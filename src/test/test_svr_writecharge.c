// test_svr_writecharge.c -- the count of writes a vws server connection has
// with libuv (writes_pending): it returns to 0 when every write has
// completed, and every way a connection ends (the peer drops it, the server
// closes it) leaves no write entry behind.
//
// Cells:
//   F4a  a reading client: 1000000 PINGs in bursts of 10000, every PONG read,
//        then one 1 MiB message echoed and read: writes_pending is 0 on the
//        live connection, which is open.
//   F4b  error leg: a client that does not read piles up writes
//        (writes_pending > 0 seen), then drops its socket hard (SO_LINGER 0):
//        the server tears the connection down (connections 0), no crash.
//   F4c  cancel leg: the same pile-up, then the SERVER closes the cid
//        (vws_tcp_svr_close) with the writes still queued: connections 0, no
//        crash. The count cannot be read after the close (the connection is
//        freed); this cell is for the checkers (valgrind, ASan): no lost write
//        entries, no invalid access in svr_on_write_complete.
//   F4d  after F4c, a NEW connection on the same server: 1000 PINGs read
//        back, then writes_pending is 0 (a reused slot does not inherit a
//        count).
//   F7   a READING client, 300000 two-byte writes in ONE loop pass through
//        the server's own on_data_out, cap 1 (floored to 64 MiB): writes the
//        kernel took at once are not charged, so the connection is not shed;
//        all 600000 bytes arrive, PING/PONG still works, writes_pending is 0.
//
// F4b/F4c pile-up: receive buffer 4096 set before connect, PINGs in blocks of
// 1000, stop at the first writes_pending > 0, bound 60000 PINGs.
//
// Suites: wc_count (F4a), wc_close (F4b, F4c, F4d) and wc_burst (F7), so the
// close legs can run alone under valgrind: test_svr_writecharge wc_close.
//
// Every cell prints one line "CELL <id> PASS|FAIL ...", then ASSERTs.
//
// Form: a real vws_svr on a loopback port; raw clients that upgrade by hand.
// A field of a server connection is read ONLY on the loop thread: the cell
// puts a job in g_job, wakes the loop, and the server's loop_cb runs it.
// Self-bounded: alarm(120) -> _Exit(99); every wait has a deadline; every
// server is stopped and its thread joined.
//
// SUBJECT, NOT MODIFIED: server.c is #included (statics), as the other
// test_svr_* files do.

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"
#include "server.h"
#include "socket.h"
#include "websocket.h"
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "../server.c"

#define PING_PAYLOAD 125
#define PING_WIRE    (2 + 4 + PING_PAYLOAD)

//------------------------------------------------------------------------------
// Watchdog, time, report
//------------------------------------------------------------------------------

static void on_alarm(int sig)
{
    (void)sig;
    static const char m[] = "test_svr_writecharge: WATCHDOG 120 s -> _Exit(99)\n";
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

static void cell(cstr id, bool pass, cstr fmt, ...)
{
    char    m[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m, sizeof(m), fmt, ap);
    va_end(ap);
    fprintf(stderr, "CELL %s %s %s\n", id, pass ? "PASS" : "FAIL", m);
}

//------------------------------------------------------------------------------
// Server: echo every ws message back as one BINARY frame
//------------------------------------------------------------------------------

static void svr_frame_send( vws_svr* s, vws_cid_t cid, int opcode,
                            cstr src, size_t len )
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
    memcpy(d + hn, src, len);

    vws_svr_data* reply = vws_svr_data_own((vws_tcp_svr*)s, cid, (ucstr)d,
                                           hn + len);
    vws_tcp_svr_send(reply);
}

static void ws_echo(vws_svr* s, vws_cid_t cid, vws_msg* m, void* x)
{
    (void)x;
    svr_frame_send(s, cid, 0x2, (cstr)m->data->data, m->data->size);
    vws_msg_free(m);
}

//> Loop-thread jobs

typedef void (*loop_job_fn)(vws_tcp_svr* s, void* arg);

static loop_job_fn g_job_fn;
static void*       g_job_arg;
static atomic_bool g_job_ready;
static atomic_bool g_job_done;

