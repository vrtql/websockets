// test_svr_stop_before_run.c -- vws_tcp_svr_stop() called before
// vws_tcp_svr_run() has reached VS_RUNNING.
//
// The test creates the thread that calls vws_tcp_svr_run() itself, so it can
// place the stop before run by construction: no hook in the library and no
// timing luck.
//
// stop.waiting_stop_then_run: a stop is still waiting (state VS_HALTING) when
// run starts. The server must reach VS_HALTED, the stop must return and run
// must return 0.
//
// stop.given_up_stop_then_run: a stop has already given up (15 s budget,
// state VS_HALTED) when run starts. run must return 0 at once and leave the
// state VS_HALTED.
//
// stop.waiting_stop_then_failed_bind: a stop is still waiting when run starts
// on a port another listener holds. run must return -1, the state must be
// VS_HALTED (not VS_FAILED), and the stop must return.
//
// stop.failed_start_stop_then_run: run fails on a held port (VS_FAILED), stop
// takes its failed-start arm (VS_HALTED, no wakeup sent), then run is called
// again on a free port. run must return 0 with state VS_HALTED: the stop is
// kept, and the run wakes its own loop to serve it.
//
// stop.run_then_stop (control): run, wait for VS_RUNNING, stop, join, free.
//
// The three give-up cells: a stop is waiting when run starts, run is held at
// one point until the stop has given up (15 s budget, state VS_HALTED), then
// released. The server must still end: run returns 0, state VS_HALTED.
//
// stop.give_up_before_loop: run is held at its "Starting uv_run()" trace,
// after both workers have left. The loop must still finish the stop.
//
// stop.give_up_before_worker_test: both workers are held in their thread
// constructor, before their exit test. They must still exit, and the join
// of the workers must return.
//
// stop.give_up_before_shutdown: both workers are held in their thread
// destructor, after their exit test. The shutdown must still stop the loop.
//
// Each cell arms a process watchdog: alarm(WATCHDOG_SECONDS), whose handler
// prints the cell name and ends the process with exit code 2. A failed check
// ends the process at once with exit code 1, so a cell never joins a thread
// after a failure.
//
// Usage: test_svr_stop_before_run [cell] runs every cell, or only the named
// one (waiting_stop_then_run, given_up_stop_then_run,
// waiting_stop_then_failed_bind, failed_start_stop_then_run, run_then_stop,
// give_up_before_loop, give_up_before_worker_test, give_up_before_shutdown).
//
// Loopback only (127.0.0.1, ports chosen by the system).

#include "server.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"

static const int WATCHDOG_SECONDS = 40;
static const int HALTING_WAIT_MS  = 2000;
static const int END_WAIT_MS      = 3000;
static const int GIVE_UP_WAIT_MS  = 17000;  // the stop budget is 15 s
static const int GIVE_UP_MIN_MS   = 14000;

static cstr        g_host = "127.0.0.1";
static const char* g_only = NULL;  // cell name from argv, or NULL
static const char* g_cell = "";

// The run thread
static vws_tcp_svr* g_run_server   = NULL;
static int          g_run_port     = 0;
static atomic_int   g_run_rc       = 0;
static atomic_int   g_run_returned = 0;  // set after vws_tcp_svr_run returns

// The stop thread
static vws_tcp_svr* g_stop_server   = NULL;
static atomic_int   g_stop_returned = 0;
static atomic_ullong g_stop_ms      = 0;

// The hold point of the give-up cells
static atomic_int g_held       = 0;  // threads now waiting at the hold point
static atomic_int g_hook_fired = 0;  // the trace hook has held once
static uv_sem_t   g_release;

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
// Helpers
//------------------------------------------------------------------------

// Process CPU time in ms
static uint64_t cpu_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);

    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// Prints the state and the process CPU time used over the next second
