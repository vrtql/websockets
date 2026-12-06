// test_svr_msgflood.c — Bound the reassembled-message size on the
// broker ingress (fragmentation memory-exhaustion DoS + no-false-positive).
//
// BUG (pre-fix): ws_svr_process_frame queued every TEXT/BINARY/CONTINUATION
// frame into the per-connection reassembly queue with no cap on aggregate bytes;
// a peer streaming CONTINUATION frames (fin=0) grew it without bound -> OOM.
//
// FIX: accumulate f->size per in-progress message; when the aggregate exceeds
// cnx->max_message_size (default VWS_MAX_MESSAGE_SIZE = 64 MiB, settable), send a
// 1009 (Message Too Big) close, flag the connection closing, and stop queuing.
// Reset the aggregate when a message completes (fin=1).
//
// CELL 1 (cap_enforced): flood the ingress with continuation frames whose
// AGGREGATE exceeds 64 MiB (a byte cap -- many tiny frames would stay UNDER it
// and correctly NOT trip). GREEN: bytes were tracked, the cap fired (queue did
// NOT retain the whole flood), the connection is flagged closing, and a 1009
// CLOSE frame was emitted to the client.
// CELL 2 (control): a legit multi-frame message UNDER the cap still assembles
// and delivers, and does not trip the cap -- proves no false-positive.
//
// SUBJECT, NOT MODIFIED. #includes server.c so ws_svr_process_frame is the
// isolated copy. Bounded (fixed sizes, watchdog); drains + frees everything.

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"
#include "server.h"
#include "websocket.h"

#include <unistd.h>
#include <signal.h>
#include <arpa/inet.h>

#include "../server.c"

// [2b7c] RAND_bytes injection (ld --wrap, see CMakeLists.txt). Stays armed while
// g_rand_fail is set, so every RAND_bytes call in the window fails; g_rand_calls
// counts the calls.
extern int __real_RAND_bytes(unsigned char* b, int n);
static int g_rand_fail = 0, g_rand_calls = 0;

int __wrap_RAND_bytes(unsigned char* b, int n)
{
    g_rand_calls++;
    if (g_rand_fail)
    {
        return 0;
    }
    return __real_RAND_bytes(b, n);
}

static const int WATCHDOG_SECONDS = 60;

// Wire a vws_cnx to the server-side frame processor with a minimal server so the
// breach path's close-send (vws_svr_data_new + vws_tcp_svr_send) has a real
// responses queue to land in.
// [18b4] A zeroed handle for the synthetic cnx: the 1002/1009 arms call
// svr_cnx_reply_and_close, whose uv_read_stop(cnx->handle) crashes on NULL.
// libuv 1.40 uv_read_stop returns 0 untouched on a handle that is not reading
// (flags 0, unix/stream.c:1590-1592).
static uv_tcp_t fake_handle;

static vws_cnx* make_server_cnx(vws_tcp_svr* s, vws_svr_cnx* svr_cnx)
{
    memset(svr_cnx, 0, sizeof(*svr_cnx));
    memset(&fake_handle, 0, sizeof(fake_handle));
    svr_cnx->server = s;
    svr_cnx->handle = (uv_stream_t*)&fake_handle;
    vws_cid_clear(&svr_cnx->cid);

    vws_cnx* c   = vws_cnx_new();
    c->process   = ws_svr_process_frame;
    c->data      = (char*)svr_cnx;
    return c;
}

static void feed(vws_cnx* c, const unsigned char* payload, size_t size,
                 unsigned char opcode, int fin)
{
    vws_frame* f = vws_frame_new(payload, size, opcode);
    f->fin       = fin;
    ws_svr_process_frame(c, f);
}

