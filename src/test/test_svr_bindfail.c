// test_svr_bindfail.c -- a failed bind is reported by the server state.
//
// The cell holds a port with a raw listening socket, then runs a server on the
// same port. vws_tcp_svr_run() fails the bind and returns -1 at once, before
// the loop; the state must then be VS_FAILED (3), not VS_HALTED (2), the state
// of a server that has not been started. A caller that polls the state can
// so tell a failed start from one not yet made.
//
// Teardown is the library's own: run() made the worker pool before the bind,
// so the cell calls vws_tcp_svr_stop(), which takes its failed-start arm
// (joins the workers, leaves the state VS_HALTED, no wait), checks VS_HALTED,
// then frees the server. Watchdog alarm.
//
// The target test_svr_bindfail_leakcheck runs this program under valgrind
// (definite leaks are errors, exit code 9).

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"
#include "server.h"

#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

// server.c is the SUBJECT.
#include "../server.c"

static const int WATCHDOG_SECONDS = 30;

// The two states as literal numbers, as the header text names them
// (VS_HALTED == 2, VS_FAILED == 3).
#define ST_HALTED 2
#define ST_FAILED 3

// Hold a port: raw socket bound + listening on 127.0.0.1:<ephemeral>. An active
// LISTEN blocks a later uv_tcp_bind (even with libuv's default SO_REUSEADDR) with
// EADDRINUSE. Returns the fd; writes the chosen port to *port.
static int hold_port(int* port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;                        // ephemeral
    bind(fd, (struct sockaddr*)&a, sizeof(a));
    listen(fd, 1);
    socklen_t l = sizeof(a);
    getsockname(fd, (struct sockaddr*)&a, &l);
    *port = ntohs(a.sin_port);
    return fd;
}

CTEST(svr_bindfail, no_failure_state)
{
    alarm(WATCHDOG_SECONDS);

    int port = 0;
    int hold  = hold_port(&port);
    ASSERT_TRUE(hold >= 0);
    ASSERT_TRUE(port > 0);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);

    // The state of a server that has not been started.
    uint8_t s0 = vws_tcp_svr_state(s);
    ASSERT_EQUAL(ST_HALTED, s0);

    // The port is held, so the bind fails: run returns -1 at once, before
    // the loop.
    int rc = vws_tcp_svr_run(s, "127.0.0.1", port);
    ASSERT_EQUAL(-1, rc);

    // The state after the failed bind is VS_FAILED, not the VS_HALTED of a
    // server that has not been started.
    uint8_t s1 = vws_tcp_svr_state(s);
    ASSERT_EQUAL(ST_FAILED, s1);

    // Teardown: stop takes its failed-start arm (joins the workers, leaves
    // VS_HALTED), then the server is freed.
    vws_tcp_svr_stop(s);
    ASSERT_EQUAL(ST_HALTED, vws_tcp_svr_state(s));
    vws_tcp_svr_free(s);
    close(hold);

    alarm(0);
}

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
