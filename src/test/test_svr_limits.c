// test_svr_limits.c -- connection clocks and the connection limit
// of a vws server.
//
// Clocks (a connection that has not upgraded): header clock from accept or
// from the first byte of a later request until the headers are complete; body
// clock from headers complete to body complete (whole body); idle clock on
// a kept-alive connection with no request in progress and no reply owed. The
// sweep closes, nothing is sent. Limit: at most connections_limit connections
// in the table; a refused accept is closed before any read, a refused adopt
// returns false and leaves the descriptor with the caller.
//
// Every cell prints one line "CELL <id> PASS|FAIL ..." with
// the measured times, then ASSERTs.
//
// Built on commit A (fields, no logic) with -DVWS_P1_ON_A: the cells that call
// helpers only commit B has (T11, C5) are left out there ("not built on A").
//
// Form: real servers on loopback ports, raw TCP clients (vws_cnx only where an
// upgrade is needed). Self-bounded: alarm(120) -> _Exit(99); no detached
// thread; every wait is a poll() or a bounded sleep loop; every server is
// stopped and its thread joined.
//
// SUBJECT, NOT MODIFIED: server.c is #included (statics), as the other
// test_svr_* files do.

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"
#include "server.h"
#include "socket.h"
#include "websocket.h"
#include "http_message.h"
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <strings.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include "../server.c"

// The body clock covers the whole body. With a clock between body bytes
// instead, T8 would stay open at 1500.
#define BODY_CLOCK_TOTAL 1

// Limits used by the clock cells (through the FIELDS).
#define HDR_MS  300
#define BODY_MS 600
#define IDLE_MS 900

// "EOF by X" = closed no later than X + one sweep tick + 500 ms.
#define SLACK_MS (VWS_LIMIT_SWEEP_MS + 500)

// Header limit for the cap cells, so the clocks stay out of the way.
#define CAP_HDR_MS 5000

// T16 reply body: more than the kernel buffers of both ends hold.
#define BIG_BODY (16u * 1024u * 1024u)

//------------------------------------------------------------------------------
// Watchdog, time
//------------------------------------------------------------------------------