// [vws SV2] The breach path now sends its 1009 TOO_BIG close reply through
// cnx->server->on_data_out (the loop-thread direct-write seam) instead of the
// blocking responses queue_push it used before. This test drives
// ws_svr_process_frame with a SYNTHETIC cnx that has no cid in the address pool,
// so the real on_data_out (svr_client_data_out) would just free the reply on its
// "connection no longer exists" arm and the reply would be unobservable. Install
// a capture hook in its place: it takes ownership of the data exactly as the real
// on_data_out does (copy the bytes we assert on, then free the block).
static ucstr  captured_data  = NULL;
static size_t captured_size  = 0;
static int    captured_count = 0;
static uint64_t captured_flags = 0;  // [18b4] flags of the first captured reply

static void capture_data_out(vws_svr_data* data, void* x)
{
    (void)x;
    captured_count++;
    if (captured_data == NULL && data->size > 0)
    {
        captured_data = (ucstr)vws.malloc(data->size);
        memcpy(captured_data, data->data, data->size);
        captured_size = data->size;
        captured_flags = (uint64_t)data->flags;
    }
    vws_svr_data_free(data);
}

CTEST(svr_msgflood, cap_enforced)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);

    // Fresh connection defaults to the 64 MiB message cap (proves the default).
    ASSERT_TRUE(c->max_message_size == VWS_MAX_MESSAGE_SIZE);

    // [vws SV2] Observe the breach path's 1009 reply at the on_data_out seam.
    captured_data  = NULL;
    captured_size  = 0;
    captured_count = 0;
    captured_flags = 0;
    s->on_data_out = capture_data_out;

    // Flood: 65 x 1 MiB continuation frames (fin=0) -> aggregate 65 MiB > 64 MiB.
    // A byte cap, so this is what trips it -- not frame count.
    const size_t chunk = 1024u * 1024u;   // 1 MiB
    unsigned char* buf = (unsigned char*)vws.malloc(chunk);
    memset(buf, 0xCD, chunk);
    for (int i = 0; i < 65; i++)
    {
        feed(c, buf, chunk, i == 0 ? BINARY_FRAME : CONTINUATION_FRAME, 0);
    }
    vws.free(buf);

    // GREEN: bytes tracked + cap fired + connection closing + queue bounded.
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);        // connection closed
    ASSERT_EQUAL(0, (int)c->msg_bytes);                // reset on breach
    ASSERT_TRUE((int)sc_queue_size(&c->queue) < 65);   // did NOT retain the flood

    // 1009 CLOSE emitted to the client via on_data_out (SV2: direct-write seam,
    // not the responses queue). The capture hook holds its serialized bytes.
    ASSERT_TRUE(captured_count >= 1);
    ASSERT_TRUE(captured_data != NULL);
    ASSERT_TRUE((captured_flags & VWS_SVR_STATE_CLOSE_AFTER_WRITE) != 0); // [18b4]
    vws_frame close_f;
    size_t consumed = 0;
    fs_t st = vws_deserialize(captured_data, captured_size, &close_f, &consumed);
    ASSERT_EQUAL(FRAME_COMPLETE, st);
    ASSERT_EQUAL(CLOSE_FRAME, close_f.opcode);
    ASSERT_TRUE(close_f.size >= 2);
    int16_t code = (int16_t)ntohs(*(uint16_t*)close_f.data);
    ASSERT_EQUAL(WS_CLOSE_TOO_BIG, code);              // 1009 Message Too Big
    vws.free(close_f.data);
    vws.free(captured_data);
    captured_data = NULL;

    // Teardown: drain retained frames + free cnx + server.
    vws_frame* f;
    while (sc_queue_size(&c->queue) > 0)
    {
        f = sc_queue_del_last(&c->queue);
        vws_frame_free(f);
    }
    vws_cnx_free(c);
    vws_tcp_svr_free(s);

    alarm(0);
}

