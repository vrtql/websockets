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
// The server is mongoose on 127.0.0.1 with a port the system gives. Nothing
// leaves the machine. It reads the request with vrtql_msg_deserialize and
// builds its reply with vrtql_rpc_reply, as a vws server does.
//
// SELF-BOUNDING: alarm(60) for the whole program.

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "rpc.h"

#include "ssl_test_util.h"
#include "util/mongoose.h"

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"

#define REPLY_PREFIX "reply to: "

static cstr content = "content of the request";

//------------------------------------------------------------------------------
// The server
//------------------------------------------------------------------------------

typedef struct
{
    atomic_int stop;
    atomic_int running;    // 1 = listening, -1 = could not listen
    atomic_int requests;   // messages read and answered
    int        port;
    pthread_t  tid;
} rpc_server;

// Static: the thread may outlive a cell that fails.
static rpc_server server;

static void answer(struct mg_connection* c, struct mg_ws_message* wm)
{
    vrtql_msg* req = vrtql_msg_new();

    if (vrtql_msg_deserialize(req, (ucstr)wm->data.ptr, wm->data.len))
    {
        vrtql_msg* reply = vrtql_rpc_reply(req);   // same tag, same format
        cstr       id    = vrtql_msg_get_header(req, "id");

        if (id != NULL)
        {
            vrtql_msg_set_header(reply, "id", id);
        }

        vws_buffer_append( reply->content, (ucstr)REPLY_PREFIX,
                           strlen(REPLY_PREFIX) );
        vws_buffer_append( reply->content, req->content->data,
                           req->content->size );

        vws_buffer* out = vrtql_msg_serialize(reply);

        if (out != NULL)
        {
            server.requests++;   // before the client can see the reply
            mg_ws_send(c, out->data, out->size, WEBSOCKET_OP_BINARY);
            vws_buffer_free(out);
        }

        vrtql_msg_free(reply);
    }

    vrtql_msg_free(req);
}

static void server_fn( struct mg_connection* c, int ev, void* ev_data,
                       void* udata )
{
    (void)udata;

    if (ev == MG_EV_ACCEPT)
    {
        struct mg_tls_opts opts =
        {
            .cert    = SSL_TEST_LOCALHOST_CERT,
            .certkey = SSL_TEST_LOCALHOST_KEY,
        };

        mg_tls_init(c, &opts);
    }
    else if (ev == MG_EV_HTTP_MSG)
    {
        struct mg_http_message* hm = (struct mg_http_message*)ev_data;

        if (mg_http_match_uri(hm, "/websocket"))
        {
            mg_ws_upgrade(c, hm, NULL);
        }
    }
    else if (ev == MG_EV_WS_MSG)
    {
        answer(c, (struct mg_ws_message*)ev_data);
    }
}

static void* server_thread(void* arg)
{
    (void)arg;

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);

    struct mg_connection* l =
        mg_http_listen(&mgr, "wss://127.0.0.1:0", server_fn, NULL);

    if (l == NULL)
    {
        server.running = -1;
        mg_mgr_free(&mgr);
        return NULL;
    }

    server.port    = ntohs(l->loc.port);
    server.running = 1;

    while (server.stop == 0)
    {
        mg_mgr_poll(&mgr, 50);
    }

    mg_mgr_free(&mgr);
    vws_cleanup();

    return NULL;
}

static bool server_start(void)
{
    memset(&server, 0, sizeof(server));

    if (pthread_create(&server.tid, NULL, server_thread, NULL) != 0)
    {
        return false;
    }

    for (int i = 0; i < 250 && server.running == 0; i++)
    {
        vws_msleep(20);
    }

    return server.running == 1;
}

static void server_stop(void)
{
    server.stop = 1;
    pthread_join(server.tid, NULL);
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
    ASSERT_EQUAL(1, server.requests);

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