static void on_alarm(int sig)
{
    (void)sig;
    static const char m[] = "test_svr_limits: WATCHDOG 120 s -> _Exit(99)\n";
    ssize_t w = write(2, m, sizeof(m) - 1);
    (void)w;
    _Exit(99);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_until(uint64_t t)
{
    uint64_t n;
    while ((n = now_ms()) < t)
    {
        vws_msleep((int)(t - n));
    }
}

//------------------------------------------------------------------------------
// Test handler (worker thread)
//------------------------------------------------------------------------------

// Gate for T10: the handler for /gate parks here until opened (bounded 10 s).
static pthread_mutex_t g_gate_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_gate_cv = PTHREAD_COND_INITIALIZER;
static bool            g_gate_open;
static atomic_bool     g_gate_entered;

// T16: when the big reply was handed back.
static atomic_uint_least64_t g_big_returned_ms;

// Slow request delay (ms) for /slow.
static int g_slow_ms;

static void gate_reset(void)
{
    pthread_mutex_lock(&g_gate_mx);
    g_gate_open = false;
    pthread_mutex_unlock(&g_gate_mx);
    atomic_store(&g_gate_entered, false);
}

static void gate_open(void)
{
    pthread_mutex_lock(&g_gate_mx);
    g_gate_open = true;
    pthread_cond_broadcast(&g_gate_cv);
    pthread_mutex_unlock(&g_gate_mx);
}

static void gate_wait(void)
{
    atomic_store(&g_gate_entered, true);

    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += 10;

    pthread_mutex_lock(&g_gate_mx);
    while (g_gate_open == false)
    {
        if (pthread_cond_timedwait(&g_gate_cv, &g_gate_mx, &dl) != 0)
        {
            break;
        }
    }
    pthread_mutex_unlock(&g_gate_mx);
}

static bool url_is(vws_http_msg* req, cstr path)
{
    size_t n = strlen(path);
    return req->url != NULL && req->url->size == n &&
           memcmp(req->url->data, path, n) == 0;
}

// Replies 200, keep-alive, with the request path as the body (so the order of
// pipelined replies can be read back). /slow sleeps g_slow_ms first; /slow300
// sleeps 300 ms; /gate waits on the gate; /big replies with BIG_BODY bytes.
static bool limits_http(vws_svr* s, vws_cid_t cid, vws_http_msg* req, void* ctx)
{
    (void)ctx;

    if (url_is(req, "/slow"))
    {
        vws_msleep(g_slow_ms);
    }
    else if (url_is(req, "/slow300"))
    {
        vws_msleep(300);
    }
    else if (url_is(req, "/gate"))
    {
        gate_wait();
    }

    bool   big  = url_is(req, "/big");
    size_t blen = big ? BIG_BODY : (req->url ? req->url->size : 0);

    char head[160];
    int  hn = snprintf( head, sizeof(head),
                        "HTTP/1.1 200 OK\r\n"
                        "Connection: keep-alive\r\n"
                        "Content-Length: %zu\r\n\r\n",
                        blen );

    size_t total = (size_t)hn + blen;
    char*  data  = (char*)vws.malloc(total);
    memcpy(data, head, (size_t)hn);

    if (big)
    {
        memset(data + hn, 'z', blen);
    }
    else if (blen > 0)
    {
        memcpy(data + hn, req->url->data, blen);
    }

    vws_svr_data* reply = vws_svr_data_own((vws_tcp_svr*)s, cid, (ucstr)data,
                                           total);
    vws_tcp_svr_send(reply);

    if (big)
    {
        atomic_store(&g_big_returned_ms, now_ms());
    }

    return true;
}

// Plain TCP server (T12): echo.
static void echo_data(vws_svr_data* req, void* ctx)
{
    (void)ctx;
    char* d = (char*)vws.malloc(req->size);
    memcpy(d, req->data, req->size);
    vws_svr_data* reply = vws_svr_data_own(req->server, req->cid, (ucstr)d,
                                           req->size);
    vws_svr_data_free(req);
    vws_tcp_svr_send(reply);
}

//------------------------------------------------------------------------------
// Servers
//------------------------------------------------------------------------------

typedef struct
{
    vws_tcp_svr* tcp;   // the server (a vws_svr when ws is true)
    bool         ws;
    int          port;
    uv_thread_t  tid;
} tsrv;

static int free_port(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;
    bind(fd, (struct sockaddr*)&a, sizeof(a));
    socklen_t l = sizeof(a);
    getsockname(fd, (struct sockaddr*)&a, &l);
    close(fd);
    return ntohs(a.sin_port);
}

static void run_thread(void* arg)
{
    tsrv* t = (tsrv*)arg;
    vws_tcp_svr_run(t->tcp, "127.0.0.1", t->port);
}

// New server (not started). ws: vws_svr_new + limits_http; else
// vws_tcp_svr_new + echo.
static void srv_new(tsrv* t, bool ws, int pool, int queue)
{
    memset(t, 0, sizeof(*t));
    t->ws = ws;

    if (ws)
    {
        vws_svr* s      = vws_svr_new(pool, 0, queue);
        s->process_http = limits_http;
        t->tcp          = (vws_tcp_svr*)s;
    }
    else
    {
        t->tcp             = vws_tcp_svr_new(pool, 0, queue);
        t->tcp->on_data_in = echo_data;
    }
}

static void srv_limits(tsrv* t, int hdr, int body, int idle, size_t cap)
{
    t->tcp->http_header_timeout_ms = hdr;
    t->tcp->http_body_timeout_ms   = body;
    t->tcp->http_idle_timeout_ms   = idle;
    t->tcp->max_connections        = cap;
}

static bool srv_start(tsrv* t)
{
    t->port = free_port();
    uv_thread_create(&t->tid, run_thread, t);

    for (int i = 0; i < 300 && vws_tcp_svr_is_running(t->tcp) == false; i++)
    {
        vws_msleep(10);
    }

    return vws_tcp_svr_is_running(t->tcp);
}

static void srv_stop(tsrv* t)
{
    vws_tcp_svr_stop(t->tcp);
    uv_thread_join(&t->tid);

    if (t->ws)
    {
        vws_svr_free((vws_svr*)t->tcp);
    }
    else
    {
        vws_tcp_svr_free(t->tcp);
    }
}

static uint32_t conns(tsrv* t)
{
    return (uint32_t)atomic_load(&t->tcp->connections);
}

// Wait (bounded) until the connection count is n. True if it got there.
static bool wait_conns(tsrv* t, uint32_t n, int bound_ms)
{
    uint64_t end = now_ms() + (uint64_t)bound_ms;

    while (conns(t) != n)
    {
        if (now_ms() >= end)
        {
            return false;
        }
        vws_msleep(10);
    }

    return true;
}

// The first connection in the server's table (white box; T10 only).
static vws_svr_cnx* first_cnx(tsrv* t)
{
    address_pool* p = t->tcp->cpool;

    for (uint32_t i = 0; i < p->capacity; i++)
    {
        if (p->slots[i] != 0)
        {
            return (vws_svr_cnx*)p->slots[i];
        }
    }

    return NULL;
}

//------------------------------------------------------------------------------
// Raw TCP clients
//------------------------------------------------------------------------------

static int cli_connect_rcvbuf(int port, int rcvbuf)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (rcvbuf > 0)
    {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = htons((uint16_t)port);

    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0)
    {
        close(fd);
        return -1;
    }

    return fd;
}

static int cli_connect(int port)
{
    return cli_connect_rcvbuf(port, 0);
}

static bool cli_send(int fd, cstr s, size_t n)
{
    size_t off = 0;

    while (off < n)
    {
        ssize_t w = send(fd, s + off, n - off, MSG_NOSIGNAL);
        if (w <= 0)
        {
            return false;
        }
        off += (size_t)w;
    }

    return true;
}

static bool cli_sends(int fd, cstr s)
{
    return cli_send(fd, s, strlen(s));
}

