// test_svr_stop_dial.c -- vws_tcp_svr_stop() while a worker is probing an
// outgoing peer.
//
// The peer is a loopback listener whose accept queue is full: listen() with a
// backlog of 1 and client connections that are never accepted. A further
// connect to it stays unanswered, so the worker's probe connect for the peer
// is still in progress when the cell calls vws_tcp_svr_stop(). The cell checks
// that stop returns promptly and leaves the server halted, and that the
// peer's connect function was not called.
//
// The control cell runs the same steps against a listener that accepts and
// closes every connection at once.
//
// The suite dial measures what a client sees while the server's only worker
// is probing an outbound peer. The server has one worker, an echo handler
// and one peer. Once the dial is with the worker, a client connects, sends
// one message and takes the time T until the echo. The upgrade is answered
// on the loop thread, so the client connects in every case; only the echo
// needs the worker. A failed client connect is a fault in the set-up, not a
// result.
//
// Each cell arms a process watchdog: alarm(WATCHDOG_SECONDS), whose handler
// prints the cell name and ends the process with exit code 2. A failed check
// ends the process at once with exit code 1, so a cell never joins a run
// thread after a failure.
//
// Usage: test_svr_stop_dial [cell] runs every cell, or only the named one.
// test_svr_stop_dial hand_row runs the hand row only (never part of a plain
// run): the steps of dial.request_while_peer_silent with no limit set, the
// client's socket limit at HAND_SECONDS and the watchdog at HAND_SECONDS + 30,
// so the client gives up first. It prints T and
// /proc/sys/net/ipv4/tcp_syn_retries and checks no time.
//
// -DDIAL_NO_LIMIT_FIELD, set by hand only: builds this file against a library
// without vws_tcp_svr.peer_connect_timeout_ms and VWS_PEER_CONNECT_TIMEOUT_MS.
// It leaves out the assignment of the field and the two bounds of
// dial.default_limit written with the macro.
//
// The suite dial also times how soon a peer is dialled again:
// silent_peer_is_paced (a silent peer, limit 300 ms: dial starts at least
// 550 ms apart) and refusing_peer_is_found (a listener opened on a refusing
// peer's port gets its first connection within 750 ms).
//
// Loopback only (127.0.0.1:8291 to 8294, 8296 to 8298, 8300, 8302 to 8307).

#include "server.h"
#include "socket.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"

static const int WATCHDOG_SECONDS = 30;
static const int FILL_WAIT_MS     = 1500;
static const int FILL_CAP         = 64;
static const int STOP_LIMIT_MS    = 2000;
static const int HAND_SECONDS     = 240;

static cstr               g_host        = "127.0.0.1";
static const char*        g_only        = NULL;  // cell name from argv, or NULL
static const char*        g_cell        = "";
static int                g_server_port = 0;
static int                g_peer_port   = 0;
static atomic_int         g_add_req     = 0;
static atomic_int         g_connected   = 0;     // the peer connect fn ran
static vws_peer* _Atomic  g_peer        = NULL;
static uint64_t           g_t_add       = 0;     // just before the peer add

//------------------------------------------------------------------------
// Watchdog and checks
//------------------------------------------------------------------------

static void on_alarm(int sig)
{
    (void)sig;

    const char* a = "[WATCHDOG] cell ";
    const char* b = ": no end within the watchdog budget\n";

    write(STDERR_FILENO, a, strlen(a));
    write(STDERR_FILENO, g_cell, strlen(g_cell));
    write(STDERR_FILENO, b, strlen(b));
    _exit(2);
}

static void cell_begin(const char* name)
{
    g_cell = name;
    signal(SIGALRM, on_alarm);
    alarm(WATCHDOG_SECONDS);
    printf("CELL %s\n", name);
    fflush(stdout);
}

static bool cell_selected(const char* name)
{
    return g_only == NULL || strcmp(g_only, name) == 0;
}

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        if (!(cond))                                                         \
        {                                                                    \
            fprintf(stderr, "[FAIL] %s: %s:%d check failed: %s\n",           \
                    g_cell, __FILE__, __LINE__, #cond);                      \
            fflush(stderr);                                                  \
            fflush(stdout);                                                  \
            _exit(1);                                                        \
        }                                                                    \
    } while (0)

//------------------------------------------------------------------------
// Loopback helpers
//------------------------------------------------------------------------

