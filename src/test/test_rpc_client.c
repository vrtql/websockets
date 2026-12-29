// test_rpc_client.c: an RPC client call over a TLS WebSocket connection, to a
// server inside this process.
//
// CELL
//   test.basic   vws_connect to wss://localhost:<port>/websocket with the test
//                certificate verified; vrtql_rpc_exec sends one request; the
//                reply with the request's tag comes back. Checked: the server
//                got one request; the reply carries the request's "id" and the
//                content the server made out of the request's content.
//
// The server is util/ws_echo.h on 127.0.0.1 with a port the system gives.
// Nothing leaves the machine. It reads the request with vrtql_msg_deserialize.
//
// SELF-BOUNDING: alarm(60) for the whole program.

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "rpc.h"

#include "ssl_test_util.h"
#include "util/ws_echo.h"

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"

#define REPLY_PREFIX "reply to: "

static cstr content = "content of the request";

//------------------------------------------------------------------------------
// The server
//------------------------------------------------------------------------------

static ws_echo    server;
static atomic_int requests;    // messages read and answered

// The answer to a request: its tag and format, as every peer has to give them
// back, its "id", and content made out of its content
static vws_buffer* answer(ucstr data, size_t size, void* ctx)
{
    (void)ctx;

    vws_buffer* out = NULL;
    vrtql_msg*  req = vrtql_msg_new();

    if (vrtql_msg_deserialize(req, data, size))
    {
        vrtql_msg* reply = vrtql_msg_new();
        cstr       tag   = vrtql_msg_get_routing(req, "t");
        cstr       id    = vrtql_msg_get_header(req, "id");

        reply->format = req->format;

        if (tag != NULL)
        {
            vrtql_msg_set_routing(reply, "t", tag);
        }

        if (id != NULL)
        {
            vrtql_msg_set_header(reply, "id", id);
        }

        vws_buffer_append( reply->content, (ucstr)REPLY_PREFIX,
                           strlen(REPLY_PREFIX) );
        vws_buffer_append( reply->content, req->content->data,
                           req->content->size );

        out = vrtql_msg_serialize(reply);
        vrtql_msg_free(reply);

        requests++;   // before the client can see the reply
    }

    vrtql_msg_free(req);

    return out;
}

static bool server_start(void)
{
    requests = 0;
    server   = (ws_echo){ .cert   = SSL_TEST_LOCALHOST_CERT,
                          .key    = SSL_TEST_LOCALHOST_KEY,
                          .opcode = BINARY_FRAME,
                          .answer = answer };

    return ws_echo_start(&server);
}

static void server_stop(void)
{
    ws_echo_stop(&server);
}

//------------------------------------------------------------------------------
// The client
//------------------------------------------------------------------------------

// The process-wide client SSL context is made by the first TLS connect. That
// connect does not trust the test certificate yet, so its result is not used.
static bool trust_test_certificate(void)
{
    if (vws_ssl_ctx == NULL)
    {
        vws_socket probe;
        vws_socket_ctor(&probe);
        probe.timeout = 1000;
        vws_socket_connect(&probe, "localhost", server.port, true);
        vws_socket_close(&probe);
        vws_buffer_free(probe.buffer);
    }

    return vws_ssl_ctx != NULL && ssl_test_trust_localhost(vws_ssl_ctx);
}

CTEST_DATA(test)
{
    vws_cnx* c;
    vrtql_rpc* rpc;
};

CTEST_SETUP(test)
{
    ASSERT_TRUE(server_start());
    ASSERT_TRUE(trust_test_certificate());

    char uri[64];
    snprintf(uri, sizeof(uri), "wss://localhost:%d/websocket", server.port);

    data->c = vws_cnx_new();
    ASSERT_TRUE(data->c != NULL);
    ASSERT_TRUE(vws_connect(data->c, uri));

    data->rpc = vrtql_rpc_new(data->c);

    // Enable tracing
    vws.tracelevel = VT_PROTOCOL;
}

CTEST_TEARDOWN(test)
{
    vws_cnx_free(data->c);
    vrtql_rpc_free(data->rpc);
    server_stop();
}

CTEST2(test, basic)
{
    // Create request message
    vrtql_msg* req = vrtql_msg_new();
    vrtql_msg_set_header(req, "id", "test.basic");
    vrtql_msg_set_content(req, content);

    vrtql_msg* reply = vrtql_rpc_exec(data->rpc, req);
    ASSERT_TRUE(reply != NULL);
    vrtql_msg_dump(reply);

    // The server answered one request, this one
    ASSERT_EQUAL(1, requests);

    cstr id = vrtql_msg_get_header(reply, "id");
    ASSERT_TRUE(id != NULL);
    ASSERT_STR("test.basic", id);

    char want[128];
    snprintf(want, sizeof(want), "%s%s", REPLY_PREFIX, content);
    ASSERT_EQUAL(strlen(want), reply->content->size);
    ASSERT_TRUE(memcmp(want, reply->content->data, strlen(want)) == 0);

    vrtql_msg_free(req);
    vrtql_msg_free(reply);
}

int main(int argc, const char* argv[])
{
    alarm(60);

    return ctest_main(argc, argv);
}
