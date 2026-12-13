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
//   F8   a peer whose reader waits until the job is over: one loop pass fills
//        the kernel buffers with 64 KiB frames (the stall), then hands over
//        150000 two-byte writes: none is charged, the link is not shed, every
//        byte arrives once the peer reads.
//   F9   the same stall, then an empty pass, then the 150000 writes in a third
//        pass, the peer never reading: the peer has had its turn, the writes
//        are charged and the link is shed (EOF).
//   F10  F8's pass, then 150000 more writes in the very next pass (one turn
//        exactly), the peer reading: none is charged, nothing is shed.
//   F11  F8's stall, then 1 MiB frames until the shed, then 100 PONG writes to
//        the closing cid, in one pass, data_lost_cb set: 101 calls, the shed
//        frame and the 100 after it, all for the client's cid.
//   F12  the same pass with no data_lost_cb: no crash, the link ends.
//   F13  a client that never reads sends PINGs until the shed, cap 1: the
//        PONGs the library made are never given to data_lost_cb (0 calls).
//   F14  a PING built as the peer sweep builds it, to a cid no longer in the
//        pool: through svr_lib_reply_out 0 calls; the same frame through
//        on_data_out 1 call (the control). Left out with -DWC_NO_LIB_REPLY.
//
// F8-F10 stall: cap 1 (floored to 64 MiB), receive buffer 4096; unmasked
// BINARY frames of 65536 bytes until the stream's write queue is not empty,
// bound 512 frames.
//
// F4b/F4c pile-up: receive buffer 4096 set before connect, PINGs in blocks of
// 1000, stop at the first writes_pending > 0, bound 60000 PINGs.
//
// Suites: wc_count (F4a), wc_close (F4b, F4c, F4d), wc_burst (F7-F10) and
// wc_lost (F11-F14), so
// the close legs can run alone under valgrind: test_svr_writecharge wc_close.
//
// Every cell prints one line "CELL <id> PASS|FAIL ...", then ASSERTs.
//
// Form: a real vws_svr on a loopback port; raw clients that upgrade by hand.
// A field of a server connection is read ONLY on the loop thread: the cell
// puts a job in g_job, wakes the loop, and the server's loop_cb runs it.
// Self-bounded: alarm(120, or VWS_TEST_WATCHDOG_S) -> _Exit(99); every wait
// has a deadline; every server is stopped and its thread joined.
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

// Watchdog length in seconds: 120, unless VWS_TEST_WATCHDOG_S holds a whole
// number from 1 to 900. Only the valgrind runner sets it (the program runs
// many times slower there); unset, empty or anything else = 120. The message
// is made before alarm() is armed, so the handler only calls write().
static char wd_msg[96];
static size_t wd_len;

static unsigned watchdog_seconds(void)
{
    unsigned s = 120;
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
                     "test_svr_writecharge: WATCHDOG %u s -> _Exit(99)\n", s);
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

// A second stage of a job (F10): a job that sets g_stage2_ready has
// g_stage2_fn run in the next call of wc_loop_cb, never in the same one (the
// flag is tested first); g_stage2_done is set when it has run.
static loop_job_fn g_stage2_fn;
static void*       g_stage2_arg;
static atomic_bool g_stage2_ready;
static atomic_bool g_stage2_done;