// Open = a non-blocking peek gives EAGAIN (nothing to read, not closed).
static bool cli_open(int fd)
{
    char    c;
    ssize_t r = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

// Read until the peer closes (recv 0 or ECONNRESET), discarding data, until
// the absolute deadline. Returns the time of the close, or 0 if still open at
// the deadline. *bytes (optional) counts what was read.
static uint64_t cli_wait_eof(int fd, uint64_t deadline, size_t* bytes)
{
    char buf[65536];

    while (true)
    {
        uint64_t n = now_ms();
        if (n >= deadline)
        {
            return 0;
        }

        struct pollfd p = { fd, POLLIN, 0 };
        int pr          = poll(&p, 1, (int)(deadline - n));

        if (pr <= 0)
        {
            continue;
        }

        ssize_t r = recv(fd, buf, sizeof(buf), 0);

        if (r == 0 || (r < 0 && errno == ECONNRESET))
        {
            return now_ms();
        }

        if (r > 0 && bytes != NULL)
        {
            *bytes += (size_t)r;
        }
    }
}

// Reply reader: a per-connection buffer, complete replies are taken from the
// front. A reply is "HTTP/1.1 ..." + headers + Content-Length body.
typedef struct
{
    char   buf[8192];
    size_t len;
} rbuf;

// Try to take one complete reply from rb; its body (if any) into body/blen.
static bool rbuf_take(rbuf* rb, char* body, size_t bodysz, size_t* blen)
{
    char* end = NULL;

    for (size_t i = 0; i + 3 < rb->len; i++)
    {
        if (memcmp(rb->buf + i, "\r\n\r\n", 4) == 0)
        {
            end = rb->buf + i + 4;
            break;
        }
    }

    if (end == NULL)
    {
        return false;
    }

    size_t cl  = 0;
    char*  clp = NULL;

    for (char* p = rb->buf; p + 15 < end; p++)
    {
        if (strncasecmp(p, "Content-Length:", 15) == 0)
        {
            clp = p + 15;
            break;
        }
    }

    if (clp != NULL)
    {
        cl = (size_t)strtoul(clp, NULL, 10);
    }

    size_t hl = (size_t)(end - rb->buf);

    if (rb->len < hl + cl)
    {
        return false;
    }

    if (body != NULL)
    {
        size_t c = cl < bodysz - 1 ? cl : bodysz - 1;
        memcpy(body, end, c);
        body[c] = 0;
        if (blen)
        {
            *blen = c;
        }
    }

    memmove(rb->buf, rb->buf + hl + cl, rb->len - hl - cl);
    rb->len -= hl + cl;

    return true;
}

// Read one complete reply within bound_ms. body: its body, NUL-terminated.
static bool cli_reply(int fd, rbuf* rb, char* body, size_t bodysz, int bound_ms)
{
    uint64_t end = now_ms() + (uint64_t)bound_ms;

    while (true)
    {
        if (rbuf_take(rb, body, bodysz, NULL))
        {
            return true;
        }

        uint64_t n = now_ms();
        if (n >= end || rb->len == sizeof(rb->buf))
        {
            return false;
        }

        struct pollfd p = { fd, POLLIN, 0 };
        if (poll(&p, 1, (int)(end - n)) <= 0)
        {
            continue;
        }

        ssize_t r = recv(fd, rb->buf + rb->len, sizeof(rb->buf) - rb->len, 0);
        if (r <= 0)
        {
            return false;
        }
        rb->len += (size_t)r;
    }
}

// GET path on fd and read the reply.
static bool cli_get(int fd, cstr path, int bound_ms)
{
    char req[128];
    snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", path);

    rbuf rb;
    rb.len = 0;
    return cli_sends(fd, req) && cli_reply(fd, &rb, NULL, 0, bound_ms);
}

//------------------------------------------------------------------------------
// ws client (upgrade + PING/PONG)
//------------------------------------------------------------------------------

static vws_cnx* ws_connect(int port)
{
    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/websocket", port);

    vws_cnx* c = vws_cnx_new();

    if (vws_connect(c, uri) == false)
    {
        vws_cnx_free(c);
        return NULL;
    }

    vws_socket_set_timeout((vws_socket*)c, 1);
    return c;
}

// Send a PING and see its PONG (the client consumes the PONG and clears
// ping_outstanding). Bounded by the 1 s socket timeout.
static bool ws_ping_pong(vws_cnx* c)
{
    c->ping_outstanding = true;

    if (vws_frame_send(c, vws_frame_new((ucstr)"p", 1, PING_FRAME)) <= 0)
    {
        return false;
    }

    for (int i = 0; i < 3 && c->ping_outstanding; i++)
    {
        vws_frame* f = vws_frame_recv(c);
        if (f != NULL)
        {
            vws_frame_free(f);
        }
    }

    return c->ping_outstanding == false;
}

static void ws_close(vws_cnx* c)
{
    if (c != NULL)
    {
        vws_disconnect(c);
        vws_cnx_free(c);
    }
}

//------------------------------------------------------------------------------
// Reporting
//------------------------------------------------------------------------------

static void cell(cstr id, bool pass, cstr fmt, ...)
{
    char    m[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    fprintf(stderr, "CELL %s %s %s\n", id, pass ? "PASS" : "FAIL", m);
}

// Elapsed ms from t0 to t, or -1 when t is 0 (no close seen).
static long el(uint64_t t, uint64_t t0)
{
    return t == 0 ? -1 : (long)(t - t0);
}

// A ws server with the clock-cell limits, started.
static bool clock_srv(tsrv* t, int pool, int queue)
{
    srv_new(t, true, pool, queue);
    srv_limits(t, HDR_MS, BODY_MS, IDLE_MS, 0);
    return srv_start(t);
}

//------------------------------------------------------------------------------
// Clocks
//------------------------------------------------------------------------------

// T1 RED silent: open at 150; EOF by 300.
CTEST(limits, T1_silent)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int      fd = cli_connect(t.port);
    uint64_t t0 = now_ms();
    ASSERT_TRUE(fd >= 0);

    sleep_until(t0 + 150);
    bool     open150 = cli_open(fd);
    uint64_t tc      = cli_wait_eof(fd, t0 + HDR_MS + SLACK_MS, NULL);
    bool     pass    = open150 && tc != 0;

    cell("T1", pass, "open@150=%d eof_ms=%ld (limit %d+%d)", open150,
         el(tc, t0), HDR_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T2 RED slow headers: 1 byte every 50 ms, never finished: EOF by 300.
CTEST(limits, T2_slow_headers)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int      fd = cli_connect(t.port);
    uint64_t t0 = now_ms();
    ASSERT_TRUE(fd >= 0);

    cstr     req = "GET /aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                   "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa HTTP/1.1";
    size_t   i   = 0;
    uint64_t tc  = 0;

    while (tc == 0 && now_ms() < t0 + HDR_MS + SLACK_MS)
    {
        if (i < strlen(req))
        {
            send(fd, req + i++, 1, MSG_NOSIGNAL);
        }

        uint64_t d = now_ms() + 50;
        tc         = cli_wait_eof(fd, d, NULL);
    }

    bool pass = tc != 0;
    cell("T2", pass, "bytes_sent=%zu eof_ms=%ld (limit %d+%d)", i,
         el(tc, t0), HDR_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T3 CTL upgrade, then silent: open at 2000; a PING gets its PONG.
CTEST(limits, T3_upgraded_not_timed)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    vws_cnx* c  = ws_connect(t.port);
    uint64_t t0 = now_ms();
    ASSERT_TRUE(c != NULL);

    sleep_until(t0 + 2000);
    bool pong = ws_ping_pong(c);

    cell("T3", pong, "upgraded, silent 2000 ms, ping->pong=%d", pong);

    ws_close(c);
    srv_stop(&t);
    ASSERT_TRUE(pong);
}

// T4 RED idle kept-alive: GET + reply, silent. Open at 700 after the reply;
// EOF by 900 after the reply.
CTEST(limits, T4_idle)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    bool     got = cli_get(fd, "/a", 2000);
    uint64_t tr  = now_ms();

    sleep_until(tr + 700);
    bool     open700 = cli_open(fd);
    uint64_t tc      = cli_wait_eof(fd, tr + IDLE_MS + SLACK_MS, NULL);
    bool     pass    = got && open700 && tc != 0;

    cell("T4", pass, "reply=%d open@700=%d eof_ms=%ld after reply (limit %d+%d)",
         got, open700, el(tc, tr), IDLE_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T5 RED second request: GET + reply, wait 400, GET + reply, then 10 bytes of
// a third and stop: EOF by 300 after those bytes.
CTEST(limits, T5_second_request)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    bool g1 = cli_get(fd, "/a", 2000);
    vws_msleep(400);
    bool g2 = cli_get(fd, "/b", 2000);

    cli_send(fd, "GET /c HTT", 10);
    uint64_t tb   = now_ms();
    uint64_t tc   = cli_wait_eof(fd, tb + HDR_MS + SLACK_MS, NULL);
    bool     pass = g1 && g2 && tc != 0;

    cell("T5", pass, "reply1=%d reply2=%d eof_ms=%ld after bytes (limit %d+%d)",
         g1, g2, el(tc, tb), HDR_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T6 CTL slow worker: the handler sleeps 2500 ms; the reply arrives; open 300
// after it (no clock while the worker computes).
CTEST(limits, T6_slow_worker)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));
    g_slow_ms = 2500;

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    uint64_t t0  = now_ms();
    bool     got = cli_get(fd, "/slow", 5000);
    uint64_t tr  = now_ms();

    sleep_until(tr + 300);
    bool open300 = cli_open(fd);
    bool pass    = got && open300;

    cell("T6", pass, "reply=%d after %ld ms, open@300 after reply=%d", got,
         (long)(tr - t0), open300);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T7 RED body never sent: POST, Content-Length 1000, headers only. Open at
// 450; EOF by 600 after the headers.
CTEST(limits, T7_body_never_sent)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    cli_sends(fd, "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n\r\n");
    uint64_t th = now_ms();

    sleep_until(th + 450);
    bool     open450 = cli_open(fd);
    uint64_t tc      = cli_wait_eof(fd, th + BODY_MS + SLACK_MS, NULL);
    bool     pass    = open450 && tc != 0;

    cell("T7", pass, "open@450=%d eof_ms=%ld after headers (limit %d+%d)",
         open450, el(tc, th), BODY_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T8 body that keeps moving: same POST, 1 body byte every 100 ms. With the
// whole-body clock (BODY_CLOCK_TOTAL 1): EOF by 600 after the headers. With a
// clock between body bytes it would be open at 1500.
CTEST(limits, T8_moving_body)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    cli_sends(fd, "POST /p HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n\r\n");
    uint64_t th   = now_ms();
    uint64_t tc   = 0;
    int      sent = 0;

    while (tc == 0 && now_ms() < th + 1500)
    {
        send(fd, "b", 1, MSG_NOSIGNAL);
        sent++;
        tc = cli_wait_eof(fd, now_ms() + 100, NULL);
    }

#if BODY_CLOCK_TOTAL
    bool pass = tc != 0 && tc <= th + BODY_MS + SLACK_MS;
    cell("T8", pass, "(c) total: body_bytes=%d eof_ms=%ld after headers "
         "(limit %d+%d)", sent, el(tc, th), BODY_MS, SLACK_MS);
#else
    bool pass = tc == 0 && cli_open(fd);
    cell("T8", pass, "(b) gap: body_bytes=%d open@1500=%d", sent, pass);
#endif

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T9 CTL pipelined (one worker): two GETs in one write, the handler sleeps
// 1200 ms on the first. Both replies, in order. T9t (fails without the
// clocks): then silent, EOF by 900 after the last reply.
CTEST(limits, T9_pipelined)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 1, 0));
    g_slow_ms = 1200;

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    cli_sends(fd, "GET /slow HTTP/1.1\r\nHost: x\r\n\r\n"
                  "GET /b HTTP/1.1\r\nHost: x\r\n\r\n");

    rbuf rb;
    rb.len = 0;
    char b1[32] = "", b2[32] = "";
    bool r1 = cli_reply(fd, &rb, b1, sizeof(b1), 4000);
    bool r2 = r1 && cli_reply(fd, &rb, b2, sizeof(b2), 2000);
    uint64_t tr = now_ms();

    bool pass = r1 && r2 && strcmp(b1, "/slow") == 0 && strcmp(b2, "/b") == 0;
    cell("T9", pass, "replies=%d,%d bodies='%s','%s'", r1, r2, b1, b2);

    uint64_t tc    = cli_wait_eof(fd, tr + IDLE_MS + SLACK_MS, NULL);
    bool     tpass = pass && tc != 0;
    cell("T9t", tpass, "eof_ms=%ld after last reply (limit %d+%d)",
         el(tc, tr), IDLE_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
    ASSERT_TRUE(tpass);
}

// T10 CTL queue full: one worker, requests queue of 1. The worker is held in
// the handler (gate), a second request fills the queue, a third pauses the
// connection (read_paused), half of a fourth is sent, hold 1200 ms (no cut
// while the pause is ours). Open the gate, send the rest at once, read all 4
// replies. T10t (fails without the clocks): then silent, EOF by 900 after
// the last.
CTEST(limits, T10_queue_full)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 1, 1));
    gate_reset();

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    cli_sends(fd, "GET /gate HTTP/1.1\r\nHost: x\r\n\r\n");

    for (int i = 0; i < 200 && atomic_load(&g_gate_entered) == false; i++)
    {
        vws_msleep(10);
    }
    bool entered = atomic_load(&g_gate_entered);

    cli_sends(fd, "GET /b HTTP/1.1\r\nHost: x\r\n\r\n");
    vws_msleep(100);
    cli_sends(fd, "GET /c HTTP/1.1\r\nHost: x\r\n\r\n");

    bool paused = false;
    for (int i = 0; i < 200 && paused == false; i++)
    {
        vws_svr_cnx* c = first_cnx(&t);
        paused         = (c != NULL && c->read_paused);
        if (paused == false)
        {
            vws_msleep(10);
        }
    }

    cli_sends(fd, "GET /d HTTP/1.1\r\nHo");
    vws_msleep(1200);
    bool open_hold = cli_open(fd);

    gate_open();
    cli_sends(fd, "st: x\r\n\r\n");

    rbuf rb;
    rb.len   = 0;
    int  got = 0;
    char b[32];
    while (got < 4 && cli_reply(fd, &rb, b, sizeof(b), 3000))
    {
        got++;
    }
    uint64_t tr = now_ms();

    bool pass = entered && paused && open_hold && got == 4;
    cell("T10", pass, "worker_held=%d read_paused=%d open_after_1200=%d "
         "replies=%d/4", entered, paused, open_hold, got);

    uint64_t tc    = cli_wait_eof(fd, tr + IDLE_MS + SLACK_MS, NULL);
    bool     tpass = pass && tc != 0;
    cell("T10t", tpass, "eof_ms=%ld after last reply (limit %d+%d)",
         el(tc, tr), IDLE_MS, SLACK_MS);

    gate_open();
    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
    ASSERT_TRUE(tpass);
}

