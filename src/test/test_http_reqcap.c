// test_http_reqcap.c — bound the total HTTP request size (url + headers + body)
// on the upgrade ingress (pre-auth memory-exhaustion DoS + no false-positive).
//
// A single running total (request_bytes) is accumulated across on_url,
// on_header_field, on_header_value and on_body; when it exceeds
// max_request_size (default VWS_MAX_HTTP_REQUEST_SIZE, 128 KiB, settable) the
// callback fails the parse, so vws_http_msg_parse returns -1 and the server
// replies 414 (URI Too Long) if the request-line tripped it or 431 (Request
// Header Fields Too Large) if a header/body did, then closes before the
// handshake completes. This consolidates the earlier header-only cap into one
// total-request cap.
//
// Drives the real server ingress ws_svr_client_read, capturing the HTTP
// response via a stubbed on_data_out.
//   CELL 1 (url_cap):     oversized request line   -> 414 + close, no upgrade.
//   CELL 2 (header_cap):  oversized header block    -> 431 + close (the former
//                         header-flood, now rejected via the unified cap). 90
//                         lines of 1500 bytes: over the size cap and under the
//                         100-line limit, so the size cap is what trips.
//   CELL 3 (body_cap):    oversized body            -> 431 + close.
//   CELL 4 (normal):      legit request under cap    -> 101 upgrade, no reject.
//   H1-H6, HT, HF1-HF4:   the header-line limit (see the block above main).
//
// SUBJECT, NOT MODIFIED. #includes server.c. Bounded (fixed sizes, watchdog).

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"
#include "server.h"
#include "http_message.h"

#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#include "../server.c"

static const int WATCHDOG_SECONDS = 30;

static char g_out[512];
static size_t g_out_len = 0;

// True if the last captured reply was flagged "close the connection once this
// is written" (VWS_SVR_STATE_CLOSE_AFTER_WRITE).
static bool g_out_close = false;

// The connection under test has a real (initialized, never connected) handle:
// the read path stops reading on it before it sends a final error reply
// [aec5f2bce9], and that needs a handle libuv knows.
static uv_loop_t g_loop;
static uv_tcp_t  g_handle;

static void capture_data_out(vws_svr_data* data, void* x)
{
    (void)x;
    g_out_len = data->size < sizeof(g_out) - 1 ? data->size : sizeof(g_out) - 1;
    memcpy(g_out, data->data, g_out_len);
    g_out[g_out_len] = '\0';
    g_out_close = vws_is_flag(&data->flags, VWS_SVR_STATE_CLOSE_AFTER_WRITE);
    vws_svr_data_free(data);
}

static void server_read(vws_svr_cnx* cnx, const char* bytes, size_t n)
{
    uv_buf_t buf;
    buf.base = (char*)vws.malloc(n);
    memcpy(buf.base, bytes, n);
    buf.len  = n;
    ws_svr_client_read(cnx, (ssize_t)n, &buf);
}

static vws_svr* make_server(vws_svr_cnx* cnx, vws_cnx** cref)
{
    vws_svr* s = vws_svr_new(2, 0, 0);
    s->base.on_data_out = capture_data_out;

    vws_cnx* c = vws_cnx_new();
    memset(cnx, 0, sizeof(*cnx));
    cnx->server = (vws_tcp_svr*)s;
    vws_cid_clear(&cnx->cid);
    cnx->upgraded = false;
    cnx->http     = vws_http_msg_new(HTTP_REQUEST);
    cnx->data     = (char*)c;

    uv_loop_init(&g_loop);
    uv_tcp_init(&g_loop, &g_handle);
    cnx->handle = (uv_stream_t*)&g_handle;

    g_out_len = 0; g_out[0] = '\0'; g_out_close = false;
    *cref = c;
    return s;
}

static void teardown(vws_svr* s, vws_cnx* c, vws_http_msg* keep_http)
{
    vws_svr_data* d;
    while (s->base.responses.size > 0)
    {
        d = queue_pop(&s->base.responses);
        vws_svr_data_free(d);
    }
    if (keep_http != NULL) { vws_http_msg_free(keep_http); }

    uv_close((uv_handle_t*)&g_handle, NULL);
    uv_run(&g_loop, UV_RUN_DEFAULT);
    uv_loop_close(&g_loop);

    vws_cnx_free(c);
    vws_tcp_svr_free((vws_tcp_svr*)s);
}

