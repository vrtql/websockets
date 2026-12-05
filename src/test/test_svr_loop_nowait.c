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

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