#ifndef VWS_P1_ON_A
// T11 RED (B only) defaults: the helpers the sweep uses; fresh servers.
CTEST(limits, T11_defaults)
{
    bool h = svr_limit_ms(0, VWS_HTTP_HEADER_TIMEOUT_MS) == 10000 &&
             svr_limit_ms(0, VWS_HTTP_IDLE_TIMEOUT_MS) == 60000 &&
             svr_limit_ms(0, VWS_HTTP_BODY_TIMEOUT_MS) == 30000 &&
             svr_limit_ms(-5, VWS_HTTP_HEADER_TIMEOUT_MS) == 10000 &&
             svr_limit_ms(300, VWS_HTTP_HEADER_TIMEOUT_MS) == 300;

    vws_svr*     ws  = vws_svr_new(1, 0, 0);
    vws_tcp_svr* tcp = vws_tcp_svr_new(1, 0, 0);
    vws_tcp_svr* wb  = (vws_tcp_svr*)ws;

    bool f = wb->max_connections == 0 && wb->http_header_timeout_ms == 0 &&
             wb->http_idle_timeout_ms == 0 && wb->http_body_timeout_ms == 0 &&
             wb->on_limit_sweep != NULL && tcp->on_limit_sweep == NULL &&
             wb->unauth_max_message_size == 0 &&
             wb->unauth_max_frame_size == 0;

    // A fresh server (not run): no limit fixed yet, the default stands.
    size_t dl = svr_connections_limit(wb);
    bool   d  = wb->connections_limit == 0 && dl == 10000;

    cell("T11", h && f && d,
         "helpers=%d fresh_fields=%d fresh_limit=%zu (connections_limit %zu)",
         h, f, dl, wb->connections_limit);

    vws_svr_free(ws);
    vws_tcp_svr_free(tcp);
    ASSERT_TRUE(h && f && d);
}
#endif