CTEST(http_reqcap, url_cap)
{
    alarm(WATCHDOG_SECONDS);
    vws_svr_cnx cnx; vws_cnx* c; vws_svr* s = make_server(&cnx, &c);

    ASSERT_TRUE(cnx.http->max_request_size == VWS_MAX_HTTP_REQUEST_SIZE);

    // "GET /" + ~192 KiB of 'a' + " HTTP/1.1\r\n\r\n" -> URL alone exceeds 128 KiB.
    size_t url = 192u * 1024u;
    size_t cap = url + 64;
    char* req  = (char*)vws.malloc(cap);
    size_t off = 0;
    off += snprintf(req + off, cap - off, "GET /");
    memset(req + off, 'a', url); off += url;
    off += snprintf(req + off, cap - off, " HTTP/1.1\r\n\r\n");
    server_read(&cnx, req, off);
    vws.free(req);

    ASSERT_TRUE(cnx.http->request_bytes > cnx.http->max_request_size);
    ASSERT_TRUE(strstr(g_out, "414") != NULL);
    ASSERT_TRUE(strstr(g_out, "URI Too Long") != NULL);
    ASSERT_TRUE(cnx.upgraded == false);

    // [aec5f2bce9] The close rides on the reply (closed once it is written);
    // the loop thread queues nothing on the responses queue, which only it
    // reads.
    ASSERT_TRUE(g_out_close == true);
    ASSERT_TRUE(s->base.responses.size == 0);

    teardown(s, c, cnx.http);
    alarm(0);
}

CTEST(http_reqcap, header_cap)
{
    alarm(WATCHDOG_SECONDS);
    vws_svr_cnx cnx; vws_cnx* c; vws_svr* s = make_server(&cnx, &c);

    // Header block exceeding 128 KiB (the former header-flood; still rejected).
    // 90 lines of 1500-byte values (about 132 KiB): fewer lines than the
    // header-line limit (100), so the size cap is the bound that trips.
    size_t cap = 256u * 1024u;
    char*  blob = (char*)vws.malloc(cap);
    char   val[1501];
    size_t off  = 0;
    memset(val, 'v', 1500);
    val[1500] = '\0';
    off += snprintf(blob + off, cap - off, "GET / HTTP/1.1\r\n");
    for (int i = 0; i < 90; i++)
    {
        off += snprintf(blob + off, cap - off, "H%06d: %s\r\n", i, val);
    }
    server_read(&cnx, blob, off);
    vws.free(blob);

    ASSERT_TRUE(cnx.http->request_bytes > cnx.http->max_request_size);
    ASSERT_TRUE(strstr(g_out, "431") != NULL);
    ASSERT_TRUE(strstr(g_out, "Request Header Fields Too Large") != NULL);
    ASSERT_TRUE(cnx.upgraded == false);
    ASSERT_TRUE(g_out_close == true);
    ASSERT_TRUE(s->base.responses.size == 0);

    teardown(s, c, cnx.http);
    alarm(0);
}

CTEST(http_reqcap, body_cap)
{
    alarm(WATCHDOG_SECONDS);
    vws_svr_cnx cnx; vws_cnx* c; vws_svr* s = make_server(&cnx, &c);

    // A POST whose body exceeds 128 KiB.
    size_t body = 192u * 1024u;
    size_t cap  = body + 128;
    char*  req  = (char*)vws.malloc(cap);
    size_t off  = snprintf(req, cap,
        "POST /x HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n\r\n", body);
    memset(req + off, 'b', body); off += body;
    server_read(&cnx, req, off);
    vws.free(req);

    ASSERT_TRUE(cnx.http->request_bytes > cnx.http->max_request_size);
    ASSERT_TRUE(strstr(g_out, "431") != NULL);
    ASSERT_TRUE(cnx.upgraded == false);
    ASSERT_TRUE(g_out_close == true);
    ASSERT_TRUE(s->base.responses.size == 0);

    teardown(s, c, cnx.http);
    alarm(0);
}

