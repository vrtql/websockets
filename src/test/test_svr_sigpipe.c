// test_svr_sigpipe.c — the server and a peer that resets its connection while
// the server is writing replies to it.
//
// While the loop runs, the loop thread keeps SIGPIPE blocked (server.c,
// svr_sigpipe_block / svr_sigpipe_restore), so a write to a connection the
// peer has reset returns an error and the server goes on serving, whatever
// the host program has set for SIGPIPE. This test checks that, and that the
// block stays on the loop thread only and leaves nothing behind.
//
// How a trial gets a write to a reset connection: after a reset, the first
// write on the socket returns ECONNRESET; the next one returns EPIPE and
// raises SIGPIPE. So each request is answered with REPLIES_PER_READ replies,
// and the client resets while they are in flight.
//
// CELLS
//   svr_sigpipe.peer_reset_default  child mode D: signal(SIGPIPE, SIG_DFL)
//   svr_sigpipe.peer_reset_handler  child mode H: sigaction, empty handler,
//                                   SA_RESTART, empty mask (as a host
//                                   program may install)
//   The SERVER runs as its own process: the parent forks BEFORE any vws
//   object or thread exists. The child starts one "stopper" thread (before
//   vws_tcp_svr_run, so before any loop-time mask change), then runs a plain
//   vws_tcp_svr on an ephemeral loopback port on ITS MAIN THREAD (so the
//   loop thread tid = child pid). on_data_in queues REPLIES_PER_READ x
//   REPLY_SIZE bytes per request; a request starting "stop" instead wakes
//   the stopper, which calls vws_tcp_svr_stop() (stop is not callable from
//   a worker: it waits for the loop to halt).
//   The parent opens up to SIGPIPE_TRIALS connections; each sends a request,
//   waits a short time that varies by trial, and closes with SO_LINGER {1,0}
//   (RST). After every trial the parent polls the child with WNOHANG.
//   The server stays up through all trials, then:
//     A1 /proc/<child>/status SigIgn bit 13 CLEAR (D and H)
//     A2 /proc/<child>/status SigCgt bit 13: CLEAR in D, SET in H
//     A3 /proc/<child>/task/<child>/status (loop thread) SigBlk bit 13 SET;
//        printed
//     A3b loop thread SigPnd bit 13 SET: the block held a SIGPIPE during
//        the trials, so the restore has one to take off
//     A4 one worker tid (not the loop, not the stopper) SigBlk bit 13 CLEAR;
//        printed (stopper printed too)
//     A1-A4 are read from /proc, whose form is the system's own. illumos
//     (HAVE_PROCFS_LWPSTATUS): the binary files /proc/<child>/sigact (A1, A2)
//     and /proc/<child>/lwp/<lwp>/lwpstatus and lwpname (A3, A3b, A4); the
//     loop thread is lwp 1 there. Every other system: the text files named
//     above. A system that does not have them FAILS here: A1-A4 are never
//     skipped.
//     serves a fresh request, then the parent sends "stop":
//     A5 child, after vws_tcp_svr_run returns: SIGPIPE not blocked
//        (pthread_sigmask query) and not pending (sigpending)
//     A6 child, after vws_tcp_svr_free (dtor bracket): A5 again; exit 0.
//     A7 mode H only: the handler counts its calls: 0 after run returns AND
//        after the free (the held signal is taken off before the mask is
//        put back, so the handler never sees it).
//        The parent asserts exit 0 (child exit codes 20-23 name the failed
//        A5/A6 leg, 26-27 the failed A7 leg, printed by the child).
//
// VALGRIND: the default-action case (mode D) cannot be judged under
// valgrind: valgrind catches every signal, so its SigCgt check does not hold
// there. Run the handler case (mode H) under valgrind.
//
// ENV:
//   SIGPIPE_TRIALS          optional trial count (default 2000; valgrind
//                           runs use fewer).
//
// SELF-BOUNDING: child alarm(CHILD_ALARM_S) (SIGALRM death is reported as
// its own failure), parent alarm(PARENT_ALARM_S) per case, every
// connect and read has a deadline, at most SIGPIPE_TRIALS trials, vws stop
// has its own 15 s budget. No fixed port.

