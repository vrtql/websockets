// test_svr_peer_dial_order.c -- the result of a peer dial stored by a worker
// is not replaced by the loop thread's sweep.
//
// WHAT: the loop thread queues a dial request for an outgoing peer and marks
// the peer PENDING. A worker takes the request, runs the dial, and stores the
// result: CLOSED when the dial failed, RECONNECTED when it returned a socket.
// That stored result must be the one the next sweep sees: a failed dial is
// queued again, a returned socket is adopted.
//
// HOW: the loop thread is held once, right after it has queued the dial
// request (in the unlock of the requests queue that follows the push), until
// the connect stub has returned and the worker has had a short grace to store
// its result. Then the loop thread goes on.
//
// The hold is a --wrap on uv_mutex_unlock in this program only. It passes
// every call straight through unless a cell has armed it, and it fires only
// on the server's requests mutex when the queue holds exactly one request
// (the dial request; no client connects in these cells). It fires at most
// once per arming.
//
// LIMITS: the wrap is linked into every cell of this program and passes
// through unless armed. The grace after the stub returns is a time (20 ms),
// so a regression is caught with high probability, not with certainty.
//
// CELLS (suite peer_dial_order):
//   failed_result_is_kept     armed; the stub fails; the peer must be dialed
//                             again (stub called at least 3 times).
//   connected_result_is_kept  armed; the stub returns a connected socket; the
//                             peer must become CONNECTED with one dial.
//   unarmed_failed_dial_redials  not armed; the stub fails; the peer is
//                             dialed again and the wrap never fired.
// A cell that cannot open its window (no shot, the wrap did not finish, or
// the stub had not returned when the hold ended) fails with "window not
// opened", which is not the same as the result check failing.
//
// The peer's address is the server's own port: before the stub runs, the
// worker probes the address with a plain connect, which the server's listen
// backlog answers while the loop thread is held.
//
// SELF-BOUNDING: every cell arms a watchdog alarm; every wait has a deadline;
// the server is stopped and joined before any assert.
//
// PORT: 10213 (VWS_TEST_PORT overrides).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>
#include <time.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "server.h"

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"

static cstr host = "127.0.0.1";
static int  port = 10213;

//------------------------------------------------------------------------
// The wrap
//------------------------------------------------------------------------

static vws_tcp_svr* _Atomic g_server = NULL;
static atomic_int g_armed     = 0;
static atomic_int g_shots     = 0;
static atomic_int g_stub_seen = 0;
static atomic_int g_stub_done = 0;
static atomic_int g_wrap_done = 0;

extern void __real_uv_mutex_unlock(uv_mutex_t* m);

void __wrap_uv_mutex_unlock(uv_mutex_t* m)
{
    vws_tcp_svr* s = atomic_load(&g_server);

    // Pass-through: not armed, no server, or not the requests mutex
    if (atomic_load(&g_armed) == 0 || s == NULL || m != &s->requests.mutex)
    {
        __real_uv_mutex_unlock(m);
        return;
    }

    // The caller holds the requests mutex: the size is stable here
    if (s->requests.size != 1)
    {
        __real_uv_mutex_unlock(m);
        return;
    }

    // The loop thread's push of the dial request. Take the one shot.
    if (atomic_exchange(&g_armed, 0) == 0)
    {
        __real_uv_mutex_unlock(m);
        return;
    }

    __real_uv_mutex_unlock(m);
    atomic_fetch_add(&g_shots, 1);

    // Hold the loop thread until the stub has returned (bounded 2 s)
    for (int i = 0; i < 2000; i++)
    {
        if (atomic_load(&g_stub_done) >= 1)
        {
            atomic_store(&g_stub_seen, 1);

            // Grace for the worker's store of the dial result
            vws_msleep(20);
            break;
        }

        vws_msleep(1);
    }

    atomic_store(&g_wrap_done, 1);
}

//------------------------------------------------------------------------
// Fixture
//------------------------------------------------------------------------

typedef enum
{
    STUB_FAIL,       // the dial fails
    STUB_CONNECT     // the dial returns a socket connected to the server
} stub_mode_t;

