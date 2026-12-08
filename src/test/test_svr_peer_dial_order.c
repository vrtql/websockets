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
//   failed_dial_is_paced      not armed; the stub fails at once; the calls
//                             are at least 190 ms apart (a pause of at least
//                             200 ms before a re-dial).
//   failed_adoption_is_paced  not armed; the stub returns a descriptor number
//                             that is not open (no adoption); the calls are
//                             at least 350 ms apart.
//   lost_peer_dialled_at_once not armed; a peer connected for 2000 ms and
//                             then lost is dialled again within 1000 ms.
//   clock_back_still_dials    not armed; vws_now_ms replaced, stepped back
//                             60000 ms during a pause and while a dial is
//                             out; the next dial still comes.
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
// PORT: 10213 (VWS_TEST_PORT overrides); lost_peer_dialled_at_once also
// listens on the port after it (10214).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>
#include <time.h>
#include <poll.h>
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

//------------------------------------------------------------------------
// The pause before a re-dial (cells A, D, E, F)
//------------------------------------------------------------------------
//
// These cells time the calls of the connect stub with the REAL clock
// (real_ms, CLOCK_MONOTONIC), never vws_now_ms: clock_back_still_dials
// replaces vws_now_ms. Every wait and deadline of these cells is on the
// real clock too (wait_real, wait_real_state); the helpers above count
// with vws_now_ms.

static uint64_t real_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool wait_real(atomic_int* v, int want, int deadline_ms)
{
    uint64_t start = real_ms();

    while ((real_ms() - start) < (uint64_t)deadline_ms)
    {
        if (atomic_load(v) >= want)
        {
            return true;
        }

        vws_msleep(1);
    }

    return atomic_load(v) >= want;
}

static bool wait_real_state(vws_peer* peer, int want, int deadline_ms)
{
    uint64_t start = real_ms();

    while ((real_ms() - start) < (uint64_t)deadline_ms)
    {
        if ((int)peer->state == want)
        {
            return true;
        }

        vws_msleep(1);
    }

    return false;
}

// The time of each stub call (real clock), taken as the stub is entered;
// calls past STAMP_CAP are counted, not stamped. g_stamped grows after the
// stamp is stored, so g_stamps[i] is set once g_stamped > i.
#define STAMP_CAP 1024

static _Atomic uint64_t g_stamps[STAMP_CAP];
static atomic_int       g_stamp_n = 0;
static atomic_int       g_stamped = 0;

typedef enum
{
    PACE_FAIL,         // the dial fails at once
    PACE_FAIL_STEP,    // fails at once; the first call steps the clock back
    PACE_LISTEN,       // connects to the cell's own listener (port + 1)
    PACE_BAD_FD        // returns a descriptor number that is not open
} pace_mode_t;

// A descriptor number that is never open in this process (as BAD_FD in
// test_svr_adopt_wake.c)
#define PACE_BAD_FD_NUM 999999

static pace_mode_t g_pace = PACE_FAIL;

// The replaced clock of clock_back_still_dials: the real clock plus an
// offset. The offset starts at 100000, so a step back of 60000 stays above 0.
static atomic_llong g_clock_offset = 100000;

static uint64_t stepped_now_ms(void)
{
    return (uint64_t)((long long)real_ms() + atomic_load(&g_clock_offset));
}

static void stamp_call(void)
{
    int i = atomic_fetch_add(&g_stamp_n, 1);

    if (i < STAMP_CAP)
    {
        atomic_store(&g_stamps[i], real_ms());
    }

    atomic_fetch_add(&g_stamped, 1);
}

