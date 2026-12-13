// test_svr_loop_nowait.c — the loop thread never waits on a queue, and a
// stopped queue lets its waiters go.
//
// Three faults, one rule each:
//
//   aec5f2bce9  The loop thread closed a connection from the HTTP read path by
//               queueing a CLOSE block on the responses queue with a blocking
//               push. The loop thread is the only reader of that queue, so
//               with the queue full it waited on itself for ever and the
//               server stopped serving. Fix: close directly on the loop
//               thread; an error reply (414/431) is written first and the
//               connection closes once it is on the wire.
//
//   aacc293ad2  The loop thread handed HTTP requests, WebSocket messages and
//               peer redials to the workers with a blocking push, and
//               vws_svr_send_irq() did the same for a caller on the loop
//               thread. With the requests queue full the loop thread waited.
//               Fix: never wait. A connection whose request cannot be queued
//               is paused (reading stops, the one request is kept) and is
//               resumed, in order, when a worker makes room;
//               vws_svr_send_irq() returns false.
//
//   e4420d3e9e  A worker waiting for room in a full responses queue was not
//               released by a stop: the wait tested only "full". The thread
//               that joins the workers then never returned (inetd close on
//               the loop thread; vws_tcp_svr_stop on a failed start).
//
// How the loop-thread cells work: a real server runs (vws_tcp_svr_run_adopt,
// no listening port) and real connections are handed to it as connected
// socket pairs. A job is run ON THE LOOP THREAD through the server's own
// loop_cb; the job fills a queue where the cell needs it full and then calls
// the production read callback for a real connection with the bytes a peer
// would send. On the unfixed code the job never returns and the cell fails by
// its bound. Cells that need the requests queue full use one worker that is
// held in its handler by a gate.
//
// Each "full" cell has a control with room in the queue.
//
// SERVER-PROTECTION (HARD): every wait is bounded, a wall-clock watchdog
// _Exit()s a wedged run, and every server that can be stopped is stopped and
// its run thread joined.
//
// SUBJECT, NOT MODIFIED: server.c is #included (statics).
//
// LOOPNOWAIT_BASE_CONTROL: define it to build this file against the source
// before the fix (vws_svr_send_irq() returned void there), to show that the
// other cells fail on it. It leaves out the one cell that cannot compile.

#define _GNU_SOURCE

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
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>

#include "../server.c"

static const int WATCHDOG_SECONDS = 120;

// Bound, in milliseconds, for anything that must happen "at once".
static const int BOUND_MS = 3000;

// Queue capacity of every server in this file.
#define QUEUE_CAP 4

//------------------------------------------------------------------------------
// Watchdog
//------------------------------------------------------------------------------

static void on_watchdog(int sig)
{
    (void)sig;
    static const char msg[] = "test_svr_loop_nowait: watchdog fired -> _Exit\n";
    ssize_t n = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)n;
    _Exit(3);
}

static void watchdog_arm(void)
{
    signal(SIGALRM, on_watchdog);
    alarm(WATCHDOG_SECONDS);
}

//------------------------------------------------------------------------------
// A real server and real connections
//------------------------------------------------------------------------------

// A loopback TCP pair: return the server end (for adoption), set *client.
static int make_pair(int* client)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;
    bind(lfd, (struct sockaddr*)&a, sizeof(a));
    listen(lfd, 1);
    socklen_t l = sizeof(a);
    getsockname(lfd, (struct sockaddr*)&a, &l);
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    connect(cfd, (struct sockaddr*)&a, l);
    int afd = accept(lfd, NULL, NULL);
    close(lfd);

    // Every client read in this file is bounded
    struct timeval tv;
    tv.tv_sec  = BOUND_MS / 1000;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    *client = cfd;
    return afd;
}

static void run_adopt_thread_fn(void* arg)
{
    vws_tcp_svr_run_adopt((vws_tcp_svr*)arg);
}

// The server of the running cell. A handler of any other server (one left
// behind by a cell that failed) records nothing.
static vws_svr* g_live = NULL;

// The one job the loop thread is to run, and whether it has finished
typedef void (*loop_job)(vws_tcp_svr* tcp);

static loop_job    g_job      = NULL;
static atomic_int  g_job_done = 0;

// Resume spy (N4): the handle the last resume ran for, whether a resume has
// run, and whether the loop callback has sampled that handle since. The loop
// callback runs in the same uv_thread() pass right after the resume.
static uv_handle_t* g_resume_handle       = NULL;
static atomic_int   g_resumed             = 0;
static atomic_int   g_sampled             = 0;
static int          g_active_after_resume = -1;

// The server's loop callback: runs on the loop thread on every pass
static void run_job_on_loop(void* data)
{
    vws_tcp_svr* tcp = (vws_tcp_svr*)data;

    if ((vws_svr*)tcp != g_live) { return; }

    if (atomic_load(&g_resumed) == 1 && atomic_load(&g_sampled) == 0)
    {
        uv_handle_t* h        = g_resume_handle;
        g_active_after_resume = uv_is_closing(h) ? 0 : uv_is_active(h);
        atomic_store(&g_sampled, 1);
    }

    if (g_job != NULL)
    {
        loop_job job = g_job;
        g_job        = NULL;

        job(tcp);
        atomic_store(&g_job_done, 1);
    }
}

// Run job on the loop thread. True if it finished within ms. False means the
// loop thread is still inside it (or never came round): it is not serving.
static bool on_loop(vws_tcp_svr* tcp, loop_job job, int ms)
{
    atomic_store(&g_job_done, 0);
    g_job = job;
    uv_async_send(tcp->wakeup);

    for (int waited = 0; waited < ms; waited += 5)
    {
        if (atomic_load(&g_job_done) == 1)
        {
            return true;
        }

        vws_msleep(5);
    }

    return atomic_load(&g_job_done) == 1;
}

// The first live connection of the server. Loop thread only.
static vws_svr_cnx* first_cnx(vws_tcp_svr* tcp)
{
    address_pool* pool = tcp->cpool;

    for (uint32_t i = 0; i < pool->capacity; i++)
    {
        if (pool->slots[i] != 0)
        {
            return (vws_svr_cnx*)pool->slots[i];
        }
    }

    return NULL;
}

// Fill a queue to capacity with blocks for a connection that does not exist.
// Never waits: it stops at capacity. Loop thread only.
static void fill_queue(vws_tcp_svr* tcp, vws_svr_queue* queue)
{
    vws_cid_t cid;
    vws_cid_clear(&cid);

    while (queue->size < queue->capacity)
    {
        unsigned char* byte = (unsigned char*)vws.malloc(1);
        byte[0]    = 'x';

        queue_push(queue, vws_svr_data_own(tcp, cid, byte, 1));
    }
}

// What the probe job saw
static bool g_have_cnx     = false;
static bool g_read_paused  = false;
static int  g_reads_paused = 0;

static void job_probe(vws_tcp_svr* tcp)
{
    vws_svr_cnx* cnx = first_cnx(tcp);

    g_have_cnx     = (cnx != NULL);
    g_read_paused  = (cnx != NULL) && (cnx->read_paused == true);
    g_reads_paused = atomic_load(&tcp->reads_paused);
}

// Start a WebSocket server with one worker and a small queue, no listening
// port, and wait until it runs.
static vws_svr* server_start(uv_thread_t* tid)
{
    (void)tid;

    vws_svr* s       = vws_svr_new(1, 0, QUEUE_CAP);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    tcp->loop_cb     = run_job_on_loop;
    g_live           = s;

    return s;
}

static bool server_run(vws_svr* s, uv_thread_t* tid)
{
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;

    uv_thread_create(tid, run_adopt_thread_fn, tcp);

    for (int spins = 0; spins < 300; spins++)
    {
        if (vws_tcp_svr_is_running(tcp) == true)
        {
            return true;
        }

        vws_msleep(10);
    }

    return false;
}

// Hand one new connection to the server and wait until the loop has it.
// Returns the client end, or -1.
static int server_connect(vws_svr* s)
{
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;

    int client;
    int afd = make_pair(&client);

    if (vws_tcp_svr_adopt(tcp, afd) == false)
    {
        close(afd);
        close(client);
        return -1;
    }

    for (int tries = 0; tries < 100; tries++)
    {
        if (on_loop(tcp, job_probe, BOUND_MS) == false)
        {
            break;
        }

        if (g_have_cnx == true)
        {
            return client;
        }

        vws_msleep(10);
    }

    close(client);
    return -1;
}

static void server_stop(vws_svr* s, uv_thread_t* tid)
{
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;

    vws_tcp_svr_stop(tcp);
    uv_thread_join(tid);
    vws_svr_free(s);
}

// Read from the client until the peer closes or the read times out. Returns
// the number of bytes read into buf (NUL-terminated); *eof says whether the
// server closed the connection.
static size_t client_read_all(int client, char* buf, size_t cap, bool* eof)
{
    size_t got = 0;
    *eof       = false;

    while (got < cap - 1)
    {
        ssize_t r = read(client, buf + got, cap - 1 - got);

        if (r == 0)
        {
            *eof = true;
            break;
        }

        if (r < 0)
        {
            break;
        }

        got += (size_t)r;
    }

    buf[got] = '\0';
    return got;
}

//------------------------------------------------------------------------------
// aec5f2bce9: closing from the HTTP read path
//------------------------------------------------------------------------------

// What the close job is to do, and what it saw
static bool        g_fill_responses = false;
static const char* g_bytes          = NULL;
static size_t      g_bytes_size     = 0;
static bool        g_stopped_read   = false;

// Deliver g_bytes to the first connection the way libuv would: through the
// server's read callback, on the loop thread.
static void job_read(vws_tcp_svr* tcp)
{
    vws_svr_cnx* cnx = first_cnx(tcp);

    if (cnx == NULL)
    {
        return;
    }

    if (g_fill_responses == true)
    {
        fill_queue(tcp, &tcp->responses);
    }

    uv_handle_t* handle = (uv_handle_t*)cnx->handle;

    uv_buf_t buf;
    buf.base = (char*)vws.malloc(g_bytes_size);
    buf.len  = g_bytes_size;
    memcpy(buf.base, g_bytes, g_bytes_size);

    tcp->on_read(cnx, (ssize_t)g_bytes_size, &buf);

    // The handle is still ours to look at: a close finishes on a later pass
    g_stopped_read = (uv_is_active(handle) == 0);
}

// One close cell: the request bytes, with the responses queue full or not.
// The read callback must return within the bound, the loop thread must go on
// serving, and the peer sees the connection closed, with nothing sent.
// prepare, if not NULL, is called on the server before it runs.
static void close_cell( const char* bytes,
                        size_t size,
                        bool full,
                        void (*prepare)(vws_svr* s) )
{
    watchdog_arm();

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;

    if (prepare != NULL)
    {
        prepare(s);
    }

    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);

    g_fill_responses = full;
    g_bytes          = bytes;
    g_bytes_size     = size;

    // The loop thread must come back from the read callback
    ASSERT_TRUE(on_loop(tcp, job_read, BOUND_MS));

    // And it still serves: another job runs
    ASSERT_TRUE(on_loop(tcp, job_probe, BOUND_MS));

    // The peer sees the close, and no bytes
    char buf[256];
    bool eof   = false;
    size_t got = client_read_all(client, buf, sizeof(buf), &eof);
    ASSERT_TRUE(eof == true);
    ASSERT_TRUE(got == 0);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

static const char BAD_REQUEST[] = "\x01\x02 not http\r\n\r\n";

static const char UPGRADE_NO_KEY[] =
    "GET /chat HTTP/1.1\r\n"
    "Host: localhost\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Version: 13\r\n"
    "\r\n";

// A malformed request (the parse-error close)
CTEST(close, parse_error_responses_full)
{
    close_cell(BAD_REQUEST, sizeof(BAD_REQUEST) - 1, true, NULL);
}

CTEST(close, parse_error_responses_room)
{
    close_cell(BAD_REQUEST, sizeof(BAD_REQUEST) - 1, false, NULL);
}

// An upgrade request with no Sec-WebSocket-Key
CTEST(close, upgrade_no_key_responses_full)
{
    close_cell(UPGRADE_NO_KEY, sizeof(UPGRADE_NO_KEY) - 1, true, NULL);
}

CTEST(close, upgrade_no_key_responses_room)
{
    close_cell(UPGRADE_NO_KEY, sizeof(UPGRADE_NO_KEY) - 1, false, NULL);
}

// A complete plain HTTP request (not an upgrade)
static const char PLAIN_REQUEST[] =
    "GET /plain HTTP/1.1\r\n"
    "Host: localhost\r\n"
    "\r\n";

// An HTTP handler that refuses every request
static int refuse_http(vws_svr_cnx* c)
{
    (void)c;
    return -1;
}

static void prepare_refuse_http(vws_svr* s)
{
    s->on_http_read = refuse_http;
}

static void prepare_null_http(vws_svr* s)
{
    s->on_http_read = NULL;
}

// The HTTP handler returns -1 (the close after a refused request)
CTEST(close, http_handler_refuses_responses_full)
{
    close_cell( PLAIN_REQUEST, sizeof(PLAIN_REQUEST) - 1, true,
                prepare_refuse_http );
}

CTEST(close, http_handler_refuses_responses_room)
{
    close_cell( PLAIN_REQUEST, sizeof(PLAIN_REQUEST) - 1, false,
                prepare_refuse_http );
}

// No HTTP handler (the close when plain HTTP is not served)
CTEST(close, http_handler_null_responses_full)
{
    close_cell( PLAIN_REQUEST, sizeof(PLAIN_REQUEST) - 1, true,
                prepare_null_http );
}

CTEST(close, http_handler_null_responses_room)
{
    close_cell( PLAIN_REQUEST, sizeof(PLAIN_REQUEST) - 1, false,
                prepare_null_http );
}