static void wc_loop_cb(void* data)
{
    vws_tcp_svr* s = (vws_tcp_svr*)data;

    if (atomic_exchange(&g_job_ready, false) == true)
    {
        g_job_fn(s, g_job_arg);
        atomic_store(&g_job_done, true);
    }
}

typedef struct
{
    vws_tcp_svr* tcp;
    int          port;
    uv_thread_t  tid;
} tsrv;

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

// What a job saw of the first (only) connection in the table.
typedef struct
{
    bool      found;
    vws_cid_t cid;
    size_t    writes_pending;
} cnx_view;

static void job_view(vws_tcp_svr* s, void* arg)
{
    cnx_view*     v = (cnx_view*)arg;
    address_pool* p = s->cpool;

    v->found = false;

    for (uint32_t i = 0; i < p->capacity; i++)
    {
        if (p->slots[i] != 0)
        {
            vws_svr_cnx* c    = (vws_svr_cnx*)p->slots[i];
            v->found          = true;
            v->cid            = c->cid;
            v->writes_pending = c->writes_pending;
            return;
        }
    }
}

// Read writes_pending (loop thread) until it is 0 (want_zero) or above 0, or
// bound_ms passes. True when it got there; *v has the last view.
static bool wait_pending(tsrv* t, bool want_zero, int bound_ms, cnx_view* v)
{
    uint64_t end = now_ms() + (uint64_t)bound_ms;

    while (true)
    {
        memset(v, 0, sizeof(*v));

        if (on_loop(t, job_view, v) && v->found)
        {
            if (want_zero ? v->writes_pending == 0 : v->writes_pending > 0)
            {
                return true;
            }
        }

        if (now_ms() >= end)
        {
            return false;
        }

        vws_msleep(10);
    }
}

//> Server and raw client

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

// write_queue_cap for the next srv_start (0 = the server's default).
static size_t g_cap;

static bool srv_start(tsrv* t)
{
    memset(t, 0, sizeof(*t));

    vws_svr* s    = vws_svr_new(2, 0, 0);
    s->process_ws = ws_echo;
    t->tcp        = (vws_tcp_svr*)s;
    t->tcp->loop_cb = wc_loop_cb;
    t->tcp->write_queue_cap = g_cap;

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
    vws_svr_free((vws_svr*)t->tcp);
}

static uint32_t conns(tsrv* t)
{
    return (uint32_t)atomic_load(&t->tcp->connections);
}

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

static bool cli_open(int fd)
{
    char    c;
    ssize_t r = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    return r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

// Connect (optional small receive buffer), upgrade by hand, read the 101
// reply byte by byte so no frame byte is taken. Sends time out after 5 s.
static int ws_raw_open_rcvbuf(int port, int rcvbuf)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (rcvbuf > 0)
    {
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }

    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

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

    cstr req = "GET /websocket HTTP/1.1\r\n"
               "Host: 127.0.0.1\r\n"
               "Upgrade: websocket\r\n"
               "Connection: Upgrade\r\n"
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
               "Sec-WebSocket-Version: 13\r\n\r\n";

    if (cli_send(fd, req, strlen(req)) == false)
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

static bool ws_send_frame(int fd, bool fin, int opcode, size_t len)
{
    static char pad[65536];
    memset(pad, 'a', sizeof(pad));

    unsigned char h[14];
    size_t        hn = ws_hdr(h, fin, opcode, len);

    if (cli_send(fd, (cstr)h, hn) == false)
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

// Send count PINGs of PING_PAYLOAD (125) bytes, batch at a time, stopping at
// the first send error. Returns the number of PINGs sent in full.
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

//> Reading server frames (PONGs counted, data payload bytes counted)

typedef struct
{
    unsigned char hdr[14];
    size_t        hlen;
    bool          in_payload;
    int           opcode;
    uint64_t      left;
    uint64_t      pongs;
    uint64_t      data_bytes;
    bool          eof;
} wrd;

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
            r->in_payload = true;

            if (len == 0)
            {
                r->in_payload = false;
                r->pongs     += (r->opcode == 0xA);
            }

            continue;
        }

        size_t k = n < r->left ? n : (size_t)r->left;

        if (r->opcode < 0x8)
        {
            r->data_bytes += k;
        }

        p       += k;
        n       -= k;
        r->left -= k;

        if (r->left == 0)
        {
            r->in_payload = false;
            r->pongs     += (r->opcode == 0xA);
        }
    }
}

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