#define _GNU_SOURCE

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>

#ifdef HAVE_PROCFS_LWPSTATUS
#include <procfs.h>
#endif

#include "server.h"

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"

#define REPLY_SIZE        (64 * 1024)
#define REPLIES_PER_READ  16
#define DEFAULT_TRIALS    2000
#define CHILD_ALARM_S     90
#define PARENT_ALARM_S    110

#define MODE_D 'D'
#define MODE_H 'H'

#define SIGPIPE_BIT (1ULL << (SIGPIPE - 1))   // bit 13 = 0x1000

// Child exit codes (besides 0)
#define CX_RUN_EARLY   3    // run() returned without a stop request
#define CX_A5_BLOCKED  20
#define CX_A5_PENDING  21
#define CX_A6_BLOCKED  22
#define CX_A6_PENDING  23
#define CX_SETUP       24
#define CX_A7_RUN      26   // the handler ran by the time run returned
#define CX_A7_FREE     27   // the handler ran by the time the free returned

static cstr host = "127.0.0.1";

//------------------------------------------------------------------------------
// Child: the server process
//------------------------------------------------------------------------------

static vws_tcp_svr* child_svr    = NULL;
static int          stop_pipe[2] = { -1, -1 };
static volatile int stop_asked   = 0;

static void reply_many(vws_svr_data* req, void* ctx)
{
    (void)ctx;

    vws_tcp_svr* server = req->server;
    vws_cid_t cid       = req->cid;

    if (req->size >= 4 && memcmp(req->data, "stop", 4) == 0)
    {
        vws_svr_data_free(req);

        stop_asked = 1;
        char b = 's';
        ssize_t w = write(stop_pipe[1], &b, 1);   // wake the stopper
        (void)w;
        return;
    }

    vws_svr_data_free(req);

    for (int i = 0; i < REPLIES_PER_READ; i++)
    {
        char* data = (char*)vws.malloc(REPLY_SIZE);
        memset(data, 'r', REPLY_SIZE);

        vws_svr_data* reply = vws_svr_data_own(server, cid, (ucstr)data,
                                               REPLY_SIZE);

        // Wakes the loop thread; the loop writes it with uv_write.
        vws_tcp_svr_send(reply);
    }
}

static void* stopper_main(void* arg)
{
    (void)arg;

    char b = 0;
    ssize_t r;

    do
    {
        r = read(stop_pipe[0], &b, 1);
    }
    while (r < 0 && errno == EINTR);

    if (r == 1)
    {
        vws_tcp_svr_stop(child_svr);   // returns once the loop has halted
    }

    return NULL;
}

// Mode H: calls of the stand-in handler (A7). Async-signal-safe increment.
static volatile sig_atomic_t handler_calls = 0;

static void empty_handler(int sig)
{
    (void)sig;
    handler_calls++;
}

// 0 = SIGPIPE neither blocked nor pending on the calling thread; else the
// failed leg (1 = blocked, 2 = pending). Prints what it saw.
static int child_mask_check(cstr when)
{
    sigset_t cur;
    sigset_t pend;

    sigemptyset(&cur);
    sigemptyset(&pend);

    pthread_sigmask(SIG_BLOCK, NULL, &cur);   // query only
    sigpending(&pend);

    int blocked = sigismember(&cur, SIGPIPE);
    int pending = sigismember(&pend, SIGPIPE);

    printf("svr_sigpipe: child %s: SIGPIPE blocked=%d pending=%d\n",
           when, blocked, pending);
    fflush(stdout);

    if (blocked)
    {
        return 1;
    }

    if (pending)
    {
        return 2;
    }

    return 0;
}

static void child_server(int port, char mode)
    __attribute__((noreturn));