// An oversized request line: the 414 reply must reach the peer BEFORE the
// connection closes, with the responses queue full. Reading from the
// connection stops at once, so nothing the peer sends after is processed.
CTEST(close, oversize_reply_then_close_responses_full)
{
    watchdog_arm();

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);

    // "GET /" + 192 KiB of 'a': the request line alone is over the cap
    size_t url = 192u * 1024u;
    size_t cap = url + 64;
    char* req  = (char*)vws.malloc(cap);
    size_t off = 0;
    off += snprintf(req + off, cap - off, "GET /");
    memset(req + off, 'a', url);
    off += url;
    off += snprintf(req + off, cap - off, " HTTP/1.1\r\n\r\n");

    g_fill_responses = true;
    g_bytes          = req;
    g_bytes_size     = off;
    g_stopped_read   = false;

    ASSERT_TRUE(on_loop(tcp, job_read, BOUND_MS));
    ASSERT_TRUE(g_stopped_read == true);
    vws.free(req);

    char buf[512];
    bool eof   = false;
    size_t got = client_read_all(client, buf, sizeof(buf), &eof);
    ASSERT_TRUE(got > 0);
    ASSERT_TRUE(strstr(buf, "414") != NULL);
    ASSERT_TRUE(strstr(buf, "URI Too Long") != NULL);
    ASSERT_TRUE(eof == true);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

//------------------------------------------------------------------------------
// aacc293ad2: handing requests to the workers
//------------------------------------------------------------------------------

// The worker's handler records what it was given, in order, and then waits at
// the gate. With one worker this holds every later request in the queue.
#define SEEN_MAX 32

static pthread_mutex_t g_seen_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_seen[SEEN_MAX][16];
static int             g_seen_count = 0;
static atomic_int      g_gate_open  = 0;

static void seen_reset(void)
{
    pthread_mutex_lock(&g_seen_lock);
    g_seen_count = 0;
    pthread_mutex_unlock(&g_seen_lock);

    atomic_store(&g_gate_open, 0);
}

static void seen_add(const char* text, size_t size)
{
    pthread_mutex_lock(&g_seen_lock);

    if (g_seen_count < SEEN_MAX)
    {
        size_t n = (size < sizeof(g_seen[0]) - 1) ? size : sizeof(g_seen[0]) - 1;
        memcpy(g_seen[g_seen_count], text, n);
        g_seen[g_seen_count][n] = '\0';
        g_seen_count++;
    }

    pthread_mutex_unlock(&g_seen_lock);
}

static int seen_count(void)
{
    pthread_mutex_lock(&g_seen_lock);
    int n = g_seen_count;
    pthread_mutex_unlock(&g_seen_lock);

    return n;
}

static bool seen_reaches(int n, int ms)
{
    for (int waited = 0; waited < ms; waited += 5)
    {
        if (seen_count() >= n)
        {
            return true;
        }

        vws_msleep(5);
    }

    return seen_count() >= n;
}

// Wait at the gate. Bounded by the watchdog; a stop opens the gate.
static void gate_wait(void)
{
    while (atomic_load(&g_gate_open) == 0)
    {
        vws_msleep(2);
    }
}

static void gated_msg_in(vws_svr* s, vws_cid_t cid, vws_msg* m, void* x)
{
    (void)cid; (void)x;

    if (s == g_live)
    {
        seen_add((const char*)m->data->data, m->data->size);
    }

    vws_msg_free(m);

    gate_wait();
}

static bool gated_http(vws_svr* s, vws_cid_t cid, vws_http_msg* req, void* x)
{
    (void)cid; (void)x;

    if (s == g_live)
    {
        seen_add((const char*)req->url->data, req->url->size);
    }

    gate_wait();

    return true;
}

// Poll, through loop-thread jobs, until the first connection is paused. False
// if the loop thread stops answering (it is stuck) or the bound passes.
static bool paused_reaches(vws_tcp_svr* tcp, bool want, int ms)
{
    for (int waited = 0; waited < ms; waited += 20)
    {
        if (on_loop(tcp, job_probe, BOUND_MS) == false)
        {
            return false;
        }

        if (g_read_paused == want)
        {
            return true;
        }

        vws_msleep(20);
    }

    return false;
}

static const char UPGRADE_REQUEST[] =
    "GET /chat HTTP/1.1\r\n"
    "Host: localhost\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Version: 13\r\n"
    "\r\n";

// Upgrade the client connection: send the request, read the 101 reply.
static bool client_upgrade(int client)
{
    size_t n = sizeof(UPGRADE_REQUEST) - 1;

    if (write(client, UPGRADE_REQUEST, n) != (ssize_t)n)
    {
        return false;
    }

    char   buf[1024];
    size_t got = 0;

    while (got < sizeof(buf) - 1)
    {
        ssize_t r = read(client, buf + got, sizeof(buf) - 1 - got);

        if (r <= 0)
        {
            return false;
        }

        got     += (size_t)r;
        buf[got] = '\0';

        if (strstr(buf, "\r\n\r\n") != NULL)
        {
            break;
        }
    }

    return strstr(buf, " 101 ") != NULL;
}

// Append one masked client frame carrying text to out
static void append_frame(vws_buffer* out, const char* text)
{
    vws_frame* f  = vws_frame_new((ucstr)text, strlen(text), BINARY_FRAME);
    vws_buffer* b = vws_serialize(f);

    vws_buffer_append(out, b->data, b->size);
    vws_buffer_free(b);
}

// Nine WebSocket messages; one worker held at the gate; queue capacity 4.
// Eight go in ONE write: the worker holds m0, the queue takes m1..m4, and m5
// finds it full. The loop thread must not wait: the connection is paused with
// m5 kept, and the loop thread goes on serving. When the worker makes room
// every message arrives, once, in order, the ones that were still buffered
// included, and reading restarts (m8, sent afterwards, arrives).
CTEST(requests, ws_messages_queue_full_pause_and_resume)
{
    watchdog_arm();
    seen_reset();

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    s->on_msg_in     = gated_msg_in;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);
    ASSERT_TRUE(client_upgrade(client));

    vws_buffer* out = vws_buffer_new();

    for (int i = 0; i < 8; i++)
    {
        char text[8];
        snprintf(text, sizeof(text), "m%d", i);
        append_frame(out, text);
    }

    ASSERT_TRUE(write(client, out->data, out->size) == (ssize_t)out->size);
    vws_buffer_free(out);

    // The worker has the first message and is held
    ASSERT_TRUE(seen_reaches(1, BOUND_MS));

    // The loop thread answers, and the connection is paused, not the loop
    ASSERT_TRUE(paused_reaches(tcp, true, BOUND_MS));
    ASSERT_TRUE(g_reads_paused == 1);
    ASSERT_TRUE(seen_count() == 1);

    // Let the worker run: everything arrives, in order
    atomic_store(&g_gate_open, 1);
    ASSERT_TRUE(seen_reaches(8, BOUND_MS));

    for (int i = 0; i < 8; i++)
    {
        char text[8];
        snprintf(text, sizeof(text), "m%d", i);
        ASSERT_STR(text, g_seen[i]);
    }

    // The pause is over and reading has restarted
    ASSERT_TRUE(paused_reaches(tcp, false, BOUND_MS));
    ASSERT_TRUE(g_reads_paused == 0);

    out = vws_buffer_new();
    append_frame(out, "m8");
    ASSERT_TRUE(write(client, out->data, out->size) == (ssize_t)out->size);
    vws_buffer_free(out);

    ASSERT_TRUE(seen_reaches(9, BOUND_MS));
    ASSERT_STR("m8", g_seen[8]);
    ASSERT_TRUE(seen_count() == 9);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

// The control: three messages fit; nothing is paused.
CTEST(requests, ws_messages_queue_room)
{
    watchdog_arm();
    seen_reset();
    atomic_store(&g_gate_open, 1);

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    s->on_msg_in     = gated_msg_in;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);
    ASSERT_TRUE(client_upgrade(client));

    vws_buffer* out = vws_buffer_new();
    append_frame(out, "m0");
    append_frame(out, "m1");
    append_frame(out, "m2");
    ASSERT_TRUE(write(client, out->data, out->size) == (ssize_t)out->size);
    vws_buffer_free(out);

    ASSERT_TRUE(seen_reaches(3, BOUND_MS));
    ASSERT_STR("m0", g_seen[0]);
    ASSERT_STR("m1", g_seen[1]);
    ASSERT_STR("m2", g_seen[2]);

    ASSERT_TRUE(on_loop(tcp, job_probe, BOUND_MS));
    ASSERT_TRUE(g_read_paused == false);
    ASSERT_TRUE(g_reads_paused == 0);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

// The same for plain HTTP: eight pipelined requests in one write, then a
// ninth after the resume.
CTEST(requests, http_pipelined_queue_full_pause_and_resume)
{
    watchdog_arm();
    seen_reset();

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    s->process_http  = gated_http;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);

    char   out[1024];
    size_t off = 0;

    for (int i = 0; i < 8; i++)
    {
        off += snprintf(out + off, sizeof(out) - off,
                        "GET /r%d HTTP/1.1\r\nHost: x\r\n\r\n", i);
    }

    ASSERT_TRUE(write(client, out, off) == (ssize_t)off);

    ASSERT_TRUE(seen_reaches(1, BOUND_MS));

    ASSERT_TRUE(paused_reaches(tcp, true, BOUND_MS));
    ASSERT_TRUE(g_reads_paused == 1);
    ASSERT_TRUE(seen_count() == 1);

    atomic_store(&g_gate_open, 1);
    ASSERT_TRUE(seen_reaches(8, BOUND_MS));

    for (int i = 0; i < 8; i++)
    {
        char text[8];
        snprintf(text, sizeof(text), "/r%d", i);
        ASSERT_STR(text, g_seen[i]);
    }

    ASSERT_TRUE(paused_reaches(tcp, false, BOUND_MS));
    ASSERT_TRUE(g_reads_paused == 0);

    off = snprintf(out, sizeof(out), "GET /r8 HTTP/1.1\r\nHost: x\r\n\r\n");
    ASSERT_TRUE(write(client, out, off) == (ssize_t)off);

    ASSERT_TRUE(seen_reaches(9, BOUND_MS));
    ASSERT_STR("/r8", g_seen[8]);
    ASSERT_TRUE(seen_count() == 9);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

#ifndef LOOPNOWAIT_BASE_CONTROL

// N4: a resume that ends in the 414 reply-then-close must not restart reading
static vws_tcp_svr_read_resume g_real_resume   = NULL;
static bool                    g_resume_result = true;

static bool spy_resume(vws_svr_cnx* cnx)
{
    bool result     = g_real_resume(cnx);
    g_resume_result = result;
    g_resume_handle = (uv_handle_t*)cnx->handle;
    atomic_store(&g_resumed, 1);

    return result;
}

// Lower the request-size cap of the paused connection's current (fresh)
// request object, so the next request in its buffer is over it.
static bool g_cap_had_http = false;

static void job_lower_cap(vws_tcp_svr* tcp)
{
    vws_svr_cnx* cnx = first_cnx(tcp);

    g_cap_had_http = (cnx != NULL) && (cnx->http != NULL);

    if (g_cap_had_http == true)
    {
        cnx->http->max_request_size = 1024;
    }
}

// Six pipelined requests and one oversized one in ONE write; one worker held;
// capacity 4. The worker holds r0, the queue takes r1..r4, r5 pauses the
// connection with the oversized request still buffered behind it. On resume
// that request is parsed, the 414 reply is sent and the connection is to
// close once it is written: the resume must report that reading must not
// restart, and the handle must not be reading after it.
CTEST(requests, http_pipelined_oversize_behind_pause_stops_reading)
{
    watchdog_arm();
    seen_reset();
    atomic_store(&g_resumed, 0);
    atomic_store(&g_sampled, 0);
    g_active_after_resume = -1;
    g_resume_result       = true;
    g_resume_handle       = NULL;

    uv_thread_t tid;
    vws_svr* s          = server_start(&tid);
    vws_tcp_svr* tcp    = (vws_tcp_svr*)s;
    s->process_http     = gated_http;
    g_real_resume       = tcp->on_read_resume;
    tcp->on_read_resume = spy_resume;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);

    size_t url = 2048;
    size_t cap = 1024 + url;
    char*  out = (char*)vws.malloc(cap);
    size_t off = 0;

    for (int i = 0; i < 6; i++)
    {
        off += snprintf(out + off, cap - off,
                        "GET /r%d HTTP/1.1\r\nHost: x\r\n\r\n", i);
    }

    off += snprintf(out + off, cap - off, "GET /");
    memset(out + off, 'a', url);
    off += url;
    off += snprintf(out + off, cap - off, " HTTP/1.1\r\n\r\n");

    ASSERT_TRUE(write(client, out, off) == (ssize_t)off);
    vws.free(out);

    ASSERT_TRUE(seen_reaches(1, BOUND_MS));
    ASSERT_TRUE(paused_reaches(tcp, true, BOUND_MS));

    ASSERT_TRUE(on_loop(tcp, job_lower_cap, BOUND_MS));
    ASSERT_TRUE(g_cap_had_http == true);

    atomic_store(&g_gate_open, 1);
    ASSERT_TRUE(seen_reaches(6, BOUND_MS));

    for (int i = 0; i < 6; i++)
    {
        char text[8];
        snprintf(text, sizeof(text), "/r%d", i);
        ASSERT_STR(text, g_seen[i]);
    }

    bool sampled = false;

    for (int waited = 0; waited < BOUND_MS; waited += 5)
    {
        if (atomic_load(&g_sampled) == 1)
        {
            sampled = true;
            break;
        }

        vws_msleep(5);
    }

    ASSERT_TRUE(sampled == true);

    if (g_resume_result == true)
    {
        CTEST_ERR("the last resume returned true: the 414 did not come "
                  "through the resume, the path was not exercised");
    }

    ASSERT_TRUE(g_resume_result == false);
    ASSERT_TRUE(g_active_after_resume == 0);

    char buf[512];
    bool eof   = false;
    size_t got = client_read_all(client, buf, sizeof(buf), &eof);
    ASSERT_TRUE(got > 0);
    ASSERT_TRUE(strstr(buf, "414") != NULL);
    ASSERT_TRUE(eof == true);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

#endif // LOOPNOWAIT_BASE_CONTROL

#ifndef LOOPNOWAIT_BASE_CONTROL