// (workers that spin use about one second of CPU per second each).
static void print_evidence(vws_tcp_svr* s)
{
    uint64_t c0 = cpu_ms();
    vws_msleep(1000);
    uint64_t c1 = cpu_ms();

    printf("CELL %s: state %d, run returned %d (rc %d), stop returned %d, "
           "CPU %llu ms in the last 1000 ms\n",
           g_cell, (int)vws_tcp_svr_state(s), atomic_load(&g_run_returned),
           atomic_load(&g_run_rc), atomic_load(&g_stop_returned),
           (unsigned long long)(c1 - c0));
    fflush(stdout);
}

static void run_thread(void* arg)
{
    (void)arg;

    int rc = vws_tcp_svr_run(g_run_server, g_host, g_run_port);

    atomic_store(&g_run_rc, rc);
    atomic_store(&g_run_returned, 1);
    vws_cleanup();
}

static void stop_thread(void* arg)
{
    (void)arg;

    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(g_stop_server);
    atomic_store(&g_stop_ms, vws_now_ms() - t0);
    atomic_store(&g_stop_returned, 1);
    vws_cleanup();
}

static void start_run(vws_tcp_svr* s, int port, uv_thread_t* tid)
{
    g_run_server = s;
    g_run_port   = port;
    atomic_store(&g_run_rc, 0);
    atomic_store(&g_run_returned, 0);

    uv_thread_create(tid, run_thread, NULL);
}

static void start_stop(vws_tcp_svr* s, uv_thread_t* tid)
{
    g_stop_server = s;
    atomic_store(&g_stop_returned, 0);
    atomic_store(&g_stop_ms, 0);

    uv_thread_create(tid, stop_thread, NULL);
}

static bool wait_state(vws_tcp_svr* s, uint8_t state, int deadline_ms)
{
    uint64_t start = vws_now_ms();

    while ((vws_now_ms() - start) < (uint64_t)deadline_ms)
    {
        if (vws_tcp_svr_state(s) == state)
        {
            return true;
        }

        vws_msleep(10);
    }

    return vws_tcp_svr_state(s) == state;
}

// Waits until the state is VS_HALTED and the given flags are set
static bool wait_end(vws_tcp_svr* s, atomic_int* a, atomic_int* b,
                     int deadline_ms)
{
    uint64_t start = vws_now_ms();

    while ((vws_now_ms() - start) < (uint64_t)deadline_ms)
    {
        if (vws_tcp_svr_state(s) == VS_HALTED &&
            (a == NULL || atomic_load(a) == 1) &&
            (b == NULL || atomic_load(b) == 1))
        {
            return true;
        }

        vws_msleep(10);
    }

    return false;
}

// A loopback listener on a port chosen by the system. Returns the socket and
// the port in *port.
static int hold_port(int* port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = 0;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    CHECK(bind(fd, (struct sockaddr*)&a, sizeof(a)) == 0);
    CHECK(listen(fd, 16) == 0);

    socklen_t len = sizeof(a);
    CHECK(getsockname(fd, (struct sockaddr*)&a, &len) == 0);
    *port = ntohs(a.sin_port);

    return fd;
}

// The hold: counts the thread in, then waits until the cell releases it
static void hold(void)
{
    atomic_fetch_add(&g_held, 1);
    uv_sem_wait(&g_release);
}

// Trace hook of the run thread: holds once, at "Starting uv_run()". Every
// other message is dropped.
static void hold_at_uv_run(vws_log_level_t level, const char* fmt, ...)
{
    (void)level;

    if (fmt == NULL || strstr(fmt, "Starting uv_run()") == NULL)
    {
        return;
    }

    if (atomic_exchange(&g_hook_fired, 1) == 0)
    {
        hold();
    }
}

// Worker thread constructor: holds, then gives the worker no context
static void* hold_in_ctor(void* data)
{
    (void)data;
    hold();

    return NULL;
}

// Worker thread destructor: holds
static void hold_in_dtor(void* data)
{
    (void)data;
    hold();
}

// Run thread with the trace hook set on this thread only (vws is thread
// local; server->trace stays 0, so the workers do not trace)
static void run_thread_traced(void* arg)
{
    (void)arg;

    vws.tracelevel = VT_SERVICE;
    vws.trace      = hold_at_uv_run;

    int rc = vws_tcp_svr_run(g_run_server, g_host, g_run_port);

    atomic_store(&g_run_rc, rc);
    atomic_store(&g_run_returned, 1);
    vws_cleanup();
}

