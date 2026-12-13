// test_connect_timeout.c — Connect with a time limit:
// vws_socket_connect_timeout() and vws_connect_timeout().
//
// The limit covers the TCP connect, the TLS handshake and the WebSocket
// upgrade. When it passes, the call returns false with vws.e.code ==
// VE_TIMEOUT. 0 or less means no limit (the same as vws_socket_connect /
// vws_connect, which are unchanged).
//
// Loopback only. A "full-backlog listener" is a socket listening with
// backlog 0 that never accepts; it is filled with non-blocking connects until
// one more connect (the probe) stays in progress for 200 ms. A connect to it
// then waits for the SYN retries (minutes).
//
// Cells:
//   char_old         characterisation, old API: vws_socket_connect to a
//                    full-backlog listener is still blocked after 3 s (in a
//                    child process, killed after). Holds on the base tree
//                    (f9c1d42496) and on this change.
//   red_tcp          500 ms to a full-backlog listener: VE_TIMEOUT in
//                    [450, 1500] ms.
//   red_tls          ssl, 500 ms to a listener that accepts and never sends:
//                    VE_TIMEOUT in [450, 1500] ms (< 2000; the old path waits
//                    the 10 s socket timeout).
//   red_upgrade      vws_connect_timeout 500 ms to a listener that accepts,
//                    reads and never answers: VE_TIMEOUT in [450, 1500] ms;
//                    c->base.timeout is 10000 before and after.
//   red_upgrade_inf  the same with c->base.timeout = -1 (no limit): VE_TIMEOUT
//                    in the bound, and -1 after.
//   ok_ws            vws_connect_timeout 2000 ms to an in-process ws echo
//                    server: connected, a message round trip, timeout field
//                    unchanged.
//   ok_wss           vws_socket_connect_timeout ssl 2000 ms to the
//                    ssl_test_util TLS listener: true.
//   ok_zero_neg      vws_connect_timeout with 0 and with -5: connect as
//                    vws_connect (true).
//   refused          2000 ms to a closed loopback port: false at once
//                    (< 200 ms), VE_SYS "Connection failed", not VE_TIMEOUT.
//   bad_host         "no-such-host.invalid", 2000 ms: false, VE_SYS, not
//                    VE_TIMEOUT. The lookup is a stub (--wrap=getaddrinfo)
//                    that refuses this one name, so no name server is asked.
//                    The library reports "getaddrinfo() failed" once; without
//                    it a failed lookup looks like a failed connect.
//
// Not covered here: the per-address split (attempt i gets time left /
// addresses left) needs a name with two addresses, one black-holed; it is
// proven by source review. The Windows branch is not compiled on this host.
//
// Build with -DCT_OLD_ONLY to compile only char_old (for the base tree, which
// has no *_connect_timeout functions).
//
// Not linked with -Wl,--wrap=poll: the timed path uses poll.
//
// SELF-BOUNDING: a 60 s alarm (SIGALRM handler: write + _Exit(99)) for the
// whole binary; every cell has its own time limit (the connect limit, or a
// socket timeout, or the 3 s wait of char_old). Under valgrind, use
// --child-silent-after-fork=yes (the char_old child is killed).

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "vws.h"
#include "socket.h"
#include "websocket.h"
#include "message.h"

#ifndef CT_OLD_ONLY
#include "ssl_test_util.h"
#include "util/mongoose.h"
#endif

#define CTEST_MAIN
#include "ctest.h"

static const int WATCHDOG_SECONDS = 60;

// The name that does not resolve. Its lookup is answered here and counted;
// every other lookup goes to the C library.
#define BAD_HOST "no-such-host.invalid"

static atomic_int bad_host_lookups = 0;

// The reports of a failed lookup. vws.e keeps only the last error, and that is
// "Connection failed" for a failed lookup and a failed connect alike, so the
// cell counts the reports as they come.
static vws_error_process_cb process_error_before = NULL;
static int lookup_errors = 0;

