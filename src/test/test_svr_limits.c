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
// upgrade is needed). Self-bounded: alarm(240, or VWS_TEST_WATCHDOG_S) ->
// _Exit(99); no detached thread; every wait is a poll() or a bounded sleep
// loop; every server is stopped and its thread joined.
//
// Websocket cells (F*, U*): the write charge (many small writes from a
// client that does not read close the connection before the write queue cap
// would) and the limits before login (frame and message limits while the cid
// has UNAUTH; 1009 close). See the section header further down.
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
#include <sys/time.h>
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

// Watchdog length in seconds: 240, unless VWS_TEST_WATCHDOG_S holds a whole
// number from 1 to 900. Only the valgrind runner sets it (the program runs
// many times slower there); unset, empty or anything else = 240. The message
// is made before alarm() is armed, so the handler only calls write().
static char wd_msg[96];
static size_t wd_len;

static unsigned watchdog_seconds(void)
{
    unsigned s = 240;
    const char* e = getenv("VWS_TEST_WATCHDOG_S");
    if (e != NULL && *e != '\0')
    {
        char* end = NULL;
        unsigned long v = strtoul(e, &end, 10);
        if (*end == '\0' && v >= 1 && v <= 900)
        {
            s = (unsigned)v;
        }
    }
    int n = snprintf(wd_msg, sizeof(wd_msg),
                     "test_svr_limits: WATCHDOG %u s -> _Exit(99)\n", s);
    wd_len = (n > 0 && (size_t)n < sizeof(wd_msg)) ? (size_t)n : 0;
    return s;
}