static void start_run_fn(vws_tcp_svr* s, int port, uv_thread_t* tid,
                         uv_thread_cb fn)
{
    g_run_server = s;
    g_run_port   = port;
    atomic_store(&g_run_rc, 0);
    atomic_store(&g_run_returned, 0);

    uv_thread_create(tid, fn, NULL);
}

// Where a give-up cell holds
typedef enum
{
    HOLD_AT_UV_RUN,       // run thread, its "Starting uv_run()" trace
    HOLD_IN_WORKER_CTOR,  // both workers, before their exit test
    HOLD_IN_WORKER_DTOR   // both workers, after their exit test
} hold_site;

// The common frame of the give-up cells: a stop is waiting when run starts,
// run is held at the site until the stop has given up, then released. The
// server must still end.
static void give_up_cell(hold_site site)
{
    int count = (site == HOLD_AT_UV_RUN) ? 1 : 2;

    // 1. The server
    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    CHECK(s != NULL);

    atomic_store(&g_held, 0);
    atomic_store(&g_hook_fired, 0);
    CHECK(uv_sem_init(&g_release, 0) == 0);

    // 2. A stop that is waiting
    uv_thread_t stid;
    start_stop(s, &stid);
    CHECK(wait_state(s, VS_HALTING, HALTING_WAIT_MS));

    // 3. Arm the hold, then run on port 0
    uv_thread_t rtid;

    if (site == HOLD_IN_WORKER_CTOR)
    {
        s->worker_ctor      = hold_in_ctor;
        s->worker_ctor_data = NULL;
    }
    else if (site == HOLD_IN_WORKER_DTOR)
    {
        s->worker_dtor = hold_in_dtor;
    }

    if (site == HOLD_AT_UV_RUN)
    {
        start_run_fn(s, 0, &rtid, run_thread_traced);
    }
    else
    {
        start_run_fn(s, 0, &rtid, run_thread);
    }

    // 4. Every thread of the site is held
    uint64_t start = vws_now_ms();

    while (atomic_load(&g_held) < count &&
           (vws_now_ms() - start) < (uint64_t)HALTING_WAIT_MS)
    {
        vws_msleep(10);
    }

    CHECK(atomic_load(&g_held) == count);
    CHECK(vws_tcp_svr_state(s) == VS_HALTING);
    CHECK(atomic_load(&g_run_returned) == 0);

    // 5. The stop gives up
    start = vws_now_ms();

    while (atomic_load(&g_stop_returned) == 0 &&
           (vws_now_ms() - start) < (uint64_t)GIVE_UP_WAIT_MS)
    {
        vws_msleep(10);
    }

    CHECK(atomic_load(&g_stop_returned) == 1);

    printf("CELL %s: stop gave up after %llu ms, state %d\n",
           g_cell, (unsigned long long)atomic_load(&g_stop_ms),
           (int)vws_tcp_svr_state(s));
    fflush(stdout);

    CHECK(atomic_load(&g_stop_ms) >= (unsigned long long)GIVE_UP_MIN_MS);
    CHECK(vws_tcp_svr_state(s) == VS_HALTED);
    CHECK(atomic_load(&g_run_returned) == 0);

    // 6. Release
    for (int i = 0; i < count; i++)
    {
        uv_sem_post(&g_release);
    }

    // 7. The server must still end
    bool ended = wait_end(s, &g_run_returned, NULL, END_WAIT_MS);

    if (ended == false)
    {
        print_evidence(s);
    }

    CHECK(ended);

    // 8. Join, check, free
    uv_thread_join(&rtid);
    uv_thread_join(&stid);

    CHECK(atomic_load(&g_run_rc) == 0);
    CHECK(vws_tcp_svr_state(s) == VS_HALTED);

    vws_tcp_svr_free(s);
    uv_sem_destroy(&g_release);

    alarm(0);
}