static void wc_loop_cb(void* data)
{
    vws_tcp_svr* s = (vws_tcp_svr*)data;

    if (atomic_exchange(&g_stage2_ready, false) == true)
    {
        g_stage2_fn(s, g_stage2_arg);
        atomic_store(&g_stage2_done, true);
    }
    else if (atomic_exchange(&g_job_ready, false) == true)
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

//------------------------------------------------------------------------------
// F8-F10: a stall inside one pass, then a run of two-byte writes
//------------------------------------------------------------------------------

#define STALL_PAYLOAD 65536
#define STALL_WIRE    (10 + STALL_PAYLOAD)
#define STALL_BOUND   512
#define RUN_WRITES    150000

// WC_BASE, set by hand only: builds this file against a library that has no
// vws_tcp_svr.loop_epoch. F10 is then left out, and F9 runs without its
// epoch reads and their assert. F8 is the same in both builds.

// The stall: unmasked BINARY frames of STALL_PAYLOAD bytes (header 0x82 0x7F
// and an 8-byte length) through the server's on_data_out until the stream's
// write queue is not empty. Returns the number of frames written (K), or -1
// when the queue stayed empty for STALL_BOUND frames or the cid is gone.
static int stall(vws_tcp_svr* s, vws_cid_t cid)
{
    static unsigned char frame[STALL_WIRE];

    frame[0] = 0x82;
    frame[1] = 0x7F;

    for (int i = 0; i < 8; i++)
    {
        frame[2 + i] = (unsigned char)((uint64_t)STALL_PAYLOAD >>
                                       (8 * (7 - i)));
    }

    memset(frame + 10, 'b', STALL_PAYLOAD);

    for (int k = 1; k <= STALL_BOUND; k++)
    {
        vws_buffer* buf = vws_buffer_new();
        vws_buffer_append(buf, (ucstr)frame, STALL_WIRE);
        s->on_data_out(vws_svr_data_new(s, cid, &buf), NULL);
        vws_buffer_free(buf);

        uintptr_t ptr = address_pool_get(s->cpool, cid.key);

        if (ptr == 0)
        {
            return -1;
        }

        vws_svr_cnx* c = (vws_svr_cnx*)ptr;

        if (uv_stream_get_write_queue_size(c->handle) > 0)
        {
            return k;
        }
    }

    return -1;
}

// n writes of a PONG (0x8A 0x00) through on_data_out. After each, if the
// handle is closing, *shed_at = i and the run stops. The cnx is looked up by
// cid first: if it is gone or closing, *shed_at = 0. *shed_at = -1 = no shed.
static void pong_run(vws_tcp_svr* s, vws_cid_t cid, int n, long* shed_at)
{
    *shed_at = -1;

    uintptr_t ptr = address_pool_get(s->cpool, cid.key);

    if (ptr == 0)
    {
        *shed_at = 0;
        return;
    }

    uv_handle_t* h = (uv_handle_t*)((vws_svr_cnx*)ptr)->handle;

    if (uv_is_closing(h))
    {
        *shed_at = 0;
        return;
    }

    for (int i = 0; i < n; i++)
    {
        static const unsigned char pong[2] = { 0x8A, 0x00 };
        vws_buffer* buf = vws_buffer_new();
        vws_buffer_append(buf, (ucstr)pong, 2);
        s->on_data_out(vws_svr_data_new(s, cid, &buf), NULL);
        vws_buffer_free(buf);

        if (uv_is_closing(h))
        {
            *shed_at = i;
            return;
        }
    }
}

// What a job saw of the connection after its writes (loop thread).
static void cnx_after(vws_tcp_svr* s, vws_cid_t cid, bool* found,
                      size_t* pending, size_t* queue)
{
    uintptr_t ptr = address_pool_get(s->cpool, cid.key);

    *found   = ptr != 0;
    *pending = 0;
    *queue   = 0;

    if (ptr != 0)
    {
        vws_svr_cnx* c = (vws_svr_cnx*)ptr;
        *pending       = c->writes_pending;
        *queue         = uv_stream_get_write_queue_size(c->handle);
    }
}

typedef struct
{
    vws_cid_t cid;
    int       k;           // frames of the stall, -1 = no stall
    long      shed_at;     // -1 = none
    uint64_t  epoch;
    bool      found_after;
    size_t    pending_after;
    size_t    queue_after;
} stall_run;

// F8, and stage 1 of F10: the stall, then RUN_WRITES PONGs, in one pass.
static void job_stall_run(vws_tcp_svr* s, void* arg)
{
    stall_run* j = (stall_run*)arg;

    j->shed_at = -1;
    j->k       = stall(s, j->cid);

    if (j->k > 0)
    {
        pong_run(s, j->cid, RUN_WRITES, &j->shed_at);
    }

    cnx_after(s, j->cid, &j->found_after, &j->pending_after, &j->queue_after);
}

// F9, job A: the stall alone.
static void job_stall(vws_tcp_svr* s, void* arg)
{
    stall_run* j = (stall_run*)arg;

#ifndef WC_BASE
    j->epoch = s->loop_epoch;
#endif
    j->k     = stall(s, j->cid);
}

// F9: one pass that does nothing.
static void job_empty(vws_tcp_svr* s, void* arg)
{
    (void)s;
    (void)arg;
}

// F9, job B: RUN_WRITES PONGs. F10 stage 2: the same, with the queue size on
// entry.
static void job_run(vws_tcp_svr* s, void* arg)
{
    stall_run* j = (stall_run*)arg;

#ifndef WC_BASE
    j->epoch = s->loop_epoch;
#endif

    bool   found;
    size_t pending;
    cnx_after(s, j->cid, &found, &pending, &j->queue_after);

    pong_run(s, j->cid, RUN_WRITES, &j->shed_at);
}

// A reader thread as f7_read_thread, with a gate: it waits for the gate
// before its first recv, then reads until target bytes, EOF or the deadline.
typedef struct
{
    int           fd;
    uint64_t      deadline;
    atomic_size_t target;
    atomic_bool   gate;
    atomic_size_t bytes;
    atomic_bool   eof;
    uint64_t      open_ms;   // when the gate was seen open
    uint64_t      end_ms;    // when target or EOF was reached (0 = neither)
} gated_reader;

static void* gated_read_thread(void* arg)
{
    gated_reader*  r   = (gated_reader*)arg;
    unsigned char* buf = (unsigned char*)malloc(1024 * 1024);

    while (atomic_load(&r->gate) == false)
    {
        if (now_ms() >= r->deadline)
        {
            free(buf);
            return NULL;
        }

        vws_msleep(1);
    }

    r->open_ms = now_ms();

    while (atomic_load(&r->bytes) < atomic_load(&r->target))
    {
        uint64_t now = now_ms();

        if (now >= r->deadline)
        {
            break;
        }

        // Short slices: the cell may set the target while this waits.
        uint64_t      left = r->deadline - now;
        struct pollfd p    = { r->fd, POLLIN, 0 };

        if (poll(&p, 1, left < 50 ? (int)left : 50) <= 0)
        {
            continue;
        }

        ssize_t got = recv(r->fd, buf, 1024 * 1024, 0);

        if (got == 0 || (got < 0 && errno == ECONNRESET))
        {
            atomic_store(&r->eof, true);
            r->end_ms = now_ms();
            break;
        }

        if (got > 0)
        {
            atomic_fetch_add(&r->bytes, (size_t)got);
        }
    }

    if (r->end_ms == 0 && atomic_load(&r->bytes) >= atomic_load(&r->target))
    {
        r->end_ms = now_ms();
    }

    free(buf);
    return NULL;
}

static void reader_init(gated_reader* r, int fd, uint64_t deadline,
                        size_t target, bool open)
{
    memset(r, 0, sizeof(*r));
    r->fd       = fd;
    r->deadline = deadline;
    atomic_init(&r->target, target);
    atomic_init(&r->gate, open);
    atomic_init(&r->bytes, 0);
    atomic_init(&r->eof, false);
}

// Start a cap-1 server and a client with a 4096-byte receive buffer; *cid is
// its connection. False if any of it failed.
static bool stall_setup(tsrv* t, int* fd, vws_cid_t* cid)
{
    g_cap = 1;
    bool started = srv_start(t);
    g_cap = 0;

    *fd = -1;

    if (started == false)
    {
        return false;
    }

    *fd = ws_raw_open_rcvbuf(t->port, 4096);

    if (*fd < 0)
    {
        return false;
    }

    // The upgrade reply is read; the connection is in the table once the
    // loop has seen it.
    cnx_view v;
    memset(&v, 0, sizeof(v));

    for (int i = 0; i < 100; i++)
    {
        if (on_loop(t, job_view, &v) && v.found)
        {
            *cid = v.cid;
            return true;
        }

        vws_msleep(10);
    }

    return false;
}

// F8: the burst in the stalling pass is kept. One job: the stall, then
// RUN_WRITES PONGs. The reader waits until the job has returned. Asserts:
// (1) no shed (RUN_WRITES of RUN_WRITES); (2) the client gets K * STALL_WIRE
// + 2 * RUN_WRITES bytes, no EOF, within 15 s of the gate; (3) one masked PING
// gets its PONG; (4) connections 1; (5) writes_pending 0 after the drain;
// (6) right after the run, in the job, writes_pending 0.
// RED before the fix: shed near 130400; (1), (2), (6) fail.
CTEST(wc_burst, F8_burst_in_stalling_pass_kept)
{
    uint64_t cell_end = now_ms() + 30000;

    tsrv      t;
    int       fd  = -1;
    vws_cid_t cid;
    memset(&cid, 0, sizeof(cid));
    bool      set = stall_setup(&t, &fd, &cid);

    gated_reader rd;
    reader_init(&rd, fd, now_ms() + 25000, 0, false);

    pthread_t th;
    bool thr = set && pthread_create(&th, NULL, gated_read_thread, &rd) == 0;

    stall_run j;
    memset(&j, 0, sizeof(j));
    j.cid     = cid;
    j.k       = -1;
    j.shed_at = -1;

    bool ran = thr && on_loop(&t, job_stall_run, &j);

    // The target is known once the job has run (K frames).
    size_t want = j.k > 0 ? (size_t)j.k * STALL_WIRE + 2 * RUN_WRITES : 0;
    atomic_store(&rd.target, want);
    atomic_store(&rd.gate, true);

    if (thr)
    {
        pthread_join(th, NULL);
    }

    size_t got = atomic_load(&rd.bytes);
    bool   eof = atomic_load(&rd.eof);
    bool   stl = ran && j.k > 0;

    if (ran && j.k < 0)
    {
        fprintf(stderr, "F8: no stall in %d frames\n", STALL_BOUND);
    }

    // (1)
    bool a1 = stl && j.shed_at < 0;

    // (2)
    bool a2 = stl && got == want && eof == false && rd.end_ms != 0 &&
              rd.end_ms - rd.open_ms <= 15000;

    // (3)
    wrd r;
    memset(&r, 0, sizeof(r));
    bool a3 = a2 && ws_send_frame(fd, true, 0x9, 0) &&
              ws_read(fd, &r, now_ms() + 5000, 1, 0);

    // (4)
    uint32_t nc = set ? conns(&t) : 0;
    bool     a4 = nc == 1;

    // (5)
    cnx_view v2;
    memset(&v2, 0, sizeof(v2));
    bool a5 = a4 && wait_pending(&t, true, 5000, &v2) &&
              v2.writes_pending == 0;

    // (6)
    bool a6 = stl && j.found_after && j.pending_after == 0;

    bool in_time = now_ms() <= cell_end;
    bool pass    = a1 && a2 && a3 && a4 && a5 && a6 && in_time;

    cell("F8", pass, "K=%d shed_at=%ld runs=%d bytes=%zu/%zu eof=%d "
         "ping_pong=%d conns=%u drain_pending=%zu after_run: live=%d "
         "pending=%zu queue=%zu in_30s=%d", j.k, j.shed_at, RUN_WRITES,
         got, want, eof, a3, nc, v2.writes_pending, j.found_after,
         j.pending_after, j.queue_after, in_time);

    if (fd >= 0)
    {
        close(fd);
    }

    if (t.tcp != NULL)
    {
        srv_stop(&t);
    }

    ASSERT_TRUE(set);
    ASSERT_TRUE(a1);
    ASSERT_TRUE(a2);
    ASSERT_TRUE(a3);
    ASSERT_TRUE(a4);
    ASSERT_TRUE(a5);
    ASSERT_TRUE(a6);
    ASSERT_TRUE(in_time);
}

// F9: a peer that has had its turn is still shed. The reader stays gated to
// the end. Job A: the stall (epoch eA). One empty job. Job B (epoch eB):
// RUN_WRITES PONGs. Asserts: eB - eA >= 2; a shed (expected near 130400);
// the client reads EOF within 5 s of the gate; connections 0.
CTEST(wc_burst, F9_peer_that_had_its_turn_shed)
{
    uint64_t cell_end = now_ms() + 30000;

    tsrv      t;
    int       fd  = -1;
    vws_cid_t cid;
    memset(&cid, 0, sizeof(cid));
    bool      set = stall_setup(&t, &fd, &cid);

    stall_run a;
    memset(&a, 0, sizeof(a));
    a.cid = cid;
    a.k   = -1;

    stall_run b;
    memset(&b, 0, sizeof(b));
    b.cid     = cid;
    b.shed_at = -1;

    bool ranA = set && on_loop(&t, job_stall, &a);
    bool stl  = ranA && a.k > 0;

    if (ranA && a.k < 0)
    {
        fprintf(stderr, "F9: no stall in %d frames\n", STALL_BOUND);
    }

    bool ranE = stl && on_loop(&t, job_empty, NULL);
    bool ranB = ranE && on_loop(&t, job_run, &b);

#ifdef WC_BASE
    bool a1 = true;   // no loop_epoch in this build
#else
    long dE = (long)(b.epoch - a.epoch);
    bool a1 = ranB && dE >= 2;

    if (ranB && dE == 1)
    {
        fprintf(stderr, "F9: eB - eA came out 1\n");
    }
#endif

    bool a2 = ranB && b.shed_at > 0;

    // The gate opens now: the reader runs to EOF (target never reached).
    gated_reader rd;
    reader_init(&rd, fd, now_ms() + 5000, (size_t)-1, true);
    pthread_t th;
    bool thr = set && pthread_create(&th, NULL, gated_read_thread, &rd) == 0;

    if (thr)
    {
        pthread_join(th, NULL);
    }

    bool eof = atomic_load(&rd.eof);
    bool a3  = eof && rd.end_ms - rd.open_ms <= 5000;

    bool a4 = set && wait_conns(&t, 0, 5000);

    bool in_time = now_ms() <= cell_end;
    bool pass    = a1 && a2 && a3 && a4 && in_time;

#ifdef WC_BASE
    cell("F9", pass, "K=%d epoch n/a shed_at=%ld eof=%d "
         "bytes=%zu conns_0=%d in_30s=%d", a.k, b.shed_at, eof,
         atomic_load(&rd.bytes), a4, in_time);
#else
    cell("F9", pass, "K=%d eA=%llu eB=%llu dE=%ld (expect 2) shed_at=%ld "
         "eof=%d bytes=%zu conns_0=%d in_30s=%d", a.k,
         (unsigned long long)a.epoch, (unsigned long long)b.epoch, dE,
         b.shed_at, eof, atomic_load(&rd.bytes), a4, in_time);
#endif

    if (fd >= 0)
    {
        close(fd);
    }

    if (t.tcp != NULL)
    {
        srv_stop(&t);
    }

    ASSERT_TRUE(set);
    ASSERT_TRUE(a1);
    ASSERT_TRUE(a2);
    ASSERT_TRUE(a3);
    ASSERT_TRUE(a4);
    ASSERT_TRUE(in_time);
}

#ifndef WC_BASE
// F10 stage 1 = F8's job; at its end the epoch and queue size are noted, and
// stage 2 is set for the next call of wc_loop_cb (a new uv_thread call in the
// next iteration: wc_loop_cb runs after the drain of its own call).
typedef struct
{
    stall_run s1;
    stall_run s2;
    uint64_t  e1;
    size_t    q1;
} f10_job;

static void job_f10_stage2(vws_tcp_svr* s, void* arg)
{
    f10_job* f = (f10_job*)arg;
    job_run(s, &f->s2);
}

static void job_f10_stage1(vws_tcp_svr* s, void* arg)
{
    f10_job* f = (f10_job*)arg;

    job_stall_run(s, &f->s1);

    f->e1 = s->loop_epoch;
    f->q1 = f->s1.queue_after;

    g_stage2_fn  = job_f10_stage2;
    g_stage2_arg = f;
    atomic_store(&g_stage2_ready, true);
    vws_tcp_svr_wakeup(s);
}

// F10: one turn exactly is not charged. The reader is not gated. Stage 1 =
// F8's pass (epoch e1, queue q1 at its end); stage 2 in the next pass (epoch
// e2, queue q2 on entry): RUN_WRITES more PONGs. Asserts: e2 - e1 == 1; no
// shed in either stage; the client gets K * STALL_WIRE + 4 * RUN_WRITES
// bytes, no EOF; PING gets PONG; connections 1; writes_pending 0 after the
// drain. q2 >= q1 is shown, not asserted.
CTEST(wc_burst, F10_one_turn_exactly_not_charged)
{
    uint64_t cell_end = now_ms() + 30000;

    tsrv      t;
    int       fd  = -1;
    vws_cid_t cid;
    memset(&cid, 0, sizeof(cid));
    bool      set = stall_setup(&t, &fd, &cid);

    // The target is set once K is known; until then the reader reads on.
    gated_reader rd;
    reader_init(&rd, fd, now_ms() + 25000, (size_t)-1, true);

    pthread_t th;
    bool thr = set && pthread_create(&th, NULL, gated_read_thread, &rd) == 0;

    f10_job f;
    memset(&f, 0, sizeof(f));
    f.s1.cid     = cid;
    f.s1.k       = -1;
    f.s1.shed_at = -1;
    f.s2.cid     = cid;
    f.s2.shed_at = -1;

    atomic_store(&g_stage2_done, false);

    bool ran = thr && on_loop(&t, job_f10_stage1, &f);

    // Stage 2 runs in the next call of wc_loop_cb: wait for its own flag.
    uint64_t s2_end = now_ms() + 5000;

    while (ran && atomic_load(&g_stage2_done) == false)
    {
        if (now_ms() >= s2_end)
        {
            atomic_store(&g_stage2_ready, false);
            ran = false;
            break;
        }

        vws_tcp_svr_wakeup(t.tcp);
        vws_msleep(5);
    }

    bool stl = ran && f.s1.k > 0;

    if (ran && f.s1.k < 0)
    {
        fprintf(stderr, "F10: no stall in %d frames\n", STALL_BOUND);
    }

    size_t want = stl ? (size_t)f.s1.k * STALL_WIRE + 4 * RUN_WRITES : 0;
    atomic_store(&rd.target, want);

    if (thr)
    {
        pthread_join(th, NULL);
    }

    size_t got = atomic_load(&rd.bytes);
    bool   eof = atomic_load(&rd.eof);
    long   dE  = (long)(f.s2.epoch - f.e1);

    if (ran && dE == 0)
    {
        fprintf(stderr, "F10: e2 - e1 came out 0\n");
    }

    bool a1 = ran && dE == 1;
    bool a2 = stl && f.s1.shed_at < 0 && f.s2.shed_at < 0;
    bool a3 = stl && got == want && eof == false;

    wrd r;
    memset(&r, 0, sizeof(r));
    bool a4 = a3 && ws_send_frame(fd, true, 0x9, 0) &&
              ws_read(fd, &r, now_ms() + 5000, 1, 0);

    uint32_t nc = set ? conns(&t) : 0;
    bool     a5 = nc == 1;

    cnx_view v2;
    memset(&v2, 0, sizeof(v2));
    bool a6 = a5 && wait_pending(&t, true, 5000, &v2) &&
              v2.writes_pending == 0;

    bool in_time = now_ms() <= cell_end;
    bool pass    = a1 && a2 && a3 && a4 && a5 && a6 && in_time;

    cell("F10", pass, "K=%d e1=%llu e2=%llu dE=%ld shed1=%ld shed2=%ld "
         "bytes=%zu/%zu eof=%d ping_pong=%d conns=%u drain_pending=%zu "
         "q1=%zu q2=%zu in_30s=%d", f.s1.k, (unsigned long long)f.e1,
         (unsigned long long)f.s2.epoch, dE, f.s1.shed_at, f.s2.shed_at,
         got, want, eof, a4, nc, v2.writes_pending, f.q1,
         f.s2.queue_after, in_time);

    if (fd >= 0)
    {
        close(fd);
    }

    if (t.tcp != NULL)
    {
        srv_stop(&t);
    }

    ASSERT_TRUE(set);
    ASSERT_TRUE(a1);
    ASSERT_TRUE(a2);
    ASSERT_TRUE(a3);
    ASSERT_TRUE(a4);
    ASSERT_TRUE(a5);
    ASSERT_TRUE(a6);
    ASSERT_TRUE(in_time);
}
#endif

//------------------------------------------------------------------------------
// F11-F14: writes that are not made reach data_lost_cb (host frames only)
//------------------------------------------------------------------------------

#define LOST_PAYLOAD (1024 * 1024)
#define LOST_WIRE    (10 + LOST_PAYLOAD)
#define LOST_BOUND   80
#define LOST_AFTER   100

// The test's data_lost_cb: counts the calls and the bytes, notes any cid that
// is not g_lost_cid, frees the data (it owns it).
static atomic_uint   g_lost_calls;
static atomic_size_t g_lost_bytes;
static atomic_uint   g_lost_other_cid;
static int64_t       g_lost_cid;

static void lost_hook(vws_svr_data* data, void* x)
{
    (void)x;
    atomic_fetch_add(&g_lost_calls, 1);
    atomic_fetch_add(&g_lost_bytes, data->size);

    if (data->cid.key != g_lost_cid)
    {
        atomic_fetch_add(&g_lost_other_cid, 1);
    }

    vws_svr_data_free(data);
}

static void lost_reset(int64_t cid)
{
    atomic_store(&g_lost_calls, 0);
    atomic_store(&g_lost_bytes, 0);
    atomic_store(&g_lost_other_cid, 0);
    g_lost_cid = cid;
}

// Read and discard until the peer ends the connection (recv 0 or
// ECONNRESET) or the deadline passes. True when it ended.
static bool cli_ends(int fd, uint64_t deadline)
{
    char buf[65536];

    while (true)
    {
        uint64_t n = now_ms();

        if (n >= deadline)
        {
            return false;
        }

        struct pollfd p = { fd, POLLIN, 0 };

        if (poll(&p, 1, (int)(deadline - n)) <= 0)
        {
            continue;
        }

        ssize_t r = recv(fd, buf, sizeof(buf), 0);

        if (r == 0 || (r < 0 && errno == ECONNRESET))
        {
            return true;
        }
    }
}

typedef struct
{
    vws_cid_t cid;
    int       k;            // frames of the stall, -1 = no stall
    int       frames;       // 1 MiB frames to the shed, -1 = no shed
    bool      in_pool;      // after the shed: cid still in the pool
    bool      closing;      // after the shed: its handle closing
    unsigned  calls_shed;   // hook calls right after the shed frame
    unsigned  calls_end;    // hook calls after the LOST_AFTER writes
} lost_run;

// F11, F12: in one pass, the stall, then 1 MiB frames through on_data_out
// until a write leaves the handle closing (the shed, bound LOST_BOUND), then
// LOST_AFTER PONG writes to the same cid.
static void job_lost(vws_tcp_svr* s, void* arg)
{
    lost_run* j = (lost_run*)arg;

    j->frames = -1;
    j->k      = stall(s, j->cid);

    if (j->k < 0)
    {
        return;
    }

    uintptr_t    ptr = address_pool_get(s->cpool, j->cid.key);
    uv_handle_t* h   = (uv_handle_t*)((vws_svr_cnx*)ptr)->handle;

    static unsigned char frame[LOST_WIRE];

    frame[0] = 0x82;
    frame[1] = 0x7F;

    for (int i = 0; i < 8; i++)
    {
        frame[2 + i] = (unsigned char)((uint64_t)LOST_PAYLOAD >>
                                       (8 * (7 - i)));
    }

    memset(frame + 10, 'l', LOST_PAYLOAD);

    for (int i = 1; i <= LOST_BOUND; i++)
    {
        vws_buffer* buf = vws_buffer_new();
        vws_buffer_append(buf, (ucstr)frame, LOST_WIRE);
        s->on_data_out(vws_svr_data_new(s, j->cid, &buf), NULL);
        vws_buffer_free(buf);

        if (uv_is_closing(h))
        {
            j->frames = i;
            break;
        }
    }

    if (j->frames < 0)
    {
        return;
    }

    j->calls_shed = atomic_load(&g_lost_calls);
    j->in_pool    = address_pool_get(s->cpool, j->cid.key) != 0;
    j->closing    = uv_is_closing(h);

    for (int i = 0; i < LOST_AFTER; i++)
    {
        static const unsigned char pong[2] = { 0x8A, 0x00 };
        vws_buffer* buf = vws_buffer_new();
        vws_buffer_append(buf, (ucstr)pong, 2);
        s->on_data_out(vws_svr_data_new(s, j->cid, &buf), NULL);
        vws_buffer_free(buf);
    }

    j->calls_end = atomic_load(&g_lost_calls);
}

// F11: the frame that trips the cap and the LOST_AFTER writes that follow it
// to the closing cid reach data_lost_cb: 1 + LOST_AFTER calls, LOST_WIRE +
// 2 * LOST_AFTER bytes, all for the client's cid; right after the shed the
// cid is still in the pool with its handle closing (not the pool-miss arm).
// RED before the fix: 0 calls.
CTEST(wc_lost, F11_frames_not_written_at_shed_reach_data_lost_cb)
{
    uint64_t cell_end = now_ms() + 30000;

    tsrv      t;
    int       fd  = -1;
    vws_cid_t cid;
    memset(&cid, 0, sizeof(cid));
    bool      set = stall_setup(&t, &fd, &cid);

    lost_reset(cid.key);

    if (set)
    {
        t.tcp->data_lost_cb = lost_hook;
    }

    lost_run j;
    memset(&j, 0, sizeof(j));
    j.cid    = cid;
    j.k      = -1;
    j.frames = -1;

    bool ran = set && on_loop(&t, job_lost, &j);

    if (ran && j.k < 0)
    {
        fprintf(stderr, "F11: no stall in %d frames\n", STALL_BOUND);
    }

    if (ran && j.k > 0 && j.frames < 0)
    {
        fprintf(stderr, "F11: no shed in %d frames\n", LOST_BOUND);
    }

    bool   shed  = ran && j.frames > 0;
    bool   ended = set && cli_ends(fd, now_ms() + 5000);
    bool   zero  = set && wait_conns(&t, 0, 5000);

    unsigned calls = atomic_load(&g_lost_calls);
    size_t   bytes = atomic_load(&g_lost_bytes);
    unsigned other = atomic_load(&g_lost_other_cid);

    bool a1 = shed && j.in_pool && j.closing;
    bool a2 = calls == 1 + LOST_AFTER && j.calls_end == calls;
    bool a3 = bytes == (size_t)LOST_WIRE + 2 * LOST_AFTER;
    bool a4 = other == 0;

    bool in_time = now_ms() <= cell_end;
    bool pass    = a1 && a2 && a3 && a4 && ended && zero && in_time;

    cell("F11", pass, "K=%d frames_to_shed=%d in_pool=%d closing=%d "
         "calls=%u (want %d, at shed %u) bytes=%zu (want %zu) other_cid=%u "
         "ended=%d conns_0=%d in_30s=%d", j.k, j.frames, j.in_pool,
         j.closing, calls, 1 + LOST_AFTER, j.calls_shed, bytes,
         (size_t)LOST_WIRE + 2 * LOST_AFTER, other, ended, zero, in_time);

    if (fd >= 0)
    {
        close(fd);
    }

    if (t.tcp != NULL)
    {
        srv_stop(&t);
    }

    ASSERT_TRUE(set);
    ASSERT_TRUE(a1);
    ASSERT_TRUE(a2);
    ASSERT_TRUE(a3);
    ASSERT_TRUE(a4);
    ASSERT_TRUE(ended);
    ASSERT_TRUE(zero);
    ASSERT_TRUE(in_time);
}

// F12 guard: the same job with no data_lost_cb: no crash, the connection
// ends for the client, connections 0 (every frame freed by the library).
CTEST(wc_lost, F12_no_callback_set)
{
    uint64_t cell_end = now_ms() + 30000;

    tsrv      t;
    int       fd  = -1;
    vws_cid_t cid;
    memset(&cid, 0, sizeof(cid));
    bool      set = stall_setup(&t, &fd, &cid);

    lost_reset(cid.key);

    lost_run j;
    memset(&j, 0, sizeof(j));
    j.cid    = cid;
    j.k      = -1;
    j.frames = -1;

    bool ran   = set && on_loop(&t, job_lost, &j);
    bool shed  = ran && j.frames > 0;
    bool ended = set && cli_ends(fd, now_ms() + 5000);
    bool zero  = set && wait_conns(&t, 0, 5000);

    bool in_time = now_ms() <= cell_end;
    bool pass    = shed && ended && zero && in_time;

    cell("F12", pass, "K=%d frames_to_shed=%d ended=%d conns_0=%d in_30s=%d",
         j.k, j.frames, ended, zero, in_time);

    if (fd >= 0)
    {
        close(fd);
    }

    if (t.tcp != NULL)
    {
        srv_stop(&t);
    }

    ASSERT_TRUE(set);
    ASSERT_TRUE(shed);
    ASSERT_TRUE(ended);
    ASSERT_TRUE(zero);
    ASSERT_TRUE(in_time);
}

// F13: a frame the library made itself is not host data. A client that never
// reads sends PINGs (up to 400000, blocks of 1000) until the send fails; the
// PONGs are made by the server's read path, one trips the cap and the rest of
// that read go to a closing cid. data_lost_cb is never called; the shed
// happened (fewer than 250000 PINGs sent, the connection ends, connections 0).
// Red when a frame the library made is handed to data_lost_cb (hook calls >= 1).
// On plain main it is green as well: a frame that tripped the cap or met a
// closing cid was freed with no hook call at all.
CTEST(wc_lost, F13_library_frame_not_host_data)
{
    uint64_t cell_end = now_ms() + 60000;

    tsrv t;
    g_cap = 1;
    bool started = srv_start(&t);
    g_cap = 0;

    int fd = -1;

    if (started)
    {
        t.tcp->data_lost_cb = lost_hook;
        fd = ws_raw_open_rcvbuf(t.port, 4096);
    }

    bool set = started && fd >= 0;

    cnx_view v;
    memset(&v, 0, sizeof(v));

    for (int i = 0; set && i < 100; i++)
    {
        if (on_loop(&t, job_view, &v) && v.found)
        {
            break;
        }

        vws_msleep(10);
    }

    lost_reset(v.cid.key);

    size_t sent  = set ? ws_send_pings(fd, 400000, 1000) : 0;
    bool   ended = set && cli_ends(fd, now_ms() + 5000);
    bool   zero  = set && wait_conns(&t, 0, 5000);

    unsigned calls = atomic_load(&g_lost_calls);

    bool in_time = now_ms() <= cell_end;
    bool pass    = set && v.found && calls == 0 && sent < 250000 && ended &&
                   zero && in_time;

    cell("F13", pass, "pings_sent=%zu/400000 (limit <250000) calls=%u "
         "(want 0) bytes=%zu ended=%d conns_0=%d in_60s=%d", sent, calls,
         atomic_load(&g_lost_bytes), ended, zero, in_time);

    if (fd >= 0)
    {
        close(fd);
    }

    if (t.tcp != NULL)
    {
        srv_stop(&t);
    }

    ASSERT_TRUE(set);
    ASSERT_TRUE(v.found);
    ASSERT_TRUE(calls == 0);
    ASSERT_TRUE(sent < 250000);
    ASSERT_TRUE(ended);
    ASSERT_TRUE(zero);
    ASSERT_TRUE(in_time);
}

// WC_NO_LIB_REPLY, set by hand only: builds this file against a library that
// has no svr_lib_reply_out (no VWS_SVR_STATE_LIB_REPLY). F14 and its job are
// then left out; no other line differs.
#ifndef WC_NO_LIB_REPLY

typedef struct
{
    vws_cid_t cid;
    unsigned  calls_lib;    // hook calls after write 1 (svr_lib_reply_out)
    unsigned  calls_host;   // hook calls after write 2 (on_data_out)
} f14_run;

// A PING built as the peer sweep builds it: unmasked, serialized.
static vws_svr_data* f14_ping(vws_tcp_svr* s, vws_cid_t cid)
{
    vws_frame* ping = vws_frame_new(NULL, 0, PING_FRAME);
    ping->mask      = 0;

    vws_buffer*   frame = vws_serialize(ping);
    vws_svr_data* data  = vws_svr_data_new(s, cid, &frame);
    vws_buffer_free(frame);

    return data;
}

// F14, one pass: write 1 through svr_lib_reply_out (the sweep's call), write
// 2 the same frame through on_data_out, unmarked; hook calls after each.
static void job_f14(vws_tcp_svr* s, void* arg)
{
    f14_run* j = (f14_run*)arg;

    svr_lib_reply_out(s, f14_ping(s, j->cid));
    j->calls_lib = atomic_load(&g_lost_calls);

    s->on_data_out(f14_ping(s, j->cid), NULL);
    j->calls_host = atomic_load(&g_lost_calls);
}

// F14: the peer sweep's PING to a cid no longer in the pool is not host data:
// 0 hook calls after the write through svr_lib_reply_out; the same frame
// through on_data_out (the control, same pass) then gives 1. The miss is made
// by hand: the sweep itself only writes to a connected peer.
CTEST(wc_lost, F14_sweep_ping_on_pool_miss_not_host_data)
{
    uint64_t cell_end = now_ms() + 30000;

    tsrv t;
    bool started = srv_start(&t);
    int  fd      = started ? ws_raw_open_rcvbuf(t.port, 0) : -1;
    bool set     = started && fd >= 0;

    cnx_view v;
    memset(&v, 0, sizeof(v));

    for (int i = 0; set && i < 100; i++)
    {
        if (on_loop(&t, job_view, &v) && v.found)
        {
            break;
        }

        vws_msleep(10);
    }

    lost_reset(v.cid.key);

    if (started)
    {
        t.tcp->data_lost_cb = lost_hook;
    }

    if (fd >= 0)
    {
        close(fd);
        fd = -1;
    }

    bool gone = set && v.found && wait_conns(&t, 0, 5000);

    f14_run j;
    memset(&j, 0, sizeof(j));
    j.cid = v.cid;

    bool ran = gone && on_loop(&t, job_f14, &j);
    bool a1  = ran && j.calls_lib == 0;
    bool a2  = ran && j.calls_host == 1;
    bool a3  = atomic_load(&g_lost_other_cid) == 0;

    bool in_time = now_ms() <= cell_end;
    bool pass    = a1 && a2 && a3 && in_time;

    cell("F14", pass, "cid_gone=%d calls_after_lib_reply=%u (want 0) "
         "calls_after_on_data_out=%u (want 1) other_cid=%u in_30s=%d", gone,
         j.calls_lib, j.calls_host, atomic_load(&g_lost_other_cid), in_time);

    if (t.tcp != NULL)
    {
        srv_stop(&t);
    }

    ASSERT_TRUE(gone);
    ASSERT_TRUE(a1);
    ASSERT_TRUE(a2);
    ASSERT_TRUE(a3);
    ASSERT_TRUE(in_time);
}

#endif

int main(int argc, const char* argv[])
{
    signal(SIGALRM, on_alarm);
    alarm(watchdog_seconds());
    signal(SIGPIPE, SIG_IGN);
    return ctest_main(argc, argv);
}