CTEST(http_reqcap, normal_upgrade)
{
    alarm(WATCHDOG_SECONDS);
    vws_svr_cnx cnx; vws_cnx* c; vws_svr* s = make_server(&cnx, &c);

    const char* req =
        "GET /chat HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n";
    server_read(&cnx, req, strlen(req));

    ASSERT_TRUE(cnx.upgraded == true);
    ASSERT_TRUE(strstr(g_out, "101") != NULL);
    ASSERT_TRUE(strstr(g_out, "Switching Protocols") != NULL);
    ASSERT_TRUE(strstr(g_out, "414") == NULL);
    ASSERT_TRUE(strstr(g_out, "431") == NULL);
    ASSERT_TRUE(g_out_close == false);

    // http freed on upgrade.
    teardown(s, c, NULL);
    alarm(0);
}

//------------------------------------------------------------------------------
// Header-line limit (vsa f6d6a9fc09). A request takes at most
// VWS_MAX_HTTP_HEADERS (100) header lines, a reply VWS_MAX_HTTP_RESPONSE_HEADERS
// (1000); the line that would pass the limit fails the parse with 431. Each
// cell prints one line "CELL <id> PASS|FAIL k=v ..." before its asserts.
//
// LIM_NO_FIELDS is set by hand on the compile line of the red build only (never
// in CMakeLists). With it the cells that read the new fields are left out, so
// the file builds against the unchanged library. The plain build is the full
// file.
//------------------------------------------------------------------------------

// The result of feeding one buffer (or two pieces of it) to a new parser.
typedef struct
{
    int    rc;        // rc of the last call made (-1 = refused)
    bool   done;      // message complete
    size_t keys;      // entries stored in headers
    int    oversize;  // oversize_status
} lim_parse;

// Request "GET / HTTP/1.1" + n header lines + empty line. Names are distinct
// ("hNNNNN: v") or all "x" (same == true). When l50 is not NULL it gets the
// offset where the 50th header line begins and l50n its length.
static char* lim_request(size_t n, bool same, size_t* len, size_t* l50,
                         size_t* l50n)
{
    size_t cap = 32 + n * 16 + 4;
    char*  b   = (char*)vws.malloc(cap);
    size_t off = (size_t)snprintf(b, cap, "GET / HTTP/1.1\r\n");

    for (size_t i = 0; i < n; i++)
    {
        size_t start = off;

        if (same == true)
        {
            off += (size_t)snprintf(b + off, cap - off, "x: v\r\n");
        }
        else
        {
            off += (size_t)snprintf(b + off, cap - off, "h%05zu: v\r\n", i);
        }

        if (i == 49 && l50 != NULL)
        {
            *l50  = start;
            *l50n = off - start;
        }
    }

    off += (size_t)snprintf(b + off, cap - off, "\r\n");
    *len = off;

    return b;
}

// Reply "HTTP/1.1 200 OK" + n header lines, the last of them
// "Content-Length: 0", + empty line.
static char* lim_reply(size_t n, size_t* len)
{
    size_t cap = 32 + n * 20 + 4;
    char*  b   = (char*)vws.malloc(cap);
    size_t off = (size_t)snprintf(b, cap, "HTTP/1.1 200 OK\r\n");

    for (size_t i = 0; i + 1 < n; i++)
    {
        off += (size_t)snprintf(b + off, cap - off, "h%05zu: v\r\n", i);
    }

    off += (size_t)snprintf(b + off, cap - off, "Content-Length: 0\r\n\r\n");
    *len = off;

    return b;
}

static lim_parse lim_result(vws_http_msg* m, int rc)
{
    lim_parse r;
    r.rc       = rc;
    r.done     = m->done;
    r.keys     = vws_kvs_size(m->headers);
    r.oversize = m->oversize_status;

    return r;
}