//------------------------------------------------------------------------
// Cells
//------------------------------------------------------------------------

// A stop that is still waiting when run starts: the server reaches
// VS_HALTED, the stop returns, run returns 0.
CTEST(stop, waiting_stop_then_run)
{
    if (cell_selected("waiting_stop_then_run") == false)
    {
        return;
    }

    cell_begin("stop.waiting_stop_then_run");

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    CHECK(s != NULL);

    uv_thread_t stid;
    start_stop(s, &stid);
    CHECK(wait_state(s, VS_HALTING, HALTING_WAIT_MS));

    // Port 0: the bind cannot fail, so this cell never takes the failed
    // start arm
    uv_thread_t rtid;
    uint64_t    t0 = vws_now_ms();
    start_run(s, 0, &rtid);

    bool ended = wait_end(s, &g_stop_returned, NULL, END_WAIT_MS);

    if (ended == false)
    {
        print_evidence(s);
    }

    CHECK(ended);

    uv_thread_join(&rtid);
    uv_thread_join(&stid);

    printf("CELL %s: halted %llu ms after run started, stop took %llu ms, "
           "run rc %d\n",
           g_cell, (unsigned long long)(vws_now_ms() - t0),
           (unsigned long long)atomic_load(&g_stop_ms),
           atomic_load(&g_run_rc));
    fflush(stdout);

    CHECK(atomic_load(&g_run_rc) == 0);
    CHECK(vws_tcp_svr_state(s) == VS_HALTED);

    vws_tcp_svr_free(s);

    alarm(0);
}

// A stop that has given up (15 s) before run starts: run returns 0 at once
// and the state stays VS_HALTED.
CTEST(stop, given_up_stop_then_run)
{
    if (cell_selected("given_up_stop_then_run") == false)
    {
        return;
    }

    cell_begin("stop.given_up_stop_then_run");

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    CHECK(s != NULL);

    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(s);

    printf("CELL %s: stop gave up after %llu ms, state %d\n",
           g_cell, (unsigned long long)(vws_now_ms() - t0),
           (int)vws_tcp_svr_state(s));
    fflush(stdout);

    CHECK(vws_tcp_svr_state(s) == VS_HALTED);

    uv_thread_t rtid;
    start_run(s, 0, &rtid);

    bool ended = wait_end(s, &g_run_returned, NULL, END_WAIT_MS);

    if (ended == false)
    {
        print_evidence(s);
    }

    CHECK(ended);

    uv_thread_join(&rtid);

    CHECK(atomic_load(&g_run_rc) == 0);
    CHECK(vws_tcp_svr_state(s) == VS_HALTED);

    vws_tcp_svr_free(s);

    alarm(0);
}

// A stop that is still waiting when run starts on a port that is held: run
// returns -1, the state is VS_HALTED, not VS_FAILED, and the stop returns.
CTEST(stop, waiting_stop_then_failed_bind)
{
    if (cell_selected("waiting_stop_then_failed_bind") == false)
    {
        return;
    }

    cell_begin("stop.waiting_stop_then_failed_bind");

    int port = 0;
    int held = hold_port(&port);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    CHECK(s != NULL);

    uv_thread_t stid;
    start_stop(s, &stid);
    CHECK(wait_state(s, VS_HALTING, HALTING_WAIT_MS));

    uv_thread_t rtid;
    start_run(s, port, &rtid);

    bool ended = wait_end(s, &g_run_returned, &g_stop_returned, END_WAIT_MS);

    if (ended == false)
    {
        print_evidence(s);
    }

    CHECK(ended);

    uv_thread_join(&rtid);
    uv_thread_join(&stid);

    printf("CELL %s: run rc %d, state %d, stop took %llu ms\n",
           g_cell, atomic_load(&g_run_rc), (int)vws_tcp_svr_state(s),
           (unsigned long long)atomic_load(&g_stop_ms));
    fflush(stdout);

    CHECK(atomic_load(&g_run_rc) == -1);
    CHECK(vws_tcp_svr_state(s) == VS_HALTED);

    vws_tcp_svr_free(s);
    close(held);

    alarm(0);
}