CTEST(svr_msgflood, under_cap_control)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);

    // A legit fragmented message well under the cap: 3 small frames, final fin=1.
    feed(c, (const unsigned char*)"AAA", 3, TEXT_FRAME,         0);
    feed(c, (const unsigned char*)"BBB", 3, CONTINUATION_FRAME, 0);
    feed(c, (const unsigned char*)"CCC", 3, CONTINUATION_FRAME, 1);

    // No false-positive: connection NOT closed, aggregate reset after the fin=1
    // completion, no close emitted.
    ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);
    ASSERT_EQUAL(0, (int)c->msg_bytes);
    ASSERT_EQUAL(0, (int)s->responses.size);

    // Delivers: the complete message assembles (9 bytes across 3 frames).
    vws_msg* m = vws_msg_pop(c);
    ASSERT_TRUE(m != NULL);
    ASSERT_EQUAL(9, (int)m->data->size);
    vws_msg_free(m);

    vws_cnx_free(c);
    vws_tcp_svr_free(s);

    alarm(0);
}

//------------------------------------------------------------------------------
// fragment order: a CONTINUATION needs an open message; a TEXT/BINARY may not
// start while one is open. Otherwise the client is sent a 1002 close.
//------------------------------------------------------------------------------

static void capture_reset(void)
{
    vws.free(captured_data);
    captured_data  = NULL;
    captured_size  = 0;
    captured_count = 0;
    captured_flags = 0;
}

// Opcode of the first captured frame, or -1 if nothing was captured, -2 if it
// does not parse. *code gets the close code for a CLOSE frame.
static int captured_opcode(int* code)
{
    *code = -1;

    if (captured_data == NULL)
    {
        return -1;
    }

    vws_frame f;
    memset(&f, 0, sizeof(f));
    size_t consumed = 0;

    if (vws_deserialize(captured_data, captured_size, &f, &consumed)
        != FRAME_COMPLETE)
    {
        vws.free(f.data);
        return -2;
    }

    if (f.opcode == CLOSE_FRAME && f.size >= 2)
    {
        *code = (int)(int16_t)ntohs(*(uint16_t*)f.data);
    }

    int oc = f.opcode;
    vws.free(f.data);
    return oc;
}

static void drain_and_free(vws_cnx* c, vws_tcp_svr* s)
{
    vws_frame* f;
    while (sc_queue_size(&c->queue) > 0)
    {
        f = sc_queue_del_last(&c->queue);
        vws_frame_free(f);
    }
    vws_cnx_free(c);
    vws_tcp_svr_free(s);
    capture_reset();
}