// PROBE (not pass/fail, wb3 review B1): the messages of
// ws_messages_queue_full_pause_and_resume followed by a Close frame in the
// same write. Prints how many messages were sent and how many the handler saw.
CTEST(probe, ws_messages_then_close_queue_full)
{
    watchdog_arm();
    seen_reset();

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    s->on_msg_in     = gated_msg_in;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);
    ASSERT_TRUE(client_upgrade(client));

    int sent        = 8;
    vws_buffer* out = vws_buffer_new();

    for (int i = 0; i < sent; i++)
    {
        char text[8];
        snprintf(text, sizeof(text), "m%d", i);
        append_frame(out, text);
    }

    // A masked Close frame, empty payload
    vws_frame* f  = vws_frame_new(NULL, 0, CLOSE_FRAME);
    vws_buffer* b = vws_serialize(f);
    vws_buffer_append(out, b->data, b->size);
    vws_buffer_free(b);

    ASSERT_TRUE(write(client, out->data, out->size) == (ssize_t)out->size);
    vws_buffer_free(out);

    seen_reaches(1, BOUND_MS);

    atomic_store(&g_gate_open, 1);
    vws_msleep(BOUND_MS);

    printf("PROBE B1 sent=%d seen=%d\n", sent, seen_count());
    fflush(stdout);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

#endif // LOOPNOWAIT_BASE_CONTROL

// Close the first connection. Loop thread only.
static void job_close_first(vws_tcp_svr* tcp)
{
    vws_svr_cnx* cnx = first_cnx(tcp);

    if (cnx != NULL)
    {
        vws_tcp_svr_uv_close(tcp, (uv_handle_t*)cnx->handle);
    }
}

// A connection that is closed while it is paused gives back its kept request
// and its place in the paused count (the kept block carries a message object
// that has its own free function: valgrind shows the leak if it is lost).
CTEST(requests, close_while_paused_releases_kept_request)
{
    watchdog_arm();
    seen_reset();

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    s->on_msg_in     = gated_msg_in;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);
    ASSERT_TRUE(client_upgrade(client));

    vws_buffer* out = vws_buffer_new();

    for (int i = 0; i < 8; i++)
    {
        char text[8];
        snprintf(text, sizeof(text), "m%d", i);
        append_frame(out, text);
    }

    ASSERT_TRUE(write(client, out->data, out->size) == (ssize_t)out->size);
    vws_buffer_free(out);

    ASSERT_TRUE(seen_reaches(1, BOUND_MS));
    ASSERT_TRUE(paused_reaches(tcp, true, BOUND_MS));

    // Close the paused connection from the server side, on the loop thread
    ASSERT_TRUE(on_loop(tcp, job_close_first, BOUND_MS));

    bool gone = false;

    for (int waited = 0; waited < BOUND_MS && gone == false; waited += 20)
    {
        ASSERT_TRUE(on_loop(tcp, job_probe, BOUND_MS));
        gone = (g_have_cnx == false);
        vws_msleep(20);
    }

    ASSERT_TRUE(gone == true);
    ASSERT_TRUE(g_reads_paused == 0);

    atomic_store(&g_gate_open, 1);

    close(client);
    server_stop(s, &tid);
    alarm(0);
}

// An outbound peer is redialed by the loop thread through the requests queue.
// With that queue full the loop thread must not wait: the peer stays closed
// and is redialed on a later pass, once a worker has made room. The queue is
// filled with real messages (a WebSocket server's workers read every plain
// block as a message).
static atomic_int    g_peer_dials = 0;
static vws_peer*     g_peer       = NULL;

// What the probe jobs saw, and on whose loop thread job B ran
static uint8_t       g_peer_state = 0;
static int           g_req_size   = 0;
static int           g_dials_seen = 0;
static bool          g_cnx_paused = false;
static vws_tcp_svr*  g_probe_tcp  = NULL;

// Port of a loopback listener: the server's resolve step (a real connect)
// succeeds, so the dial reaches the peer's connect function. An acceptor
// thread accepts and closes each connection at once, so the accept queue
// never fills and no redial waits for the kernel connect timeout.
static int           g_peer_port  = 0;
static int           g_accept_fd  = -1;
static atomic_int    g_accept_stop = 0;

static void* acceptor_thread(void* x)
{
    (void)x;

    while (atomic_load(&g_accept_stop) == 0)
    {
        struct pollfd pfd;
        pfd.fd      = g_accept_fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;

        if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN))
        {
            int afd = accept(g_accept_fd, NULL, NULL);

            if (afd >= 0)
            {
                close(afd);
            }
        }
    }

    return NULL;
}

static vws_sockfd_t counting_connect(struct vws_peer* p, void* x)
{
    (void)p;
    (void)x;

    atomic_fetch_add(&g_peer_dials, 1);

    return VWS_INVALID_SOCKET;
}

// Record the request queue size and whether the connection is paused
static void job_queue_probe(vws_tcp_svr* tcp)
{
    vws_svr_cnx* cnx = first_cnx(tcp);

    g_req_size   = tcp->requests.size;
    g_cnx_paused = (cnx != NULL) && (cnx->read_paused == true);
}

// Job A: add a peer to be dialed
static void job_add_peer(vws_tcp_svr* tcp)
{
    g_peer = vws_tcp_svr_peer_add( tcp,
                                   "127.0.0.1",
                                   g_peer_port,
                                   counting_connect,
                                   NULL );
}

// Job B: record the peer state, the queue size, the dial count, and the
// server whose loop thread ran it
static void job_peer_probe(vws_tcp_svr* tcp)
{
    g_probe_tcp  = tcp;
    g_peer_state = (g_peer != NULL) ? (uint8_t)g_peer->state : 0;
    g_req_size   = tcp->requests.size;
    g_dials_seen = atomic_load(&g_peer_dials);
}

CTEST(requests, peer_redial_queue_full_stays_closed_then_redials)
{
    watchdog_arm();
    seen_reset();
    atomic_store(&g_peer_dials, 0);
    g_peer       = NULL;
    g_probe_tcp  = NULL;
    g_peer_state = 0;
    g_req_size   = 0;

    // The peer's address: a listener on 127.0.0.1, served by the acceptor
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;
    ASSERT_TRUE(bind(lfd, (struct sockaddr*)&a, sizeof(a)) == 0);
    ASSERT_TRUE(listen(lfd, 16) == 0);
    socklen_t al = sizeof(a);
    ASSERT_TRUE(getsockname(lfd, (struct sockaddr*)&a, &al) == 0);
    g_peer_port = ntohs(a.sin_port);

    // The acceptor, started before the server
    pthread_t acceptor;
    g_accept_fd = lfd;
    atomic_store(&g_accept_stop, 0);
    ASSERT_TRUE(pthread_create(&acceptor, NULL, acceptor_thread, NULL) == 0);

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    s->on_msg_in     = gated_msg_in;
    ASSERT_TRUE(server_run(s, &tid));

    int client = server_connect(s);
    ASSERT_TRUE(client >= 0);
    ASSERT_TRUE(client_upgrade(client));

    // Five messages in one write: the worker takes m0 and is held at the
    // gate, m1..m4 fill the queue
    vws_buffer* out = vws_buffer_new();

    for (int i = 0; i < 5; i++)
    {
        char text[8];
        snprintf(text, sizeof(text), "m%d", i);
        append_frame(out, text);
    }

    ASSERT_TRUE(write(client, out->data, out->size) == (ssize_t)out->size);
    vws_buffer_free(out);

    bool full = false;

    for (int waited = 0; waited < BOUND_MS; waited += 10)
    {
        if ( on_loop(tcp, job_queue_probe, BOUND_MS) == true &&
             seen_count() == 1                              &&
             g_req_size == QUEUE_CAP                        &&
             g_cnx_paused == false )
        {
            full = true;
            break;
        }

        vws_msleep(10);
    }

    ASSERT_TRUE(full == true);

    ASSERT_TRUE(on_loop(tcp, job_add_peer, BOUND_MS));
    ASSERT_TRUE(g_peer != NULL);

    // Three 200 ms peer ticks
    vws_msleep(600);

    ASSERT_TRUE( on_loop(tcp, job_peer_probe, BOUND_MS) == true &&
                 g_probe_tcp == tcp );
    ASSERT_TRUE(g_peer_state == VWS_PEER_CLOSED);
    ASSERT_TRUE(g_req_size == QUEUE_CAP);
    ASSERT_TRUE(g_dials_seen == 0);

    // Let the worker run: the messages are handled and the peer is dialed
    atomic_store(&g_gate_open, 1);

    ASSERT_TRUE(seen_reaches(5, BOUND_MS));

    bool dialed = false;

    for (int waited = 0; waited < BOUND_MS; waited += 10)
    {
        if (atomic_load(&g_peer_dials) >= 1)
        {
            dialed = true;
            break;
        }

        vws_msleep(10);
    }

    ASSERT_TRUE(dialed == true);

    close(client);

    // The acceptor outlives server_stop, so a redial in flight during the
    // stop is still answered
    server_stop(s, &tid);
    atomic_store(&g_accept_stop, 1);
    pthread_join(acceptor, NULL);
    close(lfd);
    alarm(0);
}

#ifndef LOOPNOWAIT_BASE_CONTROL

// vws_svr_send_irq() from the loop thread with the requests queue full
static atomic_int g_irq_seen = 0;

static void gated_irq(vws_svr* s, vws_cid_t cid, void* d, size_t l, void* x)
{
    (void)cid; (void)d; (void)l; (void)x;

    if (s == g_live)
    {
        atomic_fetch_add(&g_irq_seen, 1);
    }
    gate_wait();
}

static int  g_irq_taken   = 0;
static bool g_irq_refused = false;
static int  g_irq_token   = 0;

// Send IRQs until one is refused. The data is a pointer the server never
// frees: an IRQ handler gets it as it is, and a refused one stays ours.
static void job_send_irqs(vws_tcp_svr* tcp)
{
    vws_cid_t cid;
    vws_cid_clear(&cid);

    g_irq_taken   = 0;
    g_irq_refused = false;

    for (int i = 0; i < QUEUE_CAP + 4; i++)
    {
        if (vws_svr_send_irq((vws_svr*)tcp, cid, &g_irq_token, 0) == false)
        {
            g_irq_refused = true;
            break;
        }

        g_irq_taken++;
    }
}

// One worker held at the gate. The loop thread sends IRQs until the queue is
// full: the call must return false, not wait. Every IRQ that was taken is
// delivered once the worker runs; the refused one is not.
CTEST(requests, send_irq_queue_full_returns_false)
{
    watchdog_arm();
    seen_reset();
    atomic_store(&g_irq_seen, 0);

    uv_thread_t tid;
    vws_svr* s       = server_start(&tid);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    s->process_irq   = gated_irq;
    ASSERT_TRUE(server_run(s, &tid));

    ASSERT_TRUE(on_loop(tcp, job_send_irqs, BOUND_MS));
    ASSERT_TRUE(g_irq_refused == true);

    // The queue holds QUEUE_CAP; the worker may have taken one before it filled
    ASSERT_TRUE(g_irq_taken >= QUEUE_CAP);
    ASSERT_TRUE(g_irq_taken <= QUEUE_CAP + 1);

    atomic_store(&g_gate_open, 1);

    for (int waited = 0; waited < BOUND_MS; waited += 5)
    {
        if (atomic_load(&g_irq_seen) >= g_irq_taken)
        {
            break;
        }

        vws_msleep(5);
    }

    vws_msleep(50);
    ASSERT_TRUE(atomic_load(&g_irq_seen) == g_irq_taken);

    server_stop(s, &tid);
    alarm(0);
}

#endif // LOOPNOWAIT_BASE_CONTROL

//------------------------------------------------------------------------------
// e4420d3e9e: a stop lets go a worker that waits on a full responses queue
//------------------------------------------------------------------------------

static vws_tcp_svr* g_stop_server = NULL;

// What a worker does when its handler answers a peer
static void worker_sends(void* arg)
{
    (void)arg;

    vws_cid_t cid;
    vws_cid_clear(&cid);

    unsigned char* byte = (unsigned char*)vws.malloc(1);
    byte[0]    = 'x';

    vws_tcp_svr_send(vws_svr_data_own(g_stop_server, cid, byte, 1));
}

static void* run_inetd_stop(void* arg)
{
    (void)arg;
    vws_tcp_svr_inetd_stop(g_stop_server);
    return NULL;
}

static void* run_stop(void* arg)
{
    (void)arg;
    vws_tcp_svr_stop(g_stop_server);
    return NULL;
}

#ifdef HAVE_PTHREAD_TIMEDJOIN_NP

// True if fn returned within ms
static bool returns_in(void* (*fn)(void*), int ms)
{
    pthread_t t;
    pthread_create(&t, NULL, fn, NULL);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;

    return pthread_timedjoin_np(t, NULL, &ts) == 0;
}

#else

// No timed join here: the thread marks its own end, the caller polls the mark
// up to the bound and joins only a thread that has set it.
typedef struct
{
    void* (*fn)(void*);
    atomic_int done;
} timed_call;

static void* run_timed_call(void* arg)
{
    timed_call* call = (timed_call*)arg;
    call->fn(NULL);
    atomic_store(&call->done, 1);
    return NULL;
}

// True if fn returned within ms
static bool returns_in(void* (*fn)(void*), int ms)
{
    timed_call* call = (timed_call*)vws.malloc(sizeof(timed_call));
    call->fn         = fn;
    atomic_init(&call->done, 0);

    pthread_t t;
    pthread_create(&t, NULL, run_timed_call, call);

    uint64_t end = uv_hrtime() + (uint64_t)ms * 1000000;

    while (atomic_load(&call->done) == 0)
    {
        if (uv_hrtime() >= end)
        {
            // Still running: it keeps its own call, which is not freed.
            return false;
        }

        vws_msleep(5);
    }

    pthread_join(t, NULL);
    vws.free(call);

    return true;
}

#endif // HAVE_PTHREAD_TIMEDJOIN_NP

