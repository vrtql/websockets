#if defined(__linux__) || defined(__bsd__) || defined(__sunos__)
#include <unistd.h>
#include <pthread.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

#include <openssl/ssl.h>

#include "vws.h"
#include "socket.h"
#include "ssl_test_util.h"

#define CTEST_MAIN
#include "ctest.h"

//------------------------------------------------------------------------------
// TLS client context setup: the result of setting the minimum protocol
// version is checked. If it fails, the context is freed and every TLS
// connect fails, as it does when the trust store cannot be loaded.
//
// The context is made once per process (pthread_once), so this cell needs
// the first TLS connect of its own process: it lives in this binary, alone.
// The wrap on SSL_CTX_ctrl passes every call through unless armed; armed, it
// fails the next SSL_CTRL_SET_MIN_PROTO_VERSION call once. It is armed after
// the util server has built its own context, so only the client setup sees
// it.
//
// SELF-BOUNDING: short socket timeout + a wall-clock _Exit watchdog.
//------------------------------------------------------------------------------

static const int WATCHDOG_SECONDS = 60;

static atomic_int g_min_fail = 0;   // 1 = fail the next min-version call

extern long __real_SSL_CTX_ctrl(SSL_CTX* ctx, int cmd, long larg, void* parg);

long __wrap_SSL_CTX_ctrl(SSL_CTX* ctx, int cmd, long larg, void* parg)
{
    if (cmd == SSL_CTRL_SET_MIN_PROTO_VERSION &&
        atomic_exchange(&g_min_fail, 0) == 1)
    {
        return 0;
    }

    return __real_SSL_CTX_ctrl(ctx, cmd, larg, parg);
}

CTEST(socket_ssl_init, init_min_version_refused)
{
    tls_server srv;
    ASSERT_TRUE(tls_server_start(&srv));

    // This is the first TLS connect of the process: the client ctx is made
    // now, and its min-version call fails.
    bool before_null = (vws_ssl_ctx == NULL);
    atomic_store(&g_min_fail, 1);

    vws_socket s;
    vws_socket_ctor(&s);
    s.timeout = 2000;

    vws.clear_error();
    bool ok = vws_socket_connect(&s, "localhost", srv.port, true);

    uint64_t code = vws.e.code;
    char     text[128];
    snprintf(text, sizeof(text), "%s", (vws.e.text != NULL) ? vws.e.text : "");

    int  armed_left = atomic_exchange(&g_min_fail, 0);
    bool ctx_null   = (vws_ssl_ctx == NULL);

    vws_socket_close(&s);
    vws_buffer_free(s.buffer);
    tls_server_stop(&srv);

    fprintf( stderr,
             "RECORD init_min_version_refused ok=%d ctx_null=%d code=%llu "
             "text=\"%s\" armed_left=%d\n",
             ok ? 1 : 0, ctx_null ? 1 : 0, (unsigned long long)code, text,
             armed_left );

    ASSERT_TRUE(before_null);
    ASSERT_EQUAL(0, armed_left);        // the wrap reached the setup's call
    ASSERT_TRUE(ctx_null);
    ASSERT_FALSE(ok);
    ASSERT_EQUAL(VE_SYS, (int)code);
    ASSERT_STR("SSL init failed (vws_ssl_ctx is NULL)", text);
}

//------------------------------------------------------------------------------

static void* watchdog_thread(void* arg)
{
    (void)arg;
    sleep((unsigned int)WATCHDOG_SECONDS);
    fprintf(stderr, "test_socket_ssl_init: watchdog deadline exceeded\n");
    _Exit(99);
    return NULL;
}

int main(int argc, const char* argv[])
{
    signal(SIGPIPE, SIG_IGN);

    pthread_t watch;
    pthread_create(&watch, NULL, watchdog_thread, NULL);
    pthread_detach(watch);

    return ctest_main(argc, argv);
}