// T12 CTL plain TCP server (no ws) with the three fields set: a silent
// connection is open at 2000.
CTEST(limits, T12_plain_tcp)
{
    tsrv t;
    srv_new(&t, false, 2, 0);
    srv_limits(&t, HDR_MS, BODY_MS, IDLE_MS, 0);
    ASSERT_TRUE(srv_start(&t));

    int      fd = cli_connect(t.port);
    uint64_t t0 = now_ms();
    ASSERT_TRUE(fd >= 0);

    sleep_until(t0 + 2000);
    bool open = cli_open(fd);
    cell("T12", open, "plain tcp, silent, open@2000=%d", open);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(open);
}

// T13 RED heartbeat off (ping_interval_ms 0, pong_deadline_ms 0, no peers):
// T1 again. Proves the tick is armed without the heartbeat.
CTEST(limits, T13_heartbeat_off)
{
    tsrv t;
    srv_new(&t, true, 2, 0);
    srv_limits(&t, HDR_MS, BODY_MS, IDLE_MS, 0);
    t.tcp->ping_interval_ms = 0;
    t.tcp->pong_deadline_ms = 0;
    ASSERT_TRUE(srv_start(&t));

    int      fd = cli_connect(t.port);
    uint64_t t0 = now_ms();
    ASSERT_TRUE(fd >= 0);

    sleep_until(t0 + 150);
    bool     open150 = cli_open(fd);
    uint64_t tc      = cli_wait_eof(fd, t0 + HDR_MS + SLACK_MS, NULL);
    bool     pass    = open150 && tc != 0;

    cell("T13", pass, "heartbeat off: open@150=%d eof_ms=%ld (limit %d+%d)",
         open150, el(tc, t0), HDR_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T14 RED inetd (form of test_inetd_server.c): a silent client on the one
// connection; the run returns by 300.
typedef struct
{
    vws_tcp_svr*     tcp;
    int              fd;
    atomic_uint_least64_t done_ms;
} inetd_arg;

static void inetd_thread(void* arg)
{
    inetd_arg* a = (inetd_arg*)arg;
    vws_tcp_svr_inetd_run(a->tcp, a->fd);
    atomic_store(&a->done_ms, now_ms());
}

CTEST(limits, T14_inetd)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(lfd, (struct sockaddr*)&a, sizeof(a));
    listen(lfd, 1);
    socklen_t l = sizeof(a);
    getsockname(lfd, (struct sockaddr*)&a, &l);

    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(connect(cfd, (struct sockaddr*)&a, l) == 0);
    int afd = accept(lfd, NULL, NULL);
    close(lfd);
    ASSERT_TRUE(afd >= 0);

    vws_svr* s      = vws_svr_new(2, 0, 0);
    s->process_http = limits_http;
    vws_tcp_svr* tc = (vws_tcp_svr*)s;
    tc->http_header_timeout_ms = HDR_MS;
    tc->state                  = VS_RUNNING;

    inetd_arg ia;
    ia.tcp = tc;
    ia.fd  = afd;
    atomic_store(&ia.done_ms, 0);

    uv_thread_t tid;
    uint64_t    t0 = now_ms();
    uv_thread_create(&tid, inetd_thread, &ia);

    while (atomic_load(&ia.done_ms) == 0 && now_ms() < t0 + HDR_MS + SLACK_MS)
    {
        vws_msleep(10);
    }

    uint64_t td   = atomic_load(&ia.done_ms);
    bool     pass = td != 0;
    cell("T14", pass, "inetd run returned at %ld ms (limit %d+%d)", el(td, t0),
         HDR_MS, SLACK_MS);

    if (td == 0)
    {
        // Not cut (RED): close the client only; the inetd run ends when its one
        // connection closes. The test thread does not stop the run itself.
        close(cfd);
        cfd = -1;
    }

    uv_thread_join(&tid);

    if (cfd >= 0)
    {
        close(cfd);
    }

    vws_svr_free(s);
    ASSERT_TRUE(pass);
}

// T15 CTL answer to a gone connection: GET /slow300, the client closes at
// once; a second connection is then served; connections returns to 0.
CTEST(limits, T15_reply_to_gone)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);
    cli_sends(fd, "GET /slow300 HTTP/1.1\r\nHost: x\r\n\r\n");
    close(fd);

    vws_msleep(500);   // the handler has returned into a gone cid

    int fd2 = cli_connect(t.port);
    ASSERT_TRUE(fd2 >= 0);
    bool got = cli_get(fd2, "/a", 2000);
    close(fd2);

    bool zero = wait_conns(&t, 0, 1000);
    bool pass = got && zero;
    cell("T15", pass, "second served=%d connections->0=%d (now %u)", got, zero,
         conns(&t));

    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// T16 RED cut with the reply unsent: the client (SO_RCVBUF 4096)