static int listen_on(int port, int backlog)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    CHECK(bind(fd, (struct sockaddr*)&a, sizeof(a)) == 0);
    CHECK(listen(fd, backlog) == 0);

    return fd;
}

// Starts a non-blocking connect to 127.0.0.1:port. Returns the socket.
static int connect_start(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    CHECK(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) == 0);

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int rc = connect(fd, (struct sockaddr*)&a, sizeof(a));
    CHECK(rc == 0 || errno == EINPROGRESS);

    return fd;
}

// True when the connect on fd completed within wait_ms with SO_ERROR 0.
static bool connect_done(int fd, int wait_ms)
{
    struct pollfd p;
    p.fd      = fd;
    p.events  = POLLOUT;
    p.revents = 0;

    if (poll(&p, 1, wait_ms) != 1)
    {
        return false;
    }

    int       err = 0;
    socklen_t len = sizeof(err);

    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
    {
        return false;
    }

    return err == 0;
}

// A listener on 127.0.0.1:port with a full accept queue. Client connects are
// made one after another and kept open; each one that completes counts. The
// first one still unfinished after FILL_WAIT_MS means the queue is full.
// Returns the listening socket; fds[] and *n receive the client sockets.
static int fill_accept_queue(int port, int* fds, int* n)
{
    int lfd = listen_on(port, 1);

    *n = 0;

    for (;;)
    {
        CHECK(*n < FILL_CAP);

        int fd    = connect_start(port);
        fds[(*n)++] = fd;

        if (connect_done(fd, FILL_WAIT_MS) == false)
        {
            break;
        }
    }

    printf("CELL %s: accept queue full after %d connects\n", g_cell, *n);
    fflush(stdout);

    return lfd;
}

// Accepts and closes every connection at once
static int        g_accept_fd   = -1;
static atomic_int g_accept_stop = 0;

static void acceptor_thread(void* x)
{
    (void)x;

    while (atomic_load(&g_accept_stop) == 0)
    {
        struct pollfd p;
        p.fd      = g_accept_fd;
        p.events  = POLLIN;
        p.revents = 0;

        if (poll(&p, 1, 100) > 0 && (p.revents & POLLIN))
        {
            int afd = accept(g_accept_fd, NULL, NULL);

            if (afd >= 0)
            {
                close(afd);
            }
        }
    }
}

//------------------------------------------------------------------------
// Server
//------------------------------------------------------------------------

// Worker thread: the peer's connect function
static vws_sockfd_t peer_connect(vws_peer* p, void* x)
{
    (void)p;
    (void)x;

    atomic_store(&g_connected, 1);

    return VWS_INVALID_SOCKET;
}

// Loop thread: adds the peer when the cell asks
static void on_loop(void* data)
{
    vws_tcp_svr* s = (vws_tcp_svr*)data;

    if (atomic_exchange(&g_add_req, 0) == 1)
    {
        atomic_store(&g_peer, vws_tcp_svr_peer_add(s, g_host, g_peer_port,
                                                   peer_connect, NULL));
    }
}

static void server_thread(void* arg)
{
    vws_svr* server = (vws_svr*)arg;

    vws_svr_run(server, g_host, g_server_port);
    vws_cleanup();
}

static bool wait_running(vws_tcp_svr* s, int deadline_ms)
{
    uint64_t start = vws_now_ms();

    while ((vws_now_ms() - start) < (uint64_t)deadline_ms)
    {
        if (vws_tcp_svr_state(s) == VS_RUNNING)
        {
            return true;
        }

        vws_msleep(10);
    }

    return false;
}

// Worker thread: sends each message back as it came (test_ws_server.c)
static void echo(vws_svr* s, vws_cid_t cid, vws_msg* m, void* ctx)
{
    (void)ctx;

    vws_msg* reply = vws_msg_new();
    reply->opcode  = m->opcode;
    vws_buffer_append(reply->data, m->data->data, m->data->size);

    // send() frees the reply
    s->send(s, cid, reply, NULL);
    vws_msg_free(m);
}

