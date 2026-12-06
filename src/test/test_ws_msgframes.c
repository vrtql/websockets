// test_ws_msgframes.c — Bound the number of frames in one fragmented message,
// on both the server path (ws_svr_process_frame) and the client path
// (process_frame).
//
// A byte cap (max_message_size) does not bound a flood of zero-length
// non-final frames: each one adds a queued frame and no bytes. The bound is a
// per-message count of queued non-final frames. The non-final frame that would
// be the VWS_MAX_MESSAGE_FRAMES-th (1024) of the message is not queued: the
// peer is sent a 1009 close and the connection is flagged closing. So frames
// 1..1023 are queued and frame 1024 is refused.
//
// Cells (both paths):
//   red_*       1100 zero-length fin=0 frames: one 1009 at frame 1024, 1023
//               queued. FAILS on a tree without the bound (no 1009, 1100
//               queued).
//   ctl1_*      1000 fin=0 frames then fin=1 (1 byte): delivered, no close.
//   ctl2_*      1100 complete one-frame messages in ONE vws_cnx_ingress:
//               no close, 1100 queued, 1100 pops.
//   boundary_*  1023 fin=0 frames then fin=1: delivered, no close (the last
//               allowed shape).
//   reset_*     two boundary messages on the same cnx: both delivered.
//
// The cells use only behaviour (queue length, close frame, flags) so the same
// file builds and runs on a tree without the bound (RED). The msg_frames field
// is asserted only where VWS_MAX_MESSAGE_FRAMES is defined (tree with the
// bound).
//
// Server path: #includes server.c (ws_svr_process_frame is static there), as
// test_svr_msgflood.c does; the 1009 reply is captured at the on_data_out seam.
// Client path: a vws_cnx_new() cnx, whose c->process is libvws process_frame;
// its close goes out through vws_socket_write on one end of a socketpair and
// is read back from the other end.
// Bounded: fixed sizes, alarm watchdog; drains and frees everything.

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"
#include "server.h"
#include "websocket.h"

#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <arpa/inet.h>

#include "../server.c"

static const int WATCHDOG_SECONDS = 60;

// Numbers of the bound (1024): frames 1..1023 queued, frame 1024 refused.
#define MF_FLOOD      1100
#define MF_QUEUED     1023
#define MF_REFUSED_AT 1024
#define MF_CTL1       1000

#if defined(VWS_MAX_MESSAGE_FRAMES)
// Tree with the bound: the numbers above follow from the default.
typedef char mf_default_is_1024[(VWS_MAX_MESSAGE_FRAMES == 1024u) ? 1 : -1];
#endif

//------------------------------------------------------------------------------
// Server path helpers (as test_svr_msgflood.c)
//------------------------------------------------------------------------------

// Zeroed handle: the 1002/1009 arms call svr_cnx_reply_and_close, whose
// uv_read_stop(cnx->handle) crashes on NULL; on a zeroed handle it returns 0.
static uv_tcp_t fake_handle;

static vws_cnx* make_server_cnx(vws_tcp_svr* s, vws_svr_cnx* svr_cnx)
{
    memset(svr_cnx, 0, sizeof(*svr_cnx));
    memset(&fake_handle, 0, sizeof(fake_handle));
    svr_cnx->server = s;
    svr_cnx->handle = (uv_stream_t*)&fake_handle;
    vws_cid_clear(&svr_cnx->cid);

    vws_cnx* c = vws_cnx_new();
    c->process = ws_svr_process_frame;
    c->data    = (char*)svr_cnx;
    return c;
}

static ucstr  captured_data  = NULL;
static size_t captured_size  = 0;
static int    captured_count = 0;

static void capture_data_out(vws_svr_data* data, void* x)
{
    (void)x;
    captured_count++;
    if (captured_data == NULL && data->size > 0)
    {
        captured_data = (ucstr)vws.malloc(data->size);
        memcpy(captured_data, data->data, data->size);
        captured_size = data->size;
    }
    vws_svr_data_free(data);
}

static void capture_reset(void)
{
    vws.free(captured_data);
    captured_data  = NULL;
    captured_size  = 0;
    captured_count = 0;
}

//------------------------------------------------------------------------------
// Common helpers
//------------------------------------------------------------------------------