static void child_server(int port, char mode)
{
    if (mode == MODE_H)
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = empty_handler;
        sa.sa_flags   = SA_RESTART;
        sigemptyset(&sa.sa_mask);

        if (sigaction(SIGPIPE, &sa, NULL) != 0)
        {
            _exit(CX_SETUP);
        }
    }
    else
    {
        signal(SIGPIPE, SIG_DFL);   // the default action
    }

    alarm(CHILD_ALARM_S);       // bound: SIGALRM if the parent never stops us

    if (pipe(stop_pipe) != 0)
    {
        _exit(CX_SETUP);
    }

    child_svr              = vws_tcp_svr_new(4, 0, 0);
    child_svr->on_data_in  = reply_many;

    // Stopper thread: created BEFORE run(), so it never sees a loop-time
    // mask. Named so the parent can tell it from the workers (A4).
    pthread_t stopper;
    if (pthread_create(&stopper, NULL, stopper_main, NULL) != 0)
    {
        _exit(CX_SETUP);
    }
    pthread_setname_np(stopper, "stopper");

    vws_tcp_svr_run(child_svr, host, port);   // blocks until stopped/killed

    if (stop_asked == 0)
    {
        _exit(CX_RUN_EARLY);   // bind failure or stray stop: not a result
    }

    //> A5: after run returns, on the thread that ran the loop.
    int a5 = child_mask_check("after run");
    int c5 = (int)handler_calls;

    pthread_join(stopper, NULL);   // stop() has returned: loop is halted

    vws_tcp_svr_free(child_svr);   // dtor path (its own bracket)
    child_svr = NULL;

    //> A6: after the dtor.
    int a6 = child_mask_check("after free");
    int c6 = (int)handler_calls;

    //> A7 (mode H): handler calls after run and after the dtor.
    if (mode == MODE_H)
    {
        printf("svr_sigpipe: child A7 handler calls after run=%d after "
               "free=%d (want 0 and 0)\n", c5, c6);
        fflush(stdout);
    }

    if (a5 == 1) _exit(CX_A5_BLOCKED);
    if (a5 == 2) _exit(CX_A5_PENDING);
    if (a6 == 1) _exit(CX_A6_BLOCKED);
    if (a6 == 2) _exit(CX_A6_PENDING);

    if (mode == MODE_H)
    {
        if (c5 != 0) _exit(CX_A7_RUN);
        if (c6 != 0) _exit(CX_A7_FREE);
    }

    _exit(0);
}

//------------------------------------------------------------------------------
// Parent helpers
//------------------------------------------------------------------------------

static int pick_port(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_TRUE(fd >= 0);

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port        = 0;

    ASSERT_TRUE(bind(fd, (struct sockaddr*)&a, sizeof(a)) == 0);

    socklen_t len = sizeof(a);
    ASSERT_TRUE(getsockname(fd, (struct sockaddr*)&a, &len) == 0);
    close(fd);

    return ntohs(a.sin_port);
}

// Connect with a small receive buffer (set before connect so the window is
// small and the server's replies back up). Returns fd or -1.
static int dial(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return -1;
    }

    int rcv = 4096;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));

    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0)
    {
        close(fd);
        return -1;
    }

    return fd;
}

static void close_rst(int fd)
{
    struct linger lg = { 1, 0 };   // close() sends RST, not FIN
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    close(fd);
}

// 1 = child exited/killed (status filled), 0 = still running.
static int child_gone(pid_t pid, int* status)
{
    pid_t r = waitpid(pid, status, WNOHANG);
    return (r == pid) ? 1 : 0;
}

static void report_status(cstr when, int status)
{
    if (WIFSIGNALED(status))
    {
        printf("svr_sigpipe: %s: server killed by signal %d (%s), "
               "shell exit %d, core=%d\n",
               when, WTERMSIG(status), strsignal(WTERMSIG(status)),
               128 + WTERMSIG(status), WCOREDUMP(status) ? 1 : 0);
    }
    else if (WIFEXITED(status))
    {
        printf("svr_sigpipe: %s: server exited rc=%d\n",
               when, WEXITSTATUS(status));
    }
    fflush(stdout);
}