// Starts a server with one worker and one peer at 127.0.0.1:peer_port. With
// limit_ms not 0 the server's peer_connect_timeout_ms is set to it; with
// with_echo the server echoes every message.
static vws_svr* start_server_ex( int server_port,
                                 int peer_port,
                                 uv_thread_t* tid,
                                 int limit_ms,
                                 bool with_echo )
{
    g_server_port = server_port;
    g_peer_port   = peer_port;
    atomic_store(&g_add_req, 0);
    atomic_store(&g_connected, 0);
    atomic_store(&g_peer, NULL);

    vws_svr* server = vws_svr_new(1, 0, 0);
    CHECK(server != NULL);
    ((vws_tcp_svr*)server)->loop_cb = on_loop;

    if (with_echo == true)
    {
        server->process_ws = echo;
    }

#ifndef DIAL_NO_LIMIT_FIELD
    if (limit_ms != 0)
    {
        ((vws_tcp_svr*)server)->peer_connect_timeout_ms = limit_ms;
    }
#else
    (void)limit_ms;
#endif

    uv_thread_create(tid, server_thread, server);
    CHECK(wait_running((vws_tcp_svr*)server, 5000));

    // No probe can start before this instant
    g_t_add = vws_now_ms();
    atomic_store(&g_add_req, 1);
    uv_async_send(((vws_tcp_svr*)server)->wakeup);

    uint64_t start = vws_now_ms();

    while (atomic_load(&g_peer) == NULL && (vws_now_ms() - start) < 5000)
    {
        vws_msleep(10);
    }

    CHECK(atomic_load(&g_peer) != NULL);

    return server;
}

// The suite stop: no limit set, no echo
static vws_svr* start_server(int server_port, int peer_port, uv_thread_t* tid)
{
    return start_server_ex(server_port, peer_port, tid, 0, false);
}

//------------------------------------------------------------------------
// The client request of the suite dial
//------------------------------------------------------------------------

typedef struct
{
    bool     connected;  // the client's connect and upgrade succeeded
    bool     replied;    // the echo came back whole
    uint64_t t_req;      // taken before the client's connect
    uint64_t t_rep;      // the echo in hand, or the client gave up
} dial_request;

// Waits until the dial is with the worker, then waits start_ms. With
// any_dial a dial that already reached the peer's connect function counts
// as well (the peer that answers).
static void wait_dial(vws_peer* peer, bool any_dial, int start_ms)
{
    uint64_t start = vws_now_ms();

    while (peer->state != VWS_PEER_PENDING &&
           (any_dial == false || atomic_load(&g_connected) == 0) &&
           (vws_now_ms() - start) < 5000)
    {
        vws_msleep(1);
    }

    CHECK(peer->state == VWS_PEER_PENDING ||
          (any_dial == true && atomic_load(&g_connected) == 1));

    vws_msleep(start_ms);
}

// A client connects to the server, sends one text message and waits for the
// echo. With sock_sec not 0 the client's socket limit is set to sock_sec
// after the connect; otherwise it stays its default (socket.c:181).
static dial_request request_time(int server_port, int sock_sec)
{
    dial_request r;
    memset(&r, 0, sizeof(r));

    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/websocket", server_port);

    cstr     payload = "dial";
    vws_cnx* cnx     = vws_cnx_new();
    CHECK(cnx != NULL);

    r.t_req     = vws_now_ms();
    r.connected = vws_connect(cnx, uri);

    if (r.connected == true)
    {
        if (sock_sec != 0)
        {
            CHECK(vws_socket_set_timeout((vws_socket*)cnx, sock_sec) == true);
        }

        if (vws_msg_send_text(cnx, payload) > 0)
        {
            vws_msg* m = vws_msg_recv(cnx);

            if (m != NULL)
            {
                r.replied = ( m->data->size == strlen(payload) &&
                              memcmp(m->data->data, payload,
                                     m->data->size) == 0 );
                vws_msg_free(m);
            }
        }
    }

    r.t_rep = vws_now_ms();

    if (r.connected == true)
    {
        vws_disconnect(cnx);
    }

    vws_cnx_free(cnx);

    return r;
}

// The one line each cell of the suite dial prints before its checks
static void dial_print(const dial_request* r)
{
    printf("CELL %s: connected %d reply %s T %llu ms, since add %llu ms, "
           "connect fn ran %d\n",
           g_cell, (int)r->connected, r->replied ? "yes" : "no",
           (unsigned long long)(r->t_rep - r->t_req),
           (unsigned long long)(r->t_rep - g_t_add),
           atomic_load(&g_connected));
    fflush(stdout);
}