static stub_mode_t     g_mode    = STUB_FAIL;
static atomic_int      g_add_req = 0;
static vws_peer* _Atomic g_peer  = NULL;

// Worker thread: the dial of the outgoing peer
static vws_sockfd_t stub_connect(vws_peer* p, void* x)
{
    (void)p;
    (void)x;

    vws_sockfd_t fd = VWS_INVALID_SOCKET;

    if (g_mode == STUB_CONNECT)
    {
        int s = socket(AF_INET, SOCK_STREAM, 0);

        if (s >= 0)
        {
            struct sockaddr_in a;
            memset(&a, 0, sizeof(a));
            a.sin_family      = AF_INET;
            a.sin_port        = htons((uint16_t)port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

            if (connect(s, (struct sockaddr*)&a, sizeof(a)) == 0)
            {
                fd = s;
            }
            else
            {
                close(s);
            }
        }
    }

    atomic_fetch_add(&g_stub_done, 1);

    return fd;
}

// Loop thread: add the peer when the cell asks (peer_add belongs on the
// loop thread once the server runs)
static void on_loop(void* data)
{
    vws_tcp_svr* s = (vws_tcp_svr*)data;

    if (atomic_exchange(&g_add_req, 0) == 1)
    {
        atomic_store(&g_peer, vws_tcp_svr_peer_add(s, host, port,
                                                   stub_connect, NULL));
    }
}

static void server_thread(void* arg)
{
    vws_svr* server = (vws_svr*)arg;

    vws_svr_run(server, host, port);
    vws_cleanup();
}

static bool wait_at_least(atomic_int* v, int want, int deadline_ms)
{
    uint64_t start = vws_now_ms();

    while ((vws_now_ms() - start) < (uint64_t)deadline_ms)
    {
        if (atomic_load(v) >= want)
        {
            return true;
        }

        vws_msleep(1);
    }

    return false;
}

static bool wait_peer_state(vws_peer* peer, int want, int deadline_ms)
{
    uint64_t start = vws_now_ms();

    while ((vws_now_ms() - start) < (uint64_t)deadline_ms)
    {
        if ((int)peer->state == want)
        {
            return true;
        }

        vws_msleep(1);
    }

    return false;
}

typedef struct
{
    cstr setup_failed;     // NULL when the scene was set
    bool shot;             // g_shots reached 1 within 2 s of the add
    bool wrap_done;        // the hold ended within 3 s
    bool stub_seen;        // the stub had returned when the hold ended
    bool redialed;         // the stub ran at least 3 times within 3 s
    bool closed;           // the peer was seen CLOSED
    bool connected;        // the peer was seen CONNECTED
    int  stub_at_connected;
    int  shots_end;
    int  stub_end;
} scene_t;

static void run_scene(stub_mode_t mode, bool armed, scene_t* o)
{
    memset(o, 0, sizeof(*o));
    o->stub_at_connected = -1;

    g_mode = mode;
    atomic_store(&g_armed, 0);
    atomic_store(&g_shots, 0);
    atomic_store(&g_stub_seen, 0);
    atomic_store(&g_stub_done, 0);
    atomic_store(&g_wrap_done, 0);
    atomic_store(&g_add_req, 0);
    atomic_store(&g_peer, NULL);

    vws_svr* a = vws_svr_new(3, 0, 0);
    ((vws_tcp_svr*)a)->loop_cb = on_loop;

    uv_thread_t tid;
    uv_thread_create(&tid, server_thread, a);

    //> Server up (bounded 5 s)

    bool up = false;

    for (int i = 0; i < 500 && up == false; i++)
    {
        up = vws_tcp_svr_is_running((vws_tcp_svr*)a);

        if (up == false)
        {
            vws_msleep(10);
        }
    }

    if (up == false)
    {
        o->setup_failed = "the server did not start";
        goto done;
    }

    //> Arm, then add the peer on the loop thread

    atomic_store(&g_server, (vws_tcp_svr*)a);

    if (armed == true)
    {
        atomic_store(&g_armed, 1);
    }

    atomic_store(&g_add_req, 1);
    uv_async_send(((vws_tcp_svr*)a)->wakeup);

    vws_peer* peer = NULL;

    for (int i = 0; i < 200 && peer == NULL; i++)
    {
        peer = atomic_load(&g_peer);

        if (peer == NULL)
        {
            vws_msleep(10);
        }
    }

    if (peer == NULL)
    {
        o->setup_failed = "the peer was not added";
        goto done;
    }

    //> Observe

    if (armed == true)
    {
        o->shot      = wait_at_least(&g_shots, 1, 2000);
        o->wrap_done = o->shot && wait_at_least(&g_wrap_done, 1, 3000);
        o->stub_seen = o->wrap_done && (atomic_load(&g_stub_seen) == 1);
    }

    if (mode == STUB_FAIL)
    {
        o->redialed = wait_at_least(&g_stub_done, 3, 3000);
        o->closed   = wait_peer_state(peer, VWS_PEER_CLOSED, 1000);
    }
    else
    {
        o->connected = wait_peer_state(peer, VWS_PEER_CONNECTED, 2000);

        if (o->connected == true)
        {
            o->stub_at_connected = atomic_load(&g_stub_done);
        }
    }

    o->shots_end = atomic_load(&g_shots);
    o->stub_end  = atomic_load(&g_stub_done);

done:

    atomic_store(&g_armed, 0);

    vws_tcp_svr_stop((vws_tcp_svr*)a);
    uv_thread_join(&tid);

    atomic_store(&g_server, NULL);
    vws_svr_free(a);
}

static void report(cstr cell, scene_t* o)
{
    printf( "RESULT %s setup=%s shot=%d wrap_done=%d stub_seen=%d "
            "redialed=%d closed=%d connected=%d stub_at_connected=%d "
            "shots_end=%d stub_end=%d\n",
            cell, o->setup_failed ? o->setup_failed : "ok",
            o->shot, o->wrap_done, o->stub_seen, o->redialed, o->closed,
            o->connected, o->stub_at_connected, o->shots_end, o->stub_end );
}

// A window that did not open is reported as such, not as a result failure
static void window_check(scene_t* o)
{
    if (o->shot == false || o->wrap_done == false || o->stub_seen == false)
    {
        printf( "window not opened: shot=%d wrap_done=%d stub_seen=%d\n",
                o->shot, o->wrap_done, o->stub_seen );
        ASSERT_FAIL();
    }
}

//------------------------------------------------------------------------
// Cells
//------------------------------------------------------------------------

CTEST(peer_dial_order, failed_result_is_kept)
{
    alarm(60);

    scene_t o;
    run_scene(STUB_FAIL, true, &o);
    report("failed_result_is_kept", &o);

    ASSERT_NULL(o.setup_failed);
    window_check(&o);

    ASSERT_TRUE(o.redialed);            // the failed dial was queued again
    ASSERT_TRUE(o.closed);
    ASSERT_EQUAL(1, o.shots_end);

    alarm(0);
}

CTEST(peer_dial_order, connected_result_is_kept)
{
    alarm(60);

    scene_t o;
    run_scene(STUB_CONNECT, true, &o);
    report("connected_result_is_kept", &o);

    ASSERT_NULL(o.setup_failed);
    window_check(&o);

    ASSERT_TRUE(o.connected);           // the returned socket was adopted
    ASSERT_EQUAL(1, o.stub_at_connected);
    ASSERT_EQUAL(1, o.shots_end);

    alarm(0);
}

CTEST(peer_dial_order, unarmed_failed_dial_redials)
{
    alarm(60);

    scene_t o;
    run_scene(STUB_FAIL, false, &o);
    report("unarmed_failed_dial_redials", &o);

    ASSERT_NULL(o.setup_failed);
    ASSERT_TRUE(o.redialed);
    ASSERT_TRUE(o.closed);
    ASSERT_EQUAL(0, o.shots_end);

    alarm(0);
}

int main(int argc, const char* argv[])
{
    cstr p = getenv("VWS_TEST_PORT");

    if (p != NULL)
    {
        port = atoi(p);
    }

    if (port <= 0)
    {
        fprintf(stderr, "Invalid port %s\n", p);
        return 2;
    }

    return ctest_main(argc, argv);
}