static void on_alarm(int sig)
{
    (void)sig;
    ssize_t w = write(2, wd_msg, wd_len);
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

// printf-style format checking for cell(): the compiler checks
// the format and its arguments at the callers instead of reporting the
// vsnprintf in the body as a non-literal format (-Wformat-nonliteral, clang).
// Compile-time only: no code changes.
#if defined(__GNUC__) || defined(__clang__)
#define CELL_FORMAT_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define CELL_FORMAT_PRINTF(fmt, args)
#endif

CELL_FORMAT_PRINTF(3, 4)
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
// No HTTP handler (process_http NULL, the default): a complete plain request
// closes the connection, with no reply. Suite nohttp.
//------------------------------------------------------------------------------

// A complete request with no Upgrade header: 18 bytes.
#define NOHTTP_REQ "GET / HTTP/1.1\r\n\r\n"

// A complete upgrade request, the text ws_raw_open_rcvbuf sends.
#define NOHTTP_UPGRADE                                                         \
    "GET /websocket HTTP/1.1\r\n"                                              \
    "Host: 127.0.0.1\r\n"                                                      \
    "Upgrade: websocket\r\n"                                                   \
    "Connection: Upgrade\r\n"                                                  \
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"                          \
    "Sec-WebSocket-Version: 13\r\n\r\n"

// A ws server with the clock-cell limits and no HTTP handler, started.
static bool nohttp_srv(tsrv* t)
{
    srv_new(t, true, 2, 0);
    ((vws_svr*)t->tcp)->process_http = NULL;
    srv_limits(t, HDR_MS, BODY_MS, IDLE_MS, 0);
    return srv_start(t);
}

// N1 no handler, repeated: the same request every 600 ms, up to 10 times,
// until the connection closes. Closed within 500 ms of the first request, no
// byte sent back, connections back to 0.
CTEST(nohttp, N1_no_handler_repeat)
{
    tsrv t;
    ASSERT_TRUE(nohttp_srv(&t));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    uint64_t t1      = now_ms();
    uint64_t tc      = 0;
    size_t   bytes   = 0;
    int      sent    = 0;
    long     maxlate = 0;

    for (int i = 0; i < 10 && tc == 0; i++)
    {
        uint64_t planned = t1 + 600u * (uint64_t)i;
        sleep_until(planned);

        long late = (long)(now_ms() - planned);
        if (late > maxlate)
        {
            maxlate = late;
        }

        if (cli_sends(fd, NOHTTP_REQ) == false)
        {
            tc = now_ms();
            break;
        }
        sent++;

        uint64_t next = (i < 9) ? planned + 600u : t1 + 6000u;
        tc            = cli_wait_eof(fd, next, &bytes);
    }

    if (tc == 0)
    {
        sleep_until(t1 + 6000);
    }

    bool conns0 = wait_conns(&t, 0, 1000);
    bool pass   = tc != 0 && tc <= t1 + 500 && bytes == 0 && conns0;

    cell("N1", pass, "sent=%d closed_ms=%ld (limit 500) bytes=%zu conns_0=%d "
         "max_late_ms=%ld", sent, el(tc, t1), bytes, conns0, maxlate);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// N2 no handler, once: closed within 500 ms, no byte sent back.
CTEST(nohttp, N2_no_handler_once)
{
    tsrv t;
    ASSERT_TRUE(nohttp_srv(&t));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    uint64_t t1 = now_ms();
    cli_sends(fd, NOHTTP_REQ);

    size_t   bytes = 0;
    uint64_t tc    = cli_wait_eof(fd, t1 + 500, &bytes);
    bool     pass  = tc != 0 && bytes == 0;

    cell("N2", pass, "eof_ms=%ld (limit 500) bytes=%zu", el(tc, t1), bytes);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// N3 with the handler, same rhythm: 10 GETs 600 ms apart, each answered;
// open at 6000.
CTEST(nohttp, N3_handler_repeat)
{
    tsrv t;
    ASSERT_TRUE(clock_srv(&t, 2, 0));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    uint64_t t1      = now_ms();
    int      replies = 0;
    long     maxlate = 0;

    for (int i = 0; i < 10; i++)
    {
        uint64_t planned = t1 + 600u * (uint64_t)i;
        sleep_until(planned);

        long late = (long)(now_ms() - planned);
        if (late > maxlate)
        {
            maxlate = late;
        }

        if (cli_get(fd, "/a", 2000))
        {
            replies++;
        }
    }

    sleep_until(t1 + 6000);
    bool open6000 = cli_open(fd);
    bool pass     = replies == 10 && open6000;

    cell("N3", pass, "replies=%d open@6000=%d max_late_ms=%ld", replies,
         open6000, maxlate);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// N4 no handler, upgrade: the upgrade is answered and the link works (ping
// gets its pong), one connection.
CTEST(nohttp, N4_no_handler_upgrade)
{
    tsrv t;
    ASSERT_TRUE(nohttp_srv(&t));

    vws_cnx* c    = ws_connect(t.port);
    bool     pong = c != NULL && ws_ping_pong(c);
    bool     c1   = conns(&t) == 1;
    bool     pass = c != NULL && pong && c1;

    cell("N4", pass, "upgraded=%d ping->pong=%d conns_1=%d", c != NULL, pong,
         c1);

    ws_close(c);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// N5 no handler, silent: open at 150; closed by the header clock, no byte
// sent back.
CTEST(nohttp, N5_no_handler_silent)
{
    tsrv t;
    ASSERT_TRUE(nohttp_srv(&t));

    int      fd = cli_connect(t.port);
    uint64_t t0 = now_ms();
    ASSERT_TRUE(fd >= 0);

    sleep_until(t0 + 150);
    bool     open150 = cli_open(fd);
    size_t   bytes   = 0;
    uint64_t tc      = cli_wait_eof(fd, t0 + HDR_MS + SLACK_MS, &bytes);
    bool     pass    = open150 && tc != 0 && bytes == 0;

    cell("N5", pass, "open@150=%d eof_ms=%ld bytes=%zu (limit %d+%d)", open150,
         el(tc, t0), bytes, HDR_MS, SLACK_MS);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// N6 no handler, a plain request with a complete upgrade request right behind
// it, both in one send() call: the connection is closed at the plain request
// and the upgrade is not answered (no byte sent back).
CTEST(nohttp, N6_no_handler_plain_then_upgrade)
{
    tsrv t;
    ASSERT_TRUE(nohttp_srv(&t));

    int fd = cli_connect(t.port);
    ASSERT_TRUE(fd >= 0);

    static const char both[] = NOHTTP_REQ NOHTTP_UPGRADE;

    uint64_t t1   = now_ms();
    ssize_t  w    = send(fd, both, sizeof(both) - 1, MSG_NOSIGNAL);
    bool     sent = w == (ssize_t)(sizeof(both) - 1);

    size_t   bytes = 0;
    uint64_t tc    = cli_wait_eof(fd, t1 + 500, &bytes);
    bool     pass  = sent && tc != 0 && bytes == 0;

    cell("N6", pass, "one_send=%d eof_ms=%ld (limit 500) bytes=%zu", sent,
         el(tc, t1), bytes);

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

//------------------------------------------------------------------------------
// Websocket cells: write charge, limits before login
//------------------------------------------------------------------------------
//
// Form: a real vws_svr on a loopback port; the client is a raw socket that
// upgrades by hand and then writes frames byte by byte as the cell needs them
// (a header alone, a bad frame, many PINGs without reading). Client frames
// are masked with a zero key, so the payload goes out unchanged. A field of a
// server connection is read or changed ONLY on the loop thread: the cell puts
// a job in g_job, wakes the loop, and the server's loop_cb runs the job and
// sets g_job_done.
//
// "1009" = the client reads a CLOSE frame whose code is 1009, then EOF.
// "TCP close" = the client reads EOF (or a reset) and no CLOSE frame before.

// Size of one client PING frame on the wire: 2 header + 4 mask + 125 payload.
#define PING_PAYLOAD 125
#define PING_WIRE    (2 + 4 + PING_PAYLOAD)

// The limits before login used by the U cells.
#define ULIM 65536

// Messages that reached the server's ws message callback (worker thread).
static atomic_uint           g_ws_msgs;
static atomic_uint_least64_t g_ws_bytes;

// Echo every message back as one BINARY frame.
static atomic_bool g_ws_echo;

// The next message parks the worker on the gate (U8).
static atomic_bool g_ws_gated;

// > 0: a message "big" is answered with ONE frame whose whole size on the
// wire (header + payload) is this many bytes (F6).
static atomic_uint_least64_t g_ws_big;

static void ws_reset(void)
{
    atomic_store(&g_ws_msgs, 0);
    atomic_store(&g_ws_bytes, 0);
    atomic_store(&g_ws_echo, false);
    atomic_store(&g_ws_gated, false);
    atomic_store(&g_ws_big, 0);
    gate_reset();
}

// Server frame, unmasked, FIN set, payload of len bytes filled with fill (or
// copied from src when src is not NULL). Sent through the server.
static void svr_frame_send( vws_svr* s, vws_cid_t cid, int opcode,
                            cstr src, char fill, size_t len )
{
    unsigned char h[10];
    size_t        hn = 0;

    h[hn++] = (unsigned char)(0x80 | (opcode & 0x0f));

    if (len < 126)
    {
        h[hn++] = (unsigned char)len;
    }
    else if (len <= 0xffff)
    {
        h[hn++] = 126;
        h[hn++] = (unsigned char)(len >> 8);
        h[hn++] = (unsigned char)(len & 0xff);
    }
    else
    {
        h[hn++] = 127;
        for (int i = 7; i >= 0; i--)
        {
            h[hn++] = (unsigned char)((uint64_t)len >> (8 * i));
        }
    }

    char* d = (char*)vws.malloc(hn + len);
    memcpy(d, h, hn);

    if (src != NULL)
    {
        memcpy(d + hn, src, len);
    }
    else
    {
        memset(d + hn, fill, len);
    }

    vws_svr_data* reply = vws_svr_data_own((vws_tcp_svr*)s, cid, (ucstr)d,
                                           hn + len);
    vws_tcp_svr_send(reply);
}

static void ws_msg_in(vws_svr* s, vws_cid_t cid, vws_msg* m, void* x)
{
    (void)x;

    if (atomic_exchange(&g_ws_gated, false) == true)
    {
        gate_wait();
    }

    size_t   n   = m->data->size;
    uint64_t big = atomic_load(&g_ws_big);

    if (big > 10 && n == 3 && memcmp(m->data->data, "big", 3) == 0)
    {
        // Header of a payload >= 64 KiB is 10 bytes.
        svr_frame_send(s, cid, 0x2, NULL, 'b', (size_t)big - 10);
    }
    else if (atomic_load(&g_ws_echo) == true)
    {
        svr_frame_send(s, cid, 0x2, (cstr)m->data->data, 0, n);
    }

    atomic_fetch_add(&g_ws_bytes, n);
    atomic_fetch_add(&g_ws_msgs, 1);

    vws_msg_free(m);
}

//> Loop-thread jobs

typedef void (*loop_job_fn)(vws_tcp_svr* s, void* arg);

static loop_job_fn g_job_fn;
static void*       g_job_arg;
static atomic_bool g_job_ready;
static atomic_bool g_job_done;

static void ws_loop_cb(void* data)
{
    vws_tcp_svr* s = (vws_tcp_svr*)data;

    if (atomic_exchange(&g_job_ready, false) == true)
    {
        g_job_fn(s, g_job_arg);
        atomic_store(&g_job_done, true);
    }
}

// Run fn(server, arg) on the loop thread and wait (5 s) until it has run.
static bool on_loop(tsrv* t, loop_job_fn fn, void* arg)
{
    g_job_fn  = fn;
    g_job_arg = arg;
    atomic_store(&g_job_done, false);
    atomic_store(&g_job_ready, true);

    uint64_t end = now_ms() + 5000;

    while (atomic_load(&g_job_done) == false)
    {
        if (now_ms() >= end)
        {
            atomic_store(&g_job_ready, false);
            return false;
        }

        vws_tcp_svr_wakeup(t->tcp);
        vws_msleep(5);
    }

    return true;
}

// What a job saw of the first connection in the table.
typedef struct
{
    bool      found;
    vws_cid_t cid;
    bool      read_paused;
    uint64_t  flags;
    int       set;   // job_auth: 1 = set AUTH; 2 = set AUTH and clear UNAUTH
} cnx_view;

static vws_svr_cnx* loop_first_cnx(vws_tcp_svr* s)
{
    address_pool* p = s->cpool;

    for (uint32_t i = 0; i < p->capacity; i++)
    {
        if (p->slots[i] != 0)
        {
            return (vws_svr_cnx*)p->slots[i];
        }
    }

    return NULL;
}

static void job_view(vws_tcp_svr* s, void* arg)
{
    cnx_view*    v = (cnx_view*)arg;
    vws_svr_cnx* c = loop_first_cnx(s);

    v->found = (c != NULL);

    if (c != NULL)
    {
        v->cid         = c->cid;
        v->read_paused = c->read_paused;
        v->flags       = (uint64_t)c->cid.flags;
    }
}

static void job_auth(vws_tcp_svr* s, void* arg)
{
    cnx_view*    v = (cnx_view*)arg;
    vws_svr_cnx* c = loop_first_cnx(s);

    v->found = (c != NULL);

    if (c == NULL)
    {
        return;
    }

    vws_set_flag(&c->cid.flags, VWS_SVR_STATE_AUTH);

    if (v->set == 2)
    {
        vws_clear_flag(&c->cid.flags, VWS_SVR_STATE_UNAUTH);
    }

    v->flags = (uint64_t)c->cid.flags;
}

//> Server and raw client

// A vws_svr with the ws callback and the loop job hook, started.
static bool ws_srv( tsrv* t, int pool, int queue,
                    size_t unauth_frame, size_t unauth_msg, size_t wcap )
{
    memset(t, 0, sizeof(*t));
    t->ws = true;

    vws_svr* s    = vws_svr_new(pool, 0, queue);
    s->process_ws = ws_msg_in;
    t->tcp        = (vws_tcp_svr*)s;

    t->tcp->loop_cb                 = ws_loop_cb;
    t->tcp->unauth_max_frame_size   = unauth_frame;
    t->tcp->unauth_max_message_size = unauth_msg;
    t->tcp->write_queue_cap         = wcap;

    return srv_start(t);
}

// Connect (optional small receive buffer), upgrade by hand, read the 101
// reply byte by byte so no frame byte is taken. Sends time out after 5 s.
static int ws_raw_open_rcvbuf(int port, int rcvbuf)
{
    int fd = cli_connect_rcvbuf(port, rcvbuf);

    if (fd < 0)
    {
        return -1;
    }

    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (cli_sends(fd, "GET /websocket HTTP/1.1\r\n"
                      "Host: 127.0.0.1\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                      "Sec-WebSocket-Version: 13\r\n\r\n") == false)
    {
        close(fd);
        return -1;
    }

    char     h[2048];
    size_t   n   = 0;
    uint64_t end = now_ms() + 5000;

    while (n < sizeof(h))
    {
        uint64_t now = now_ms();

        if (now >= end)
        {
            break;
        }

        struct pollfd p = { fd, POLLIN, 0 };

        if (poll(&p, 1, (int)(end - now)) <= 0)
        {
            continue;
        }

        if (recv(fd, h + n, 1, 0) != 1)
        {
            break;
        }

        n++;

        if (n >= 4 && memcmp(h + n - 4, "\r\n\r\n", 4) == 0)
        {
            if (n >= 12 && memcmp(h, "HTTP/1.1 101", 12) == 0)
            {
                return fd;
            }

            break;
        }
    }

    close(fd);
    return -1;
}

static int ws_raw_open(int port)
{
    return ws_raw_open_rcvbuf(port, 0);
}

// Client frame header (masked, zero key) into h. Returns its size.
static size_t ws_hdr(unsigned char* h, bool fin, int opcode, uint64_t len)
{
    size_t n = 0;

    h[n++] = (unsigned char)((fin ? 0x80 : 0) | (opcode & 0x0f));

    if (len < 126)
    {
        h[n++] = (unsigned char)(0x80 | len);
    }
    else if (len <= 0xffff)
    {
        h[n++] = 0x80 | 126;
        h[n++] = (unsigned char)(len >> 8);
        h[n++] = (unsigned char)(len & 0xff);
    }
    else
    {
        h[n++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--)
        {
            h[n++] = (unsigned char)(len >> (8 * i));
        }
    }

    memset(h + n, 0, 4);
    return n + 4;
}

// Send a header only (with its mask key): it announces len bytes, none sent.
static bool ws_send_hdr(int fd, bool fin, int opcode, uint64_t len)
{
    unsigned char h[14];
    size_t        n = ws_hdr(h, fin, opcode, len);
    return cli_send(fd, (cstr)h, n);
}

// Send a whole frame of len bytes of 'a'.
static bool ws_send_frame(int fd, bool fin, int opcode, size_t len)
{
    static char pad[65536];
    memset(pad, 'a', sizeof(pad));

    if (ws_send_hdr(fd, fin, opcode, len) == false)
    {
        return false;
    }

    while (len > 0)
    {
        size_t k = len < sizeof(pad) ? len : sizeof(pad);

        if (cli_send(fd, pad, k) == false)
        {
            return false;
        }

        len -= k;
    }

    return true;
}

// Send count PINGs of PING_PAYLOAD bytes, batch at a time, stopping at the
// first send error. Returns the number of PINGs sent in full.
static size_t ws_send_pings(int fd, size_t count, size_t batch)
{
    unsigned char* b = (unsigned char*)malloc(batch * PING_WIRE);

    for (size_t i = 0; i < batch; i++)
    {
        unsigned char* f = b + i * PING_WIRE;
        size_t         n = ws_hdr(f, true, 0x9, PING_PAYLOAD);
        memset(f + n, 'p', PING_PAYLOAD);
    }

    size_t bytes = 0;
    size_t total = count * PING_WIRE;

    while (bytes < total)
    {
        size_t  left = total - bytes;
        size_t  off  = bytes % (batch * PING_WIRE);
        size_t  k    = batch * PING_WIRE - off;
        k            = k < left ? k : left;
        ssize_t w    = send(fd, b + off, k, MSG_NOSIGNAL);

        if (w <= 0)
        {
            break;
        }

        bytes += (size_t)w;
    }

    free(b);
    return bytes / PING_WIRE;
}

//> Reading server frames

typedef struct
{
    unsigned char hdr[14];
    size_t        hlen;
    bool          in_payload;
    int           opcode;
    uint64_t      left;
    unsigned char cp[2];
    size_t        cpn;

    uint64_t pongs;       // PONG frames read
    uint64_t data_bytes;  // payload bytes of data frames read
    bool     got_close;   // a CLOSE frame was read
    int      close_code;  // its code (0 if it had none)
    bool     eof;         // EOF or reset seen
} wrd;

static void wrd_done(wrd* r)
{
    r->in_payload = false;

    if (r->opcode == 0xA)
    {
        r->pongs++;
    }
    else if (r->opcode == 0x8 && r->got_close == false)
    {
        r->got_close  = true;
        r->close_code = r->cpn == 2 ? (r->cp[0] << 8) | r->cp[1] : 0;
    }
}

static void wrd_feed(wrd* r, const unsigned char* p, size_t n)
{
    while (n > 0)
    {
        if (r->in_payload == false)
        {
            r->hdr[r->hlen++] = *p++;
            n--;

            if (r->hlen < 2)
            {
                continue;
            }

            unsigned l7   = r->hdr[1] & 0x7f;
            size_t   need = l7 == 126 ? 4 : (l7 == 127 ? 10 : 2);

            if (r->hdr[1] & 0x80)
            {
                need += 4;
            }

            if (r->hlen < need)
            {
                continue;
            }

            uint64_t len = l7;

            if (l7 == 126)
            {
                len = ((uint64_t)r->hdr[2] << 8) | r->hdr[3];
            }
            else if (l7 == 127)
            {
                len = 0;
                for (int i = 2; i < 10; i++)
                {
                    len = (len << 8) | r->hdr[i];
                }
            }

            r->opcode     = r->hdr[0] & 0x0f;
            r->left       = len;
            r->hlen       = 0;
            r->cpn        = 0;
            r->in_payload = true;

            if (len == 0)
            {
                wrd_done(r);
            }

            continue;
        }

        size_t k = n < r->left ? n : (size_t)r->left;

        if (r->opcode == 0x8)
        {
            for (size_t i = 0; i < k && r->cpn < 2; i++)
            {
                r->cp[r->cpn++] = p[i];
            }
        }
        else if (r->opcode < 0x8)
        {
            r->data_bytes += k;
        }

        p       += k;
        n       -= k;
        r->left -= k;

        if (r->left == 0)
        {
            wrd_done(r);
        }
    }
}

// Read until pongs >= want_pongs and data_bytes >= want_data (true), or EOF or
// the deadline (false). Pass UINT64_MAX to read until EOF.
static bool ws_read( int fd, wrd* r, uint64_t deadline,
                     uint64_t want_pongs, uint64_t want_data )
{
    static unsigned char buf[65536];

    while (r->pongs < want_pongs || r->data_bytes < want_data)
    {
        uint64_t now = now_ms();

        if (now >= deadline || r->eof)
        {
            return false;
        }

        struct pollfd p = { fd, POLLIN, 0 };

        if (poll(&p, 1, (int)(deadline - now)) <= 0)
        {
            continue;
        }

        ssize_t got = recv(fd, buf, sizeof(buf), 0);

        if (got == 0 || (got < 0 && errno == ECONNRESET))
        {
            r->eof = true;
            return false;
        }

        if (got > 0)
        {
            wrd_feed(r, buf, (size_t)got);
        }
    }

    return true;
}

// Read until EOF (5 s). True when a 1009 CLOSE frame came, then EOF.
static bool ws_got_1009(int fd, wrd* r)
{
    ws_read(fd, r, now_ms() + 5000, UINT64_MAX, UINT64_MAX);
    return r->eof && r->got_close && r->close_code == 1009;
}

// Read until EOF (5 s). True when EOF came with no CLOSE frame before it.
static bool ws_got_tcp_close(int fd, wrd* r)
{
    ws_read(fd, r, now_ms() + 5000, UINT64_MAX, UINT64_MAX);
    return r->eof && r->got_close == false;
}

// Wait (bounded) until n messages have reached the ws callback.
static bool wait_msgs(unsigned n, int bound_ms)
{
    uint64_t end = now_ms() + (uint64_t)bound_ms;

    while (atomic_load(&g_ws_msgs) < n)
    {
        if (now_ms() >= end)
        {
            return false;
        }
        vws_msleep(5);
    }

    return atomic_load(&g_ws_msgs) == n;
}

//------------------------------------------------------------------------------
// Write charge (server write_queue_cap = 1, floored to 64 MiB)
//------------------------------------------------------------------------------

// F1: a client that never reads sends up to 400000 PINGs of 125 bytes. Each
// PONG is a small write; the server must close the connection before PING
// 250000 and count it down to 0 connections.
// F3 (after F1, same server): a second connection is served in full: 1000
// PINGs read back and one 1 MiB message echoed.
CTEST(limits, F1_write_charge)
{
    tsrv t;
    ws_reset();
    atomic_store(&g_ws_echo, true);
    ASSERT_TRUE(ws_srv(&t, 2, 0, 0, 0, 1));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    size_t   sent   = ws_send_pings(fd, 400000, 1000);
    uint64_t tc     = cli_wait_eof(fd, now_ms() + 5000, NULL);
    bool     closed = (tc != 0);
    bool     zero   = wait_conns(&t, 0, 5000);
    close(fd);

    bool pass = sent < 250000 && closed && zero;
    cell("F1", pass, "pings_sent=%zu/400000 (limit <250000) closed=%d "
         "conns_0=%d", sent, closed, zero);

    // F3
    int  fd2 = ws_raw_open(t.port);
    wrd  r;
    memset(&r, 0, sizeof(r));
    bool p3a = fd2 >= 0 && ws_send_pings(fd2, 1000, 1000) == 1000 &&
               ws_read(fd2, &r, now_ms() + 5000, 1000, 0);
    bool p3b = fd2 >= 0 && ws_send_frame(fd2, true, 0x2, 1024 * 1024) &&
               ws_read(fd2, &r, now_ms() + 5000, 0, 1024 * 1024);
    bool p3  = p3a && p3b && r.data_bytes == 1024 * 1024 && cli_open(fd2);
    cell("F3", p3, "second: pongs=%llu/1000 echo_bytes=%llu/1048576",
         (unsigned long long)r.pongs, (unsigned long long)r.data_bytes);

    if (fd2 >= 0)
    {
        close(fd2);
    }

    srv_stop(&t);
    ASSERT_TRUE(pass);
    ASSERT_TRUE(p3);
}

// F2 guard: the same 400000 PINGs from a client that reads every PONG as it
// goes: all answered, the connection stays open (no early shed).
CTEST(limits, F2_reader_not_shed)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, 0, 0, 1));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    wrd r;
    memset(&r, 0, sizeof(r));
    size_t sent = 0;
    bool   ok   = true;

    while (ok && sent < 400000)
    {
        ok = ws_send_pings(fd, 1000, 1000) == 1000;
        if (ok)
        {
            sent += 1000;
            ok    = ws_read(fd, &r, now_ms() + 5000, sent, 0);
        }
    }

    bool open = cli_open(fd);
    bool pass = ok && r.pongs == 400000 && open;
    cell("F2", pass, "pongs=%llu/400000 open=%d",
         (unsigned long long)r.pongs, open);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// F6 guard (the floor): with nothing pending, ONE server write of exactly
// VWS_MAX_MESSAGE_SIZE bytes on the wire (header + payload) to a reading
// client is delivered, not shed.
CTEST(limits, F6_floor_one_max_write)
{
    tsrv t;
    ws_reset();
    atomic_store(&g_ws_big, (uint64_t)VWS_MAX_MESSAGE_SIZE);
    ASSERT_TRUE(ws_srv(&t, 2, 0, 0, 0, 1));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    unsigned char h[14];
    size_t        hn = ws_hdr(h, true, 0x1, 3);
    memcpy(h + hn, "big", 3);
    cli_send(fd, (cstr)h, hn + 3);

    wrd      r;
    memset(&r, 0, sizeof(r));
    uint64_t want = (uint64_t)VWS_MAX_MESSAGE_SIZE - 10;
    bool     got  = ws_read(fd, &r, now_ms() + 20000, 0, want);
    bool     open = cli_open(fd) && conns(&t) == 1;
    bool     pass = got && r.data_bytes == want && open;
    cell("F6", pass, "payload=%llu/%llu open=%d",
         (unsigned long long)r.data_bytes, (unsigned long long)want, open);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

//------------------------------------------------------------------------------
// Limits before login (a new connection has UNAUTH)
//------------------------------------------------------------------------------

// U1: only a 10-byte header (BINARY, FIN, masked, 8-byte length 65537), no
// mask key, no body: 1009 within 5 s.
CTEST(limits, U1_header_over_frame_limit)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, ULIM, ULIM, 0));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    unsigned char h[14];
    ws_hdr(h, true, 0x2, ULIM + 1);
    cli_send(fd, (cstr)h, 10);

    wrd r;
    memset(&r, 0, sizeof(r));
    bool pass = ws_got_1009(fd, &r);
    cell("U1", pass, "close_frame=%d code=%d eof=%d", r.got_close,
         r.close_code, r.eof);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// U2: fragments of 32768 bytes (FIN=0); the third takes the message to 98304:
// 1009 after the third, open after the second.
CTEST(limits, U2_fragments_over_message_limit)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, ULIM, ULIM, 0));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    ws_send_frame(fd, false, 0x2, 32768);
    ws_send_frame(fd, false, 0x0, 32768);
    vws_msleep(200);
    bool open2 = cli_open(fd);
    ws_send_frame(fd, false, 0x0, 32768);

    wrd r;
    memset(&r, 0, sizeof(r));
    bool pass = open2 && ws_got_1009(fd, &r);
    cell("U2", pass, "open_after_2=%d close_frame=%d code=%d eof=%d", open2,
         r.got_close, r.close_code, r.eof);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// U3 guard: one frame of exactly 65536 bytes is delivered; connection open.
CTEST(limits, U3_frame_at_limit)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, ULIM, ULIM, 0));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    ws_send_frame(fd, true, 0x2, ULIM);
    bool got  = wait_msgs(1, 5000);
    bool open = cli_open(fd);
    bool pass = got && atomic_load(&g_ws_bytes) == ULIM && open;
    cell("U3", pass, "msgs=%u bytes=%llu open=%d", atomic_load(&g_ws_msgs),
         (unsigned long long)atomic_load(&g_ws_bytes), open);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// One connection, its flags changed on the loop thread (set: 1 = AUTH only,
// 2 = AUTH and UNAUTH cleared), then a frame of 1 MiB. full: the whole frame
// is sent; otherwise only its header (the limit reads the header).
static int auth_then_1mib(tsrv* t, int set, bool full, cnx_view* v)
{
    int fd = ws_raw_open(t->port);

    if (fd < 0)
    {
        return -1;
    }

    memset(v, 0, sizeof(*v));
    v->set = set;

    if (on_loop(t, job_auth, v) == false || v->found == false)
    {
        close(fd);
        return -1;
    }

    if (full)
    {
        ws_send_frame(fd, true, 0x2, 1024 * 1024);
    }
    else
    {
        ws_send_hdr(fd, true, 0x2, 1024 * 1024);
    }

    return fd;
}

// U4 guard: AUTH set and UNAUTH cleared (as the broker's loop pass does):
// a 1 MiB frame is delivered; connection open.
CTEST(limits, U4_limits_lift_after_login)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, ULIM, ULIM, 0));

    cnx_view v;
    int      fd = auth_then_1mib(&t, 2, true, &v);
    ASSERT_TRUE(fd >= 0);

    bool got  = wait_msgs(1, 5000);
    bool open = cli_open(fd);
    bool pass = got && atomic_load(&g_ws_bytes) == 1024 * 1024 && open;
    cell("U4", pass, "msgs=%u bytes=%llu open=%d", atomic_load(&g_ws_msgs),
         (unsigned long long)atomic_load(&g_ws_bytes), open);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// U4b: only AUTH set, UNAUTH left set: the limits follow UNAUTH, so a frame