// Hand one frame to the cnx's frame processor (server: ws_svr_process_frame,
// client: libvws process_frame).
static void feed(vws_cnx* c, const unsigned char* payload, size_t size,
                 unsigned char opcode, int fin)
{
    vws_frame* f = vws_frame_new(payload, size, opcode);
    f->fin       = fin;
    c->process(c, f);
}

// Feed n zero-length fin=0 frames (TEXT, then CONTINUATION). Stops after the
// frame that flags the cnx closing, as vws_cnx_ingress does ([F8]). Returns
// the 1-based number of the frame that flagged it closing, or 0 if none did.
static int feed_nonfinal(vws_cnx* c, int n)
{
    for (int i = 1; i <= n; i++)
    {
        feed(c, NULL, 0, i == 1 ? TEXT_FRAME : CONTINUATION_FRAME, 0);

        if (vws_is_flag(&c->flags, CNX_CLOSING))
        {
            return i;
        }
    }

    return 0;
}

static void drain_queue(vws_cnx* c)
{
    while (sc_queue_size(&c->queue) > 0)
    {
        vws_frame* f = sc_queue_del_last(&c->queue);
        vws_frame_free(f);
    }
}

// Pop one message; assert it exists and has @p size bytes.
static int pop_one(vws_cnx* c, size_t size)
{
    vws_msg* m = vws_msg_pop(c);
    if (m == NULL)
    {
        return 0;
    }
    int ok = (m->data->size == size);
    vws_msg_free(m);
    return ok;
}

// Append one serialized frame (masked if @p mask) to @p out.
static void wire_frame(vws_buffer* out, const void* data, size_t len,
                       unsigned char opcode, unsigned char fin, int mask)
{
    vws_frame* f  = vws_frame_new((ucstr)data, len, opcode);
    f->fin        = fin;
    f->mask       = mask ? 1 : 0;
    vws_buffer* b = vws_serialize(f);
    vws_buffer_append(out, b->data, b->size);
    vws_buffer_free(b);
}

// Client cnx on one end of a socketpair; what it writes is read from fds[1].
static vws_cnx* make_client_cnx(int fds[2])
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
    {
        return NULL;
    }

    vws_cnx* c     = vws_cnx_new();
    c->base.sockfd = fds[0];
    vws_socket_set_timeout(&c->base, 1);
    fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);
    return c;
}

// Read what the client wrote (non-blocking). Returns bytes read into buf.
static size_t client_sent(int fd, unsigned char* buf, size_t cap)
{
    size_t got = 0;
    while (got < cap)
    {
        ssize_t r = read(fd, buf + got, cap - got);
        if (r > 0) { got += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) { continue; }
        break;
    }
    return got;
}

//------------------------------------------------------------------------------
// Server path
//------------------------------------------------------------------------------

// 1100 zero-length fin=0 frames: exactly one 1009, at frame 1024, unmasked;
// CNX_CLOSING; 1023 queued.
CTEST(ws_msgframes, red_server)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    // No reply before the refused frame: check after every frame.
    int first_capture = 0;
    for (int i = 1; i <= MF_FLOOD; i++)
    {
        feed(c, NULL, 0, i == 1 ? TEXT_FRAME : CONTINUATION_FRAME, 0);

        if (captured_count > 0 && first_capture == 0)
        {
            first_capture = i;
        }
        if (vws_is_flag(&c->flags, CNX_CLOSING))
        {
            break;
        }
    }

    int queued = (int)sc_queue_size(&c->queue);
    printf("\n  red_server: first capture at frame %d, queued %d\n",
           first_capture, queued);

    ASSERT_EQUAL(MF_REFUSED_AT, first_capture);
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(MF_QUEUED, queued);

    // Exactly one block: an unmasked CLOSE 1009 (88 02 03 F1).
    const unsigned char exp[] = { 0x88, 0x02, 0x03, 0xF1 };
    ASSERT_EQUAL(1, captured_count);
    ASSERT_EQUAL((int)sizeof(exp), (int)captured_size);
    ASSERT_TRUE(memcmp(captured_data, exp, sizeof(exp)) == 0);

#if defined(VWS_MAX_MESSAGE_FRAMES)
    ASSERT_EQUAL(0, (int)c->msg_frames);
#endif

    drain_queue(c);
    vws_cnx_free(c);
    vws_tcp_svr_free(s);
    capture_reset();

    alarm(0);
}