static int count_lookup_errors(int code, cstr message)
{
    if (code == VE_SYS && strcmp(message, "getaddrinfo() failed") == 0)
    {
        lookup_errors++;
    }

    return process_error_before(code, message);
}

int __real_getaddrinfo( const char* node, const char* service,
                        const struct addrinfo* hints, struct addrinfo** res );

int __wrap_getaddrinfo( const char* node, const char* service,
                        const struct addrinfo* hints, struct addrinfo** res )
{
    if (node != NULL && strcmp(node, BAD_HOST) == 0)
    {
        bad_host_lookups++;
        return EAI_NONAME;
    }

    return __real_getaddrinfo(node, service, hints, res);
}

//------------------------------------------------------------------------------
// Helpers
//------------------------------------------------------------------------------

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

// A listening socket on 127.0.0.1, ephemeral port. Returns the fd, port out.
static int listen_loopback(int backlog, int* port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
    {
        return -1;
    }

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;

    socklen_t len = sizeof(a);

    if ( bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 ||
         listen(fd, backlog) != 0 ||
         getsockname(fd, (struct sockaddr*)&a, &len) != 0 )
    {
        close(fd);
        return -1;
    }

    *port = ntohs(a.sin_port);

    return fd;
}

// Full-backlog listener: listen(fd, 0), never accept, filled with
// non-blocking connects until a probe connect is still in progress after
// 200 ms.
#define FULL_MAX_FILLERS 64

typedef struct
{
    int listenfd;
    int port;
    int fillers[FULL_MAX_FILLERS];
    int nfillers;
} full_backlog;

static void full_backlog_close(full_backlog* f)
{
    for (int i = 0; i < f->nfillers; i++)
    {
        close(f->fillers[i]);
    }

    f->nfillers = 0;

    if (f->listenfd >= 0)
    {
        close(f->listenfd);
        f->listenfd = -1;
    }
}

// Returns true when the backlog is full (a probe stayed in progress for
// 200 ms). False is a SETUP error, not a result.
static bool full_backlog_open(full_backlog* f)
{
    memset(f, 0, sizeof(*f));
    f->listenfd = listen_loopback(0, &f->port);

    if (f->listenfd < 0)
    {
        return false;
    }

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = htons((uint16_t)f->port);

    while (f->nfillers < FULL_MAX_FILLERS)
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);

        if (fd < 0)
        {
            break;
        }

        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        f->fillers[f->nfillers++] = fd;

        if (connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0)
        {
            continue; // Accepted into the queue
        }

        if (errno != EINPROGRESS)
        {
            break;
        }

        struct pollfd p = { .fd = fd, .events = POLLOUT, .revents = 0 };

        if (poll(&p, 1, 200) == 0)
        {
            return true; // The probe is still in progress: the queue is full
        }
    }

    fprintf(stderr, "SETUP: backlog did not fill after %d connects\n",
            f->nfillers);
    full_backlog_close(f);

    return false;
}

#ifndef CT_OLD_ONLY

// A free loopback port with nothing listening (bind, read the port, close).
static int closed_port(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
    {
        return -1;
    }

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;

    socklen_t len = sizeof(a);
    int port      = -1;

    if ( bind(fd, (struct sockaddr*)&a, sizeof(a)) == 0 &&
         getsockname(fd, (struct sockaddr*)&a, &len) == 0 )
    {
        port = ntohs(a.sin_port);
    }

    close(fd);

    return port;
}

// Silent server: accepts connections on its own thread and reads what they
// send, never writing a byte. Accepted fds are held until stop.
#define SILENT_MAX_CNX 16

typedef struct
{
    int        listenfd;
    int        port;
    int        cnx[SILENT_MAX_CNX];
    int        ncnx;
    atomic_int stop;
    atomic_long rx;
    pthread_t  tid;
} silent_server;