// sends one GET and never reads; the handler replies 16 MiB and returns. The
// connection is cut by idle 900 after the handler returned (connections -> 0);
// then the client reads to the end: more than 0 bytes, fewer than the reply,
// ending in 0 or ECONNRESET.
CTEST(limits, T16_cut_reply_unsent)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));
    atomic_store(&g_big_returned_ms, 0);

    int fd = cli_connect_rcvbuf(t.port, 4096);
    ASSERT_TRUE(fd >= 0);
    cli_sends(fd, "GET /big HTTP/1.1\r\nHost: x\r\n\r\n");

    for (int i = 0; i < 500 && atomic_load(&g_big_returned_ms) == 0; i++)
    {
        vws_msleep(10);
    }
    uint64_t tret = atomic_load(&g_big_returned_ms);

    bool     cut    = false;
    bool     held   = false;
    uint64_t tz     = 0;
    if (tret != 0)
    {
        // Lower bound: still there at 700 ms after the handler returned.
        sleep_until(tret + 700);
        held = conns(&t) == 1;

        uint64_t dl = tret + IDLE_MS + SLACK_MS;
        while (now_ms() < dl && conns(&t) != 0)
        {
            vws_msleep(10);
        }
        cut = conns(&t) == 0;
        tz  = now_ms();
    }

    size_t   bytes = 0;
    uint64_t tc    = cli_wait_eof(fd, now_ms() + 5000, &bytes);
    size_t   full  = BIG_BODY + 60;   // header is about 60 bytes

    bool pass = tret != 0 && held && cut && tc != 0 && bytes > 0 &&
                bytes < BIG_BODY;
    cell("T16", pass, "handler_returned=%d held@700=%d cut=%d at %ld ms after "
         "return (limit %d+%d) client_read=%zu of ~%zu end=%d", tret != 0,
         held, cut, el(cut ? tz : 0, tret), IDLE_MS, SLACK_MS, bytes, full,
         tc != 0);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

//------------------------------------------------------------------------------
// Connection limit (header limit CAP_HDR_MS except C6)
//------------------------------------------------------------------------------

static bool cap_srv(tsrv* t, size_t cap, int hdr)
{
    srv_new(t, true, 2, 0);
    srv_limits(t, hdr, BODY_MS, CAP_HDR_MS * 2, cap);
    return srv_start(t);
}

// Holds 4: one upgraded ws client + three raw. Returns true when all 4 are in.
static bool hold_four(tsrv* t, vws_cnx** ws, int raw[3])
{
    *ws = ws_connect(t->port);

    for (int i = 0; i < 3; i++)
    {
        raw[i] = cli_connect(t->port);
    }

    return *ws != NULL && raw[0] >= 0 && raw[1] >= 0 && raw[2] >= 0 &&
           wait_conns(t, 4, 1000);
}