CTEST(svr_msgflood, frag_new_data_while_open)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    feed(c, (const unsigned char*)"\xAA", 1, BINARY_FRAME, 0);
    feed(c, (const unsigned char*)"\xBB", 1, TEXT_FRAME,   1);

    int code = 0;
    ASSERT_TRUE(captured_count >= 1);
    ASSERT_EQUAL(CLOSE_FRAME, captured_opcode(&code));
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, code);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
    ASSERT_TRUE((captured_flags & VWS_SVR_STATE_CLOSE_AFTER_WRITE) != 0); // [18b4]
    ASSERT_EQUAL(1, (int)sc_queue_size(&c->queue));
    vws_msg* m = vws_msg_pop(c);
    if (m != NULL)
    {
        printf("frag_new_data_while_open: opcode=%d size=%d\n",
               (int)m->opcode, (int)m->data->size);
        vws_msg_free(m);
    }
    ASSERT_TRUE(m == NULL);

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, frag_bare_continuation)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    feed(c, (const unsigned char*)"\xBB", 1, CONTINUATION_FRAME, 1);

    int code = 0;
    ASSERT_TRUE(captured_count >= 1);
    ASSERT_EQUAL(CLOSE_FRAME, captured_opcode(&code));
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, code);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
    ASSERT_TRUE((captured_flags & VWS_SVR_STATE_CLOSE_AFTER_WRITE) != 0); // [18b4]
    ASSERT_EQUAL(0, (int)sc_queue_size(&c->queue));

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, frag_fragmented_then_new)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    feed(c, (const unsigned char*)"aa", 2, TEXT_FRAME,         0);
    feed(c, (const unsigned char*)"bb", 2, CONTINUATION_FRAME, 1);
    feed(c, (const unsigned char*)"cc", 2, BINARY_FRAME,       1);

    ASSERT_EQUAL(0, captured_count);
    ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);

    vws_msg* m1 = vws_msg_pop(c);
    ASSERT_TRUE(m1 != NULL);
    ASSERT_EQUAL(TEXT_FRAME, m1->opcode);
    ASSERT_DATA((const unsigned char*)"aabb", 4, m1->data->data, m1->data->size);
    vws_msg_free(m1);

    vws_msg* m2 = vws_msg_pop(c);
    ASSERT_TRUE(m2 != NULL);
    ASSERT_EQUAL(BINARY_FRAME, m2->opcode);
    ASSERT_DATA((const unsigned char*)"cc", 2, m2->data->data, m2->data->size);
    vws_msg_free(m2);

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, frag_control_frame_inside)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    feed(c, (const unsigned char*)"AA", 2, TEXT_FRAME,         0);
    feed(c, (const unsigned char*)"P",  1, PING_FRAME,         1);
    feed(c, (const unsigned char*)"BB", 2, CONTINUATION_FRAME, 1);

    ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);

    // The PING's PONG may be captured; nothing captured may be a CLOSE.
    int code = 0;
    if (captured_count > 0)
    {
        ASSERT_TRUE(captured_opcode(&code) != CLOSE_FRAME);
    }

    vws_msg* m = vws_msg_pop(c);
    ASSERT_TRUE(m != NULL);
    ASSERT_EQUAL(TEXT_FRAME, m->opcode);
    ASSERT_DATA((const unsigned char*)"AABB", 4, m->data->data, m->data->size);
    vws_msg_free(m);

    drain_and_free(c, s);
    alarm(0);
}

//------------------------------------------------------------------------------
// frame header checks, through the real ingress: bytes go
// into the cnx input buffer and vws_cnx_ingress parses them (vws_deserialize)
// and hands each frame to ws_svr_process_frame. Client frames are masked with
// key 00 00 00 00, so the payload bytes stay literal.
//------------------------------------------------------------------------------

static ssize_t ingress_bytes(vws_cnx* c, const unsigned char* bytes, size_t n)
{
    vws_buffer_append(c->base.buffer, (ucstr)bytes, n);
    return vws_cnx_ingress(c);
}

CTEST(svr_msgflood, hdr_ingress_masked_ok)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    unsigned char bytes[] = { 0x81, 0x82, 0x00, 0x00, 0x00, 0x00, 'h', 'i' };
    ssize_t rc = ingress_bytes(c, bytes, sizeof(bytes));

    ASSERT_TRUE(rc > 0);
    ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);
    ASSERT_EQUAL(0, captured_count);

    vws_msg* m = vws_msg_pop(c);
    ASSERT_TRUE(m != NULL);
    ASSERT_EQUAL(TEXT_FRAME, m->opcode);
    ASSERT_DATA((const unsigned char*)"hi", 2, m->data->data, m->data->size);
    vws_msg_free(m);

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, hdr_ping_oversize)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    unsigned char bytes[8 + 126];
    bytes[0] = 0x89;
    bytes[1] = 0xFE;
    bytes[2] = 0x00;
    bytes[3] = 0x7E;
    memset(bytes + 4, 0x00, 4);
    memset(bytes + 8, 'p', 126);
    ssize_t rc = ingress_bytes(c, bytes, sizeof(bytes));

    if (captured_count > 0)
    {
        int code = 0;
        printf("hdr_ping_oversize: captured opcode=%d size=%d\n",
               captured_opcode(&code), (int)captured_size);
    }

    ASSERT_EQUAL(-1, (int)rc);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
    ASSERT_EQUAL(0, captured_count);

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, hdr_ping_fin0)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    unsigned char bytes[] = { 0x09, 0x81, 0x00, 0x00, 0x00, 0x00, 0xAA };
    ssize_t rc = ingress_bytes(c, bytes, sizeof(bytes));

    ASSERT_EQUAL(-1, (int)rc);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
    ASSERT_EQUAL(0, captured_count);

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, hdr_rsv1_text)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    unsigned char bytes[] = { 0xC1, 0x81, 0x00, 0x00, 0x00, 0x00, 0xAA };
    ssize_t rc = ingress_bytes(c, bytes, sizeof(bytes));

    ASSERT_EQUAL(-1, (int)rc);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);

    vws_msg* m = vws_msg_pop(c);
    if (m != NULL)
    {
        printf("hdr_rsv1_text: opcode=%d size=%d\n", (int)m->opcode,
               (int)m->data->size);
        vws_msg_free(m);
    }
    ASSERT_TRUE(m == NULL);

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, hdr_unknown_op)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    unsigned char bytes[] = { 0x83, 0x80, 0x00, 0x00, 0x00, 0x00 };
    ssize_t rc = ingress_bytes(c, bytes, sizeof(bytes));

    ASSERT_EQUAL(-1, (int)rc);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);

    drain_and_free(c, s);
    alarm(0);
}