// One stop cell. A server with one worker that is in the middle of answering
// a peer; the responses queue full or not; then the stop, which joins the
// worker on the calling thread: the inetd close, or vws_tcp_svr_stop on a
// server whose start failed (the arm in which stop does the join itself).
// The loop never runs here, so nothing drains the queue: that is the state
// the real stop is in once the loop has been told to stop.
static void stop_cell(bool inetd, bool full)
{
    watchdog_arm();

    vws_tcp_svr* tcp = vws_tcp_svr_new(1, 0, QUEUE_CAP);
    g_stop_server    = tcp;
    tcp->state       = VS_RUNNING;
    tcp->inetd_mode  = inetd ? 1 : 0;

    if (full == true)
    {
        fill_queue(tcp, &tcp->responses);
    }

    uv_thread_create(&tcp->threads[0], worker_sends, NULL);

    // Let the worker reach its push (and, when full, its wait)
    vws_msleep(300);

    if (inetd == true)
    {
        ASSERT_TRUE(returns_in(run_inetd_stop, BOUND_MS));
    }
    else
    {
        tcp->state = VS_FAILED;
        ASSERT_TRUE(returns_in(run_stop, BOUND_MS));
    }

    ASSERT_TRUE(vws_tcp_svr_is_halted(tcp));

    // A stop after a failed start does not run svr_shutdown(), the only place
    // that releases blocks still in the queues, and vws_tcp_svr_free() frees
    // the ring only [926050972d]. Release what this cell left queued. (After the
    // inetd close svr_shutdown() has run and the queue is already destroyed.)
    if (inetd == false)
    {
        vws_svr_queue* queue = &tcp->responses;

        while (queue->size > 0)
        {
            vws_svr_data* data = queue->buffer[queue->head];
            queue->head        = (queue->head + 1) % queue->capacity;
            queue->size--;

            svr_data_dispose(data);
        }
    }

    vws_tcp_svr_free(tcp);
    alarm(0);
}

CTEST(stop, inetd_close_responses_full)
{
    stop_cell(true, true);
}

CTEST(stop, inetd_close_responses_room)
{
    stop_cell(true, false);
}

CTEST(stop, failed_start_stop_responses_full)
{
    stop_cell(false, true);
}

CTEST(stop, failed_start_stop_responses_room)
{
    stop_cell(false, false);
}

//------------------------------------------------------------------------------
// 18b48fac91 PROBE.
// Do the 1002 / 1009 close frames reach the client before the server tears the
// connection down? Real read path: adopted loopback pair, client_upgrade, raw
// client frames by write(2), client reads to the end and classifies how the
// stream ended. Not pass/fail on the result: each cell asserts only that the
// probe completed (done == n) with no setup failure. One PROBE18b4 line per
// cell to stdout, one raw line per connection to $P18_RAW (if set).
//------------------------------------------------------------------------------

#ifndef LOOPNOWAIT_BASE_CONTROL

#include <signal.h>
#include <stdint.h>
#include <stdlib.h>

#define P18_N           200
#define P18_CONC        32
#define P18_RCVTIMEO_MS 1000
#define P18_DEADLINE_MS 90000
#define P18_TRAIL       256     // trailing BINARY frames of 1 KiB
#define P18_PINGS       2000    // backlog PINGs of 125 B
#define P18_SMALLBUF    4096
#define P18_LATE_US     (200 * 1000)
#define P18_RDCAP       (2 * 1024 * 1024)

typedef enum
{
    P18_ALONE, P18_TRAILING, P18_TRAILING_LATE, P18_BACKLOG, P18_CONCURRENT
} p18_kind;

typedef enum { P18_EOF, P18_RST, P18_TIMEOUT, P18_OTHER } p18_end;

static const char* p18_end_name[] = { "EOF", "RST", "TIMEOUT", "OTHER" };

static unsigned char p18_rd[P18_RDCAP];

static long p18_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

// One listener per cell. Every return checked.
typedef struct { int fd; struct sockaddr_in a; } p18_listener;

static bool p18_listen(p18_listener* L)
{
    L->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (L->fd < 0) { return false; }
    memset(&L->a, 0, sizeof(L->a));
    L->a.sin_family      = AF_INET;
    L->a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    L->a.sin_port        = 0;
    socklen_t l = sizeof(L->a);
    if (bind(L->fd, (struct sockaddr*)&L->a, sizeof(L->a)) != 0 ||
        listen(L->fd, 128) != 0 ||
        getsockname(L->fd, (struct sockaddr*)&L->a, &l) != 0)
    {
        close(L->fd);
        L->fd = -1;
        return false;
    }
    return true;
}

typedef struct
{
    bool small_bufs;   // client SO_RCVBUF before connect, server SO_SNDBUF
    bool linger_rst;   // SO_LINGER {1,0} on the server fd: close sends RST
} p18_opts;

// A connected, adopted, upgraded client fd, or -1 (a setup failure).
static int p18_connect(vws_svr* s, p18_listener* L, const p18_opts* o)
{
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    if (cfd < 0) { return -1; }

    if (o->small_bufs)
    {
        int v = P18_SMALLBUF;
        if (setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &v, sizeof(v)) != 0)
        {
            close(cfd);
            return -1;
        }
    }

    if (connect(cfd, (struct sockaddr*)&L->a, sizeof(L->a)) != 0)
    {
        close(cfd);
        return -1;
    }

    int afd = accept(L->fd, NULL, NULL);
    if (afd < 0) { close(cfd); return -1; }

    bool ok = true;
    if (o->small_bufs)
    {
        int v = P18_SMALLBUF;
        ok = ok && setsockopt(afd, SOL_SOCKET, SO_SNDBUF, &v, sizeof(v)) == 0;
    }
    if (o->linger_rst)
    {
        struct linger lg = { 1, 0 };
        ok = ok && setsockopt(afd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)) == 0;
    }
    struct timeval tv = { P18_RCVTIMEO_MS / 1000, (P18_RCVTIMEO_MS % 1000) * 1000 };
    ok = ok && setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;

    if (!ok) { close(afd); close(cfd); return -1; }

    if (vws_tcp_svr_adopt((vws_tcp_svr*)s, afd) == false)
    {
        close(afd);
        close(cfd);
        return -1;
    }

    if (client_upgrade(cfd) == false)
    {
        close(cfd);
        return -1;
    }

    return cfd;
}

// Append one masked client frame with the given opcode and fin bit
static void p18_frame(vws_buffer* out, const void* data, size_t len,
                      unsigned char opcode, unsigned char fin)
{
    vws_frame* f  = vws_frame_new((ucstr)data, len, opcode);
    f->fin        = fin;
    vws_buffer* b = vws_serialize(f);
    vws_buffer_append(out, b->data, b->size);
    vws_buffer_free(b);
}

static void p18_trigger(vws_buffer* out, int code)
{
    unsigned char k[1024];
    memset(k, 'k', sizeof(k));

    if (code == 1002)
    {
        // Bare CONTINUATION, no message open -> 1002 arm (server.c:3619)
        p18_frame(out, "\xBB", 1, CONTINUATION_FRAME, 1);
    }
    else if (code == 1009)
    {
        // 5 x 1 KiB fragments against max_message_size 4096 -> 1009 arm
        p18_frame(out, k, sizeof(k), BINARY_FRAME, 0);
        for (int i = 0; i < 4; i++)
        {
            p18_frame(out, k, sizeof(k), CONTINUATION_FRAME, 0);
        }
    }
    else
    {
        // Masked CLOSE 1000 -> CLOSE echo arm (CLOSE_AFTER_WRITE, :3597)
        unsigned char c[2] = { 0x03, 0xE8 };
        p18_frame(out, c, 2, CLOSE_FRAME, 1);
    }
}

static void p18_trailing(vws_buffer* out)
{
    unsigned char t[1024];
    memset(t, 't', sizeof(t));
    for (int i = 0; i < P18_TRAIL; i++)
    {
        p18_frame(out, t, sizeof(t), BINARY_FRAME, 1);
    }
}

static void p18_pings(vws_buffer* out)
{
    unsigned char p[125];
    memset(p, 'p', sizeof(p));
    for (int i = 0; i < P18_PINGS; i++)
    {
        p18_frame(out, p, sizeof(p), PING_FRAME, 1);
    }
}

// Send without SIGPIPE, without blocking for ever. Stops at the first error
// (the server may close with RST while trailing bytes are still going out).
// Returns bytes sent.
static size_t p18_send(int fd, const unsigned char* d, size_t n)
{
    size_t sent = 0;
    long   end  = p18_now_ms() + 5000;

    while (sent < n && p18_now_ms() < end)
    {
        ssize_t r = send(fd, d + sent, n - sent, MSG_NOSIGNAL | MSG_DONTWAIT);

        if (r > 0) { sent += (size_t)r; continue; }

        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            struct pollfd p = { fd, POLLOUT, 0 };
            poll(&p, 1, 1000);
            continue;
        }

        if (r < 0 && errno == EINTR) { continue; }

        break;
    }

    return sent;
}

// Read until the stream ends; keep how it ended.
static p18_end p18_read(int fd, size_t* got, int* err)
{
    *got = 0;
    *err = 0;

    while (*got < P18_RDCAP)
    {
        ssize_t r = read(fd, p18_rd + *got, P18_RDCAP - *got);

        if (r > 0) { *got += (size_t)r; continue; }
        if (r == 0) { return P18_EOF; }
        if (errno == EINTR) { continue; }

        *err = errno;
        if (errno == ECONNRESET) { return P18_RST; }
        if (errno == EAGAIN || errno == EWOULDBLOCK) { return P18_TIMEOUT; }
        return P18_OTHER;
    }

    return P18_OTHER;
}

// Walk the unmasked server frames from byte 0.
typedef struct
{
    int    code;      // first close frame's code, -1 none, 1005 no payload
    int    pongs;     // complete PONG frames
    size_t partial;   // bytes after the last whole frame
    bool   last;      // the close frame is the last whole frame read
    size_t pong_bytes;
} p18_scan;

static void p18_find_close(const unsigned char* b, size_t n, p18_scan* sc)
{
    memset(sc, 0, sizeof(*sc));
    sc->code = -1;
    size_t i = 0;

    while (i < n)
    {
        if (n - i < 2) { break; }
        unsigned char op  = b[i] & 0x0F;
        bool          msk = (b[i + 1] & 0x80) != 0;
        uint64_t      len = b[i + 1] & 0x7F;
        size_t        h   = 2;

        if (len == 126)
        {
            if (n - i < 4) { break; }
            len = ((uint64_t)b[i + 2] << 8) | b[i + 3];
            h   = 4;
        }
        else if (len == 127)
        {
            if (n - i < 10) { break; }
            len = 0;
            for (int k = 0; k < 8; k++) { len = (len << 8) | b[i + 2 + k]; }
            h = 10;
        }
        if (msk) { h += 4; }

        if ((uint64_t)(n - i) < h + len) { break; }

        const unsigned char* p = b + i + h;
        if (op == CLOSE_FRAME && sc->code == -1)
        {
            sc->code = (len >= 2 && !msk) ? ((p[0] << 8) | p[1]) : 1005;
            sc->last = (i + h + len == n);
        }
        else if (op == PONG_FRAME)
        {
            sc->pongs++;
            sc->pong_bytes += h + len;
        }

        i += h + (size_t)len;
    }

    sc->partial = n - i;
}

typedef struct
{
    int  n, done, setup_fail, unsent;
    int  seen, wrongcode, partial, close_last;
    int  lost[4];     // by end class
    int  seen_end[4]; // by end class
    int  pongs_min, pongs_max;
    long ms_max, ms_sum;
} p18_stats;

static FILE* p18_raw(void)
{
    static FILE* f    = NULL;
    static bool  done = false;
    if (!done)
    {
        done = true;
        const char* p = getenv("P18_RAW");
        if (p != NULL) { f = fopen(p, "a"); }
    }
    return f;
}

static const char* p18_build(void)
{
    const char* b = getenv("P18_BUILD");
    return b != NULL ? b : "base";
}

// One connection's outcome
static void p18_record(p18_stats* st, const char* cname, int iter, int code,
                       bool trig_sent, p18_end end, int err, size_t got,
                       long ms)
{
    st->done++;
    FILE* raw = p18_raw();

    if (!trig_sent)
    {
        st->unsent++;
        st->setup_fail++;
        if (raw) { fprintf(raw, "%s %s %d UNSENT\n", p18_build(), cname, iter); }
        return;
    }

    p18_scan sc;
    p18_find_close(p18_rd, got, &sc);

    if (sc.partial > 0) { st->partial++; }
    if (sc.pongs < st->pongs_min || st->pongs_min < 0) { st->pongs_min = sc.pongs; }
    if (sc.pongs > st->pongs_max) { st->pongs_max = sc.pongs; }
    if (ms > st->ms_max) { st->ms_max = ms; }
    st->ms_sum += ms;

    const char* cls;
    if (sc.code == code)
    {
        st->seen++;
        st->seen_end[end]++;
        if (sc.last) { st->close_last++; }
        cls = "SEEN";
    }
    else if (sc.code != -1)
    {
        st->wrongcode++;
        cls = "WRONGCODE";
    }
    else
    {
        st->lost[end]++;
        cls = "LOST";
    }

    if (raw)
    {
        fprintf(raw, "%s %s %d %s close=%d end=%s errno=%d bytes=%zu "
                "partial=%zu pongs=%d last=%d ms=%ld\n",
                p18_build(), cname, iter, cls, sc.code, p18_end_name[end],
                err, got, sc.partial, sc.pongs, sc.last ? 1 : 0, ms);
    }
}

static void p18_msg_in(vws_svr* s, vws_cid_t cid, vws_msg* m, void* x)
{
    (void)s; (void)cid; (void)x;
    vws_msg_free(m);
}