static void* silent_thread(void* arg)
{
    silent_server* s = (silent_server*)arg;

    while (s->stop == 0)
    {
        struct pollfd p[1 + SILENT_MAX_CNX];
        int n = 0;

        p[n].fd = s->listenfd; p[n].events = POLLIN; p[n].revents = 0; n++;

        for (int i = 0; i < s->ncnx; i++)
        {
            p[n].fd = s->cnx[i]; p[n].events = POLLIN; p[n].revents = 0; n++;
        }

        if (poll(p, (nfds_t)n, 50) <= 0)
        {
            continue;
        }

        if ((p[0].revents & POLLIN) && s->ncnx < SILENT_MAX_CNX)
        {
            int fd = accept(s->listenfd, NULL, NULL);

            if (fd >= 0)
            {
                s->cnx[s->ncnx++] = fd;
            }
        }

        for (int i = 1; i < n; i++)
        {
            if (p[i].revents & (POLLIN | POLLHUP | POLLERR))
            {
                char buf[4096];
                ssize_t r = recv(p[i].fd, buf, sizeof(buf), 0);

                if (r > 0)
                {
                    s->rx += r;
                }
            }
        }
    }

    return NULL;
}

static bool silent_start(silent_server* s)
{
    memset(s, 0, sizeof(*s));
    s->listenfd = listen_loopback(16, &s->port);

    if (s->listenfd < 0)
    {
        return false;
    }

    return pthread_create(&s->tid, NULL, silent_thread, s) == 0;
}

static void silent_stop(silent_server* s)
{
    s->stop = 1;
    pthread_join(s->tid, NULL);

    for (int i = 0; i < s->ncnx; i++)
    {
        close(s->cnx[i]);
    }

    close(s->listenfd);
}

// In-process mongoose ws echo server on an ephemeral port (path /websocket).
typedef struct
{
    atomic_int stop;
    atomic_int running;
    int        port;
    pthread_t  tid;
} ws_server;

static void ws_server_fn( struct mg_connection* c, int ev, void* ev_data,
                          void* udata )
{
    (void)udata;

    if (ev == MG_EV_HTTP_MSG)
    {
        struct mg_http_message* hm = (struct mg_http_message*)ev_data;

        if (mg_http_match_uri(hm, "/websocket"))
        {
            mg_ws_upgrade(c, hm, NULL);
        }
    }
    else if (ev == MG_EV_WS_MSG)
    {
        struct mg_ws_message* wm = (struct mg_ws_message*)ev_data;
        mg_ws_send(c, wm->data.ptr, wm->data.len, WEBSOCKET_OP_TEXT);
    }
}

static void* ws_server_thread(void* arg)
{
    ws_server* s = (ws_server*)arg;

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);

    struct mg_connection* l =
        mg_http_listen(&mgr, "ws://127.0.0.1:0", ws_server_fn, s);

    if (l == NULL)
    {
        s->running = -1;
        mg_mgr_free(&mgr);
        return NULL;
    }

    s->port    = ntohs(l->loc.port);
    s->running = 1;

    while (s->stop == 0)
    {
        mg_mgr_poll(&mgr, 50);
    }

    mg_mgr_free(&mgr);

    return NULL;
}

static bool ws_server_start(ws_server* s)
{
    memset(s, 0, sizeof(*s));

    if (pthread_create(&s->tid, NULL, ws_server_thread, s) != 0)
    {
        return false;
    }

    for (int i = 0; i < 250 && s->running == 0; i++)
    {
        vws_msleep(20);
    }

    return s->running == 1;
}

static void ws_server_stop(ws_server* s)
{
    s->stop = 1;
    pthread_join(s->tid, NULL);
}

#endif // CT_OLD_ONLY

//------------------------------------------------------------------------------
// 1. Characterisation: the old API has no limit (both trees)
//------------------------------------------------------------------------------