// What A1-A4 need from /proc, one set of functions per system. A mask has bit
// (signal - 1) set for each signal in it. Each function returns 1 and fills
// its outputs, or 0 if it could not read them.
//
//   proc_actions  signals the process ignores (ign) and catches (cgt)
//   proc_thread   signals blocked on (blk) and pending for (pnd) one thread
//   proc_comm     the name of one thread
//   loop_tid      id of the child's main thread, which runs the loop
//   PROC_THREADS  directory with one entry per thread

#ifdef HAVE_PROCFS_LWPSTATUS

#define PROC_THREADS "/proc/%d/lwp"

static uint64_t set_mask(const sigset_t* set)
{
    uint64_t mask = 0;

    for (int sig = 1; sig <= 64; sig++)
    {
        if (sigismember(set, sig) == 1)
        {
            mask |= 1ULL << (sig - 1);
        }
    }

    return mask;
}

// /proc/<pid>/sigact is an array of struct sigaction; entry 0 is signal 1.
static int proc_actions(pid_t pid, uint64_t* ign, uint64_t* cgt)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/sigact", (int)pid);

    FILE* f = fopen(path, "r");
    if (f == NULL)
    {
        return 0;
    }

    struct sigaction sa;
    int              sig = 0;

    *ign = 0;
    *cgt = 0;

    while (sig < 64 && fread(&sa, sizeof(sa), 1, f) == 1)
    {
        sig++;

        if (sa.sa_handler == SIG_IGN)
        {
            *ign |= 1ULL << (sig - 1);
        }
        else if (sa.sa_handler != SIG_DFL)
        {
            *cgt |= 1ULL << (sig - 1);
        }
    }

    fclose(f);

    return (sig >= SIGPIPE) ? 1 : 0;   // the entry of SIGPIPE was read
}

static int proc_thread(pid_t pid, pid_t tid, uint64_t* blk, uint64_t* pnd)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/lwp/%d/lwpstatus",
             (int)pid, (int)tid);

    FILE* f = fopen(path, "r");
    if (f == NULL)
    {
        return 0;
    }

    lwpstatus_t st;
    size_t      n = fread(&st, sizeof(st), 1, f);
    fclose(f);

    if (n != 1 || (pid_t)st.pr_lwpid != tid)
    {
        return 0;
    }

    *blk = set_mask(&st.pr_lwphold);
    *pnd = set_mask(&st.pr_lwppend);

    return 1;
}

static int proc_comm(pid_t pid, pid_t tid, char* buf, size_t len)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/lwp/%d/lwpname",
             (int)pid, (int)tid);

    FILE* f = fopen(path, "r");
    if (f == NULL)
    {
        return 0;
    }

    size_t n = fread(buf, 1, len - 1, f);   // padded with zeros, no newline
    fclose(f);
    buf[n] = 0;

    return (n > 0) ? 1 : 0;
}

static pid_t loop_tid(pid_t pid)
{
    (void)pid;
    return 1;
}

#else

#define PROC_THREADS "/proc/%d/task"

// Read a hex mask line ("SigBlk:\t0000000000001000") from a /proc status
// file. Returns 1 and fills *out, or 0 if the file or key is missing.
static int proc_mask(cstr path, cstr key, uint64_t* out)
{
    FILE* f = fopen(path, "r");
    if (f == NULL)
    {
        return 0;
    }

    char   line[256];
    size_t kl    = strlen(key);
    int    found = 0;

    while (fgets(line, sizeof(line), f) != NULL)
    {
        if (strncmp(line, key, kl) == 0 && line[kl] == ':')
        {
            *out  = strtoull(line + kl + 1, NULL, 16);
            found = 1;
            break;
        }
    }

    fclose(f);
    return found;
}

static int proc_comm(pid_t pid, pid_t tid, char* buf, size_t len)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/task/%d/comm", (int)pid, (int)tid);

    FILE* f = fopen(path, "r");
    if (f == NULL)
    {
        return 0;
    }

    if (fgets(buf, (int)len, f) == NULL)
    {
        fclose(f);
        return 0;
    }

    fclose(f);
    buf[strcspn(buf, "\n")] = 0;
    return 1;
}

static int proc_actions(pid_t pid, uint64_t* ign, uint64_t* cgt)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);

    return proc_mask(path, "SigIgn", ign) == 1 &&
           proc_mask(path, "SigCgt", cgt) == 1;
}