// A new parser of the given mode takes the whole buffer in one call.
static lim_parse lim_parse_one(int mode, cstr b, size_t len)
{
    vws_http_msg* m  = vws_http_msg_new(mode);
    lim_parse     r  = lim_result(m, vws_http_msg_parse(m, b, len));
    vws_http_msg_free(m);

    return r;
}

// A new request parser takes the buffer in two calls, cut at byte cut. The
// second call is not made when the first refuses.
static lim_parse lim_parse_two(cstr b, size_t len, size_t cut)
{
    vws_http_msg* m  = vws_http_msg_new(HTTP_REQUEST);
    int           rc = vws_http_msg_parse(m, b, cut);

    if (rc != -1)
    {
        rc = vws_http_msg_parse(m, b + cut, len - cut);
    }

    lim_parse r = lim_result(m, rc);
    vws_http_msg_free(m);

    return r;
}

static bool lim_parsed(lim_parse r, size_t keys)
{
    return r.rc > 0 && r.done == true && r.keys == keys;
}

static bool lim_refused(lim_parse r)
{
    return r.rc == -1 && r.oversize == 431;
}

static void lim_print(cstr id, bool pass, cstr half, lim_parse r)
{
    printf("CELL %s %s %s rc=%d done=%d keys=%zu oversize=%d\n", id,
           pass ? "PASS" : "FAIL", half, r.rc, (int)r.done, r.keys,
           r.oversize);
    fflush(stdout);
}

static double lim_cpu_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);

    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

CTEST(http_reqcap, H1_100_lines_parse)
{
    alarm(WATCHDOG_SECONDS);

    size_t    len;
    char*     b = lim_request(100, false, &len, NULL, NULL);
    lim_parse r = lim_parse_one(HTTP_REQUEST, b, len);
    bool      p = lim_parsed(r, 100);

    lim_print("H1", p, "n=100", r);
    vws.free(b);

    ASSERT_TRUE(p);
    alarm(0);
}

CTEST(http_reqcap, H2_101_lines_refused)
{
    alarm(WATCHDOG_SECONDS);

    size_t    len;
    char*     b = lim_request(101, false, &len, NULL, NULL);
    lim_parse r = lim_parse_one(HTTP_REQUEST, b, len);
    bool      p = lim_refused(r);

    lim_print("H2", p, "n=101", r);
    vws.free(b);

    ASSERT_TRUE(p);
    alarm(0);
}

CTEST(http_reqcap, H3_repeated_name_counts)
{
    alarm(WATCHDOG_SECONDS);

    // 101 lines, every one named "x": each line counts.
    size_t    len;
    char*     b = lim_request(101, true, &len, NULL, NULL);
    lim_parse r = lim_parse_one(HTTP_REQUEST, b, len);
    bool      p = (r.rc == -1);

    lim_print("H3", p, "n=101 same-name", r);
    vws.free(b);

    ASSERT_TRUE(p);
    alarm(0);
}

CTEST(http_reqcap, H4_split_name_counts_once)
{
    alarm(WATCHDOG_SECONDS);

    // Two calls, cut in the middle of the 50th field name, then cut before
    // every byte of the 50th line: one new parser per cut. 100 lines parse
    // at every cut; 101 lines are refused at every cut.
    bool p100 = true;
    bool p101 = true;
    int  cuts = 0;

    for (size_t n = 100; n <= 101; n++)
    {
        size_t len, l50 = 0, l50n = 0;
        char*  b = lim_request(n, false, &len, &l50, &l50n);

        // i = 0: the cut inside the 50th field name ("h00" | "049: v");
        // i = 1 .. l50n: the cut before byte i - 1 of the 50th line (byte 3
        // is the first cut already).
        for (size_t i = 0; i <= l50n; i++)
        {
            size_t off = (i == 0) ? 3 : i - 1;

            if (i > 0 && off == 3)
            {
                continue;
            }

            lim_parse r  = lim_parse_two(b, len, l50 + off);
            bool      ok = (n == 100) ? lim_parsed(r, 100) : lim_refused(r);

            if (ok == false)
            {
                lim_print("H4", false, n == 100 ? "n=100" : "n=101", r);
                printf("CELL H4 cut=%zu (line 50 byte %zu)\n", l50 + off, off);

                if (n == 100) { p100 = false; } else { p101 = false; }
            }

            if (n == 100) { cuts++; }
        }

        vws.free(b);
    }

    printf("CELL H4 %s cuts=%d n100_all_parse=%d n101_all_refused=%d\n",
           (p100 && p101) ? "PASS" : "FAIL", cuts, (int)p100, (int)p101);
    fflush(stdout);

    ASSERT_TRUE(p100);
    ASSERT_TRUE(p101);
    alarm(0);
}