CTEST(svr_msgflood, unmasked_text_accepted)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    // The server accepts unmasked client frames by design: internal links
    // (broker-to-broker, client-to-vsa) send unmasked in server mode.
    unsigned char bytes[] = { 0x81, 0x02, 'h', 'i' };
    ssize_t rc = ingress_bytes(c, bytes, sizeof(bytes));

    ASSERT_TRUE(rc > 0);

    vws_msg* m = vws_msg_pop(c);
    ASSERT_TRUE(m != NULL);
    ASSERT_EQUAL(TEXT_FRAME, m->opcode);
    ASSERT_DATA((const unsigned char*)"hi", 2, m->data->data, m->data->size);
    vws_msg_free(m);

    ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);
    ASSERT_EQUAL(0, captured_count);

    drain_and_free(c, s);
    alarm(0);
}

//------------------------------------------------------------------------------
// Server replies are unmasked (RFC 6455 5.1: a server must not mask the frames
// it sends). The checks read the bytes the server hands to on_data_out
// directly: vws_deserialize decodes masked and unmasked frames alike, so it
// cannot tell them apart. An unmasked frame with a payload under 126 bytes is
// exactly 2 header bytes + payload; a masked one has the mask bit (0x80 of
// byte 1) set and 4 more bytes for the masking key.
//------------------------------------------------------------------------------

// Assert the server sent exactly one block and that it is, byte for byte,
// the unmasked frame @p exp (byte 0 whole: FIN, RSV and opcode).
#define ASSERT_CAPTURED_UNMASKED(exp)                                      \
    do                                                                     \
    {                                                                      \
        ASSERT_EQUAL(1, captured_count);                                   \
        ASSERT_EQUAL((int)sizeof(exp), (int)captured_size);                \
        ASSERT_TRUE(memcmp(captured_data, (exp), sizeof(exp)) == 0);       \
    } while (0)

// CLOSE from the client: the echo is 88 02 03 E8 (1000, unmasked).
CTEST(svr_msgflood, svr_close_echo_unmasked)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    const unsigned char code[] = { 0x03, 0xE8 };
    feed(c, code, sizeof(code), CLOSE_FRAME, 1);

    const unsigned char exp[] = { 0x88, 0x02, 0x03, 0xE8 };
    ASSERT_CAPTURED_UNMASKED(exp);

    drain_and_free(c, s);
    alarm(0);
}