CTEST(connect_timeout, char_old)
{
    full_backlog f;
    ASSERT_TRUE(full_backlog_open(&f)); // false = SETUP error

    pid_t pid = fork();
    ASSERT_TRUE(pid >= 0);

    if (pid == 0)
    {
        vws_socket* s = vws_socket_new();
        vws_socket_connect(s, "127.0.0.1", f.port, false);
        _exit(0); // Returned: the old connect was not blocked
    }

    // Wait 3 s; the child must not exit.
    uint64_t start  = now_ms();
    bool     exited = false;
    int      status = 0;

    while (now_ms() - start < 3000)
    {
        if (waitpid(pid, &status, WNOHANG) == pid)
        {
            exited = true;
            break;
        }

        vws_msleep(50);
    }

    if (exited == false)
    {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }

    full_backlog_close(&f);

    printf("  char_old: child %s after %llu ms\n",
           exited ? "EXITED" : "still blocked, killed",
           (unsigned long long)(now_ms() - start));

    ASSERT_FALSE(exited);
}

#ifndef CT_OLD_ONLY

//------------------------------------------------------------------------------
// 2-5. The limit is kept: TCP connect, TLS handshake, WebSocket upgrade
//------------------------------------------------------------------------------

CTEST(connect_timeout, red_tcp)
{
    full_backlog f;
    ASSERT_TRUE(full_backlog_open(&f)); // false = SETUP error

    vws_socket* s = vws_socket_new();

    uint64_t start = now_ms();
    bool ok = vws_socket_connect_timeout(s, "127.0.0.1", f.port, false, 500);
    uint64_t elapsed = now_ms() - start;
    uint64_t code    = vws.e.code;

    vws_socket_free(s);
    full_backlog_close(&f);

    printf("  red_tcp: ok=%d code=%llu elapsed=%llu ms\n", ok,
           (unsigned long long)code, (unsigned long long)elapsed);

    ASSERT_FALSE(ok);
    ASSERT_TRUE(code == VE_TIMEOUT);
    ASSERT_TRUE(elapsed >= 450 && elapsed <= 1500);
}

CTEST(connect_timeout, red_tls)
{
    silent_server srv;
    ASSERT_TRUE(silent_start(&srv));

    vws_socket* s = vws_socket_new();

    uint64_t start = now_ms();
    bool ok = vws_socket_connect_timeout(s, "127.0.0.1", srv.port, true, 500);
    uint64_t elapsed = now_ms() - start;
    uint64_t code    = vws.e.code;

    vws_socket_free(s);
    silent_stop(&srv);

    printf("  red_tls: ok=%d code=%llu elapsed=%llu ms\n", ok,
           (unsigned long long)code, (unsigned long long)elapsed);

    ASSERT_FALSE(ok);
    ASSERT_TRUE(code == VE_TIMEOUT);
    ASSERT_TRUE(elapsed >= 450 && elapsed <= 1500);
    ASSERT_TRUE(elapsed < 2000);
}

CTEST(connect_timeout, red_upgrade)
{
    silent_server srv;
    ASSERT_TRUE(silent_start(&srv));

    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", srv.port);

    vws_cnx* c = vws_cnx_new();
    ASSERT_TRUE(c != NULL);

    int before = c->base.timeout;

    uint64_t start = now_ms();
    bool ok = vws_connect_timeout(c, uri, 500);
    uint64_t elapsed = now_ms() - start;
    uint64_t code    = vws.e.code;
    int      after   = c->base.timeout;

    vws_cnx_free(c);
    silent_stop(&srv);

    printf("  red_upgrade: ok=%d code=%llu elapsed=%llu ms timeout %d -> %d\n",
           ok, (unsigned long long)code, (unsigned long long)elapsed, before,
           after);

    ASSERT_EQUAL(10000, before);
    ASSERT_FALSE(ok);
    ASSERT_TRUE(code == VE_TIMEOUT);
    ASSERT_TRUE(elapsed >= 450 && elapsed <= 1500);
    ASSERT_EQUAL(before, after);
}