CTEST(http_reqcap, H5_reply_1000_parse_1001_refused)
{
    alarm(WATCHDOG_SECONDS);

    size_t    len;
    char*     b  = lim_reply(1000, &len);
    lim_parse r  = lim_parse_one(HTTP_RESPONSE, b, len);
    bool      ok = lim_parsed(r, 1000);
    lim_print("H5", ok, "n=1000", r);
    vws.free(b);

    b = lim_reply(1001, &len);
    lim_parse r2  = lim_parse_one(HTTP_RESPONSE, b, len);
    bool      ok2 = (r2.rc == -1);
    lim_print("H5", ok2, "n=1001", r2);
    vws.free(b);

    ASSERT_TRUE(ok);
    ASSERT_TRUE(ok2);
    alarm(0);
}

CTEST(http_reqcap, H6_reply_101_parses)
{
    alarm(WATCHDOG_SECONDS);

    // The request number does not act on a reply.
    size_t    len;
    char*     b = lim_reply(101, &len);
    lim_parse r = lim_parse_one(HTTP_RESPONSE, b, len);
    bool      p = lim_parsed(r, 101);

    lim_print("H6", p, "reply n=101", r);
    vws.free(b);

    ASSERT_TRUE(p);
    alarm(0);
}

// The descending input of the cost probe (park probe kvs_cost_probe.c): equal
// width lower-case names, empty values.
static void lim_name_of(size_t i, size_t width, char* out)
{
    for (size_t k = 0; k < width; k++)
    {
        out[width - 1 - k] = (char)('a' + (i % 26));
        i /= 26;
    }
}

static size_t lim_width_for(size_t n)
{
    size_t width = 1;
    size_t span  = 26;

    while (span < n)
    {
        span *= 26;
        width++;
    }

    return width;
}

CTEST(http_reqcap, HT_time_32000_desc)
{
    alarm(WATCHDOG_SECONDS);

    size_t n     = 32000;
    size_t width = lim_width_for(n);
    size_t cap   = 64 + n * (width + 3) + 4;
    char*  req   = (char*)vws.malloc(cap);
    size_t len   = 0;

    len += (size_t)snprintf(req + len, cap - len, "GET / HTTP/1.1\r\n");

    for (size_t i = 0; i < n; i++)
    {
        lim_name_of(n - 1 - i, width, req + len);
        len += width;
        memcpy(req + len, ":\r\n", 3);
        len += 3;
    }

    memcpy(req + len, "\r\n", 2);
    len += 2;

    vws_http_msg* m  = vws_http_msg_new(HTTP_REQUEST);
    double        t0 = lim_cpu_ms();
    int           rc = vws_http_msg_parse(m, req, len);
    double        ms = lim_cpu_ms() - t0;
    bool          p  = (rc == -1 && ms < 1000.0);

    printf("CELL HT %s n=32000 rc=%d cpu_ms=%.1f\n", p ? "PASS" : "FAIL", rc,
           ms);
    fflush(stdout);

    vws_http_msg_free(m);
    vws.free(req);

    ASSERT_TRUE(rc == -1);
    ASSERT_TRUE(ms < 1000.0);
    alarm(0);
}

// Group 2: the new fields. Left out of the red build (LIM_NO_FIELDS).
#ifndef LIM_NO_FIELDS