// 1000 fin=0 frames then CONTINUATION fin=1 (1 byte): one message of 1 byte,
// no close.
CTEST(ws_msgframes, ctl1_server)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    ASSERT_EQUAL(0, feed_nonfinal(c, MF_CTL1));
    feed(c, (const unsigned char*)"Z", 1, CONTINUATION_FRAME, 1);

    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(0, captured_count);
#if defined(VWS_MAX_MESSAGE_FRAMES)
    ASSERT_EQUAL(0, (int)c->msg_frames);
#endif
    ASSERT_TRUE(pop_one(c, 1));
    ASSERT_EQUAL(0, (int)sc_queue_size(&c->queue));

    drain_queue(c);
    vws_cnx_free(c);
    vws_tcp_svr_free(s);
    capture_reset();

    alarm(0);
}

// 1100 complete one-frame messages (masked, 1 byte) in ONE vws_cnx_ingress:
// no close, 1100 queued, 1100 pops.
CTEST(ws_msgframes, ctl2_server)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    for (int i = 0; i < MF_FLOOD; i++)
    {
        wire_frame(c->base.buffer, "m", 1, TEXT_FRAME, 1, 1);
    }

    ssize_t n = vws_cnx_ingress(c);

    ASSERT_TRUE(n > 0);
    ASSERT_EQUAL(0, (int)c->base.buffer->size);
    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(0, captured_count);
    ASSERT_EQUAL(MF_FLOOD, (int)sc_queue_size(&c->queue));

    int pops = 0;
    while (pop_one(c, 1))
    {
        pops++;
    }
    ASSERT_EQUAL(MF_FLOOD, pops);

    drain_queue(c);
    vws_cnx_free(c);
    vws_tcp_svr_free(s);
    capture_reset();

    alarm(0);
}

// 1023 fin=0 frames then fin=1: delivered, no close.
CTEST(ws_msgframes, boundary_server)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    ASSERT_EQUAL(0, feed_nonfinal(c, MF_QUEUED));
    ASSERT_EQUAL(MF_QUEUED, (int)sc_queue_size(&c->queue));
    feed(c, (const unsigned char*)"Z", 1, CONTINUATION_FRAME, 1);

    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(0, captured_count);
    ASSERT_TRUE(pop_one(c, 1));

    drain_queue(c);
    vws_cnx_free(c);
    vws_tcp_svr_free(s);
    capture_reset();

    alarm(0);
}

// Two boundary messages on the same cnx: both delivered (count resets).
CTEST(ws_msgframes, reset_server)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    for (int k = 0; k < 2; k++)
    {
        ASSERT_EQUAL(0, feed_nonfinal(c, MF_QUEUED));
        feed(c, (const unsigned char*)"Z", 1, CONTINUATION_FRAME, 1);
        ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
        ASSERT_TRUE(pop_one(c, 1));
    }
    ASSERT_EQUAL(0, captured_count);

    drain_queue(c);
    vws_cnx_free(c);
    vws_tcp_svr_free(s);
    capture_reset();

    alarm(0);
}

//------------------------------------------------------------------------------
// Client path
//------------------------------------------------------------------------------

// 1100 zero-length fin=0 frames: CNX_CLOSING at frame 1024, 1023 queued, and
// exactly one CLOSE 1009 written to the socket.
CTEST(ws_msgframes, red_client)
{
    alarm(WATCHDOG_SECONDS);

    int fds[2];
    vws_cnx* c = make_client_cnx(fds);
    ASSERT_TRUE(c != NULL);

    int closed_at = feed_nonfinal(c, MF_FLOOD);
    int queued    = (int)sc_queue_size(&c->queue);

    unsigned char buf[256];
    size_t got = client_sent(fds[1], buf, sizeof(buf));
    printf("\n  red_client: closing at frame %d, queued %d, sent %zu bytes\n",
           closed_at, queued, got);

    ASSERT_EQUAL(MF_REFUSED_AT, closed_at);
    ASSERT_EQUAL(MF_QUEUED, queued);

    // One frame was sent and it is a CLOSE 1009 (client frames are masked;
    // vws_deserialize unmasks).
    ASSERT_TRUE(got > 0);
    vws_frame f;
    memset(&f, 0, sizeof(f));
    size_t consumed = 0;
    ASSERT_EQUAL(FRAME_COMPLETE, vws_deserialize(buf, got, &f, &consumed));
    ASSERT_EQUAL((int)got, (int)consumed);
    ASSERT_EQUAL(CLOSE_FRAME, f.opcode);
    ASSERT_TRUE(f.size >= 2);
    int code = (int)(int16_t)ntohs(*(uint16_t*)f.data);
    vws.free(f.data);
    ASSERT_EQUAL(WS_CLOSE_TOO_BIG, code);

#if defined(VWS_MAX_MESSAGE_FRAMES)
    ASSERT_EQUAL(0, (int)c->msg_frames);
#endif

    drain_queue(c);
    close(fds[1]);
    vws_cnx_free(c);

    alarm(0);
}