// One cell: ONE server, a new adopted connection per iteration (or P18_CONC
// per iteration for P18_CONCURRENT).
__attribute__((unused))
static void p18_cell(const char* cname, int code, p18_kind kind,
                     const p18_opts* o, p18_stats* st)
{
    watchdog_arm();
    signal(SIGPIPE, SIG_IGN);

    memset(st, 0, sizeof(*st));
    st->pongs_min = -1;
    int conns     = (kind == P18_CONCURRENT) ? P18_CONC : 1;
    st->n         = P18_N * conns;

    // Input bytes: [pings] trigger [trailing]
    vws_buffer* in = vws_buffer_new();
    if (kind == P18_BACKLOG) { p18_pings(in); }
    p18_trigger(in, code);
    size_t trig_end = in->size;
    if (kind == P18_TRAILING || kind == P18_TRAILING_LATE ||
        kind == P18_CONCURRENT)
    {
        p18_trailing(in);
    }

    uv_thread_t tid;
    vws_svr* s   = server_start(&tid);
    s->on_msg_in = p18_msg_in;
    if (code == 1009) { ((vws_tcp_svr*)s)->max_message_size = 4096; }

    p18_listener L;
    bool up = p18_listen(&L) && server_run(s, &tid);

    long start = p18_now_ms();
    int  fds[P18_CONC];
    bool trig[P18_CONC];
    long t0[P18_CONC];

    for (int it = 0; up && it < P18_N; it++)
    {
        if (p18_now_ms() - start > P18_DEADLINE_MS) { break; }

        for (int c = 0; c < conns; c++)
        {
            fds[c] = p18_connect(s, &L, o);
            if (fds[c] < 0) { st->setup_fail++; st->done++; }
        }

        for (int c = 0; c < conns; c++)
        {
            if (fds[c] < 0) { continue; }
            size_t sent = p18_send(fds[c], in->data, in->size);
            trig[c]     = sent >= trig_end;
            t0[c]       = p18_now_ms();
        }

        if (kind == P18_TRAILING_LATE) { usleep(P18_LATE_US); }

        for (int c = 0; c < conns; c++)
        {
            if (fds[c] < 0) { continue; }
            size_t got;
            int    err;
            p18_end end = trig[c] ? p18_read(fds[c], &got, &err) : P18_OTHER;
            if (!trig[c]) { got = 0; err = 0; }
            p18_record(st, cname, it * conns + c, code, trig[c], end, err, got,
                       p18_now_ms() - t0[c]);
            close(fds[c]);
        }
    }

    long elapsed = p18_now_ms() - start;

    if (L.fd >= 0) { close(L.fd); }
    server_stop(s, &tid);
    vws_buffer_free(in);
    alarm(0);

    printf("PROBE18b4 build=%s case=%s n=%d done=%d setup_fail=%d unsent=%d "
           "seen=%d wrongcode=%d lost_eof=%d lost_rst=%d lost_timeout=%d "
           "lost_other=%d partial=%d seen_eof=%d seen_rst=%d seen_timeout=%d "
           "seen_other=%d close_last=%d pongs_min=%d pongs_max=%d "
           "ms_max=%ld ms_avg=%ld ms=%ld\n",
           p18_build(), cname, st->n, st->done, st->setup_fail, st->unsent,
           st->seen, st->wrongcode, st->lost[P18_EOF], st->lost[P18_RST],
           st->lost[P18_TIMEOUT], st->lost[P18_OTHER], st->partial,
           st->seen_end[P18_EOF], st->seen_end[P18_RST],
           st->seen_end[P18_TIMEOUT], st->seen_end[P18_OTHER], st->close_last,
           st->pongs_min, st->pongs_max, st->ms_max,
           st->done ? st->ms_sum / st->done : 0, elapsed);
    fflush(stdout);
    if (p18_raw()) { fflush(p18_raw()); }
}