// Stops and frees the server, then closes the peer's sockets
static void dial_end(vws_svr* server, uv_thread_t* tid, int lfd, int* fds,
                     int nfds)
{
    vws_tcp_svr_stop((vws_tcp_svr*)server);
    uv_thread_join(tid);
    vws_svr_free(server);

    if (lfd >= 0)
    {
        close(lfd);
    }

    for (int i = 0; i < nfds; i++)
    {
        close(fds[i]);
    }
}

//------------------------------------------------------------------------
// Cells
//------------------------------------------------------------------------

// A worker is probing a peer that does not answer. stop returns within
// STOP_LIMIT_MS, the server is halted and the peer's connect function was not
// called.
CTEST(stop, dialling_worker_stop_prompt)
{
    if (cell_selected("dialling_worker_stop_prompt") == false)
    {
        return;
    }

    cell_begin("stop.dialling_worker_stop_prompt");

    int fds[64];
    int nfds = 0;
    int lfd  = fill_accept_queue(8292, fds, &nfds);

    uv_thread_t tid;
    vws_svr*    server = start_server(8291, 8292, &tid);
    vws_tcp_svr* base  = (vws_tcp_svr*)server;
    vws_peer*    peer  = atomic_load(&g_peer);

    // The loop has handed the dial to the worker
    uint64_t start = vws_now_ms();

    while (peer->state != VWS_PEER_PENDING && (vws_now_ms() - start) < 5000)
    {
        vws_msleep(1);
    }

    CHECK(peer->state == VWS_PEER_PENDING);
    vws_msleep(300);

    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(base);
    uint64_t t1 = vws_now_ms();

    printf("CELL %s: stop took %llu ms, state %d, connect fn ran %d\n",
           g_cell, (unsigned long long)(t1 - t0), (int)vws_tcp_svr_state(base),
           atomic_load(&g_connected));
    fflush(stdout);

    CHECK(t1 - t0 < (uint64_t)STOP_LIMIT_MS);
    CHECK(vws_tcp_svr_state(base) == VS_HALTED);
    CHECK(atomic_load(&g_connected) == 0);

    uv_thread_join(&tid);
    vws_svr_free(server);

    close(lfd);

    for (int i = 0; i < nfds; i++)
    {
        close(fds[i]);
    }

    alarm(0);
}

// The same with a peer that answers: stop returns within STOP_LIMIT_MS and
// the server is halted.
CTEST(stop, answering_peer_control)
{
    if (cell_selected("answering_peer_control") == false)
    {
        return;
    }

    cell_begin("stop.answering_peer_control");

    g_accept_fd = listen_on(8294, 16);
    atomic_store(&g_accept_stop, 0);

    uv_thread_t acceptor;
    uv_thread_create(&acceptor, acceptor_thread, NULL);

    uv_thread_t tid;
    vws_svr*    server = start_server(8293, 8294, &tid);
    vws_tcp_svr* base  = (vws_tcp_svr*)server;
    vws_peer*    peer  = atomic_load(&g_peer);

    // The loop has handed a dial to the worker: seen PENDING, or the dial
    // already reached the connect function
    uint64_t start = vws_now_ms();

    while (peer->state != VWS_PEER_PENDING &&
           atomic_load(&g_connected) == 0 &&
           (vws_now_ms() - start) < 5000)
    {
        vws_msleep(1);
    }

    CHECK(peer->state == VWS_PEER_PENDING || atomic_load(&g_connected) == 1);
    vws_msleep(300);

    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(base);
    uint64_t t1 = vws_now_ms();

    printf("CELL %s: stop took %llu ms, state %d, connect fn ran %d\n",
           g_cell, (unsigned long long)(t1 - t0), (int)vws_tcp_svr_state(base),
           atomic_load(&g_connected));
    fflush(stdout);

    CHECK(t1 - t0 < (uint64_t)STOP_LIMIT_MS);
    CHECK(vws_tcp_svr_state(base) == VS_HALTED);

    uv_thread_join(&tid);
    vws_svr_free(server);

    atomic_store(&g_accept_stop, 1);
    uv_thread_join(&acceptor);
    close(g_accept_fd);
    g_accept_fd = -1;

    alarm(0);
}