CTEST(ws_msgframes, ctl1_client)
{
    alarm(WATCHDOG_SECONDS);

    int fds[2];
    vws_cnx* c = make_client_cnx(fds);
    ASSERT_TRUE(c != NULL);

    ASSERT_EQUAL(0, feed_nonfinal(c, MF_CTL1));
    feed(c, (const unsigned char*)"Z", 1, CONTINUATION_FRAME, 1);

    unsigned char buf[64];
    ASSERT_EQUAL(0, (int)client_sent(fds[1], buf, sizeof(buf)));
    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
#if defined(VWS_MAX_MESSAGE_FRAMES)
    ASSERT_EQUAL(0, (int)c->msg_frames);
#endif
    ASSERT_TRUE(pop_one(c, 1));
    ASSERT_EQUAL(0, (int)sc_queue_size(&c->queue));

    drain_queue(c);
    close(fds[1]);
    vws_cnx_free(c);

    alarm(0);
}

// 1100 complete one-frame messages (unmasked, as from a server) in ONE
// vws_cnx_ingress.
CTEST(ws_msgframes, ctl2_client)
{
    alarm(WATCHDOG_SECONDS);

    int fds[2];
    vws_cnx* c = make_client_cnx(fds);
    ASSERT_TRUE(c != NULL);

    for (int i = 0; i < MF_FLOOD; i++)
    {
        wire_frame(c->base.buffer, "m", 1, TEXT_FRAME, 1, 0);
    }

    ssize_t n = vws_cnx_ingress(c);

    unsigned char buf[64];
    ASSERT_TRUE(n > 0);
    ASSERT_EQUAL(0, (int)c->base.buffer->size);
    ASSERT_EQUAL(0, (int)client_sent(fds[1], buf, sizeof(buf)));
    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(MF_FLOOD, (int)sc_queue_size(&c->queue));

    int pops = 0;
    while (pop_one(c, 1))
    {
        pops++;
    }
    ASSERT_EQUAL(MF_FLOOD, pops);

    drain_queue(c);
    close(fds[1]);
    vws_cnx_free(c);

    alarm(0);
}

CTEST(ws_msgframes, boundary_client)
{
    alarm(WATCHDOG_SECONDS);

    int fds[2];
    vws_cnx* c = make_client_cnx(fds);
    ASSERT_TRUE(c != NULL);

    ASSERT_EQUAL(0, feed_nonfinal(c, MF_QUEUED));
    ASSERT_EQUAL(MF_QUEUED, (int)sc_queue_size(&c->queue));
    feed(c, (const unsigned char*)"Z", 1, CONTINUATION_FRAME, 1);

    unsigned char buf[64];
    ASSERT_EQUAL(0, (int)client_sent(fds[1], buf, sizeof(buf)));
    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_TRUE(pop_one(c, 1));

    drain_queue(c);
    close(fds[1]);
    vws_cnx_free(c);

    alarm(0);
}

CTEST(ws_msgframes, reset_client)
{
    alarm(WATCHDOG_SECONDS);

    int fds[2];
    vws_cnx* c = make_client_cnx(fds);
    ASSERT_TRUE(c != NULL);

    for (int k = 0; k < 2; k++)
    {
        ASSERT_EQUAL(0, feed_nonfinal(c, MF_QUEUED));
        feed(c, (const unsigned char*)"Z", 1, CONTINUATION_FRAME, 1);
        ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
        ASSERT_TRUE(pop_one(c, 1));
    }

    unsigned char buf[64];
    ASSERT_EQUAL(0, (int)client_sent(fds[1], buf, sizeof(buf)));

    drain_queue(c);
    close(fds[1]);
    vws_cnx_free(c);

    alarm(0);
}

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