// announcing 1 MiB gets 1009.
CTEST(limits, U4b_limits_follow_unauth)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, ULIM, ULIM, 0));

    cnx_view v;
    int      fd = auth_then_1mib(&t, 1, false, &v);
    ASSERT_TRUE(fd >= 0);

    wrd r;
    memset(&r, 0, sizeof(r));
    bool pass = ws_got_1009(fd, &r) && atomic_load(&g_ws_msgs) == 0;
    cell("U4b", pass, "close_frame=%d code=%d eof=%d msgs=%u", r.got_close,
         r.close_code, r.eof, atomic_load(&g_ws_msgs));

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// U5 guard: both limits 0: a 1 MiB frame from a peer before login is
// delivered.
CTEST(limits, U5_no_limits_set)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, 0, 0, 0));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    ws_send_frame(fd, true, 0x2, 1024 * 1024);
    bool got  = wait_msgs(1, 5000);
    bool open = cli_open(fd);
    bool pass = got && atomic_load(&g_ws_bytes) == 1024 * 1024 && open;
    cell("U5", pass, "msgs=%u bytes=%llu open=%d", atomic_load(&g_ws_msgs),
         (unsigned long long)atomic_load(&g_ws_bytes), open);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// Header announcing 64 MiB + 1 on a server with the given frame/message