CTEST(connect_timeout, red_upgrade_inf)
{
    silent_server srv;
    ASSERT_TRUE(silent_start(&srv));

    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/", srv.port);

    vws_cnx* c = vws_cnx_new();
    ASSERT_TRUE(c != NULL);

    // -1 = no limit. Set directly: vws_socket_set_timeout fails before
    // connect.
    c->base.timeout = -1;

    uint64_t start = now_ms();
    bool ok = vws_connect_timeout(c, uri, 500);
    uint64_t elapsed = now_ms() - start;
    uint64_t code    = vws.e.code;
    int      after   = c->base.timeout;

    vws_cnx_free(c);
    silent_stop(&srv);

    printf("  red_upgrade_inf: ok=%d code=%llu elapsed=%llu ms timeout -> %d\n",
           ok, (unsigned long long)code, (unsigned long long)elapsed, after);

    ASSERT_FALSE(ok);
    ASSERT_TRUE(code == VE_TIMEOUT);
    ASSERT_TRUE(elapsed >= 450 && elapsed <= 1500);
    ASSERT_EQUAL(-1, after);
}

//------------------------------------------------------------------------------
// 6-10. Controls
//------------------------------------------------------------------------------

CTEST(connect_timeout, ok_ws)
{
    ws_server srv;
    ASSERT_TRUE(ws_server_start(&srv));

    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/websocket", srv.port);

    vws_cnx* c = vws_cnx_new();
    ASSERT_TRUE(c != NULL);

    int before = c->base.timeout;

    bool ok        = vws_connect_timeout(c, uri, 2000);
    bool connected = ok && vws_cnx_is_connected(c);
    int  after     = c->base.timeout;

    // Round trip
    bool echoed = false;

    if (connected && vws_msg_send_text(c, "ping-7b8a") > 0)
    {
        vws_msg* m = vws_msg_recv(c);

        if (m != NULL)
        {
            echoed = (m->data->size == 9) &&
                     (memcmp(m->data->data, "ping-7b8a", 9) == 0);
            vws_msg_free(m);
        }
    }

    vws_disconnect(c);
    vws_cnx_free(c);
    ws_server_stop(&srv);

    printf("  ok_ws: ok=%d connected=%d echoed=%d timeout %d -> %d\n", ok,
           connected, echoed, before, after);

    ASSERT_TRUE(ok);
    ASSERT_TRUE(connected);
    ASSERT_TRUE(echoed);
    ASSERT_EQUAL(before, after);
}

CTEST(connect_timeout, ok_wss)
{
    tls_server srv;
    memset(&srv, 0, sizeof(srv));
    ASSERT_TRUE(tls_server_start(&srv));

    // Prime the process-global vws_ssl_ctx and trust the localhost test cert
    // (as test_socket_ssl.c does).
    if (vws_ssl_ctx == NULL)
    {
        vws_socket probe;
        vws_socket_ctor(&probe);
        probe.timeout = 1000;
        vws_socket_connect(&probe, "localhost", srv.port, true);
        vws_socket_close(&probe);
        vws_buffer_free(probe.buffer);
    }

    ASSERT_TRUE(vws_ssl_ctx != NULL);
    ASSERT_TRUE(ssl_test_trust_localhost(vws_ssl_ctx));

    vws_socket* s = vws_socket_new();

    uint64_t start = now_ms();
    bool ok = vws_socket_connect_timeout(s, "localhost", srv.port, true, 2000);
    uint64_t elapsed = now_ms() - start;
    uint64_t code    = vws.e.code;

    vws_socket_free(s);
    tls_server_stop(&srv);

    printf("  ok_wss: ok=%d code=%llu elapsed=%llu ms\n", ok,
           (unsigned long long)code, (unsigned long long)elapsed);

    ASSERT_TRUE(ok);
}