// Fragment-order violation (bare CONTINUATION): 88 02 03 EA (1002, unmasked).
CTEST(svr_msgflood, svr_close_1002_unmasked)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    feed(c, (const unsigned char*)"\xBB", 1, CONTINUATION_FRAME, 1);

    const unsigned char exp[] = { 0x88, 0x02, 0x03, 0xEA };
    ASSERT_CAPTURED_UNMASKED(exp);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
    ASSERT_TRUE((captured_flags & VWS_SVR_STATE_CLOSE_AFTER_WRITE) != 0); // [18b4]

    drain_and_free(c, s);
    alarm(0);
}

// Message over the per-connection cap (lowered to 16 bytes so the cell stays
// cheap): 88 02 03 F1 (1009, unmasked).
CTEST(svr_msgflood, svr_close_1009_unmasked)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    c->max_message_size = 16;

    unsigned char buf[17];
    memset(buf, 0xCD, sizeof(buf));
    feed(c, buf, sizeof(buf), BINARY_FRAME, 0);

    const unsigned char exp[] = { 0x88, 0x02, 0x03, 0xF1 };
    ASSERT_CAPTURED_UNMASKED(exp);
    ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
    ASSERT_TRUE((captured_flags & VWS_SVR_STATE_CLOSE_AFTER_WRITE) != 0); // [18b4]

    drain_and_free(c, s);
    alarm(0);
}

// PING "hi": the PONG is 8A 02 68 69 (payload echoed, unmasked).
CTEST(svr_msgflood, svr_pong_unmasked)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    feed(c, (const unsigned char*)"hi", 2, PING_FRAME, 1);

    const unsigned char exp[] = { 0x8A, 0x02, 0x68, 0x69 };
    ASSERT_CAPTURED_UNMASKED(exp);
    ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);

    drain_and_free(c, s);
    alarm(0);
}

// PING with an empty payload: the PONG is 8A 00.
CTEST(svr_msgflood, svr_pong_empty_unmasked)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    feed(c, NULL, 0, PING_FRAME, 1);

    const unsigned char exp[] = { 0x8A, 0x00 };
    ASSERT_CAPTURED_UNMASKED(exp);

    drain_and_free(c, s);
    alarm(0);
}

// PING "hi" through the real ingress (masked client frame, key 00 00 00 00):
// the PONG is 8A 02 68 69.
CTEST(svr_msgflood, svr_ingress_ping_unmasked)
{
    alarm(WATCHDOG_SECONDS);

    vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
    ASSERT_TRUE(s != NULL);
    vws_svr_cnx svr_cnx;
    vws_cnx* c = make_server_cnx(s, &svr_cnx);
    capture_reset();
    s->on_data_out = capture_data_out;

    unsigned char bytes[] = { 0x89, 0x82, 0x00, 0x00, 0x00, 0x00, 'h', 'i' };
    ssize_t rc = ingress_bytes(c, bytes, sizeof(bytes));
    ASSERT_TRUE(rc >= 0);

    const unsigned char exp[] = { 0x8A, 0x02, 0x68, 0x69 };
    ASSERT_CAPTURED_UNMASKED(exp);
    ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);

    drain_and_free(c, s);
    alarm(0);
}

//------------------------------------------------------------------------------
// [2b7c] Server replies need no RAND_bytes. The CLOSE echo, 1002, 1009 and PONG
// replies are unmasked, so a RAND_bytes failure must not stop them being built
// and sent.
//------------------------------------------------------------------------------

// Negative control: the wrap is live in this binary. A masked frame fails to
// serialize while RAND_bytes is armed to fail.
CTEST(svr_msgflood, rand_fail_injection_control)
{
    alarm(WATCHDOG_SECONDS);

    g_rand_fail  = 1;
    g_rand_calls = 0;
    vws_buffer* b = vws_serialize(vws_frame_new((ucstr)"x", 1, TEXT_FRAME));
    g_rand_fail  = 0;

    ASSERT_NULL(b);
    ASSERT_EQUAL(1, g_rand_calls);

    alarm(0);
}