// The peer does not answer and peer_connect_timeout_ms is 400. The echo
// comes within 1000 ms, not earlier than 380 ms after the peer was added,
// and the peer's connect function was not called.
CTEST(dial, request_while_peer_silent)
{
    if (cell_selected("request_while_peer_silent") == false)
    {
        return;
    }

    cell_begin("dial.request_while_peer_silent");

    int fds[64];
    int nfds = 0;
    int lfd  = fill_accept_queue(8297, fds, &nfds);

    uv_thread_t tid;
    vws_svr*    server = start_server_ex(8296, 8297, &tid, 400, true);

    wait_dial(atomic_load(&g_peer), false, 100);

    dial_request r = request_time(8296, 0);
    dial_print(&r);

    CHECK(r.connected == true);
    CHECK(r.replied == true);
    CHECK(r.t_rep - r.t_req < 1000);
    CHECK(r.t_rep - g_t_add >= 380);
    CHECK(atomic_load(&g_connected) == 0);

    dial_end(server, &tid, lfd, fds, nfds);

    alarm(0);
}

// The control: the peer accepts and closes at once, peer_connect_timeout_ms
// is 400. The echo comes within 2000 ms.
CTEST(dial, request_while_peer_answers)
{
    if (cell_selected("request_while_peer_answers") == false)
    {
        return;
    }

    cell_begin("dial.request_while_peer_answers");

    g_accept_fd = listen_on(8300, 16);
    atomic_store(&g_accept_stop, 0);

    uv_thread_t acceptor;
    uv_thread_create(&acceptor, acceptor_thread, NULL);

    uv_thread_t tid;
    vws_svr*    server = start_server_ex(8298, 8300, &tid, 400, true);

    wait_dial(atomic_load(&g_peer), true, 100);

    dial_request r = request_time(8298, 0);
    dial_print(&r);

    CHECK(r.connected == true);
    CHECK(r.replied == true);
    CHECK(r.t_rep - r.t_req < 2000);

    dial_end(server, &tid, -1, NULL, 0);

    atomic_store(&g_accept_stop, 1);
    uv_thread_join(&acceptor);
    close(g_accept_fd);
    g_accept_fd = -1;

    alarm(0);
}

// The peer does not answer and peer_connect_timeout_ms is left 0, so the
// default applies. The echo comes within VWS_PEER_CONNECT_TIMEOUT_MS + 1500
// ms, not earlier than VWS_PEER_CONNECT_TIMEOUT_MS - 20 ms after the peer was
// added, and the peer's connect function was not called.
CTEST(dial, default_limit)
{
    if (cell_selected("default_limit") == false)
    {
        return;
    }

    cell_begin("dial.default_limit");

    int fds[64];
    int nfds = 0;
    int lfd  = fill_accept_queue(8303, fds, &nfds);

    uv_thread_t tid;
    vws_svr*    server = start_server_ex(8302, 8303, &tid, 0, true);

    wait_dial(atomic_load(&g_peer), false, 300);

    dial_request r = request_time(8302, 0);
    dial_print(&r);

    CHECK(r.connected == true);
    CHECK(r.replied == true);
#ifndef DIAL_NO_LIMIT_FIELD
    CHECK(r.t_rep - r.t_req < (uint64_t)(VWS_PEER_CONNECT_TIMEOUT_MS + 1500));
    CHECK(r.t_rep - g_t_add >= (uint64_t)(VWS_PEER_CONNECT_TIMEOUT_MS - 20));
#endif
    CHECK(atomic_load(&g_connected) == 0);

    dial_end(server, &tid, lfd, fds, nfds);

    alarm(0);
}

// The peer does not answer and peer_connect_timeout_ms is 300. Over 4000 ms
// the starts of a dial (changes INTO PENDING) are timed: at least 3 starts,
// no two less than 550 ms apart, at most 7 starts, and the peer's connect
// function was not called.
CTEST(dial, silent_peer_is_paced)
{
    if (cell_selected("silent_peer_is_paced") == false)
    {
        return;
    }

    cell_begin("dial.silent_peer_is_paced");

    int fds[64];
    int nfds = 0;
    int lfd  = fill_accept_queue(8305, fds, &nfds);

    uv_thread_t tid;
    vws_svr*    server = start_server_ex(8304, 8305, &tid, 300, false);
    vws_peer*   peer   = atomic_load(&g_peer);

    wait_dial(peer, false, 0);

    // A read every 1 ms; the first start (at t0) counts
    uint64_t starts[64];
    int      n    = 0;
    uint64_t t0   = vws_now_ms();
    int      prev = (int)VWS_PEER_PENDING;

    starts[n++] = t0;

    while (vws_now_ms() - t0 < 4000)
    {
        int st = (int)peer->state;

        if (st == (int)VWS_PEER_PENDING && prev != (int)VWS_PEER_PENDING &&
            n < 64)
        {
            starts[n++] = vws_now_ms();
        }

        prev = st;
        vws_msleep(1);
    }

    uint64_t min_gap = UINT64_MAX;

    printf("CELL %s: starts %d gaps", g_cell, n);

    for (int i = 1; i < n; i++)
    {
        uint64_t g = starts[i] - starts[i - 1];

        if (g < min_gap)
        {
            min_gap = g;
        }

        printf(" %llu", (unsigned long long)g);
    }

    printf(" connect fn ran %d\n", atomic_load(&g_connected));
    fflush(stdout);

    dial_end(server, &tid, lfd, fds, nfds);

    CHECK(n >= 3);
    CHECK(min_gap >= 550);
    CHECK(n <= 7);
    CHECK(atomic_load(&g_connected) == 0);

    alarm(0);
}