// run fails on a held port, stop takes its failed-start arm, then run again
// on a free port: run returns 0 at once and the state is VS_HALTED.
CTEST(stop, failed_start_stop_then_run)
{
    if (cell_selected("failed_start_stop_then_run") == false)
    {
        return;
    }

    cell_begin("stop.failed_start_stop_then_run");

    int port = 0;
    int held = hold_port(&port);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    CHECK(s != NULL);

    atomic_store(&g_run_returned, 0);
    atomic_store(&g_stop_returned, 0);

    int rc = vws_tcp_svr_run(s, g_host, port);

    printf("CELL %s: first run rc %d, state %d\n",
           g_cell, rc, (int)vws_tcp_svr_state(s));
    fflush(stdout);

    CHECK(rc == -1);
    CHECK(vws_tcp_svr_state(s) == VS_FAILED);

    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(s);
    uint64_t t1 = vws_now_ms();
    atomic_store(&g_stop_returned, 1);

    printf("CELL %s: stop took %llu ms, state %d\n",
           g_cell, (unsigned long long)(t1 - t0), (int)vws_tcp_svr_state(s));
    fflush(stdout);

    CHECK(t1 - t0 < 2000);
    CHECK(vws_tcp_svr_state(s) == VS_HALTED);

    close(held);

    uv_thread_t rtid;
    start_run(s, 0, &rtid);

    bool ended = wait_end(s, &g_run_returned, NULL, END_WAIT_MS);

    if (ended == false)
    {
        print_evidence(s);
    }

    CHECK(ended);

    uv_thread_join(&rtid);

    CHECK(atomic_load(&g_run_rc) == 0);
    CHECK(vws_tcp_svr_state(s) == VS_HALTED);

    vws_tcp_svr_free(s);

    alarm(0);
}

// Control: the normal order, run then stop.
CTEST(stop, run_then_stop)
{
    if (cell_selected("run_then_stop") == false)
    {
        return;
    }

    cell_begin("stop.run_then_stop");

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    CHECK(s != NULL);

    uv_thread_t rtid;
    start_run(s, 0, &rtid);
    CHECK(wait_state(s, VS_RUNNING, 5000));

    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(s);
    uint64_t t1 = vws_now_ms();

    uv_thread_join(&rtid);

    printf("CELL %s: stop took %llu ms, state %d, run rc %d\n",
           g_cell, (unsigned long long)(t1 - t0), (int)vws_tcp_svr_state(s),
           atomic_load(&g_run_rc));
    fflush(stdout);

    CHECK(vws_tcp_svr_state(s) == VS_HALTED);
    CHECK(atomic_load(&g_run_rc) == 0);

    vws_tcp_svr_free(s);

    alarm(0);
}

// A waiting stop gives up while run is held at "Starting uv_run()", after
// both workers have left: the loop must still finish the stop.
CTEST(stop, give_up_before_loop)
{
    if (cell_selected("give_up_before_loop") == false)
    {
        return;
    }

    cell_begin("stop.give_up_before_loop");
    give_up_cell(HOLD_AT_UV_RUN);
}

// A waiting stop gives up while both workers are held before their exit
// test: they must still exit and the join of the workers must return.
CTEST(stop, give_up_before_worker_test)
{
    if (cell_selected("give_up_before_worker_test") == false)
    {
        return;
    }

    cell_begin("stop.give_up_before_worker_test");
    give_up_cell(HOLD_IN_WORKER_CTOR);
}

// A waiting stop gives up while both workers are held after their exit test:
// the shutdown must still stop the loop.
CTEST(stop, give_up_before_shutdown)
{
    if (cell_selected("give_up_before_shutdown") == false)
    {
        return;
    }

    cell_begin("stop.give_up_before_shutdown");
    give_up_cell(HOLD_IN_WORKER_DTOR);
}

int main(int argc, const char* argv[])
{
    if (argc == 2)
    {
        g_only = argv[1];
        argc   = 1;
    }

    int rc = ctest_main(argc, argv);

    vws_cleanup();

    return rc;
}