static int proc_thread(pid_t pid, pid_t tid, uint64_t* blk, uint64_t* pnd)
{
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/task/%d/status",
             (int)pid, (int)tid);

    return proc_mask(path, "SigBlk", blk) == 1 &&
           proc_mask(path, "SigPnd", pnd) == 1;   // thread-pending
}

static pid_t loop_tid(pid_t pid)
{
    return pid;
}

#endif

static int trial_count(void)
{
    cstr v = getenv("SIGPIPE_TRIALS");

    if (v != NULL)
    {
        int n = atoi(v);
        if (n > 0 && n <= DEFAULT_TRIALS)
        {
            return n;
        }
    }

    return DEFAULT_TRIALS;
}

//------------------------------------------------------------------------------
// The cells
//------------------------------------------------------------------------------

static void check_signal_state(pid_t pid, char mode)
{
    //> A1-A4: the child's signal state while it serves.
    char path[128];
    uint64_t ign = 0, cgt = 0, blk = 0, pnd = 0;

    pid_t loop = loop_tid(pid);

    ASSERT_TRUE(proc_actions(pid, &ign, &cgt) == 1);
    ASSERT_TRUE(proc_thread(pid, loop, &blk, &pnd) == 1);

    printf("svr_sigpipe: A1 SigIgn=%016llx bit13=%d (want 0)\n",
           (unsigned long long)ign, (ign & SIGPIPE_BIT) ? 1 : 0);
    printf("svr_sigpipe: A2 SigCgt=%016llx bit13=%d (want %d)\n",
           (unsigned long long)cgt, (cgt & SIGPIPE_BIT) ? 1 : 0,
           (mode == MODE_H) ? 1 : 0);
    printf("svr_sigpipe: A3 loop tid %d SigBlk=%016llx bit13=%d (want 1)\n",
           (int)loop, (unsigned long long)blk, (blk & SIGPIPE_BIT) ? 1 : 0);
    printf("svr_sigpipe: A3b loop tid %d SigPnd=%016llx bit13=%d (want 1)\n",
           (int)loop, (unsigned long long)pnd, (pnd & SIGPIPE_BIT) ? 1 : 0);

    // A4: one worker tid = any task that is neither the loop nor the stopper.
    pid_t    worker  = 0;
    uint64_t wblk    = 0;
    pid_t    stopper = 0;
    uint64_t sblk    = 0;

    snprintf(path, sizeof(path), PROC_THREADS, (int)pid);
    DIR* d = opendir(path);
    ASSERT_TRUE(d != NULL);

    struct dirent* e;
    while ((e = readdir(d)) != NULL)
    {
        pid_t tid = (pid_t)atoi(e->d_name);
        if (tid <= 0 || tid == loop)
        {
            continue;
        }

        char comm[64] = { 0 };
        proc_comm(pid, tid, comm, sizeof(comm));

        uint64_t m = 0;
        uint64_t p = 0;
        if (proc_thread(pid, tid, &m, &p) == 0)
        {
            continue;
        }

        if (strcmp(comm, "stopper") == 0)
        {
            stopper = tid;
            sblk    = m;
        }
        else if (worker == 0)
        {
            worker = tid;
            wblk   = m;
        }
    }
    closedir(d);

    printf("svr_sigpipe: A4 worker tid %d SigBlk=%016llx bit13=%d (want 0); "
           "stopper tid %d SigBlk=%016llx bit13=%d\n",
           (int)worker, (unsigned long long)wblk, (wblk & SIGPIPE_BIT) ? 1 : 0,
           (int)stopper, (unsigned long long)sblk,
           (sblk & SIGPIPE_BIT) ? 1 : 0);
    fflush(stdout);

    ASSERT_TRUE((ign & SIGPIPE_BIT) == 0);                             // A1
    ASSERT_TRUE(((cgt & SIGPIPE_BIT) != 0) == (mode == MODE_H));        // A2
    ASSERT_TRUE((blk & SIGPIPE_BIT) != 0);                             // A3
    ASSERT_TRUE((pnd & SIGPIPE_BIT) != 0);                             // A3b
    ASSERT_TRUE(worker != 0);                                          // A4
    ASSERT_TRUE((wblk & SIGPIPE_BIT) == 0);                            // A4
}