// The control: the peer's port has no listener, so every probe is refused.
// Ten times a listener is opened on it and the time to its first connection
// is taken: every one within 750 ms.
CTEST(dial, refusing_peer_is_found)
{
    if (cell_selected("refusing_peer_is_found") == false)
    {
        return;
    }

    cell_begin("dial.refusing_peer_is_found");

    uv_thread_t tid;
    vws_svr*    server = start_server_ex(8306, 8307, &tid, 0, false);

    long long delays[10];
    long long largest = -1;
    bool      all     = true;

    for (int i = 0; i < 10; i++)
    {
        // The rounds fall on different parts of the dial cycle
        vws_msleep(150 + 70 * i);

        int      lfd  = listen_on(8307, 16);
        uint64_t t_up = vws_now_ms();

        delays[i] = -1;

        while (vws_now_ms() - t_up < 3000)
        {
            struct pollfd p;
            p.fd      = lfd;
            p.events  = POLLIN;
            p.revents = 0;

            if (poll(&p, 1, 1) > 0 && (p.revents & POLLIN))
            {
                int afd = accept(lfd, NULL, NULL);

                if (afd >= 0)
                {
                    delays[i] = (long long)(vws_now_ms() - t_up);
                    close(afd);
                    break;
                }
            }
        }

        close(lfd);

        if (delays[i] < 0)
        {
            all = false;
        }

        if (delays[i] > largest)
        {
            largest = delays[i];
        }
    }

    printf("CELL %s: delays", g_cell);

    for (int i = 0; i < 10; i++)
    {
        printf(" %lld", delays[i]);
    }

    printf(" largest %lld\n", largest);
    fflush(stdout);

    dial_end(server, &tid, -1, NULL, 0);

    CHECK(all == true);

    for (int i = 0; i < 10; i++)
    {
        // 600 ms by design, plus 150 ms of margin for the host.
        CHECK(delays[i] <= 750);
    }

    alarm(0);
}

// The hand row: run by name only (see the head of the file)
static int hand_row(void)
{
    cell_begin("dial.hand_row");
    alarm(HAND_SECONDS + 30);

    char retries[32] = "?";
    FILE* f = fopen("/proc/sys/net/ipv4/tcp_syn_retries", "r");

    if (f != NULL)
    {
        if (fgets(retries, sizeof(retries), f) != NULL)
        {
            retries[strcspn(retries, "\n")] = '\0';
        }

        fclose(f);
    }

    int fds[64];
    int nfds = 0;
    int lfd  = fill_accept_queue(8297, fds, &nfds);

    uv_thread_t tid;
    vws_svr*    server = start_server_ex(8296, 8297, &tid, 0, true);

    wait_dial(atomic_load(&g_peer), false, 100);

    dial_request r = request_time(8296, HAND_SECONDS);
    dial_print(&r);

    printf("CELL %s: T %llu ms, tcp_syn_retries %s\n", g_cell,
           (unsigned long long)(r.t_rep - r.t_req), retries);
    fflush(stdout);

    CHECK(r.connected == true);

    dial_end(server, &tid, lfd, fds, nfds);

    alarm(0);

    return 0;
}

int main(int argc, const char* argv[])
{
    if (argc == 2 && strcmp(argv[1], "hand_row") == 0)
    {
        int rc = hand_row();
        vws_cleanup();

        return rc;
    }

    if (argc == 2)
    {
        g_only = argv[1];
        argc   = 1;
    }

    int rc = ctest_main(argc, argv);

    vws_cleanup();

    return rc;
}