static void drop_four(vws_cnx* ws, int raw[3])
{
    ws_close(ws);
    for (int i = 0; i < 3; i++)
    {
        if (raw[i] >= 0)
        {
            close(raw[i]);
        }
    }
}

// C1 RED cap 4: four held; the fifth sees EOF within 1 s; the four still
// answer (PING on the upgraded one, GET on a raw one); never above 4.
CTEST(limits, C1_cap)
{
    tsrv t;
    ASSERT_TRUE(cap_srv(&t, 4, CAP_HDR_MS));

    vws_cnx* ws;
    int      raw[3];
    bool     four = hold_four(&t, &ws, raw);

    int      f5  = cli_connect(t.port);
    uint64_t t0  = now_ms();
    uint32_t max = 0;
    uint64_t tc  = 0;

    while (tc == 0 && now_ms() < t0 + 1000)
    {
        uint32_t c = conns(&t);
        max        = c > max ? c : max;
        tc         = cli_wait_eof(f5, now_ms() + 20, NULL);
    }
    uint32_t c = conns(&t);
    max        = c > max ? c : max;

    bool pong = ws != NULL && ws_ping_pong(ws);
    bool get  = raw[0] >= 0 && cli_get(raw[0], "/a", 2000);
    bool pass = four && tc != 0 && pong && get && max <= 4;

    cell("C1", pass, "four_in=%d fifth_eof_ms=%ld ping=%d get=%d max_conns=%u",
         four, el(tc, t0), pong, get, max);

    if (f5 >= 0)
    {
        close(f5);
    }
    drop_four(ws, raw);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// C2 RED after C1: close one of the four, wait until connections == 3,
// then a new connection is kept at 1 s.
CTEST(limits, C2_slot_freed)
{
    tsrv t;
    ASSERT_TRUE(cap_srv(&t, 4, CAP_HDR_MS));

    vws_cnx* ws;
    int      raw[3];
    bool     four = hold_four(&t, &ws, raw);

    close(raw[1]);
    raw[1]     = -1;
    bool three = wait_conns(&t, 3, 1000);

    int      fn = cli_connect(t.port);
    uint64_t t0 = now_ms();
    sleep_until(t0 + 1000);
    bool open = fn >= 0 && cli_open(fn);
    bool pass = four && three && open;

    cell("C2", pass, "four_in=%d back_to_3=%d (now %u) new_open@1000=%d", four,
         three, conns(&t), open);

    if (fn >= 0)
    {
        close(fn);
    }
    drop_four(ws, raw);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// C3 RED adopt: run_adopt server, cap 1, one adopted; a second
// vws_tcp_svr_adopt returns false and the descriptor is still open and the
// caller's (F_GETFD != -1); the test closes it. If adopt returned true the
// server owns it and the test must not close it.
static void run_adopt_thread(void* arg)
{
    vws_tcp_svr_run_adopt((vws_tcp_svr*)arg);
}

static int make_pair(int* client)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(lfd, (struct sockaddr*)&a, sizeof(a));
    listen(lfd, 1);
    socklen_t l = sizeof(a);
    getsockname(lfd, (struct sockaddr*)&a, &l);
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    connect(cfd, (struct sockaddr*)&a, l);
    int afd = accept(lfd, NULL, NULL);
    close(lfd);
    *client = cfd;
    return afd;
}

CTEST(limits, C3_adopt_refused)
{
    vws_svr* s      = vws_svr_new(2, 0, 0);
    s->process_http = limits_http;
    tsrv t;
    memset(&t, 0, sizeof(t));
    t.tcp                        = (vws_tcp_svr*)s;
    t.ws                         = true;
    t.tcp->max_connections       = 1;
    t.tcp->http_header_timeout_ms = CAP_HDR_MS;

    uv_thread_create(&t.tid, run_adopt_thread, t.tcp);
    for (int i = 0; i < 300 && vws_tcp_svr_is_running(t.tcp) == false; i++)
    {
        vws_msleep(10);
    }
    ASSERT_TRUE(vws_tcp_svr_is_running(t.tcp));

    int  c1, c2;
    int  a1    = make_pair(&c1);
    int  a2    = make_pair(&c2);
    bool ok1   = vws_tcp_svr_adopt(t.tcp, a1);
    bool one   = wait_conns(&t, 1, 1000);
    bool ok2   = vws_tcp_svr_adopt(t.tcp, a2);
    bool still = ok2 == false && fcntl(a2, F_GETFD) != -1;
    bool pass  = ok1 && one && ok2 == false && still;

    cell("C3", pass, "first_adopt=%d conns_1=%d second_adopt=%d "
         "fd_still_open_and_ours=%d", ok1, one, ok2, still);

    if (ok2 == false)
    {
        close(a2);
    }
    close(c1);
    close(c2);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// C4 RED outbound: cap 1, one inbound held; a peer link to a second test
// server connects (never refused); connections == 2; a new inbound is refused.
static vws_sockfd_t peer_dial(vws_peer* p, void* x)
{
    (void)x;
    int fd = cli_connect(p->port);
    return fd < 0 ? VWS_INVALID_SOCKET : fd;
}

CTEST(limits, C4_outbound_counts)
{
    tsrv other;
    srv_new(&other, true, 2, 0);
    ASSERT_TRUE(srv_start(&other));

    tsrv t;
    srv_new(&t, true, 2, 0);
    srv_limits(&t, CAP_HDR_MS, BODY_MS, CAP_HDR_MS * 2, 1);
    ASSERT_TRUE(srv_start(&t));

    int  in1 = cli_connect(t.port);
    bool one = wait_conns(&t, 1, 1000);

    vws_peer* p   = vws_tcp_svr_peer_add(t.tcp, "127.0.0.1", other.port,
                                         peer_dial, NULL);
    bool      two = p != NULL && wait_conns(&t, 2, 5000);

    int      in2 = cli_connect(t.port);
    uint64_t t0  = now_ms();
    uint64_t tc  = in2 >= 0 ? cli_wait_eof(in2, t0 + 1000, NULL) : 0;
    bool     pass = one && two && tc != 0;

    cell("C4", pass, "inbound_1=%d peer_link_counted(2)=%d (now %u) "
         "new_inbound_eof_ms=%ld", one, two, conns(&t), el(tc, t0));

    if (in2 >= 0)
    {
        close(in2);
    }
    if (in1 >= 0)
    {
        close(in1);
    }
    srv_stop(&t);
    srv_stop(&other);
    ASSERT_TRUE(pass);
}

#ifndef VWS_P1_ON_A
// C5 RED (B only) default limit from the descriptor limit (a server not run).
CTEST(limits, C5_default_limit)
{
    struct rlimit saved;
    ASSERT_TRUE(getrlimit(RLIMIT_NOFILE, &saved) == 0);

    vws_tcp_svr* s = vws_tcp_svr_new(1, 0, 0);
    struct rlimit r = saved;

    r.rlim_cur = 1024;
    setrlimit(RLIMIT_NOFILE, &r);
    svr_connections_limit_init(s);
    size_t l1024 = s->connections_limit;

    r.rlim_cur = 400;
    setrlimit(RLIMIT_NOFILE, &r);
    svr_connections_limit_init(s);
    size_t l400 = s->connections_limit;

    size_t l4096  = 0;
    bool   skip4k = saved.rlim_max != RLIM_INFINITY && saved.rlim_max < 4096;
    if (skip4k == false)
    {
        r.rlim_cur = 4096;
        setrlimit(RLIMIT_NOFILE, &r);
        svr_connections_limit_init(s);
        l4096 = s->connections_limit;
    }

    size_t l65536 = 0;
    bool   skip   = saved.rlim_max != RLIM_INFINITY && saved.rlim_max < 65536;
    if (skip == false)
    {
        r.rlim_cur = 65536;
        setrlimit(RLIMIT_NOFILE, &r);
        svr_connections_limit_init(s);
        l65536 = s->connections_limit;
    }

    r.rlim_cur = 1024;
    setrlimit(RLIMIT_NOFILE, &r);
    s->max_connections = 50;
    svr_connections_limit_init(s);
    size_t l50 = s->connections_limit;

    setrlimit(RLIMIT_NOFILE, &saved);
    vws_tcp_svr_free(s);

    bool pass = l1024 == 768 && l400 == 200 && l50 == 50 &&
                (skip4k || l4096 == 3840) && (skip || l65536 == 10000);

    if (skip4k)
    {
        fprintf(stderr, "C5: SKIP arm 4096 (hard limit %lu)\n",
                (unsigned long)saved.rlim_max);
    }

    if (skip)
    {
        fprintf(stderr, "C5: SKIP arm 65536 (hard limit %lu)\n",
                (unsigned long)saved.rlim_max);
    }

    cell("C5", pass,
         "soft1024->%zu soft400->%zu soft4096->%zu%s soft65536->%zu%s "
         "max50->%zu",
         l1024, l400, l4096, skip4k ? "(skipped)" : "",
         l65536, skip ? "(skipped)" : "", l50);
    ASSERT_TRUE(pass);
}
#endif

// C6 RED cap + clock: cap 2, header 300. Two silent connections take both
// slots, a third is refused; by 300 both are cut; then a fourth is served.
CTEST(limits, C6_cap_and_clock)
{
    tsrv t;
    ASSERT_TRUE(cap_srv(&t, 2, HDR_MS));

    int      s1  = cli_connect(t.port);
    int      s2  = cli_connect(t.port);
    uint64_t t0  = now_ms();
    bool     two = wait_conns(&t, 2, 1000);

    int      s3 = cli_connect(t.port);
    uint64_t t3 = cli_wait_eof(s3, now_ms() + 1000, NULL);

    uint64_t e1   = cli_wait_eof(s1, t0 + HDR_MS + SLACK_MS, NULL);
    uint64_t e2   = cli_wait_eof(s2, t0 + HDR_MS + SLACK_MS, NULL);
    bool     zero = wait_conns(&t, 0, 1000);

    int  s4   = cli_connect(t.port);
    bool get  = s4 >= 0 && cli_get(s4, "/a", 2000);
    bool pass = two && t3 != 0 && e1 != 0 && e2 != 0 && zero && get;

    cell("C6", pass, "two_in=%d third_refused=%d cut_ms=%ld,%ld (limit %d+%d) "
         "conns_0=%d fourth_served=%d", two, t3 != 0, el(e1, t0), el(e2, t0),
         HDR_MS, SLACK_MS, zero, get);

    close(s1);
    close(s2);
    close(s3);
    if (s4 >= 0)
    {
        close(s4);
    }
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// C7 CTL count goes down: cap 4, 20 connections one after another, each GET +
// reply + close; all served; connections returns to 0 (bounded 1 s).
CTEST(limits, C7_count_down)
{
    tsrv t;
    ASSERT_TRUE(cap_srv(&t, 4, CAP_HDR_MS));

    int served = 0;
    for (int i = 0; i < 20; i++)
    {
        int fd = cli_connect(t.port);
        if (fd >= 0 && cli_get(fd, "/a", 2000))
        {
            served++;
        }
        if (fd >= 0)
        {
            close(fd);
        }
    }

    bool zero = wait_conns(&t, 0, 1000);
    bool pass = served == 20 && zero;
    cell("C7", pass, "served=%d/20 conns_0=%d (now %u)", served, zero,
         conns(&t));

    srv_stop(&t);
    ASSERT_TRUE(pass);
}

int main(int argc, const char* argv[])
{
    signal(SIGALRM, on_alarm);
    alarm(120);
    signal(SIGPIPE, SIG_IGN);
    return ctest_main(argc, argv);
}
