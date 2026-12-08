// test_svr_free_halting.c -- the free functions on a server that
// vws_tcp_svr_stop() stopped waiting for, and stop on a server that was never
// run.
//
// free.refused_while_halting_then_freed: a message server with two workers;
// the application holds the first message on a semaphore, so stop cannot
// finish and returns after its 15 s budget with the state VS_HALTING. Each of
// the four free entries (vrtql_msg_svr_free, vrtql_msg_svr_dtor, vws_svr_free,
// vws_tcp_svr_free) then reports VE_RT and frees nothing: the state is still
// VS_HALTING after each call. Once the worker is released the run thread ends,
// the state is VS_HALTED and the free is accepted.
//
// free.never_run_stop_then_free: stop on a server that was never run waits
// out its budget and leaves the state VS_HALTED; the free is accepted.
//
// Each cell arms a process watchdog: alarm(WATCHDOG_SECONDS), whose handler
// prints the cell name and ends the process with exit code 2. A failed check
// ends the process at once with exit code 1.
//
// Usage: test_svr_free_halting [cell] runs every cell, or only the named one.
//
// The memory check is the custom target test_svr_free_halting_leakcheck.
//
// Loopback only (127.0.0.1:8295).

#include "server.h"
#include "message.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"

static const int WATCHDOG_SECONDS = 60;
static const int STOP_MIN_MS      = 14000;
static const int STOP_MAX_MS      = 20000;

static cstr        g_host = "127.0.0.1";
static int         g_port = 8295;
static cstr        g_uri  = "ws://127.0.0.1:8295/websocket";
static const char* g_only = NULL;  // cell name from argv, or NULL
static const char* g_cell = "";

static uv_sem_t   held;       // posted when a worker holds the first message
static uv_sem_t   release;    // posted to let that worker go on
static atomic_int delivered;  // messages that reached the application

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
// Server
//------------------------------------------------------------------------

// Worker thread: holds the first message until the cell releases it
static void process(vws_svr* s, vws_cid_t cid, vrtql_msg* m, void* ctx)
{
    (void)s; (void)cid; (void)ctx;

    if (atomic_fetch_add(&delivered, 1) == 0)
    {
        uv_sem_post(&held);
        uv_sem_wait(&release);
    }

    vrtql_msg_free(m);
}

static void server_thread(void* arg)
{
    vrtql_msg_svr* server = (vrtql_msg_svr*)arg;

    vrtql_msg_svr_run(server, g_host, g_port);
    vws_cleanup();
}

static bool wait_state(vws_tcp_svr* s, int want, int deadline_ms)
{
    uint64_t start = vws_now_ms();

    while ((vws_now_ms() - start) < (uint64_t)deadline_ms)
    {
        if (vws_tcp_svr_state(s) == want)
        {
            return true;
        }

        vws_msleep(10);
    }

    return false;
}

// One free entry on a server whose stop gave up: VE_RT, state unchanged
#define CHECK_REFUSED(call, base)                                            \
    do                                                                       \
    {                                                                        \
        call;                                                                \
        printf("CELL %s: %s -> code %llu state %d\n", g_cell, #call,         \
               (unsigned long long)vws.e.code,                               \
               (int)vws_tcp_svr_state(base));                                \
        fflush(stdout);                                                      \
        CHECK(vws.e.code == VE_RT);                                          \
        CHECK(vws_tcp_svr_state(base) == VS_HALTING);                        \
        vws.success();                                                       \
    } while (0)

//------------------------------------------------------------------------
// Cells
//------------------------------------------------------------------------

CTEST(free, refused_while_halting_then_freed)
{
    if (cell_selected("refused_while_halting_then_freed") == false)
    {
        return;
    }

    cell_begin("free.refused_while_halting_then_freed");

    uv_sem_init(&held, 0);
    uv_sem_init(&release, 0);
    atomic_store(&delivered, 0);

    vrtql_msg_svr* server = vrtql_msg_svr_new(2, 0, 0);
    CHECK(server != NULL);
    server->process    = process;
    vws_tcp_svr* base  = (vws_tcp_svr*)server;

    uv_thread_t tid;
    uv_thread_create(&tid, server_thread, server);
    CHECK(wait_state(base, VS_RUNNING, 5000));

    // One message; a worker holds it
    vws_cnx* cnx = vws_cnx_new();
    CHECK(vws_connect(cnx, g_uri));

    vrtql_msg* request = vrtql_msg_new();
    vrtql_msg_set_content(request, "hold");
    CHECK(vrtql_msg_send(cnx, request) > 0);
    vrtql_msg_free(request);

    bool is_held = false;
    uint64_t start = vws_now_ms();

    while (is_held == false && (vws_now_ms() - start) < 5000)
    {
        is_held = (uv_sem_trywait(&held) == 0);

        if (is_held == false)
        {
            vws_msleep(10);
        }
    }

    CHECK(is_held);

    // stop waits out its budget and leaves the server halting
    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(base);
    uint64_t t1 = vws_now_ms();

    printf("CELL %s: stop took %llu ms, state %d\n", g_cell,
           (unsigned long long)(t1 - t0), (int)vws_tcp_svr_state(base));
    fflush(stdout);

    CHECK(t1 - t0 >= (uint64_t)STOP_MIN_MS);
    CHECK(t1 - t0 <  (uint64_t)STOP_MAX_MS);
    CHECK(vws_tcp_svr_state(base) == VS_HALTING);

    // Every free entry is refused; the run thread is not joined first
    vws.success();
    CHECK_REFUSED(vrtql_msg_svr_free(server), base);
    CHECK_REFUSED(vrtql_msg_svr_dtor(server), base);
    CHECK_REFUSED(vws_svr_free((vws_svr*)server), base);
    CHECK_REFUSED(vws_tcp_svr_free(base), base);

    // Released, the server halts and the free is accepted
    uv_sem_post(&release);
    uv_thread_join(&tid);
    CHECK(vws_tcp_svr_state(base) == VS_HALTED);

    vws.success();
    vrtql_msg_svr_free(server);
    CHECK(vws.e.code != VE_RT);

    vws_disconnect(cnx);
    vws_cnx_free(cnx);

    uv_sem_destroy(&held);
    uv_sem_destroy(&release);

    alarm(0);
}

CTEST(free, never_run_stop_then_free)
{
    if (cell_selected("never_run_stop_then_free") == false)
    {
        return;
    }

    cell_begin("free.never_run_stop_then_free");

    vws_tcp_svr* server = vws_tcp_svr_new(2, 0, 0);
    CHECK(server != NULL);

    uint64_t t0 = vws_now_ms();
    vws_tcp_svr_stop(server);
    uint64_t t1 = vws_now_ms();

    printf("CELL %s: stop took %llu ms, state %d\n", g_cell,
           (unsigned long long)(t1 - t0), (int)vws_tcp_svr_state(server));
    fflush(stdout);

    CHECK(t1 - t0 >= (uint64_t)STOP_MIN_MS);
    CHECK(t1 - t0 <  (uint64_t)STOP_MAX_MS);
    CHECK(vws_tcp_svr_state(server) == VS_HALTED);

    vws.success();
    vws_tcp_svr_free(server);
    CHECK(vws.e.code != VE_RT);

    alarm(0);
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