// A client that does not read (receive buffer 4096, set before connect) sends
// PINGs in blocks of 1000 and after each block reads writes_pending on the
// loop thread; it stops at the first value > 0. Hard bound 60000 PINGs (well
// under the shed count of the write charge): past it, FAIL "no pile-up".
#define PILE_BLOCK 1000
#define PILE_BOUND 60000

static bool pile_up(tsrv* t, int fd, size_t* sent, cnx_view* v)
{
    *sent = 0;
    memset(v, 0, sizeof(*v));

    while (*sent < PILE_BOUND)
    {
        if (ws_send_pings(fd, PILE_BLOCK, PILE_BLOCK) != PILE_BLOCK)
        {
            fprintf(stderr, "pile_up: send error after %zu pings\n", *sent);
            return false;
        }

        *sent += PILE_BLOCK;

        // Short wait: the block reaches the server's loop asynchronously.
        if (wait_pending(t, false, 50, v))
        {
            return true;
        }
    }

    fprintf(stderr, "pile_up: no pile-up: writes_pending still 0 after "
            "%zu pings\n", *sent);
    return false;
}

//------------------------------------------------------------------------------
// Cells
//------------------------------------------------------------------------------

// F4a: reading client; 1000000 PINGs of 125 bytes in bursts of 10000, every
// PONG read; then one 1 MiB message echoed and read in full: writes_pending
// on the live connection is 0 (5 s), connection open.
CTEST(wc_count, F4a_count_returns_to_zero)
{
    tsrv t;
    ASSERT_TRUE(srv_start(&t));

    int fd = ws_raw_open_rcvbuf(t.port, 0);
    ASSERT_TRUE(fd >= 0);

    wrd r;
    memset(&r, 0, sizeof(r));
    uint64_t sent = 0;
    bool     ok   = true;

    while (ok && sent < 1000000)
    {
        ok = ws_send_pings(fd, 10000, 10000) == 10000;
        if (ok)
        {
            sent += 10000;
            ok    = ws_read(fd, &r, now_ms() + 10000, sent, 0);
        }
    }

    bool echo = ok && ws_send_frame(fd, true, 0x2, 1024 * 1024) &&
                ws_read(fd, &r, now_ms() + 5000, sent, 1024 * 1024);

    cnx_view v;
    bool     zero = wait_pending(&t, true, 5000, &v);
    bool     open = cli_open(fd);
    bool     pass = ok && echo && r.pongs == 1000000 &&
                    r.data_bytes == 1024 * 1024 && zero && open;
    cell("F4a", pass, "pongs=%llu/1000000 echo_bytes=%llu live=%d "
         "writes_pending=%zu open=%d", (unsigned long long)r.pongs,
         (unsigned long long)r.data_bytes, v.found, v.writes_pending, open);

    close(fd);
    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// F4b: error leg. Writes pile up (writes_pending > 0 seen), then the CLIENT
// drops its socket hard (SO_LINGER 0): connections back to 0, server running.
CTEST(wc_close, F4b_peer_drops_with_writes_queued)
{
    tsrv t;
    ASSERT_TRUE(srv_start(&t));

    int fd = ws_raw_open_rcvbuf(t.port, 4096);
    ASSERT_TRUE(fd >= 0);

    size_t   sent = 0;
    cnx_view v;
    bool     seen = pile_up(&t, fd, &sent, &v);

    struct linger lg = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    close(fd);

    bool zero = wait_conns(&t, 0, 5000);
    bool run  = vws_tcp_svr_is_running(t.tcp);
    bool pass = seen && zero && run;
    cell("F4b", pass, "pings=%zu writes_pending_seen=%zu conns_0=%d "
         "running=%d", sent, v.writes_pending, zero, run);

    srv_stop(&t);
    ASSERT_TRUE(pass);
}

// F4c: cancel leg. Writes pile up (writes_pending > 0 seen), then the SERVER
// closes the cid with the writes still queued: connections back to 0, no
// crash (the checkers judge the write entries).
// F4d: then a NEW connection on the same server: 1000 PINGs read back, and
// its writes_pending is 0.
CTEST(wc_close, F4c_server_closes_with_writes_queued)
{
    tsrv t;
    ASSERT_TRUE(srv_start(&t));

    int fd = ws_raw_open_rcvbuf(t.port, 4096);
    ASSERT_TRUE(fd >= 0);

    size_t   sent = 0;
    cnx_view v;
    bool     seen = pile_up(&t, fd, &sent, &v);

    if (seen)
    {
        vws_tcp_svr_close(t.tcp, v.cid);
    }

    bool zero = wait_conns(&t, 0, 5000);
    bool run  = vws_tcp_svr_is_running(t.tcp);
    bool pass = seen && zero && run;
    cell("F4c", pass, "pings=%zu writes_pending_seen=%zu conns_0=%d "
         "running=%d", sent, v.writes_pending, zero, run);

    close(fd);

    // F4d
    int fd2 = ws_raw_open_rcvbuf(t.port, 0);
    wrd r;
    memset(&r, 0, sizeof(r));
    bool got = fd2 >= 0 && ws_send_pings(fd2, 1000, 1000) == 1000 &&
               ws_read(fd2, &r, now_ms() + 5000, 1000, 0);

    cnx_view v2;
    bool     z2  = got && wait_pending(&t, true, 5000, &v2);
    bool     p4d = got && z2;
    cell("F4d", p4d, "pongs=%llu/1000 live=%d writes_pending=%zu",
         (unsigned long long)r.pongs, z2 ? v2.found : 0,
         z2 ? v2.writes_pending : (size_t)0);

    if (fd2 >= 0)
    {
        close(fd2);
    }

    srv_stop(&t);
    ASSERT_TRUE(pass);
    ASSERT_TRUE(p4d);
}

// F7: a READING peer, 300000 two-byte writes (PONG 0x8A 0x00) in ONE loop
// pass through the production on_data_out (svr_client_data_out), cap = 1
// (floored to 64 MiB). Writes the kernel took at once are not charged, so the
// connection is NOT shed. Asserts: (1) the client receives exactly 600000
// bytes within 10 s, no EOF; (2) one masked PING then gets its PONG; (3)
// connections is 1; (4) writes_pending read on the loop thread after the
// drain is 0; (5) right after the burst, on the loop thread, writes_pending
// is 0 and the stream write queue size is 0. Bound 20 s.
#define F7_WRITES 300000
#define F7_BYTES  (2 * F7_WRITES)

typedef struct
{
    vws_cid_t cid;
    bool      found_after;
    size_t    pending_after;
    size_t    queue_after;
} f7_burst;

static void job_f7_burst(vws_tcp_svr* s, void* arg)
{
    f7_burst* b = (f7_burst*)arg;

    for (int i = 0; i < F7_WRITES; i++)
    {
        // A fresh buffer per write: vws_svr_data_new takes the data and
        // zeroes data/size but leaves 'allocated', so a taken buffer cannot
        // be appended to again.
        static const unsigned char pong[2] = { 0x8A, 0x00 };
        vws_buffer* buf = vws_buffer_new();
        vws_buffer_append(buf, (ucstr)pong, 2);
        s->on_data_out(vws_svr_data_new(s, b->cid, &buf), NULL);
        vws_buffer_free(buf);
    }

    // Look the cnx up again: on a shed it is gone by now.
    uintptr_t ptr = address_pool_get(s->cpool, b->cid.key);

    b->found_after = ptr != 0;

    if (ptr != 0)
    {
        vws_svr_cnx* c   = (vws_svr_cnx*)ptr;
        b->pending_after = c->writes_pending;
        b->queue_after   = uv_stream_get_write_queue_size(c->handle);
    }
}

typedef struct
{
    int           fd;
    uint64_t      deadline;
    atomic_size_t bytes;
    atomic_bool   eof;
} f7_reader;

static void* f7_read_thread(void* arg)
{
    f7_reader*     r   = (f7_reader*)arg;
    unsigned char* buf = (unsigned char*)malloc(1024 * 1024);

    while (atomic_load(&r->bytes) < F7_BYTES)
    {
        uint64_t now = now_ms();

        if (now >= r->deadline)
        {
            break;
        }

        struct pollfd p = { r->fd, POLLIN, 0 };

        if (poll(&p, 1, (int)(r->deadline - now)) <= 0)
        {
            continue;
        }

        ssize_t got = recv(r->fd, buf, 1024 * 1024, 0);

        if (got == 0 || (got < 0 && errno == ECONNRESET))
        {
            atomic_store(&r->eof, true);
            break;
        }

        if (got > 0)
        {
            atomic_fetch_add(&r->bytes, (size_t)got);
        }
    }

    free(buf);
    return NULL;
}

CTEST(wc_burst, F7_reading_peer_long_pass_not_shed)
{
    uint64_t cell_end = now_ms() + 20000;

    g_cap = 1;
    tsrv t;
    bool started = srv_start(&t);
    g_cap = 0;
    ASSERT_TRUE(started);

    int fd = ws_raw_open_rcvbuf(t.port, 0);
    ASSERT_TRUE(fd >= 0);

    cnx_view v;
    memset(&v, 0, sizeof(v));
    bool have = on_loop(&t, job_view, &v) && v.found;

    f7_reader rd;
    rd.fd       = fd;
    rd.deadline = now_ms() + 10000;
    atomic_init(&rd.bytes, 0);
    atomic_init(&rd.eof, false);

    pthread_t th;
    bool thr = pthread_create(&th, NULL, f7_read_thread, &rd) == 0;

    f7_burst b;
    memset(&b, 0, sizeof(b));
    b.cid = v.cid;

    bool ran = have && thr && on_loop(&t, job_f7_burst, &b);

    if (thr)
    {
        pthread_join(th, NULL);
    }

    size_t got = atomic_load(&rd.bytes);
    bool   eof = atomic_load(&rd.eof);

    // (1)
    bool a1 = ran && got == F7_BYTES && eof == false;

    // (2) one masked PING (no payload), read its PONG.
    wrd r;
    memset(&r, 0, sizeof(r));
    bool a2 = a1 && ws_send_frame(fd, true, 0x9, 0) &&
              ws_read(fd, &r, now_ms() + 5000, 1, 0);

    // (3)
    uint32_t nc = conns(&t);
    bool     a3 = nc == 1;

    // (4)
    cnx_view v2;
    memset(&v2, 0, sizeof(v2));
    bool a4 = wait_pending(&t, true, 5000, &v2) && v2.writes_pending == 0;

    // (5) the pair right after the burst: asserted, not only shown
    bool a5 = ran && b.found_after && b.pending_after == 0 &&
              b.queue_after == 0;

    bool in_time = now_ms() <= cell_end;
    bool pass    = a1 && a2 && a3 && a4 && a5 && in_time;

    cell("F7", pass, "bytes=%zu/%d eof=%d ping_pong=%d conns=%u "
         "drain_pending=%zu(live=%d) burst_after: live=%d pending=%zu "
         "queue=%zu in_20s=%d", got, F7_BYTES, eof, a2, nc,
         v2.writes_pending, v2.found, b.found_after, b.pending_after,
         b.queue_after, in_time);

    close(fd);
    srv_stop(&t);

    ASSERT_TRUE(a1);
    ASSERT_TRUE(a2);
    ASSERT_TRUE(a3);
    ASSERT_TRUE(a4);
    ASSERT_TRUE(a5);
    ASSERT_TRUE(in_time);
}

int main(int argc, const char* argv[])
{
    signal(SIGALRM, on_alarm);
    alarm(120);
    signal(SIGPIPE, SIG_IGN);
    return ctest_main(argc, argv);
}
