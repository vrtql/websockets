#include "server.h"
#include "message.h"

#define CTEST_MAIN
#include "ctest.h"
#include "common.h"

#include <unistd.h>
#include <signal.h>

cstr server_host = "127.0.0.1";
int  server_port = 8181;
cstr uri         = "ws://localhost:8181/websocket";
cstr content     = "Lorem ipsum dolor sit amet";

// Server function to process messages. Runs in context of worker thread.
void process(vws_svr* s, vws_cid_t cid, vrtql_msg* m, void* ctx)
{
    vrtql_msg_svr* server = (vrtql_msg_svr*)s;

    vws.trace(VL_INFO, "process (%lu) %p", cid, m);

    // Echo back. Note: You should always set reply messages format to the
    // format of the connection.

    // Create reply message
    vrtql_msg* reply = vrtql_msg_new();
    reply->format    = m->format;

    // Copy content
    ucstr data  = m->content->data;
    size_t size = m->content->size;
    vws_buffer_append(reply->content, data, size);

    // Send. We don't free message as send() does it for us.
    server->send(s, cid, reply, NULL);

    // Clean up request
    vrtql_msg_free(m);
}

void server_thread(void* arg)
{
    vrtql_msg_svr* server = (vrtql_msg_svr*)arg;
    vws.tracelevel        = VT_THREAD;
    ((vws_tcp_svr*)server)->trace = vws.tracelevel;

    // Exercise the vrtql_msg_svr run wrapper (forwards to the base run).
    vrtql_msg_svr_run(server, server_host, server_port);

    vws_cleanup();
}

void client_thread(void* arg)
{
    vws_cnx* cnx = vws_cnx_new();

    while (vws_connect(cnx, uri) == false)
    {
        vws.trace(VL_ERROR, "[client]: connecting %s", uri);
    }

    cstr payload = "payload";

    int i = 0;
    while (true)
    {
        if (i++ > 10)
        {
            break;
        }

        // Create
        vrtql_msg* request = vrtql_msg_new();
        vrtql_msg_set_content(request, payload);

        // Send
        while (vrtql_msg_send(cnx, request) < 0)
        {
            if (vws_socket_is_connected((vws_socket*)cnx) == false)
            {
                goto restart;
            }
        }

        // Receive
        vrtql_msg* reply = NULL;

        while (reply == NULL)
        {
            printf("vrtql_msg_recv(cnx)\n");
            reply = vrtql_msg_recv(cnx);
            if (vws_socket_is_connected((vws_socket*)cnx) == false)
            {
                goto restart;
            }
        }

        // Check
        ucstr content = reply->content->data;
        size_t size   = reply->content->size;
        ASSERT_TRUE(strncmp(payload, (cstr)content, size) == 0);
        vrtql_msg_free(reply);

restart:

        // Cleanup
        vrtql_msg_free(request);
    }

    // Disconnect
    vws_disconnect(cnx);
    vws_cnx_free(cnx);

    vws_cleanup();
}

void client_test(int iterations, int nt)
{
    for (int i = 0; i < iterations; i++)
    {
        uv_thread_t* threads = vws.malloc(sizeof(uv_thread_t) * nt);

        for (int i = 0; i < nt; i++)
        {
            uv_thread_create(&threads[i], client_thread, NULL);
            vws.trace(VL_INFO, "started client thread %p", threads[i]);
        }

        for (int i = 0; i < nt; i++)
        {
            uv_thread_join(&threads[i]);
            vws.trace(VL_INFO, "stopped client thread %p", threads[i]);
        }

        free(threads);
    }
}

CTEST(test_msg_server, echo)
{
    vrtql_msg_svr* server = vrtql_msg_svr_new(10, 0, 0);
    server->process       = process;

    uv_thread_t server_tid;
    uv_thread_create(&server_tid, server_thread, server);

    // Wait for server to start up
    while (vws_tcp_svr_state((vws_tcp_svr*)server) != VS_RUNNING)
    {
        vws_msleep(100);
    }

    client_test(5, 50);

    // Shutdown

    // Need to give the server time to properly send out CLOSE frames, etc. If
    // we don't give it time, then it will it may fail to complete sending
    // CLOSE_FRAME ws_svr_process_frame() and look like a memory leak in
    // valgrind.
    sleep(1);

    // Shutdown server
    vws_tcp_svr_stop((vws_tcp_svr*)server);
    uv_thread_join(&server_tid);
    vrtql_msg_svr_free(server);
}

//------------------------------------------------------------------------------
// Map-entry limit (vsa f6d6a9fc09): a client message with 65 routing entries
// ends the connection; control: 64 entries get the echo and the connection
// stays open. The file has no watchdog, so the cell brings its own bound:
// alarm(30) for the whole cell, and each wait is 2 s (40 polls of 50 ms).
//------------------------------------------------------------------------------