// limits; *r gets what the client read until EOF.
static bool over_builtin_cap(size_t ufr, size_t umsg, wrd* r, bool want_1009)
{
    tsrv t;
    ws_reset();

    if (ws_srv(&t, 2, 0, ufr, umsg, 0) == false)
    {
        return false;
    }

    int fd = ws_raw_open(t.port);

    if (fd < 0)
    {
        srv_stop(&t);
        return false;
    }

    ws_send_hdr(fd, true, 0x2, (uint64_t)VWS_MAX_MESSAGE_SIZE + 1);

    memset(r, 0, sizeof(*r));
    bool pass = want_1009 ? ws_got_1009(fd, r) : ws_got_tcp_close(fd, r);

    close(fd);
    srv_stop(&t);
    return pass;
}

// U6 guard: limits 0; a header announcing 64 MiB + 1: TCP close, no close
// frame (the old path).
CTEST(limits, U6_builtin_cap_unchanged)
{
    wrd  r;
    bool pass = over_builtin_cap(0, 0, &r, false);
    cell("U6", pass, "close_frame=%d code=%d eof=%d", r.got_close,
         r.close_code, r.eof);
    ASSERT_TRUE(pass);
}

// U7 guard: limits 65536; a frame with an RSV bit set (first byte 0xC2):
// TCP close, no close frame.
CTEST(limits, U7_bad_frame_unchanged)
{
    tsrv t;
    ws_reset();
    ASSERT_TRUE(ws_srv(&t, 2, 0, ULIM, ULIM, 0));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    unsigned char f[] = { 0xC2, 0x85, 0, 0, 0, 0, 'h', 'e', 'l', 'l', 'o' };
    cli_send(fd, (cstr)f, sizeof(f));

    wrd r;
    memset(&r, 0, sizeof(r));
    bool pass = ws_got_tcp_close(fd, &r);
    cell("U7", pass, "close_frame=%d code=%d eof=%d", r.got_close,
         r.close_code, r.eof);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// U8: limits 65536; reads paused by a full request queue (one worker held on
// the gate, one message queued, a third pending); a header announcing 65537
// arrives while paused; the gate opens, reads resume: 1009.
CTEST(limits, U8_limit_after_paused_reads)
{
    tsrv t;
    ws_reset();
    atomic_store(&g_ws_gated, true);
    ASSERT_TRUE(ws_srv(&t, 1, 1, ULIM, ULIM, 0));

    int fd = ws_raw_open(t.port);
    ASSERT_TRUE(fd >= 0);

    ws_send_frame(fd, true, 0x2, 8);

    for (int i = 0; i < 200 && atomic_load(&g_gate_entered) == false; i++)
    {
        vws_msleep(10);
    }
    bool entered = atomic_load(&g_gate_entered);

    ws_send_frame(fd, true, 0x2, 8);
    vws_msleep(100);
    ws_send_frame(fd, true, 0x2, 8);

    cnx_view v;
    bool     paused = false;
    for (int i = 0; i < 200 && paused == false; i++)
    {
        memset(&v, 0, sizeof(v));
        paused = on_loop(&t, job_view, &v) && v.found && v.read_paused;
        if (paused == false)
        {
            vws_msleep(10);
        }
    }

    ws_send_hdr(fd, true, 0x2, ULIM + 1);
    vws_msleep(300);
    gate_open();

    wrd r;
    memset(&r, 0, sizeof(r));
    bool c1009 = ws_got_1009(fd, &r);
    bool pass  = entered && paused && c1009;
    cell("U8", pass, "worker_held=%d read_paused=%d close_frame=%d code=%d "
         "eof=%d msgs=%u", entered, paused, r.got_close, r.close_code, r.eof,
         atomic_load(&g_ws_msgs));

    gate_open();
    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// U9: limits 65536; a header announcing 64 MiB + 1: 1009 (over the
// connection's own limit).
CTEST(limits, U9_own_limit_before_builtin_cap)
{
    wrd  r;
    bool pass = over_builtin_cap(ULIM, ULIM, &r, true);
    cell("U9", pass, "close_frame=%d code=%d eof=%d", r.got_close,
         r.close_code, r.eof);
    ASSERT_TRUE(pass);
}

// U10 guard: frame limit 100 MiB (above the built-in cap); a header
// announcing 64 MiB + 1: TCP close, no close frame (the built-in cap
// tripped, not the connection's limit).
CTEST(limits, U10_limit_above_builtin_cap)
{
    wrd  r;
    bool pass = over_builtin_cap(100u * 1024u * 1024u, ULIM, &r, false);
    cell("U10", pass, "close_frame=%d code=%d eof=%d", r.got_close,
         r.close_code, r.eof);
    ASSERT_TRUE(pass);
}

int main(int argc, const char* argv[])
{
    signal(SIGALRM, on_alarm);
    alarm(watchdog_seconds());
    signal(SIGPIPE, SIG_IGN);
    return ctest_main(argc, argv);
}