static void run_case(char mode)
{
    int trials = trial_count();

    alarm(PARENT_ALARM_S);

    // The parent itself must not die if one of its own writes hits a reset.
    signal(SIGPIPE, SIG_IGN);

    int port = pick_port();

    fflush(stdout);
    fflush(stderr);

    pid_t pid = fork();
    ASSERT_TRUE(pid >= 0);

    if (pid == 0)
    {
        // The child must not inherit the parent's SIG_IGN: child_server sets
        // the disposition explicitly for its mode.
        child_server(port, mode);
    }

    // Wait (bounded) for the server to listen.
    int fd = -1;
    for (int i = 0; i < 100 && fd < 0; i++)
    {
        int st = 0;
        if (child_gone(pid, &st))
        {
            report_status("before listen", st);
            ASSERT_FAIL();
        }

        fd = dial(port);
        if (fd < 0)
        {
            vws_msleep(50);
        }
    }
    ASSERT_TRUE(fd >= 0);
    close(fd);

    printf("svr_sigpipe: mode %c, server pid %d on 127.0.0.1:%d; up to %d "
           "trials, %d x %d B replies per request\n",
           mode, (int)pid, port, trials, REPLIES_PER_READ, REPLY_SIZE);
    fflush(stdout);

    int status = 0;
    int died   = 0;
    int trial  = 0;

    for (trial = 1; trial <= trials; trial++)
    {
        fd = dial(port);

        if (fd >= 0)
        {
            const char req[] = "ping";
            ssize_t w = send(fd, req, sizeof(req) - 1, MSG_NOSIGNAL);
            (void)w;

            // Vary the moment of the reset: 0 .. 3 ms, and on every 4th
            // trial read a little first so replies are mid-flight.
            if ((trial % 4) == 0)
            {
                char buf[1024];
                ssize_t n = recv(fd, buf, sizeof(buf), 0);
                (void)n;
            }

            int us = (trial * 37) % 3000;
            if (us > 0)
            {
                usleep((useconds_t)us);
            }

            close_rst(fd);
        }

        vws_msleep(1);

        if (child_gone(pid, &status))
        {
            died = 1;
            break;
        }
    }

    // Give a death caused by the last reset a moment to land.
    if (died == 0)
    {
        vws_msleep(200);
        died = child_gone(pid, &status);
    }

    if (died)
    {
        printf("svr_sigpipe: trial %d\n", trial);
        report_status("RESULT", status);

        //> The server must not be ended by SIGPIPE. Any other end is a
        // harness failure, reported above.
        ASSERT_FALSE(WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE);

        // Not SIGPIPE, but the server is gone: fail.
        ASSERT_FAIL();
    }

    printf("svr_sigpipe: RESULT: server alive after %d resets\n", trials);
    fflush(stdout);

    check_signal_state(pid, mode);

    //> It must still serve a new client.
    fd = dial(port);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(send(fd, "ping", 4, MSG_NOSIGNAL) == 4);

    char buf[1024];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    printf("svr_sigpipe: final request got %zd bytes\n", n);
    fflush(stdout);
    ASSERT_TRUE(n > 0);
    close_rst(fd);

    //> A5/A6: ask the child to stop; it checks its own mask after run()
    // returns and after the dtor, and exits 0 only if both are clean.
    fd = dial(port);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(send(fd, "stop", 4, MSG_NOSIGNAL) == 4);

    int r = waitpid(pid, &status, 0);   // bounded by the parent alarm
    close(fd);

    ASSERT_TRUE(r == pid);
    report_status("STOP", status);

    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQUAL(0, WEXITSTATUS(status));

    alarm(0);
}

CTEST(svr_sigpipe, peer_reset_default)
{
    run_case(MODE_D);
}

CTEST(svr_sigpipe, peer_reset_handler)
{
    run_case(MODE_H);
}

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