CTEST(http_reqcap, HF1_default_by_mode)
{
    alarm(WATCHDOG_SECONDS);

    vws_http_msg* q = vws_http_msg_new(HTTP_REQUEST);
    vws_http_msg* a = vws_http_msg_new(HTTP_RESPONSE);
    bool p = q->max_headers == VWS_MAX_HTTP_HEADERS && q->header_count == 0 &&
             a->max_headers == VWS_MAX_HTTP_RESPONSE_HEADERS &&
             a->header_count == 0;

    printf("CELL HF1 %s request_max=%zu request_count=%zu reply_max=%zu "
           "reply_count=%zu\n", p ? "PASS" : "FAIL", q->max_headers,
           q->header_count, a->max_headers, a->header_count);
    fflush(stdout);

    vws_http_msg_free(q);
    vws_http_msg_free(a);

    ASSERT_TRUE(p);
    alarm(0);
}

// A new parser of the mode with max_headers set to max takes the buffer.
static lim_parse lim_parse_max(int mode, size_t max, cstr b, size_t len)
{
    vws_http_msg* m = vws_http_msg_new(mode);
    m->max_headers  = max;
    lim_parse r     = lim_result(m, vws_http_msg_parse(m, b, len));
    vws_http_msg_free(m);

    return r;
}

CTEST(http_reqcap, HF2_zero_is_default)
{
    alarm(WATCHDOG_SECONDS);

    size_t len;
    char*  b;

    b = lim_request(100, false, &len, NULL, NULL);
    lim_parse r1 = lim_parse_max(HTTP_REQUEST, 0, b, len);
    vws.free(b);
    b = lim_request(101, false, &len, NULL, NULL);
    lim_parse r2 = lim_parse_max(HTTP_REQUEST, 0, b, len);
    vws.free(b);
    b = lim_reply(1000, &len);
    lim_parse r3 = lim_parse_max(HTTP_RESPONSE, 0, b, len);
    vws.free(b);
    b = lim_reply(1001, &len);
    lim_parse r4 = lim_parse_max(HTTP_RESPONSE, 0, b, len);
    vws.free(b);

    bool p1 = lim_parsed(r1, 100), p2 = lim_refused(r2);
    bool p3 = lim_parsed(r3, 1000), p4 = lim_refused(r4);

    lim_print("HF2", p1, "request n=100 max=0", r1);
    lim_print("HF2", p2, "request n=101 max=0", r2);
    lim_print("HF2", p3, "reply n=1000 max=0", r3);
    lim_print("HF2", p4, "reply n=1001 max=0", r4);

    ASSERT_TRUE(p1);
    ASSERT_TRUE(p2);
    ASSERT_TRUE(p3);
    ASSERT_TRUE(p4);
    alarm(0);
}

CTEST(http_reqcap, HF3_changed_field_obeyed)
{
    alarm(WATCHDOG_SECONDS);

    size_t len;
    char*  b;

    b = lim_request(5, false, &len, NULL, NULL);
    lim_parse r1 = lim_parse_max(HTTP_REQUEST, 5, b, len);
    vws.free(b);
    b = lim_request(6, false, &len, NULL, NULL);
    lim_parse r2 = lim_parse_max(HTTP_REQUEST, 5, b, len);
    vws.free(b);

    bool p1 = lim_parsed(r1, 5), p2 = lim_refused(r2);

    lim_print("HF3", p1, "n=5 max=5", r1);
    lim_print("HF3", p2, "n=6 max=5", r2);

    ASSERT_TRUE(p1);
    ASSERT_TRUE(p2);
    alarm(0);
}

CTEST(http_reqcap, HF4_no_carry)
{
    alarm(WATCHDOG_SECONDS);

    // A parser that took 100 lines, then a NEW parser takes 100 more.
    size_t    len;
    char*     b  = lim_request(100, false, &len, NULL, NULL);
    lim_parse r1 = lim_parse_one(HTTP_REQUEST, b, len);
    lim_parse r2 = lim_parse_one(HTTP_REQUEST, b, len);
    vws.free(b);

    bool p1 = lim_parsed(r1, 100), p2 = lim_parsed(r2, 100);

    lim_print("HF4", p1, "first n=100", r1);
    lim_print("HF4", p2, "second n=100", r2);

    ASSERT_TRUE(p1);
    ASSERT_TRUE(p2);
    alarm(0);
}

#endif // LIM_NO_FIELDS

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