static const int S2_ALARM_SECONDS = 30;
static const int S2_POLLS         = 40;   // x 50 ms = 2 s per wait

// MessagePack: routing map32 of r entries ("kNNNNN": "v"), empty headers,
// content bin8 "payload".
static unsigned char* s2_mpack(uint32_t r, size_t* len)
{
    size_t         cap = 32 + (size_t)r * 10;
    unsigned char* b   = (unsigned char*)vws.malloc(cap);
    size_t         n   = 0;

    b[n++] = 0x93;
    b[n++] = 0xdf;
    b[n++] = (unsigned char)(r >> 24);
    b[n++] = (unsigned char)(r >> 16);
    b[n++] = (unsigned char)(r >> 8);
    b[n++] = (unsigned char)(r);

    for (uint32_t i = 0; i < r; i++)
    {
        char key[16];   // "k" + up to 10 digits; 6 bytes are sent
        snprintf(key, sizeof(key), "k%05u", (unsigned)i);
        b[n++] = 0xa6;
        memcpy(b + n, key, 6);
        n += 6;
        b[n++] = 0xa1;
        b[n++] = 'v';
    }

    b[n++] = 0x80;
    b[n++] = 0xc4;
    b[n++] = 7;
    memcpy(b + n, "payload", 7);
    n += 7;

    *len = n;

    return b;
}

// Connect a client (bounded tries); each receive waits at most 50 ms.
static vws_cnx* s2_connect(void)
{
    vws_cnx* c = vws_cnx_new();

    for (int i = 0; i < S2_POLLS; i++)
    {
        if (vws_connect(c, uri) == true)
        {
            ((vws_socket*)c)->timeout = 50;   // ms, per receive
            return c;
        }

        vws_msleep(50);
    }

    return c;
}

// Send r routing entries as one binary frame.
static void s2_send(vws_cnx* c, uint32_t r)
{
    size_t         len;
    unsigned char* b = s2_mpack(r, &len);
    vws_frame_send_binary(c, b, len);
    vws.free(b);
}

// Wait (2 s) for the echo; true if it came.
static bool s2_wait_reply(vws_cnx* c)
{
    for (int i = 0; i < S2_POLLS; i++)
    {
        vrtql_msg* reply = vrtql_msg_recv(c);

        if (reply != NULL)
        {
            vrtql_msg_free(reply);
            return true;
        }

        if (vws_socket_is_connected((vws_socket*)c) == false)
        {
            return false;
        }
    }

    return false;
}

// Wait (2 s) for the connection to end; true if it did.
static bool s2_wait_closed(vws_cnx* c)
{
    for (int i = 0; i < S2_POLLS; i++)
    {
        if (vws_socket_is_connected((vws_socket*)c) == false)
        {
            return true;
        }

        vrtql_msg* reply = vrtql_msg_recv(c);

        if (reply != NULL)
        {
            vrtql_msg_free(reply);
        }
    }

    return vws_socket_is_connected((vws_socket*)c) == false;
}

CTEST(test_msg_server, S2_msg_65_entries_closes)
{
    alarm(S2_ALARM_SECONDS);

    vrtql_msg_svr* server = vrtql_msg_svr_new(10, 0, 0);
    server->process       = process;

    uv_thread_t server_tid;
    uv_thread_create(&server_tid, server_thread, server);

    while (vws_tcp_svr_state((vws_tcp_svr*)server) != VS_RUNNING)
    {
        vws_msleep(50);
    }

    // Control: 64 entries -> the echo comes and the connection stays open.
    vws_cnx* a = s2_connect();
    s2_send(a, 64);
    bool a_reply = s2_wait_reply(a);
    bool a_open  = vws_socket_is_connected((vws_socket*)a);

    // 65 entries -> the connection ends.
    vws_cnx* b = s2_connect();
    s2_send(b, 65);
    bool b_closed = s2_wait_closed(b);

    bool p = a_reply && a_open && b_closed;

    printf("CELL S2 %s n=64 reply=%d open=%d; n=65 closed=%d\n",
           p ? "PASS" : "FAIL", (int)a_reply, (int)a_open, (int)b_closed);
    fflush(stdout);

    vws_disconnect(a);
    vws_cnx_free(a);

    if (vws_socket_is_connected((vws_socket*)b) == true)
    {
        vws_disconnect(b);
    }

    vws_cnx_free(b);

    // Let the server send its CLOSE frames (as the echo cell does).
    sleep(1);

    vws_tcp_svr_stop((vws_tcp_svr*)server);
    uv_thread_join(&server_tid);
    vrtql_msg_svr_free(server);

    alarm(0);

    ASSERT_TRUE(a_reply);
    ASSERT_TRUE(a_open);
    ASSERT_TRUE(b_closed);
}

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