// With RAND_bytes failing, all four replies are still built and sent, byte
// for byte, and RAND_bytes is never called.
CTEST(svr_msgflood, svr_replies_rand_fail)
{
    alarm(WATCHDOG_SECONDS);

    // CLOSE echo: 88 02 03 E8.
    {
        vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
        ASSERT_TRUE(s != NULL);
        vws_svr_cnx svr_cnx;
        vws_cnx* c = make_server_cnx(s, &svr_cnx);
        capture_reset();
        s->on_data_out = capture_data_out;

        const unsigned char code[] = { 0x03, 0xE8 };
        g_rand_fail  = 1;
        g_rand_calls = 0;
        feed(c, code, sizeof(code), CLOSE_FRAME, 1);
        g_rand_fail  = 0;

        const unsigned char exp[] = { 0x88, 0x02, 0x03, 0xE8 };
        ASSERT_CAPTURED_UNMASKED(exp);
        ASSERT_EQUAL(0, g_rand_calls);

        drain_and_free(c, s);
    }

    // 1002 (bare CONTINUATION): 88 02 03 EA.
    {
        vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
        ASSERT_TRUE(s != NULL);
        vws_svr_cnx svr_cnx;
        vws_cnx* c = make_server_cnx(s, &svr_cnx);
        capture_reset();
        s->on_data_out = capture_data_out;

        g_rand_fail  = 1;
        g_rand_calls = 0;
        feed(c, (const unsigned char*)"\xBB", 1, CONTINUATION_FRAME, 1);
        g_rand_fail  = 0;

        const unsigned char exp[] = { 0x88, 0x02, 0x03, 0xEA };
        ASSERT_CAPTURED_UNMASKED(exp);
        ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
        ASSERT_TRUE((captured_flags & VWS_SVR_STATE_CLOSE_AFTER_WRITE) != 0);
        ASSERT_EQUAL(0, g_rand_calls);

        drain_and_free(c, s);
    }

    // 1009 (cap lowered to 16, 17-byte message): 88 02 03 F1.
    {
        vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
        ASSERT_TRUE(s != NULL);
        vws_svr_cnx svr_cnx;
        vws_cnx* c = make_server_cnx(s, &svr_cnx);
        capture_reset();
        s->on_data_out = capture_data_out;

        c->max_message_size = 16;

        unsigned char buf[17];
        memset(buf, 0xCD, sizeof(buf));
        g_rand_fail  = 1;
        g_rand_calls = 0;
        feed(c, buf, sizeof(buf), BINARY_FRAME, 0);
        g_rand_fail  = 0;

        const unsigned char exp[] = { 0x88, 0x02, 0x03, 0xF1 };
        ASSERT_CAPTURED_UNMASKED(exp);
        ASSERT_TRUE((c->flags & CNX_CLOSING) != 0);
        ASSERT_TRUE((captured_flags & VWS_SVR_STATE_CLOSE_AFTER_WRITE) != 0);
        ASSERT_EQUAL(0, g_rand_calls);

        drain_and_free(c, s);
    }

    // PONG to PING "hi": 8A 02 68 69.
    {
        vws_tcp_svr* s = vws_tcp_svr_new(2, 0, 0);
        ASSERT_TRUE(s != NULL);
        vws_svr_cnx svr_cnx;
        vws_cnx* c = make_server_cnx(s, &svr_cnx);
        capture_reset();
        s->on_data_out = capture_data_out;

        g_rand_fail  = 1;
        g_rand_calls = 0;
        feed(c, (const unsigned char*)"hi", 2, PING_FRAME, 1);
        g_rand_fail  = 0;

        const unsigned char exp[] = { 0x8A, 0x02, 0x68, 0x69 };
        ASSERT_CAPTURED_UNMASKED(exp);
        ASSERT_TRUE((c->flags & CNX_CLOSING) == 0);
        ASSERT_EQUAL(0, g_rand_calls);

        drain_and_free(c, s);
    }

    alarm(0);
}

int main(int argc, const char* argv[])
{
    return ctest_main(argc, argv);
}