// Worker thread: the dial of the outgoing peer, for the pace cells
static vws_sockfd_t pace_connect(vws_peer* p, void* x)
{
    (void)p;
    (void)x;

    stamp_call();

    vws_sockfd_t fd = VWS_INVALID_SOCKET;

    if (g_pace == PACE_FAIL_STEP && atomic_load(&g_stub_done) == 0)
    {
        // The first call only: the clock goes back while the dial is out
        atomic_fetch_sub(&g_clock_offset, 60000);
    }
    else if (g_pace == PACE_LISTEN)
    {
        int s = socket(AF_INET, SOCK_STREAM, 0);

        if (s >= 0)
        {
            struct sockaddr_in a;
            memset(&a, 0, sizeof(a));
            a.sin_family      = AF_INET;
            a.sin_port        = htons((uint16_t)(port + 1));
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
    else if (g_pace == PACE_BAD_FD)
    {
        fd = PACE_BAD_FD_NUM;
    }

    atomic_fetch_add(&g_stub_done, 1);

    return fd;
}

// Loop thread: add the peer (pace stub) when the cell asks
static void on_loop_pace(void* data)
{
    vws_tcp_svr* s = (vws_tcp_svr*)data;

    if (atomic_exchange(&g_add_req, 0) == 1)
    {
        atomic_store(&g_peer, vws_tcp_svr_peer_add(s, host, port,
                                                   pace_connect, NULL));
    }
}

typedef struct
{
    vws_svr*    server;
    uv_thread_t tid;
    vws_peer*   peer;      // NULL when the set-up failed
    cstr        setup_failed;
} pace_t;

// Starts a server (3 workers, not armed) and adds the peer. The peer's
// address is the server's own port, so the worker's probe passes.
static void pace_start(pace_mode_t mode, pace_t* o)
{
    memset(o, 0, sizeof(*o));

    g_pace = mode;
    atomic_store(&g_armed, 0);
    atomic_store(&g_stub_done, 0);
    atomic_store(&g_stamp_n, 0);
    atomic_store(&g_stamped, 0);

    for (int i = 0; i < STAMP_CAP; i++)
    {
        atomic_store(&g_stamps[i], 0);
    }

    atomic_store(&g_add_req, 0);
    atomic_store(&g_peer, NULL);

    o->server = vws_svr_new(3, 0, 0);
    ((vws_tcp_svr*)o->server)->loop_cb = on_loop_pace;

    uv_thread_create(&o->tid, server_thread, o->server);

    bool up = false;

    for (int i = 0; i < 500 && up == false; i++)
    {
        up = vws_tcp_svr_is_running((vws_tcp_svr*)o->server);

        if (up == false)
        {
            vws_msleep(10);
        }
    }

    if (up == false)
    {
        o->setup_failed = "the server did not start";
        return;
    }

    atomic_store(&g_add_req, 1);
    uv_async_send(((vws_tcp_svr*)o->server)->wakeup);

    for (int i = 0; i < 200 && o->peer == NULL; i++)
    {
        o->peer = atomic_load(&g_peer);

        if (o->peer == NULL)
        {
            vws_msleep(10);
        }
    }

    if (o->peer == NULL)
    {
        o->setup_failed = "the peer was not added";
    }
}

static void pace_stop(pace_t* o)
{
    vws_tcp_svr_stop((vws_tcp_svr*)o->server);
    uv_thread_join(&o->tid);
    vws_svr_free(o->server);
}

typedef struct
{
    int      n;         // calls within the window, the first included
    uint64_t min_gap;
    uint64_t max_gap;
    uint64_t gaps[16];  // the first 16 gaps
    int      ngaps;
} pace_stats_t;

// Calls stamped within window_ms after the first call
static void pace_stats(int window_ms, pace_stats_t* s)
{
    memset(s, 0, sizeof(*s));

    int total = atomic_load(&g_stamped);

    if (total > STAMP_CAP)
    {
        total = STAMP_CAP;
    }

    if (total == 0)
    {
        return;
    }

    uint64_t first = atomic_load(&g_stamps[0]);
    uint64_t prev  = first;
    s->n           = 1;
    s->min_gap     = UINT64_MAX;

    for (int i = 1; i < total; i++)
    {
        uint64_t t = atomic_load(&g_stamps[i]);

        if (t - first > (uint64_t)window_ms)
        {
            break;
        }

        uint64_t g = t - prev;

        if (s->ngaps < 16)
        {
            s->gaps[s->ngaps] = g;
        }

        s->ngaps++;
        s->n++;

        if (g < s->min_gap)
        {
            s->min_gap = g;
        }

        if (g > s->max_gap)
        {
            s->max_gap = g;
        }

        prev = t;
    }

    if (s->n < 2)
    {
        s->min_gap = 0;
    }
}

static void pace_print(cstr cell, cstr setup, pace_stats_t* s)
{
    printf("PACE %s setup=%s n=%d min_gap=%llu max_gap=%llu gaps=", cell,
           setup ? setup : "ok", s->n, (unsigned long long)s->min_gap,
           (unsigned long long)s->max_gap);

    int k = (s->ngaps < 16) ? s->ngaps : 16;

    for (int i = 0; i < k; i++)
    {
        printf("%s%llu", i ? "," : "", (unsigned long long)s->gaps[i]);
    }

    printf("\n");
    fflush(stdout);
}

// Cell A (RED until the fix): the connect function fails at once. Over the
// 3000 ms after the first call: at least 5 calls, no two less than 190 ms
// apart (the floor of 200, less 10 for the clock), at most 17 calls
// (3000 / 200 + 2), no two more than 750 ms apart.
CTEST(peer_dial_order, failed_dial_is_paced)
{
    alarm(60);

    pace_t o;
    pace_start(PACE_FAIL, &o);

    bool first = false;

    if (o.setup_failed == NULL)
    {
        first = wait_real(&g_stamped, 1, 2000);

        if (first == true)
        {
            vws_msleep(3000);
        }
    }

    pace_stop(&o);

    pace_stats_t s;
    pace_stats(3000, &s);
    pace_print("failed_dial_is_paced", o.setup_failed, &s);

    ASSERT_NULL(o.setup_failed);
    ASSERT_TRUE(first);
    ASSERT_TRUE(s.n >= 5);
    ASSERT_TRUE(s.min_gap >= 190);
    ASSERT_TRUE(s.n <= 17);
    ASSERT_TRUE(s.max_gap <= 750);

    alarm(0);
}

// Cell F (RED until the fix): the connect function returns a descriptor
// number that is not open, so the loop cannot adopt it. Over the 3000 ms
// after the first call: at least 3 calls, no two less than 350 ms apart, no
// two more than 750 ms apart.
CTEST(peer_dial_order, failed_adoption_is_paced)
{
    alarm(60);

    pace_t o;
    pace_start(PACE_BAD_FD, &o);

    bool first = false;

    if (o.setup_failed == NULL)
    {
        first = wait_real(&g_stamped, 1, 2000);

        if (first == true)
        {
            vws_msleep(3000);
        }
    }

    pace_stop(&o);

    pace_stats_t s;
    pace_stats(3000, &s);
    pace_print("failed_adoption_is_paced", o.setup_failed, &s);

    ASSERT_NULL(o.setup_failed);
    ASSERT_TRUE(first);
    ASSERT_TRUE(s.n >= 3);
    ASSERT_TRUE(s.min_gap >= 350);
    ASSERT_TRUE(s.max_gap <= 750);

    alarm(0);
}

// The listener of lost_peer_dialled_at_once (port + 1): accepts and KEEPS
// every connection until the cell closes them.
static int        g_lst_fd    = -1;
static atomic_int g_lst_stop  = 0;
static atomic_int g_kept_n    = 0;
static atomic_int g_kept[16];

static void keeper_thread(void* x)
{
    (void)x;

    while (atomic_load(&g_lst_stop) == 0)
    {
        struct pollfd pf;
        pf.fd      = g_lst_fd;
        pf.events  = POLLIN;
        pf.revents = 0;

        if (poll(&pf, 1, 50) > 0 && (pf.revents & POLLIN))
        {
            int afd = accept(g_lst_fd, NULL, NULL);

            if (afd >= 0)
            {
                int i = atomic_fetch_add(&g_kept_n, 1);

                if (i < 16)
                {
                    atomic_store(&g_kept[i], afd);
                }
                else
                {
                    close(afd);
                }
            }
        }
    }
}

// Cell D (control): the peer connects, stays connected for 2000 ms and is
// then closed from the far end. The connect function is called again within
// 1000 ms.
CTEST(peer_dial_order, lost_peer_dialled_at_once)
{
    alarm(60);

    cstr     setup     = NULL;
    bool     connected = false;
    bool     second    = false;
    uint64_t gap       = 0;
    int      st_end    = -1;

    atomic_store(&g_lst_stop, 0);
    atomic_store(&g_kept_n, 0);

    for (int i = 0; i < 16; i++)
    {
        atomic_store(&g_kept[i], -1);
    }

    g_lst_fd = socket(AF_INET, SOCK_STREAM, 0);

    int one = 1;
    setsockopt(g_lst_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons((uint16_t)(port + 1));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (g_lst_fd < 0 ||
        bind(g_lst_fd, (struct sockaddr*)&a, sizeof(a)) != 0 ||
        listen(g_lst_fd, 16) != 0)
    {
        printf("LOST setup=the listener on port %d failed gap=0 stub=0 "
               "state=-1\n", port + 1);
        fflush(stdout);

        if (g_lst_fd >= 0)
        {
            close(g_lst_fd);
        }

        ASSERT_FAIL();
    }

    uv_thread_t keeper;
    uv_thread_create(&keeper, keeper_thread, NULL);

    pace_t o;
    pace_start(PACE_LISTEN, &o);
    setup = o.setup_failed;

    if (setup == NULL)
    {
        connected = wait_real_state(o.peer, VWS_PEER_CONNECTED, 2000);
    }

    if (connected == true)
    {
        vws_msleep(2000);

        uint64_t t_close = real_ms();
        int      k       = atomic_load(&g_kept[0]);

        if (k >= 0)
        {
            close(k);
            atomic_store(&g_kept[0], -1);
        }

        second = wait_real(&g_stamped, 2, 5000);

        if (second == true)
        {
            gap = atomic_load(&g_stamps[1]) - t_close;
        }
    }

    int stub_n = atomic_load(&g_stamped);

    if (o.peer != NULL)
    {
        st_end = (int)o.peer->state;
    }

    pace_stop(&o);

    atomic_store(&g_lst_stop, 1);
    uv_thread_join(&keeper);

    for (int i = 0; i < 16; i++)
    {
        int k = atomic_load(&g_kept[i]);

        if (k >= 0)
        {
            close(k);
        }
    }

    close(g_lst_fd);
    g_lst_fd = -1;

    printf("LOST setup=%s connected=%d gap=%llu stub=%d state=%d\n",
           setup ? setup : "ok", (int)connected, (unsigned long long)gap,
           stub_n, st_end);
    fflush(stdout);

    ASSERT_NULL(setup);
    ASSERT_TRUE(connected);
    ASSERT_TRUE(second);
    ASSERT_TRUE(gap <= 1000);

    alarm(0);
}

// Cell E (control): vws_now_ms is replaced by the real clock plus an offset
// the cell can step. Scene 1: the clock goes back by 60000 during a pause;
// the next call comes within 1000 ms. Scene 2: the clock goes back by 60000
// while a dial is out (the stub's first call); the second call comes within
// 750 ms of the first.
CTEST(peer_dial_order, clock_back_still_dials)
{
    alarm(60);

    //> Scene 1: the last line of svr_peer_dial_due

    atomic_store(&g_clock_offset, 100000);
    vws_now_ms_fn = stepped_now_ms;

    pace_t o1;
    pace_start(PACE_FAIL, &o1);

    cstr     setup1 = o1.setup_failed;
    bool     came1  = false;
    uint64_t gap1   = 0;
    int      n1     = 0;

    if (setup1 == NULL && wait_real(&g_stamped, 1, 2000) == true)
    {
        vws_msleep(50);

        atomic_fetch_sub(&g_clock_offset, 60000);
        uint64_t t_step = real_ms();
        n1 = atomic_load(&g_stamped);

        // The next call is the first one entered at or after the step (a
        // call entered just before it is not counted)
        int seen = 0;

        while (came1 == false && (real_ms() - t_step) < 3000)
        {
            int k = atomic_load(&g_stamped);

            if (k > STAMP_CAP)
            {
                k = STAMP_CAP;
            }

            for (; seen < k; seen++)
            {
                uint64_t t = atomic_load(&g_stamps[seen]);

                if (t >= t_step)
                {
                    came1 = true;
                    gap1  = t - t_step;
                    break;
                }
            }

            if (came1 == false)
            {
                vws_msleep(1);
            }
        }
    }

    int end1 = atomic_load(&g_stamped);

    pace_stop(&o1);
    vws_now_ms_fn = NULL;

    printf("CLOCK scene1 setup=%s came=%d gap1=%llu stub_before=%d "
           "stub_end=%d\n", setup1 ? setup1 : "ok", (int)came1,
           (unsigned long long)gap1, n1, end1);
    fflush(stdout);

    //> Scene 2: the guarded subtraction

    atomic_store(&g_clock_offset, 100000);
    vws_now_ms_fn = stepped_now_ms;

    pace_t o2;
    pace_start(PACE_FAIL_STEP, &o2);

    cstr     setup2 = o2.setup_failed;
    bool     came2  = false;
    uint64_t gap2   = 0;

    if (setup2 == NULL)
    {
        came2 = wait_real(&g_stamped, 2, 5000);

        if (came2 == true)
        {
            gap2 = atomic_load(&g_stamps[1]) - atomic_load(&g_stamps[0]);
        }
    }

    int end2 = atomic_load(&g_stamped);

    pace_stop(&o2);
    vws_now_ms_fn = NULL;

    printf("CLOCK scene2 setup=%s came=%d gap2=%llu stub_end=%d\n",
           setup2 ? setup2 : "ok", (int)came2, (unsigned long long)gap2,
           end2);
    fflush(stdout);

    ASSERT_NULL(setup1);
    ASSERT_TRUE(came1);
    ASSERT_TRUE(gap1 <= 1000);
    ASSERT_NULL(setup2);
    ASSERT_TRUE(came2);
    ASSERT_TRUE(gap2 <= 750);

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