// The probe cells are evidence, not suite gates (runtime ~7 s): built only
// with -DVWS_PROBE18B4. Their helpers serve the 18b4 cells below.
#ifdef VWS_PROBE18B4
#define P18_CELL(suite, name, code, kind, small, linger)                   \
    CTEST(suite, name)                                                     \
    {                                                                      \
        p18_opts  o = { small, linger };                                   \
        p18_stats st;                                                      \
        p18_cell(#name, code, kind, &o, &st);                              \
        ASSERT_TRUE(st.setup_fail == 0);                                   \
        ASSERT_TRUE(st.done == st.n);                                      \
    }

// Alone, trailing, trailing_late, concurrent; backlog in its own suite so the
// NC3 build can run it alone.
P18_CELL(p18main, c1002_alone,         1002, P18_ALONE,         false, false)
P18_CELL(p18main, c1009_alone,         1009, P18_ALONE,         false, false)
P18_CELL(p18main, c1002_trailing,      1002, P18_TRAILING,      false, false)
P18_CELL(p18main, c1009_trailing,      1009, P18_TRAILING,      false, false)
P18_CELL(p18main, c1002_trailing_late, 1002, P18_TRAILING_LATE, false, false)
P18_CELL(p18main, c1009_trailing_late, 1009, P18_TRAILING_LATE, false, false)
P18_CELL(p18main, c1002_concurrent,    1002, P18_CONCURRENT,    false, false)
P18_CELL(p18main, c1009_concurrent,    1009, P18_CONCURRENT,    false, false)
P18_CELL(p18back, c1002_backlog,       1002, P18_BACKLOG,       true,  false)
P18_CELL(p18back, c1009_backlog,       1009, P18_BACKLOG,       true,  false)

// Controls: (+) RST classifier, (-) CLOSE echo alone / trailing
P18_CELL(p18ctl, ctl_1002_alone_linger_rst, 1002, P18_ALONE,    false, true)
P18_CELL(p18ctl, ctl_close1000_alone,       1000, P18_ALONE,    false, false)
P18_CELL(p18ctl, ctl_close1000_trailing,    1000, P18_TRAILING, false, false)
#endif // VWS_PROBE18B4

//------------------------------------------------------------------------------
// 18b48fac91: a 1002 / 1009 close frame reaches the peer, after the replies
// queued ahead of it, and the connection then closes.
//
// B1/B2 backlog_det: small buffers, 2000 PINGs + the trigger in one write; the
//   client reads NOTHING until a loop job sees the trigger handled (cnx
//   CNX_CLOSING, or gone). The PONG backlog is then still queued in libuv.
//   Unfixed: the arm's uv_close cancels the queue, the close frame is lost.
// E1: after the close frame the stream ends (EOF within 1 s, not a timeout)
//   and the connection leaves the pool.
// G1: frames after the trigger in the same read are not processed (no PONG
//   after the close frame, no message delivered).
// G2: reading has stopped: bytes sent after the trigger are not buffered.
// G3: a FRAME_ERROR (declared length over the frame cap) still closes at once.
//------------------------------------------------------------------------------

#define C18_N 20

// The connection under test, by cid (pool slots of earlier iterations may
// still be closing). Loop-thread jobs read and write these.
static vws_cid_t   c18_cid;
static int         c18_live;        // live pool slots (job_c18_count)
static bool        c18_present;     // cid found in the pool
static bool        c18_closing;     // CNX_CLOSING on its ws cnx
static bool        c18_uv_closing;  // uv_is_closing(handle)
static size_t      c18_bufsize;     // c->base.buffer->size
static atomic_int  c18_msgs;        // messages delivered to on_msg_in

static void c18_msg_in(vws_svr* s, vws_cid_t cid, vws_msg* m, void* x)
{
    (void)s; (void)cid; (void)x;
    atomic_fetch_add(&c18_msgs, 1);
    vws_msg_free(m);
}

// Count live slots; remember the cid of the (last) live one.
static void job_c18_count(vws_tcp_svr* tcp)
{
    address_pool* pool = tcp->cpool;
    c18_live           = 0;

    for (uint32_t i = 0; i < pool->capacity; i++)
    {
        if (pool->slots[i] != 0)
        {
            c18_live++;
            c18_cid = ((vws_svr_cnx*)pool->slots[i])->cid;
        }
    }
}

// State of the connection c18_cid
static void job_c18_state(vws_tcp_svr* tcp)
{
    uintptr_t ptr  = address_pool_get(tcp->cpool, c18_cid.key);
    c18_present    = (ptr != 0);
    c18_closing    = false;
    c18_uv_closing = false;
    c18_bufsize    = 0;

    if (ptr != 0)
    {
        vws_svr_cnx* cnx = (vws_svr_cnx*)ptr;
        vws_cnx*     c   = (vws_cnx*)cnx->data;
        c18_uv_closing   = uv_is_closing((uv_handle_t*)cnx->handle) != 0;

        if (c != NULL)
        {
            c18_closing = vws_is_flag(&c->flags, CNX_CLOSING);
            c18_bufsize = c->base.buffer->size;
        }
    }
}

// Wait until the pool is empty (earlier connections fully closed)
static bool c18_pool_empty(vws_tcp_svr* tcp)
{
    for (int t = 0; t < BOUND_MS / 10; t++)
    {
        if (on_loop(tcp, job_c18_count, BOUND_MS) == false) { return false; }
        if (c18_live == 0) { return true; }
        vws_msleep(10);
    }
    return false;
}

// A new connection on an empty pool; c18_cid set. -1 on a setup failure.
static int c18_connect(vws_svr* s, p18_listener* L, bool small)
{
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    p18_opts     o   = { small, false };

    if (c18_pool_empty(tcp) == false) { return -1; }

    int fd = p18_connect(s, L, &o);
    if (fd < 0) { return -1; }

    if (on_loop(tcp, job_c18_count, BOUND_MS) == false || c18_live != 1)
    {
        close(fd);
        return -1;
    }

    return fd;
}

// Wait until the loop has handled the trigger: CNX_CLOSING set, or gone
static bool c18_handled(vws_tcp_svr* tcp)
{
    for (int t = 0; t < BOUND_MS / 5; t++)
    {
        if (on_loop(tcp, job_c18_state, BOUND_MS) == false) { return false; }
        if (c18_present == false || c18_closing == true) { return true; }
        vws_msleep(5);
    }
    return false;
}

// Wait until c18_cid has left the pool
static bool c18_gone(vws_tcp_svr* tcp)
{
    for (int t = 0; t < BOUND_MS / 5; t++)
    {
        if (on_loop(tcp, job_c18_state, BOUND_MS) == false) { return false; }
        if (c18_present == false) { return true; }
        vws_msleep(5);
    }
    return false;
}

static vws_svr* c18_server(uv_thread_t* tid, int code, p18_listener* L)
{
    vws_svr* s   = server_start(tid);
    s->on_msg_in = c18_msg_in;
    if (code == 1009) { ((vws_tcp_svr*)s)->max_message_size = 4096; }
    atomic_store(&c18_msgs, 0);

    if (p18_listen(L) == false || server_run(s, tid) == false)
    {
        return NULL;
    }
    return s;
}

static void c18_server_end(vws_svr* s, uv_thread_t* tid, p18_listener* L)
{
    if (L->fd >= 0) { close(L->fd); }
    if (s != NULL) { server_stop(s, tid); }
}

// Per-iteration outcome
typedef struct
{
    bool     ok_setup;   // connect + whole input sent
    bool     handled;    // loop saw the trigger handled before any read
    p18_end  end;
    size_t   got;
    p18_scan sc;
    bool     gone;       // cid left the pool after the stream ended
} c18_out;

// One connection: [pings] trigger [extra], wait handled (if wait), read to
// end, wait gone.
static void c18_run(vws_svr* s, p18_listener* L, int code, bool backlog,
                    const unsigned char* extra, size_t extra_n, bool wait,
                    c18_out* o)
{
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    memset(o, 0, sizeof(*o));
    o->sc.code = -1;

    vws_buffer* in = vws_buffer_new();
    if (backlog) { p18_pings(in); }
    p18_trigger(in, code);
    if (extra != NULL) { vws_buffer_append(in, (ucstr)extra, extra_n); }

    int fd = c18_connect(s, L, backlog);

    if (fd >= 0 && p18_send(fd, in->data, in->size) == in->size)
    {
        o->ok_setup = true;
        o->handled  = wait ? c18_handled(tcp) : true;
        int err;
        o->end = p18_read(fd, &o->got, &err);
        p18_find_close(p18_rd, o->got, &o->sc);
        o->gone = c18_gone(tcp);
    }

    if (fd >= 0) { close(fd); }
    vws_buffer_free(in);
}

static void c18_print(const char* cell, int iter, const c18_out* o)
{
    printf("C18 %s it=%d setup=%d handled=%d end=%s bytes=%zu close=%d "
           "last=%d pongs=%d partial=%zu gone=%d\n",
           cell, iter, o->ok_setup, o->handled, p18_end_name[o->end], o->got,
           o->sc.code, o->sc.last, o->sc.pongs, o->sc.partial, o->gone);
}

// B1 / B2: backlog_det
static void c18_backlog_det(int code)
{
    watchdog_arm();
    signal(SIGPIPE, SIG_IGN);

    uv_thread_t  tid;
    p18_listener L;
    memset(&L, 0, sizeof(L));
    L.fd = -1;
    vws_svr*     s = c18_server(&tid, code, &L);
    int fails      = (s == NULL) ? C18_N : 0;

    for (int i = 0; s != NULL && i < C18_N; i++)
    {
        c18_out o;
        c18_run(s, &L, code, true, NULL, 0, true, &o);
        bool good = o.ok_setup && o.handled && o.sc.code == code &&
                    o.sc.last && o.sc.pongs == P18_PINGS && o.sc.partial == 0;
        if (!good) { fails++; c18_print(code == 1002 ? "B1" : "B2", i, &o); }
    }

    c18_server_end(s, &tid, &L);
    alarm(0);
    printf("C18 backlog_det code=%d n=%d fails=%d\n", code, C18_N, fails);
    ASSERT_EQUAL(0, fails);
}

CTEST(c18b, b1_1002_backlog_det) { c18_backlog_det(1002); }
CTEST(c18b, b2_1009_backlog_det) { c18_backlog_det(1009); }

// E1: EOF follows the close frame within 1 s; the cid leaves the pool
static void c18_eof_follows(int code, bool backlog)
{
    watchdog_arm();
    signal(SIGPIPE, SIG_IGN);

    uv_thread_t  tid;
    p18_listener L;
    memset(&L, 0, sizeof(L));
    L.fd = -1;
    vws_svr*     s = c18_server(&tid, code, &L);
    int fails      = (s == NULL) ? C18_N : 0;

    for (int i = 0; s != NULL && i < C18_N; i++)
    {
        c18_out o;
        c18_run(s, &L, code, backlog, NULL, 0, backlog, &o);
        bool good = o.ok_setup && o.handled && o.sc.code == code &&
                    o.sc.last && o.end == P18_EOF && o.gone;
        if (!good) { fails++; c18_print("E1", i, &o); }
    }

    c18_server_end(s, &tid, &L);
    alarm(0);
    printf("C18 eof_follows code=%d backlog=%d n=%d fails=%d\n", code,
           backlog, C18_N, fails);
    ASSERT_EQUAL(0, fails);
}

CTEST(c18e, e1_1002_alone)   { c18_eof_follows(1002, false); }
CTEST(c18e, e1_1009_alone)   { c18_eof_follows(1009, false); }
CTEST(c18e, e1_1002_backlog) { c18_eof_follows(1002, true); }
CTEST(c18e, e1_1009_backlog) { c18_eof_follows(1009, true); }

// G1: trigger + PING "zz" + BINARY "data" in one write: the close frame is
// the last frame, no PONG, no message delivered.
static void c18_after_trigger(int code)
{
    watchdog_arm();
    signal(SIGPIPE, SIG_IGN);

    vws_buffer* extra = vws_buffer_new();
    p18_frame(extra, "zz", 2, PING_FRAME, 1);
    p18_frame(extra, "data", 4, BINARY_FRAME, 1);

    uv_thread_t  tid;
    p18_listener L;
    memset(&L, 0, sizeof(L));
    L.fd = -1;
    vws_svr*     s = c18_server(&tid, code, &L);
    int fails      = (s == NULL) ? C18_N : 0;

    for (int i = 0; s != NULL && i < C18_N; i++)
    {
        c18_out o;
        c18_run(s, &L, code, false, extra->data, extra->size, false, &o);
        bool good = o.ok_setup && o.sc.code == code && o.sc.last &&
                    o.sc.pongs == 0;
        if (!good) { fails++; c18_print("G1", i, &o); }
    }

    // A message, if one had been queued, is with the worker by now
    vws_msleep(100);
    int msgs = atomic_load(&c18_msgs);

    c18_server_end(s, &tid, &L);
    vws_buffer_free(extra);
    alarm(0);
    printf("C18 after_trigger code=%d n=%d fails=%d msgs=%d\n", code, C18_N,
           fails, msgs);
    ASSERT_EQUAL(0, fails);
    ASSERT_EQUAL(0, msgs);
}

CTEST(c18g, g1_1002_after_trigger) { c18_after_trigger(1002); }
CTEST(c18g, g1_1009_after_trigger) { c18_after_trigger(1009); }

// G2: with the close frame still queued behind the backlog, 4 KB more from
// the client are not read into the connection's buffer.
static void c18_reads_stopped(int code)
{
    watchdog_arm();
    signal(SIGPIPE, SIG_IGN);

    unsigned char more[4096];
    memset(more, 'm', sizeof(more));

    uv_thread_t  tid;
    p18_listener L;
    memset(&L, 0, sizeof(L));
    L.fd = -1;
    vws_svr*     s  = c18_server(&tid, code, &L);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    int fails       = (s == NULL) ? C18_N : 0;
    int skipped     = 0;

    vws_buffer* in = vws_buffer_new();
    p18_pings(in);
    p18_trigger(in, code);

    for (int i = 0; s != NULL && i < C18_N; i++)
    {
        int fd = c18_connect(s, &L, true);
        if (fd < 0 || p18_send(fd, in->data, in->size) != in->size ||
            c18_handled(tcp) == false)
        {
            fails++;
            printf("C18 G2 it=%d setup failed\n", i);
            if (fd >= 0) { close(fd); }
            continue;
        }

        if (c18_present == false || c18_uv_closing == true)
        {
            // Unfixed: the connection is already closing; nothing to test
            skipped++;
        }
        else
        {
            size_t before = c18_bufsize;
            p18_send(fd, more, sizeof(more));
            vws_msleep(100);
            bool ran = on_loop(tcp, job_c18_state, BOUND_MS);
            if (!ran || !c18_present || c18_bufsize != before)
            {
                fails++;
                printf("C18 G2 it=%d present=%d before=%zu after=%zu\n", i,
                       c18_present, before, c18_bufsize);
            }
        }

        size_t got;
        int    err;
        p18_read(fd, &got, &err);
        close(fd);
        c18_gone(tcp);
    }

    vws_buffer_free(in);
    c18_server_end(s, &tid, &L);
    alarm(0);
    printf("C18 reads_stopped code=%d n=%d fails=%d skipped=%d\n", code,
           C18_N, fails, skipped);
    ASSERT_EQUAL(0, fails);
}

CTEST(c18g, g2_1002_reads_stopped) { c18_reads_stopped(1002); }
CTEST(c18g, g2_1009_reads_stopped) { c18_reads_stopped(1009); }

// G3: a frame header declaring more than the frame cap is a FRAME_ERROR
// (websocket.c:1006): EOF within 1 s, no close frame.
CTEST(c18g, g3_frame_error_closes_at_once)
{
    watchdog_arm();
    signal(SIGPIPE, SIG_IGN);

    // BINARY, masked, 64-bit length 2^40, mask key
    const unsigned char hdr[] = { 0x82, 0xFF, 0x00, 0x00, 0x01, 0x00, 0x00,
                                  0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44 };

    uv_thread_t  tid;
    p18_listener L;
    memset(&L, 0, sizeof(L));
    L.fd = -1;
    vws_svr*     s = c18_server(&tid, 1002, &L);
    int fails      = (s == NULL) ? C18_N : 0;

    for (int i = 0; s != NULL && i < C18_N; i++)
    {
        int fd = c18_connect(s, &L, false);
        bool sent = fd >= 0 && p18_send(fd, hdr, sizeof(hdr)) == sizeof(hdr);
        size_t got = 0;
        int    err = 0;
        p18_end end = sent ? p18_read(fd, &got, &err) : P18_OTHER;
        if (!sent || end != P18_EOF || got != 0)
        {
            fails++;
            printf("C18 G3 it=%d sent=%d end=%s bytes=%zu\n", i, sent,
                   p18_end_name[end], got);
        }
        if (fd >= 0) { close(fd); }
    }

    c18_server_end(s, &tid, &L);
    alarm(0);
    printf("C18 frame_error n=%d fails=%d\n", C18_N, fails);
    ASSERT_EQUAL(0, fails);
}

#endif // LOOPNOWAIT_BASE_CONTROL

//------------------------------------------------------------------------------
// Heartbeat sweep on a PEER link whose reads are paused by request-queue
// backpressure.
//
// Topology: the server under test (one worker, QUEUE_CAP 4, gated handler)
// owns one outbound peer. The peer's connect function dials a loopback
// listener of this test and hands the accepted end to the "B end" thread, a
// raw socket that plays the other side of the link. The adopted peer fd is
// treated as already upgraded, so there is no HTTP handshake. A loop callback
// samples the peer's cnx on every uv_thread() pass (after the sweep and the
// resume). PINGs are counted where B reads them, never by changes of
// ping_sent_ts. All times are vws_now_ms() values.
//
//   hb_c1a  batch first, link paused, B answers every PING: no PING is sent
//           to the paused link, no close, 8 of 8 delivered.
//   hb_c1b  a PING is outstanding before the pause and its PONG sits behind
//           the batch: no close, the PING clock is held while paused, the
//           PONG is read after the resume.
//   hb_c2   as hb_c1b but B never answers: not closed while paused; closed
//           one deadline after the held clock.
//   hb_c3   dialer paused with one stashed frame (its requests queue filled
//           by a client): no PING while paused, no close, frame delivered.
//   hb_k1   control: never paused, B answers: not closed, PONGs = PINGs.
//   hb_k2   control: paused for less than the deadline: not closed, 8 of 8.
//   hb_k3   control: never paused, B silent: closed one deadline after the
//           PING.
//
// Each cell tears down first, prints its event log and a PROBE line, and
// then asserts, so a red run still shows the numbers.
//------------------------------------------------------------------------------

#define HB_PING_MS     200
#define HB_PONG_MS     400
#define HB_TICK_MS     200    // the peer tick (fixed repeat timer)
#define HB_HOLD_MS     2000   // gate held, from the batch write
#define HB_AFTER_MS    1500   // watched after the gate opens
#define HB_K2_OPEN_MS  500    // K2: gate opened before the deadline
#define HB_PINGS_MAX   64
#define HB_NMSG        8

// B end modes
#define HB_B_ANSWER        0  // answer every PING at once
#define HB_B_BATCH_PONG    1  // first PING: batch, 50 ms, then its PONG
#define HB_B_BATCH_SILENT  2  // first PING: batch only; never answer
#define HB_B_SILENT        3  // never answer, no batch

static vws_peer*        hb_peer   = NULL;
static int              hb_lfd    = -1;
static int              hb_port   = 0;
static atomic_int       hb_dials  = 0;
static atomic_int       hb_bfd    = -1;   // current B end fd
static atomic_int       hb_bgen   = 0;    // bumped per new B end
static atomic_int       hb_bstop  = 0;
static atomic_int       hb_bmode  = HB_B_ANSWER;
static uint64_t         hb_start  = 0;    // cell start
static _Atomic uint64_t hb_t0     = 0;    // batch write
static _Atomic uint64_t hb_gate   = 0;    // gate opened

// B end (B thread writes; read after join, except the atomics)
static int        hb_b_pings = 0;
static uint64_t   hb_b_ping_at[HB_PINGS_MAX];
static int        hb_b_pongs = 0;
static atomic_int hb_b_eof   = 0;
static atomic_int hb_b_close = 0;
static int        hb_b_conns = 0;
static int        hb_b_other = 0;

// Sampler (loop thread writes; read after the server is stopped)
static int        hb_s_prev_state  = 0;
static atomic_int hb_s_connects    = 0;
static int        hb_s_closes      = 0;
static uintptr_t  hb_s_cnx         = 0;
static uintptr_t  hb_s_first_cnx   = 0;
static uint64_t   hb_s_last_ts     = 0;   // TS_last while CONNECTED
static bool       hb_s_last_out    = false;
static int        hb_s_last_paused = 0;
static uint64_t   hb_s_pause_first = 0;   // first pass that saw read_paused
static uint64_t   hb_s_lp          = 0;   // T_lp: last pass that saw it
static int        hb_s_po_passes   = 0;   // passes: paused and outstanding
static int        hb_s_po_values   = 0;   // distinct ping_sent_ts in those
static uint64_t   hb_s_po_prev     = 0;
static int        hb_s_pings       = 0;
static int        hb_s_pongs       = 0;
static int        hb_s_pong_after_gate = 0;
static uint64_t   hb_s_close_at    = 0;   // first close
static int        hb_s_close_paused = -1; // read_paused at the sample before
static uint64_t   hb_s_close_ts    = 0;   // TS_last at the first close
static uint64_t   hb_s_close_lp    = 0;   // T_lp at the first close
static int        hb_s_close_seen  = -1;  // messages delivered at the close
static int        hb_s_end_state   = 0;

static char            hb_log[16384];
static size_t          hb_log_len = 0;
static pthread_mutex_t hb_log_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t hb_rel(uint64_t t)
{
    return (t == 0) ? -1 : (int64_t)(t - hb_start);
}

// printf-style format checking for hb_evt(): the compiler checks
// the format and its arguments at the callers instead of reporting the
// vsnprintf in the body as a non-literal format (-Wformat-nonliteral, clang).
// Compile-time only: no code changes.
#if defined(__GNUC__) || defined(__clang__)
#define HB_FORMAT_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define HB_FORMAT_PRINTF(fmt, args)
#endif

HB_FORMAT_PRINTF(1, 2)
static void hb_evt(const char* fmt, ...)
{
    pthread_mutex_lock(&hb_log_lock);

    if (hb_log_len < sizeof(hb_log) - 200)
    {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(hb_log + hb_log_len, sizeof(hb_log) - hb_log_len,
                          fmt, ap);
        va_end(ap);

        if (n > 0)
        {
            hb_log_len += (size_t)n;
        }
    }

    pthread_mutex_unlock(&hb_log_lock);
}

static void hb_reset(void)
{
    hb_peer = NULL; hb_lfd = -1; hb_port = 0;
    atomic_store(&hb_dials, 0);  atomic_store(&hb_bfd, -1);
    atomic_store(&hb_bgen, 0);   atomic_store(&hb_bstop, 0);
    atomic_store(&hb_bmode, HB_B_ANSWER);
    hb_start = vws_now_ms();
    hb_t0    = 0;
    hb_gate  = 0;

    hb_b_pings = hb_b_pongs = hb_b_conns = hb_b_other = 0;
    memset(hb_b_ping_at, 0, sizeof(hb_b_ping_at));
    atomic_store(&hb_b_eof, 0); atomic_store(&hb_b_close, 0);

    hb_s_prev_state = 0; atomic_store(&hb_s_connects, 0); hb_s_closes = 0;
    hb_s_cnx = hb_s_first_cnx = 0;
    hb_s_last_ts = 0; hb_s_last_out = false; hb_s_last_paused = 0;
    hb_s_pause_first = hb_s_lp = 0;
    hb_s_po_passes = hb_s_po_values = 0; hb_s_po_prev = 0;
    hb_s_pings = hb_s_pongs = hb_s_pong_after_gate = 0;
    hb_s_close_at = 0; hb_s_close_paused = -1;
    hb_s_close_ts = hb_s_close_lp = 0; hb_s_close_seen = -1;
    hb_s_end_state = 0;

    hb_log_len = 0;
    hb_log[0]  = '\0';
}

// The peer's connect function (worker thread): dial the listener, accept the
// matching end (svr_resolve's probe connection is accepted first and closed),
// hand the accepted end to the B thread, return the dialed end.
static vws_sockfd_t hb_connect(struct vws_peer* p, void* x)
{
    (void)p; (void)x;
    atomic_fetch_add(&hb_dials, 1);

    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = htons((uint16_t)hb_port);

    if (connect(cfd, (struct sockaddr*)&a, sizeof(a)) != 0)
    {
        close(cfd);
        return VWS_INVALID_SOCKET;
    }

    struct sockaddr_in me;
    socklen_t ml = sizeof(me);
    getsockname(cfd, (struct sockaddr*)&me, &ml);

    for (int tries = 0; tries < 16; tries++)
    {
        struct sockaddr_in them;
        socklen_t tl = sizeof(them);
        int afd = accept(hb_lfd, (struct sockaddr*)&them, &tl);

        if (afd < 0)
        {
            break;
        }

        if (them.sin_port == me.sin_port)
        {
            atomic_store(&hb_bfd, afd);
            atomic_fetch_add(&hb_bgen, 1);
            return cfd;
        }

        close(afd);   // svr_resolve's probe connection
    }

    close(cfd);
    return VWS_INVALID_SOCKET;
}

static void hb_job_add_peer(vws_tcp_svr* tcp)
{
    hb_peer = vws_tcp_svr_peer_add(tcp, "127.0.0.1", hb_port, hb_connect, NULL);
}

// Loop callback: the harness job runner, then the sampler.
static void hb_loop_cb(void* data)
{
    run_job_on_loop(data);

    vws_tcp_svr* tcp = (vws_tcp_svr*)data;

    if ((vws_svr*)tcp != g_live || hb_peer == NULL)
    {
        return;
    }

    uint64_t now = vws_now_ms();
    int st       = (int)hb_peer->state;

    if (st == VWS_PEER_CONNECTED && hb_peer->info.cnx != NULL)
    {
        vws_svr_cnx* sc = hb_peer->info.cnx;
        vws_cnx* c      = (vws_cnx*)sc->data;

        if (hb_s_prev_state != VWS_PEER_CONNECTED)
        {
            int n = atomic_fetch_add(&hb_s_connects, 1) + 1;
            hb_s_cnx = (uintptr_t)c;

            if (n == 1)
            {
                hb_s_first_cnx = (uintptr_t)c;
            }

            hb_s_last_ts  = (c != NULL) ? c->ping_sent_ts : 0;
            hb_s_last_out = (c != NULL) && c->ping_outstanding;
            hb_evt("EVT %6lld connected #%d\n", (long long)hb_rel(now), n);
        }

        if (c != NULL && (uintptr_t)c == hb_s_cnx)
        {
            bool paused = sc->read_paused;

            if (c->ping_sent_ts != hb_s_last_ts && c->ping_sent_ts != 0)
            {
                if (paused && hb_s_last_out && c->ping_outstanding)
                {
                    // Same PING, its stamp moved while paused.
                    hb_evt("EVT %6lld ping stamp moved while paused\n",
                           (long long)hb_rel(now));
                }
                else
                {
                    if (hb_s_last_out)
                    {
                        // A new PING goes out only with none outstanding, so
                        // a PONG was read in between.
                        hb_s_pongs++;
                    }

                    hb_s_pings++;
                    hb_evt("EVT %6lld server ping #%d sent (paused=%d)\n",
                           (long long)hb_rel(now), hb_s_pings, paused ? 1 : 0);
                }
            }

            if (hb_s_last_out && c->ping_outstanding == false)
            {
                hb_s_pongs++;

                if ( (uintptr_t)c == hb_s_first_cnx &&
                     hb_gate != 0 && now >= hb_gate )
                {
                    hb_s_pong_after_gate++;
                }

                hb_evt("EVT %6lld server read pong #%d\n",
                       (long long)hb_rel(now), hb_s_pongs);
            }

            if (paused && c->ping_outstanding)
            {
                hb_s_po_passes++;

                if (hb_s_po_values == 0 || c->ping_sent_ts != hb_s_po_prev)
                {
                    hb_s_po_values++;
                    hb_s_po_prev = c->ping_sent_ts;
                }
            }

            if (paused)
            {
                if (hb_s_pause_first == 0)
                {
                    hb_s_pause_first = now;
                }

                hb_s_lp = now;
            }

            if (paused != (hb_s_last_paused == 1))
            {
                hb_evt("EVT %6lld read_paused=%d\n", (long long)hb_rel(now),
                       paused ? 1 : 0);
            }

            hb_s_last_ts     = c->ping_sent_ts;
            hb_s_last_out    = c->ping_outstanding;
            hb_s_last_paused = paused ? 1 : 0;
        }
    }
    else if (hb_s_prev_state == VWS_PEER_CONNECTED)
    {
        // The sweep (or an EOF) took the peer out of CONNECTED in this pass.
        hb_s_closes++;

        if (hb_s_close_at == 0)
        {
            hb_s_close_at     = now;
            hb_s_close_paused = hb_s_last_paused;
            hb_s_close_ts     = hb_s_last_ts;
            hb_s_close_lp     = hb_s_lp;
            hb_s_close_seen   = seen_count();
        }

        hb_evt("EVT %6lld peer left CONNECTED -> state=%d (outstanding=%d, "
               "ping age=%lld ms, paused before=%d)\n",
               (long long)hb_rel(now), st, hb_s_last_out ? 1 : 0,
               (long long)(hb_s_last_ts ? (int64_t)(now - hb_s_last_ts) : -1),
               hb_s_last_paused);

        hb_s_last_paused = 0;
    }

    hb_s_prev_state = st;
    hb_s_end_state  = st;
}

// The batch: HB_NMSG masked BINARY messages m0.. in ONE write, optionally
// followed by a masked PONG in the same write.
static void hb_write_batch(int fd, int nmsg, bool pong)
{
    vws_buffer* out = vws_buffer_new();

    for (int i = 0; i < nmsg; i++)
    {
        char text[16];
        snprintf(text, sizeof(text), "m%d", i);
        append_frame(out, text);
    }

    if (pong)
    {
        vws_frame* f  = vws_frame_new(NULL, 0, PONG_FRAME);
        vws_buffer* b = vws_serialize(f);
        vws_buffer_append(out, b->data, b->size);
        vws_buffer_free(b);
    }

    hb_t0 = vws_now_ms();
    hb_evt("EVT %6lld B end: wrote %d messages%s in one write\n",
           (long long)hb_rel(hb_t0), nmsg, pong ? " + PONG" : "");

    ssize_t n = write(fd, out->data, out->size);
    (void)n;
    vws_buffer_free(out);
}

static void hb_send_pong(int fd)
{
    vws_frame* f  = vws_frame_new(NULL, 0, PONG_FRAME);
    vws_buffer* b = vws_serialize(f);
    ssize_t n     = write(fd, b->data, b->size);
    (void)n;
    vws_buffer_free(b);
}

// The B end: plays the other side on the raw socket.
static void* hb_b_thread(void* x)
{
    (void)x;
    int gen = 0, fd = -1;
    unsigned char buf[8192];
    size_t have = 0;

    while (atomic_load(&hb_bstop) == 0)
    {
        if (atomic_load(&hb_bgen) != gen)
        {
            gen  = atomic_load(&hb_bgen);
            fd   = atomic_load(&hb_bfd);
            have = 0;
            hb_b_conns++;
            hb_evt("EVT %6lld B end: connection #%d\n",
                   (long long)hb_rel(vws_now_ms()), hb_b_conns);
        }

        if (fd < 0)
        {
            vws_msleep(2);
            continue;
        }

        struct pollfd pfd = { fd, POLLIN, 0 };

        if (poll(&pfd, 1, 20) <= 0)
        {
            continue;
        }

        ssize_t r = read(fd, buf + have, sizeof(buf) - have);

        if (r <= 0)
        {
            atomic_fetch_add(&hb_b_eof, 1);
            hb_evt("EVT %6lld B end: read %zd (%s) on connection #%d\n",
                   (long long)hb_rel(vws_now_ms()), r,
                   r == 0 ? "EOF" : strerror(errno), hb_b_conns);
            close(fd);
            fd = -1;
            continue;
        }

        have += (size_t)r;

        // Parse whole frames from the server
        size_t off = 0;

        while (have - off >= 2)
        {
            unsigned char b0 = buf[off], b1 = buf[off + 1];
            int op     = b0 & 0x0f;
            int masked = (b1 & 0x80) ? 1 : 0;
            uint64_t len = b1 & 0x7f;
            size_t hdr   = 2;

            if (len == 126)
            {
                if (have - off < 4) { break; }
                len = ((uint64_t)buf[off + 2] << 8) | buf[off + 3];
                hdr = 4;
            }
            else if (len == 127)
            {
                if (have - off < 10) { break; }
                len = 0;
                for (int i = 0; i < 8; i++) { len = (len << 8) | buf[off + 2 + i]; }
                hdr = 10;
            }

            size_t mlen = masked ? 4 : 0;

            if (have - off < hdr + mlen + len)
            {
                break;
            }

            if (op == 0x9)
            {
                uint64_t now = vws_now_ms();
                int mode     = atomic_load(&hb_bmode);

                if (hb_b_pings < HB_PINGS_MAX)
                {
                    hb_b_ping_at[hb_b_pings] = now;
                }

                hb_b_pings++;
                hb_evt("EVT %6lld B end: PING #%d read\n",
                       (long long)hb_rel(now), hb_b_pings);

                if ( hb_b_pings == 1 &&
                     (mode == HB_B_BATCH_PONG || mode == HB_B_BATCH_SILENT) )
                {
                    hb_write_batch(fd, HB_NMSG, false);

                    if (mode == HB_B_BATCH_PONG)
                    {
                        // Second write, after the server has paused on
                        // the batch: the PONG arrives while it is paused.
                        vws_msleep(50);
                        hb_send_pong(fd);
                        hb_b_pongs++;
                    }
                }
                else if (mode == HB_B_ANSWER || mode == HB_B_BATCH_PONG)
                {
                    hb_send_pong(fd);
                    hb_b_pongs++;
                }
            }
            else if (op == 0x8)
            {
                atomic_fetch_add(&hb_b_close, 1);
                hb_evt("EVT %6lld B end: CLOSE read\n",
                       (long long)hb_rel(vws_now_ms()));
            }
            else
            {
                hb_b_other++;
            }

            off += hdr + mlen + len;
        }

        memmove(buf, buf + off, have - off);
        have -= off;
    }

    if (fd >= 0)
    {
        close(fd);
    }

    return NULL;
}

// PINGs B read with lo <= time <= hi
static int hb_b_pings_in(uint64_t lo, uint64_t hi)
{
    int n   = 0;
    int max = (hb_b_pings < HB_PINGS_MAX) ? hb_b_pings : HB_PINGS_MAX;

    for (int i = 0; i < max; i++)
    {
        if (hb_b_ping_at[i] >= lo && hb_b_ping_at[i] <= hi)
        {
            n++;
        }
    }

    return n;
}

static void hb_seen_list(char* out, size_t cap)
{
    size_t o = 0;
    out[0]   = '\0';

    pthread_mutex_lock(&g_seen_lock);

    for (int i = 0; i < g_seen_count && o < cap - 8; i++)
    {
        o += (size_t)snprintf(out + o, cap - o, "%s%s", i ? "," : "",
                              g_seen[i]);
    }

    pthread_mutex_unlock(&g_seen_lock);
}

static int hb_seen_index(const char* text)
{
    int at = -1;

    pthread_mutex_lock(&g_seen_lock);

    for (int i = 0; i < g_seen_count; i++)
    {
        if (strcmp(g_seen[i], text) == 0)
        {
            at = i;
            break;
        }
    }

    pthread_mutex_unlock(&g_seen_lock);

    return at;
}

static void hb_write_frame(int fd, const char* text)
{
    vws_buffer* out = vws_buffer_new();
    append_frame(out, text);
    ssize_t n = write(fd, out->data, out->size);
    (void)n;
    vws_buffer_free(out);
}

// What a cell run leaves for its asserts
typedef struct
{
    bool     up;           // the peer came up with a B end
    bool     batch;        // the batch was written
    int      dials;
    int      eof;          // B saw EOF or a reset before teardown
    int      bclose;       // B read a CLOSE before teardown
    int      seen_end;
    char     seen[512];
    int      req_size;     // C3: requests queue size before "peered"
    int      peered_at_hold;
    int      peered_end;
    int64_t  p2_write;
    int64_t  p2_seen;
} hb_result;

static vws_svr* hb_setup(uv_thread_t* tid, pthread_t* bt, int bmode,
                         bool gate_open, hb_result* r)
{
    watchdog_arm();
    seen_reset();
    hb_reset();
    memset(r, 0, sizeof(*r));
    r->peered_at_hold = -1;
    r->peered_end     = -1;
    r->p2_write       = -1;
    r->p2_seen        = -1;
    atomic_store(&hb_bmode, bmode);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;

    if ( bind(lfd, (struct sockaddr*)&a, sizeof(a)) != 0 ||
         listen(lfd, 16) != 0 )
    {
        close(lfd);
        return NULL;
    }

    socklen_t al = sizeof(a);
    getsockname(lfd, (struct sockaddr*)&a, &al);
    hb_lfd  = lfd;
    hb_port = ntohs(a.sin_port);

    if (pthread_create(bt, NULL, hb_b_thread, NULL) != 0)
    {
        close(lfd);
        return NULL;
    }

    vws_svr* s            = server_start(tid);
    vws_tcp_svr* tcp      = (vws_tcp_svr*)s;
    tcp->loop_cb          = hb_loop_cb;
    tcp->ping_interval_ms = HB_PING_MS;
    tcp->pong_deadline_ms = HB_PONG_MS;
    s->on_msg_in          = gated_msg_in;

    if (gate_open)
    {
        atomic_store(&g_gate_open, 1);
    }

    if ( server_run(s, tid) == true &&
         on_loop(tcp, hb_job_add_peer, BOUND_MS) == true )
    {
        for (int w = 0; w < 5000; w += 10)
        {
            if ( atomic_load(&hb_s_connects) >= 1 &&
                 atomic_load(&hb_bfd) >= 0 )
            {
                r->up = true;
                break;
            }

            vws_msleep(10);
        }
    }

    return s;
}

static void hb_open_gate(void)
{
    atomic_store(&g_gate_open, 1);
    hb_gate = vws_now_ms();
    hb_evt("EVT %6lld gate opened\n", (long long)hb_rel(hb_gate));
}

static void hb_until(uint64_t t)
{
    while (vws_now_ms() < t)
    {
        vws_msleep(5);
    }
}

static void hb_teardown(vws_svr* s, uv_thread_t* tid, pthread_t* bt,
                        hb_result* r)
{
    hb_seen_list(r->seen, sizeof(r->seen));
    r->seen_end   = seen_count();
    r->dials      = atomic_load(&hb_dials);
    r->eof        = atomic_load(&hb_b_eof);
    r->bclose     = atomic_load(&hb_b_close);
    r->peered_end = hb_seen_index("peered");

    atomic_store(&g_gate_open, 1);
    server_stop(s, tid);
    atomic_store(&hb_bstop, 1);
    pthread_join(*bt, NULL);
    close(hb_lfd);
}

static void hb_probe(const char* cell, const hb_result* r)
{
    uint64_t gate = hb_gate;
    uint64_t t0   = hb_t0;

    printf("\n%s", hb_log);
    printf("PROBE %s ping=%d pong=%d hold=%d up=%d batch=%d t0=%lld gate=%lld "
           "b_pings=%d b_pings_t0_gate=%d b_pings_to_gate=%d "
           "b_pings_pause_gate=%d b_pongs=%d first_b_ping=%lld "
           "s_pings=%d s_pongs=%d pause_first=%lld t_lp=%lld "
           "po_passes=%d po_values=%d pong_after_gate=%d "
           "closes=%d close_at=%lld close_paused=%d close_ts=%lld "
           "close_lp=%lld close_age=%lld close_seen=%d "
           "b_eof=%d b_close=%d dials=%d connects=%d b_conns=%d b_other=%d "
           "req_size=%d peered_at_hold=%d peered_end=%d p2_write=%lld "
           "p2_seen=%lld seen_end=%d seen=[%s] end_state=%d\n",
           cell, HB_PING_MS, HB_PONG_MS, HB_HOLD_MS, r->up ? 1 : 0,
           r->batch ? 1 : 0, (long long)hb_rel(t0), (long long)hb_rel(gate),
           hb_b_pings,
           (t0 && gate) ? hb_b_pings_in(t0, gate) : -1,
           gate ? hb_b_pings_in(0, gate) : -1,
           (hb_s_pause_first && gate) ? hb_b_pings_in(hb_s_pause_first + 1, gate) : -1,
           hb_b_pongs, (long long)hb_rel(hb_b_pings ? hb_b_ping_at[0] : 0),
           hb_s_pings, hb_s_pongs, (long long)hb_rel(hb_s_pause_first),
           (long long)hb_rel(hb_s_lp), hb_s_po_passes, hb_s_po_values,
           hb_s_pong_after_gate, hb_s_closes, (long long)hb_rel(hb_s_close_at),
           hb_s_close_paused, (long long)hb_rel(hb_s_close_ts),
           (long long)hb_rel(hb_s_close_lp),
           (long long)(hb_s_close_at ? (int64_t)(hb_s_close_at - hb_s_close_ts) : -1),
           hb_s_close_seen, r->eof, r->bclose, r->dials,
           atomic_load(&hb_s_connects), hb_b_conns, hb_b_other, r->req_size,
           r->peered_at_hold, r->peered_end, (long long)r->p2_write,
           (long long)r->p2_seen, r->seen_end, r->seen, hb_s_end_state);
    fflush(stdout);
}

static const char* HB_ALL8 = "m0,m1,m2,m3,m4,m5,m6,m7";

//------------------------------------------------------------------------------
// C1a: pause first, B answers every PING
//------------------------------------------------------------------------------

CTEST(hb_c1a, pause_first_no_ping_no_close)
{
    uv_thread_t tid;
    pthread_t bt;
    hb_result r;
    vws_svr* s = hb_setup(&tid, &bt, HB_B_ANSWER, false, &r);
    ASSERT_NOT_NULL(s);

    if (r.up)
    {
        vws_msleep(50);
        hb_write_batch(atomic_load(&hb_bfd), HB_NMSG, false);
        r.batch = true;
        hb_until(hb_t0 + HB_HOLD_MS);
        hb_open_gate();
        hb_until(hb_gate + HB_AFTER_MS);
    }

    hb_teardown(s, &tid, &bt, &r);
    hb_probe("C1a", &r);
    alarm(0);

    ASSERT_TRUE(r.up);

    // 1: no PING read by B between the batch write and the gate
    ASSERT_EQUAL(0, hb_b_pings_in(hb_t0, hb_gate));

    // 2: no close, one dial, connected throughout, no EOF or reset at B
    ASSERT_EQUAL(0, hb_s_closes);
    ASSERT_EQUAL(1, r.dials);
    ASSERT_EQUAL(1, atomic_load(&hb_s_connects));
    ASSERT_EQUAL(0, r.eof);
    ASSERT_EQUAL(0, r.bclose);

    // 3: all delivered after the gate
    ASSERT_STR(HB_ALL8, r.seen);
}

//------------------------------------------------------------------------------
// C1b: PING outstanding before the pause, its PONG behind the batch
//------------------------------------------------------------------------------

CTEST(hb_c1b, ping_before_pause_pong_behind_batch)
{
    uv_thread_t tid;
    pthread_t bt;
    hb_result r;
    vws_svr* s = hb_setup(&tid, &bt, HB_B_BATCH_PONG, false, &r);
    ASSERT_NOT_NULL(s);

    if (r.up)
    {
        for (int w = 0; w < BOUND_MS && hb_t0 == 0; w += 2)
        {
            vws_msleep(2);
        }

        r.batch = (hb_t0 != 0);

        if (r.batch)
        {
            hb_until(hb_t0 + HB_HOLD_MS);
            hb_open_gate();
            hb_until(hb_gate + HB_AFTER_MS);
        }
    }

    hb_teardown(s, &tid, &bt, &r);
    hb_probe("C1b", &r);
    alarm(0);

    ASSERT_TRUE(r.up);
    ASSERT_TRUE(r.batch);

    // 1: no close, one dial, connected throughout, no EOF or reset at B
    ASSERT_EQUAL(0, hb_s_closes);
    ASSERT_EQUAL(1, r.dials);
    ASSERT_EQUAL(1, atomic_load(&hb_s_connects));
    ASSERT_EQUAL(0, r.eof);
    ASSERT_EQUAL(0, r.bclose);

    // 2: exactly one PING read by B from the connect up to the gate
    ASSERT_EQUAL(1, hb_b_pings_in(0, hb_gate));

    // 3: paused with the PING outstanding, and its stamp moved
    ASSERT_TRUE(hb_s_po_passes > 0);
    ASSERT_TRUE(hb_s_po_values >= 2);

    // 4: all delivered after the gate, and the waiting PONG was read
    ASSERT_STR(HB_ALL8, r.seen);
    ASSERT_TRUE(hb_s_pong_after_gate >= 1);
}

//------------------------------------------------------------------------------
// C2: PING outstanding before the pause, B silent
//------------------------------------------------------------------------------

CTEST(hb_c2, ping_before_pause_peer_silent)
{
    uv_thread_t tid;
    pthread_t bt;
    hb_result r;
    vws_svr* s = hb_setup(&tid, &bt, HB_B_BATCH_SILENT, false, &r);
    ASSERT_NOT_NULL(s);

    if (r.up)
    {
        for (int w = 0; w < BOUND_MS && hb_t0 == 0; w += 2)
        {
            vws_msleep(2);
        }

        r.batch = (hb_t0 != 0);

        if (r.batch)
        {
            hb_until(hb_t0 + HB_HOLD_MS);
            hb_open_gate();
            hb_until(hb_gate + HB_AFTER_MS);
        }
    }

    hb_teardown(s, &tid, &bt, &r);
    hb_probe("C2", &r);
    alarm(0);

    ASSERT_TRUE(r.up);
    ASSERT_TRUE(r.batch);

    // 1: no close while paused: the first close is in a pass with
    //    read_paused false, after the gate
    ASSERT_TRUE( hb_s_close_at == 0 ||
                 (hb_s_close_paused == 0 && hb_s_close_at > hb_gate) );

    // 2: all delivered, before the close
    ASSERT_STR(HB_ALL8, r.seen);
    ASSERT_EQUAL(HB_NMSG, hb_s_close_seen);

    // 3: closed one deadline after the held stamp; the stamp was held up to
    //    the end of the pause
    ASSERT_TRUE(hb_s_close_at != 0);
    ASSERT_TRUE(hb_s_close_at - hb_s_close_ts > (uint64_t)HB_PONG_MS);
    ASSERT_TRUE( hb_s_close_at - hb_s_close_ts <=
                 (uint64_t)(HB_PONG_MS + 2 * HB_TICK_MS + 50) );
    ASSERT_TRUE(hb_s_close_ts + HB_TICK_MS >= hb_s_close_lp);
}

//------------------------------------------------------------------------------
// C3: dialer paused with one stashed frame
//------------------------------------------------------------------------------

CTEST(hb_c3, stashed_frame_at_paused_dialer)
{
    uv_thread_t tid;
    pthread_t bt;
    hb_result r;
    vws_svr* s = hb_setup(&tid, &bt, HB_B_ANSWER, false, &r);
    ASSERT_NOT_NULL(s);
    vws_tcp_svr* tcp = (vws_tcp_svr*)s;
    int client       = -1;
    r.req_size       = -1;

    if (r.up)
    {
        // Fill the requests queue from a separate client connection
        client = server_connect(s);

        if (client >= 0 && client_upgrade(client) == true)
        {
            vws_buffer* out = vws_buffer_new();

            for (int i = 0; i < 5; i++)
            {
                char text[8];
                snprintf(text, sizeof(text), "c%d", i);
                append_frame(out, text);
            }

            ssize_t n = write(client, out->data, out->size);
            (void)n;
            vws_buffer_free(out);

            if (seen_reaches(1, BOUND_MS) == true)
            {
                for (int w = 0; w < BOUND_MS; w += 10)
                {
                    if ( on_loop(tcp, job_queue_probe, BOUND_MS) == true &&
                         g_req_size == QUEUE_CAP )
                    {
                        r.req_size = g_req_size;
                        break;
                    }

                    vws_msleep(10);
                }
            }
        }
    }

    if (r.req_size == QUEUE_CAP)
    {
        // The stashed frame, B -> dialer, on the peer link
        hb_t0 = vws_now_ms();
        hb_evt("EVT %6lld B end: wrote \"peered\"\n", (long long)hb_rel(hb_t0));
        hb_write_frame(atomic_load(&hb_bfd), "peered");
        r.batch = true;

        hb_until(hb_t0 + HB_HOLD_MS);
        r.peered_at_hold = hb_seen_index("peered");
        hb_open_gate();

        // On a redialed connection, B sends "peered2" at once
        for (int w = 0; w < HB_AFTER_MS && atomic_load(&hb_bgen) < 2; w += 2)
        {
            vws_msleep(2);
        }

        if (atomic_load(&hb_bgen) >= 2)
        {
            for (int w = 0; w < 1000 && atomic_load(&hb_s_connects) < 2; w += 2)
            {
                vws_msleep(2);
            }

            r.p2_write = hb_rel(vws_now_ms());
            hb_write_frame(atomic_load(&hb_bfd), "peered2");

            for (int w = 0; w < BOUND_MS; w += 2)
            {
                if (hb_seen_index("peered2") >= 0)
                {
                    r.p2_seen = hb_rel(vws_now_ms());
                    break;
                }

                vws_msleep(2);
            }
        }

        hb_until(hb_gate + HB_AFTER_MS);
    }

    hb_teardown(s, &tid, &bt, &r);

    if (client >= 0)
    {
        close(client);
    }

    hb_probe("C3", &r);
    alarm(0);

    ASSERT_TRUE(r.up);
    ASSERT_EQUAL(QUEUE_CAP, r.req_size);
    ASSERT_TRUE(hb_s_pause_first != 0);

    // 1: no close, one dial, no EOF or reset at B
    ASSERT_EQUAL(0, hb_s_closes);
    ASSERT_EQUAL(1, r.dials);
    ASSERT_EQUAL(0, r.eof);
    ASSERT_EQUAL(0, r.bclose);

    // 2: no PING read by B while the link is paused
    ASSERT_EQUAL(0, hb_b_pings_in(hb_s_pause_first + 1, hb_gate));

    // 3: the stashed frame is delivered after the gate
    ASSERT_TRUE(r.peered_at_hold < 0);
    ASSERT_TRUE(r.peered_end >= 0);
}

//------------------------------------------------------------------------------
// Controls
//------------------------------------------------------------------------------

CTEST(hb_k1, never_paused_answered)
{
    uv_thread_t tid;
    pthread_t bt;
    hb_result r;
    vws_svr* s = hb_setup(&tid, &bt, HB_B_ANSWER, true, &r);
    ASSERT_NOT_NULL(s);

    if (r.up)
    {
        vws_msleep(50);
        hb_write_batch(atomic_load(&hb_bfd), 3, false);
        r.batch = true;
        hb_until(hb_t0 + HB_HOLD_MS + 200);
    }

    hb_teardown(s, &tid, &bt, &r);
    hb_probe("K1", &r);
    alarm(0);

    ASSERT_TRUE(r.up);
    ASSERT_EQUAL(0, hb_s_closes);
    ASSERT_EQUAL(1, r.dials);
    ASSERT_TRUE(hb_b_pings >= 3);
    ASSERT_TRUE(hb_s_pongs <= hb_b_pings);
    ASSERT_TRUE(hb_s_pongs >= hb_b_pings - 1);
    ASSERT_STR("m0,m1,m2", r.seen);
}

CTEST(hb_k2, paused_less_than_deadline)
{
    uv_thread_t tid;
    pthread_t bt;
    hb_result r;
    vws_svr* s = hb_setup(&tid, &bt, HB_B_ANSWER, false, &r);
    ASSERT_NOT_NULL(s);

    if (r.up)
    {
        vws_msleep(50);
        hb_write_batch(atomic_load(&hb_bfd), HB_NMSG, false);
        r.batch = true;
        hb_until(hb_t0 + HB_K2_OPEN_MS);
        hb_open_gate();
        hb_until(hb_t0 + HB_HOLD_MS + 200);
    }

    hb_teardown(s, &tid, &bt, &r);
    hb_probe("K2", &r);
    alarm(0);

    ASSERT_TRUE(r.up);
    ASSERT_EQUAL(0, hb_s_closes);
    ASSERT_EQUAL(1, r.dials);
    ASSERT_STR(HB_ALL8, r.seen);
}

CTEST(hb_k3, never_paused_silent_closed)
{
    uv_thread_t tid;
    pthread_t bt;
    hb_result r;
    vws_svr* s = hb_setup(&tid, &bt, HB_B_SILENT, true, &r);
    ASSERT_NOT_NULL(s);

    if (r.up)
    {
        // First PING ~HB_PING_MS after the connect, close one deadline
        // (plus up to two ticks) later: well inside the hold.
        hb_until(vws_now_ms() + HB_HOLD_MS);
    }

    hb_teardown(s, &tid, &bt, &r);
    hb_probe("K3", &r);
    alarm(0);

    ASSERT_TRUE(r.up);
    ASSERT_TRUE(hb_b_pings >= 1);
    ASSERT_TRUE(hb_s_close_at != 0);
    // Lower bound from the server's own stamp (B reads the PING up to a ms
    // later); upper bound from the PING B read.
    ASSERT_TRUE(hb_s_close_at - hb_s_close_ts > (uint64_t)HB_PONG_MS);
    ASSERT_TRUE( hb_s_close_at - hb_b_ping_at[0] <=
                 (uint64_t)(HB_PONG_MS + 2 * HB_TICK_MS + 50) );
}

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