CTEST(connect_timeout, ok_zero_neg)
{
    ws_server srv;
    ASSERT_TRUE(ws_server_start(&srv));

    char uri[64];
    snprintf(uri, sizeof(uri), "ws://127.0.0.1:%d/websocket", srv.port);

    vws_cnx* c0 = vws_cnx_new();
    ASSERT_TRUE(c0 != NULL);
    bool ok0 = vws_connect_timeout(c0, uri, 0);
    bool cn0 = ok0 && vws_cnx_is_connected(c0);
    vws_disconnect(c0);
    vws_cnx_free(c0);

    vws_cnx* c5 = vws_cnx_new();
    ASSERT_TRUE(c5 != NULL);
    bool ok5 = vws_connect_timeout(c5, uri, -5);
    bool cn5 = ok5 && vws_cnx_is_connected(c5);
    vws_disconnect(c5);
    vws_cnx_free(c5);

    ws_server_stop(&srv);

    printf("  ok_zero_neg: 0 -> ok=%d connected=%d; -5 -> ok=%d connected=%d\n",
           ok0, cn0, ok5, cn5);

    ASSERT_TRUE(ok0);
    ASSERT_TRUE(cn0);
    ASSERT_TRUE(ok5);
    ASSERT_TRUE(cn5);
}

CTEST(connect_timeout, refused)
{
    int port = closed_port();
    ASSERT_TRUE(port > 0);

    vws_socket* s = vws_socket_new();

    uint64_t start = now_ms();
    bool ok = vws_socket_connect_timeout(s, "127.0.0.1", port, false, 2000);
    uint64_t elapsed = now_ms() - start;
    uint64_t code    = vws.e.code;

    char text[128] = "";

    if (vws.e.text != NULL)
    {
        snprintf(text, sizeof(text), "%s", vws.e.text);
    }

    vws_socket_free(s);

    printf("  refused: ok=%d code=%llu text='%s' elapsed=%llu ms\n", ok,
           (unsigned long long)code, text, (unsigned long long)elapsed);

    ASSERT_FALSE(ok);
    ASSERT_TRUE(elapsed < 200);
    ASSERT_TRUE(code == VE_SYS);
    ASSERT_STR("Connection failed", text);
}

CTEST(connect_timeout, bad_host)
{
    vws_socket* s = vws_socket_new();

    bad_host_lookups     = 0;
    lookup_errors        = 0;
    process_error_before = vws.process_error;
    vws.process_error    = count_lookup_errors;

    uint64_t start = now_ms();
    bool ok = vws_socket_connect_timeout(s, BAD_HOST, 80, false, 2000);
    uint64_t elapsed = now_ms() - start;
    uint64_t code    = vws.e.code;

    vws.process_error = process_error_before;

    vws_socket_free(s);

    printf("  bad_host: ok=%d code=%llu elapsed=%llu ms lookups=%d "
           "lookup errors=%d\n", ok, (unsigned long long)code,
           (unsigned long long)elapsed, (int)bad_host_lookups, lookup_errors);

    ASSERT_EQUAL(1, bad_host_lookups);   // the library's lookup met the stub
    ASSERT_EQUAL(1, lookup_errors);      // and its refusal was not ignored
    ASSERT_FALSE(ok);
    ASSERT_TRUE(code == VE_SYS);
    ASSERT_TRUE(code != VE_TIMEOUT);
}

#endif // CT_OLD_ONLY

//------------------------------------------------------------------------------
// Watchdog + main
//------------------------------------------------------------------------------

// SIGALRM handler: async-signal-safe only (write + _Exit). No thread is left
// running at exit, so valgrind sees no watchdog stack.
static void watchdog_alarm(int sig)
{
    (void)sig;
    static const char msg[] =
        "test_connect_timeout: watchdog deadline exceeded\n";
    ssize_t r = write(2, msg, sizeof(msg) - 1);
    (void)r;
    _Exit(99);
}

int main(int argc, const char* argv[])
{
    signal(SIGPIPE, SIG_IGN);

    // A pending alarm is not inherited by fork(); the char_old child is
    // killed by the parent.
    signal(SIGALRM, watchdog_alarm);
    alarm((unsigned int)WATCHDOG_SECONDS);

    return ctest_main(argc, argv);
}
