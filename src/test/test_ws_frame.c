// test_ws_frame.c — websocket.c NON-SSL coverage (item-4 BATCH-1, module 4).
//
// The non-transport surface of websocket.c: frame serialize/deserialize +
// framing length encodings + masking, frame/message new/free, the opcode
// dispatch (process_frame), message assembly (vws_msg_pop /
// has_complete_message), the control-frame generators, and the handshake
// key/accept helpers. The SSL/socket transport paths (cnx_connect,
// socket_handshake, vws_cnx_ingress, the send wrappers) are OUT OF SCOPE
// (covered by test_socket_ssl / the live ws tests).
//
// #includes websocket.c (reaches the statics + isolates coverage) + links clean
// libvws for the socket/sc_queue/base64/SHA1 deps (the #included symbols shadow
// websocket.o -> no dup, libs non-instrumented). One-shot ld --wrap on
// RAND_bytes (masking + key gen) and vws_socket_write (the CLOSE/PING responses
// in process_frame) where a socket is otherwise required.
//
// SUBJECT, not modified: a real bug a cell surfaces is ESCALATED, not patched.
// SELF-BOUNDING: a wall-clock _Exit watchdog.

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"
#include "websocket.h"

#include <pthread.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>

//------------------------------------------------------------------------------
// One-shot fault injection
//------------------------------------------------------------------------------

extern int __real_RAND_bytes(unsigned char* buf, int num);
static int g_rand_fail = 0;

int __wrap_RAND_bytes(unsigned char* buf, int num)
{
    if (g_rand_fail)
    {
        g_rand_fail = 0;
        return 0;   // failure (!= 1)
    }
    return __real_RAND_bytes(buf, num);
}

// Countdown fault injection on the BIO constructors used by
// vws_base64_encode / vws_base64_decode (vws.c, reached through static_lib).
// g_bio_fail_at = N makes the Nth BIO_new / BIO_new_mem_buf call (the two
// share one count) return NULL, then the wrap disarms itself. 0 = off.
extern BIO* __real_BIO_new(const BIO_METHOD* type);
extern BIO* __real_BIO_new_mem_buf(const void* buf, int len);
static int g_bio_fail_at = 0;

static int bio_fail_now(void)
{
    if (g_bio_fail_at > 0 && --g_bio_fail_at == 0)
    {
        return 1;
    }
    return 0;
}

BIO* __wrap_BIO_new(const BIO_METHOD* type)
{
    if (bio_fail_now())
    {
        return NULL;
    }
    return __real_BIO_new(type);
}

BIO* __wrap_BIO_new_mem_buf(const void* buf, int len)
{
    if (bio_fail_now())
    {
        return NULL;
    }
    return __real_BIO_new_mem_buf(buf, len);
}

// process_frame sends CLOSE/PING responses via vws_socket_write -> wrap it so
// no live socket is needed (echo the size). A copy of the last write is kept
// so a cell can check the close frame that was sent.
static int g_disc_after_write = 0;
static unsigned char* g_last_write = NULL;
static size_t g_last_write_size    = 0;

static void last_write_reset(void)
{
    free(g_last_write);
    g_last_write      = NULL;
    g_last_write_size = 0;
}

ssize_t __wrap_vws_socket_write(vws_socket* s, ucstr data, size_t size)
{
    last_write_reset();
    if (data != NULL && size > 0)
    {
        g_last_write = (unsigned char*)malloc(size);
        memcpy(g_last_write, data, size);
        g_last_write_size = size;
    }
    if (g_disc_after_write) { g_disc_after_write = 0; s->sockfd = -1; }
    return (ssize_t)size;
}

// websocket.c is the SUBJECT (statics + isolated coverage).
#include "../websocket.c"

static const int WATCHDOG_SECONDS = 60;

//------------------------------------------------------------------------------
// frame new / free
//------------------------------------------------------------------------------

CTEST(ws, frame_new_free)
{
    vws_frame* f = vws_frame_new((ucstr)"hello", 5, TEXT_FRAME);
    ASSERT_NOT_NULL(f);
    ASSERT_EQUAL(TEXT_FRAME, f->opcode);
    ASSERT_EQUAL(5, (int)f->size);
    vws_frame_free(f);

    vws_frame* z = vws_frame_new(NULL, 0, TEXT_FRAME);   // size 0 -> no data
    ASSERT_NOT_NULL(z);
    ASSERT_NULL(z->data);
    vws_frame_free(z);

    vws_frame_free(NULL);   // NULL guard
}

CTEST(ws, f_c_ws_1_send_not_connected)
{
    // C-WS-1: vws_frame_send OWNS `frame` (the connected path frees it via
    // vws_serialize). A fresh cnx is not connected, so the early-return path is
    // taken -- which leaked the frame pre-fix. Parent valgrind: RED (definitely
    // lost) pre-fix, GREEN after the vws_frame_free. Also pins the -1 contract.
    vws_cnx* c = vws_cnx_new();
    ASSERT_NOT_NULL(c);
    ASSERT_TRUE(vws_cnx_is_connected(c) == false);

    vws_frame* f = vws_frame_new((ucstr)"hi", 2, TEXT_FRAME);
    ssize_t r = vws_frame_send(c, f);
    ASSERT_TRUE(r == -1);

    vws_cnx_free(c);
}

//------------------------------------------------------------------------------
// serialize / deserialize round-trips at every length encoding + mask mode
//------------------------------------------------------------------------------

// Serialize a frame then deserialize it back, asserting the payload survives.
static void roundtrip(size_t len, int server_mode)
{
    unsigned char* payload = (unsigned char*)malloc(len ? len : 1);
    for (size_t i = 0; i < len; i++) payload[i] = (unsigned char)('a' + (i % 26));

    vws_frame* f = vws_frame_new((ucstr)payload, len, BINARY_FRAME);
    if (server_mode) f->mask = 0;   // server frames are unmasked

    vws_buffer* b = vws_serialize(f);   // frees f
    ASSERT_NOT_NULL(b);

    vws_frame g;
    memset(&g, 0, sizeof(g));
    size_t consumed = 0;
    fs_t rc = vws_deserialize(b->data, b->size, &g, &consumed);
    ASSERT_EQUAL(FRAME_COMPLETE, rc);
    ASSERT_EQUAL((int)len, (int)g.size);
    if (len > 0) ASSERT_TRUE(memcmp(g.data, payload, len) == 0);
    ASSERT_EQUAL((int)b->size, (int)consumed);

    if (g.data) vws.free(g.data);
    vws_buffer_free(b);
    free(payload);
}

CTEST(ws, serialize_roundtrip_small)   { roundtrip(5, 0); }      // <=125, masked
CTEST(ws, serialize_roundtrip_125)     { roundtrip(125, 0); }    // boundary
CTEST(ws, serialize_roundtrip_126)     { roundtrip(200, 0); }    // 2-byte length
CTEST(ws, serialize_roundtrip_65535)   { roundtrip(65535, 0); }  // 2-byte boundary
CTEST(ws, serialize_roundtrip_65536)   { roundtrip(65536, 0); }  // 8-byte length
CTEST(ws, serialize_roundtrip_unmasked){ roundtrip(50, 1); }     // server mode

CTEST(ws, serialize_null)
{
    ASSERT_NULL(vws_serialize(NULL));   // empty frame -> NULL
}

CTEST(ws, serialize_rand_fail)
{
    vws_frame* f = vws_frame_new((ucstr)"x", 1, TEXT_FRAME);   // masked
    g_rand_fail = 1;
    vws_buffer* b = vws_serialize(f);   // RAND_bytes fails -> NULL (frees f)
    g_rand_fail = 0;
    ASSERT_NULL(b);
}

//------------------------------------------------------------------------------
// deserialize incomplete frames
//------------------------------------------------------------------------------

CTEST(ws, deserialize_incomplete)
{
    vws_frame g;
    size_t consumed = 0;

    // < 2 header bytes
    unsigned char a[] = { 0x81 };
    ASSERT_EQUAL(FRAME_INCOMPLETE, vws_deserialize(a, 1, &g, &consumed));

    // length 126 but extended-length bytes truncated
    unsigned char b[] = { 0x82, 0x7e, 0x00 };
    ASSERT_EQUAL(FRAME_INCOMPLETE, vws_deserialize(b, 3, &g, &consumed));

    // header complete, payload truncated (unmasked, says 5, gives 2)
    unsigned char c[] = { 0x82, 0x05, 'a', 'b' };
    ASSERT_EQUAL(FRAME_INCOMPLETE, vws_deserialize(c, 4, &g, &consumed));

    // masked, masking key + payload truncated
    unsigned char d[] = { 0x82, 0x83, 0x00, 0x00 };
    ASSERT_EQUAL(FRAME_INCOMPLETE, vws_deserialize(d, 4, &g, &consumed));
}

CTEST(ws, f_c_ws_2_overflow)
{
    // C-WS-2 (wire-reachable HIGH): a peer 8-byte length of 2^64-1 overflows
    // required_bytes, bypassing the incomplete-guard -> vws.malloc(~2^64) ->
    // OOB/NULL-deref. Fork-repro: RED on current (child SIGSEGV); GREEN after
    // (FRAME_ERROR, no malloc, child exits 0). Masked + unmasked.
    unsigned char um[] = {
        0x82, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    unsigned char mk[] = {
        0x82, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xAA, 0xBB, 0xCC, 0xDD };
    pid_t pid = fork();
    if (pid == 0)
    {
        signal(SIGSEGV, SIG_DFL);
        vws_frame f;
        size_t c;
        memset(&f, 0, sizeof(f));
        if (vws_deserialize(um, sizeof(um), &f, &c) != FRAME_ERROR) _exit(1);
        memset(&f, 0, sizeof(f));
        if (vws_deserialize(mk, sizeof(mk), &f, &c) != FRAME_ERROR) _exit(2);
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    ASSERT_TRUE(WIFEXITED(status));         // RED: SIGSEGV on current
    ASSERT_EQUAL(0, WEXITSTATUS(status));   // both returned FRAME_ERROR
}

CTEST(ws, deserialize_length_bounds)
{
    vws_frame f;
    size_t c;
    fs_t rc;

    // Over the 64 MiB cap (0x04000001) -> FRAME_ERROR (malformed). RED on
    // current (INCOMPLETE there, no crash) -> GREEN. No fork needed.
    unsigned char over[] = { 0x82, 0x7F, 0,0,0,0, 0x04,0,0,0x01 };
    memset(&f, 0, sizeof(f));
    rc = vws_deserialize(over, sizeof(over), &f, &c);
    ASSERT_EQUAL(FRAME_ERROR, rc);

    // At the cap (0x04000000 = 64 MiB) with data absent -> FRAME_INCOMPLETE
    // (the cap must NOT reject a legit large frame still being buffered).
    unsigned char atcap[] = { 0x82, 0x7F, 0,0,0,0, 0x04,0,0,0 };
    memset(&f, 0, sizeof(f));
    rc = vws_deserialize(atcap, sizeof(atcap), &f, &c);
    ASSERT_EQUAL(FRAME_INCOMPLETE, rc);

    // A normal small valid frame still parses (regression).
    unsigned char ok[] = { 0x82, 0x02, 'h', 'i' };
    memset(&f, 0, sizeof(f));
    rc = vws_deserialize(ok, sizeof(ok), &f, &c);
    ASSERT_EQUAL(FRAME_COMPLETE, rc);
    if (f.data) vws.free(f.data);
}

//------------------------------------------------------------------------------
// process_frame opcode dispatch (queue ops + wrapped socket responses)
//------------------------------------------------------------------------------

CTEST(ws, process_frame_data)
{
    vws_cnx* c = vws_cnx_new();

    // TEXT/BINARY/CONTINUATION are queued.
    process_frame(c, vws_frame_new((ucstr)"a", 1, TEXT_FRAME));
    ASSERT_EQUAL(1, (int)sc_queue_size(&c->queue));
    vws_frame* fb = vws_frame_new((ucstr)"b", 1, BINARY_FRAME);
    fb->fin = 0;
    process_frame(c, fb);
    process_frame(c, vws_frame_new((ucstr)"c", 1, CONTINUATION_FRAME));
    ASSERT_EQUAL(3, (int)sc_queue_size(&c->queue));

    // PONG is discarded (freed, not queued).
    process_frame(c, vws_frame_new((ucstr)"p", 1, PONG_FRAME));
    ASSERT_EQUAL(3, (int)sc_queue_size(&c->queue));

    // An invalid/reserved opcode hits the default (freed).
    process_frame(c, vws_frame_new((ucstr)"x", 1, 0x03));
    ASSERT_EQUAL(3, (int)sc_queue_size(&c->queue));

    vws_cnx_free(c);
}

CTEST(ws, process_frame_control)
{
    vws_cnx* c = vws_cnx_new();
    // CLOSE + PING send a response via the wrapped vws_socket_write.
    process_frame(c, vws_frame_new(NULL, 0, CLOSE_FRAME));
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    process_frame(c, vws_frame_new((ucstr)"pingdata", 8, PING_FRAME));
    vws_cnx_free(c);
}

//------------------------------------------------------------------------------
// FRAME_ERROR record survives the close write (the F1 record's purpose)
//------------------------------------------------------------------------------

// A malformed frame inside vws_msg_recv() must leave the FRAME_ERROR
// record IN PLACE when recv returns NULL: the 1002 close goes out through
// vws_socket_write(), whose leading vws.success() used to wipe the record
// before the caller could read it — making a bad frame indistinguishable
// from an ordinary close at the vws_msg_recv() NULL-return contract. Full
// wire path on a real fd: socketpair end under the cnx, an unmasked
// header declaring an over-cap 64-bit payload (the C-WS-2 reject).
CTEST(ws, frame_error_record_survives_close_write)
{
    int fds[2];
    ASSERT_EQUAL(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    vws_cnx* c     = vws_cnx_new();
    c->base.sockfd = fds[0];
    vws_socket_set_timeout(&c->base, 1);

    unsigned char hdr[10] = { 0x81, 0x7F,
                              0xFF, 0xFF, 0xFF, 0xFF,
                              0xFF, 0xFF, 0xFF, 0xFF };
    ASSERT_EQUAL((int)sizeof(hdr), (int)write(fds[1], hdr, sizeof(hdr)));

    vws.success();
    vws_msg* m = vws_msg_recv(c);

    ASSERT_NULL(m);
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    // The regression pin: the record survives the 1002 close write.
    ASSERT_EQUAL(VE_WARN, (int)vws.e.code);
    ASSERT_NOT_NULL(vws.e.text);
    ASSERT_STR("FRAME_ERROR", vws.e.text);

    close(fds[1]);
    vws_cnx_free(c);
}

//------------------------------------------------------------------------------
// message assembly: has_complete_message + vws_msg_pop (single + fragmented)
//------------------------------------------------------------------------------

CTEST(ws, msg_pop_single)
{
    vws_cnx* c = vws_cnx_new();
    ASSERT_FALSE(has_complete_message(c));     // empty
    ASSERT_NULL(vws_msg_pop(c));

    vws_frame* f = vws_frame_new((ucstr)"hello", 5, TEXT_FRAME);  // fin=1
    process_frame(c, f);
    ASSERT_TRUE(has_complete_message(c));
    vws_msg* m = vws_msg_pop(c);
    ASSERT_NOT_NULL(m);
    ASSERT_EQUAL(TEXT_FRAME, m->opcode);
    ASSERT_EQUAL(5, (int)m->data->size);
    vws_msg_free(m);
    vws_cnx_free(c);
}

CTEST(ws, msg_pop_fragmented)
{
    vws_cnx* c = vws_cnx_new();

    // TEXT(fin=0) + CONTINUATION(fin=0) + CONTINUATION(fin=1) -> one message.
    vws_frame* f1 = vws_frame_new((ucstr)"aa", 2, TEXT_FRAME);
    f1->fin = 0;
    vws_frame* f2 = vws_frame_new((ucstr)"bb", 2, CONTINUATION_FRAME);
    f2->fin = 0;
    vws_frame* f3 = vws_frame_new((ucstr)"cc", 2, CONTINUATION_FRAME);
    f3->fin = 1;
    process_frame(c, f1);
    process_frame(c, f2);
    process_frame(c, f3);

    ASSERT_TRUE(has_complete_message(c));
    vws_msg* m = vws_msg_pop(c);
    ASSERT_NOT_NULL(m);
    ASSERT_EQUAL(TEXT_FRAME, m->opcode);    // opcode from the first frame
    ASSERT_EQUAL(6, (int)m->data->size);    // aa+bb+cc
    vws_msg_free(m);
    vws_cnx_free(c);
}

//------------------------------------------------------------------------------
// fragment order: a CONTINUATION needs an open message; a TEXT/BINARY may not
// start while one is open. Otherwise the connection is failed with a 1002.
//------------------------------------------------------------------------------

// Close code of the last frame written through the wrap: the code, or -1 if
// nothing was written, -2 if it does not parse, -3 if it is not a CLOSE.
static int last_write_close_code(void)
{
    if (g_last_write == NULL)
    {
        return -1;
    }

    vws_frame f;
    memset(&f, 0, sizeof(f));
    size_t consumed = 0;

    if (vws_deserialize(g_last_write, g_last_write_size, &f, &consumed)
        != FRAME_COMPLETE)
    {
        vws.free(f.data);
        return -2;
    }

    int code = -3;
    if (f.opcode == CLOSE_FRAME && f.size >= 2)
    {
        code = (int)(int16_t)ntohs(*(uint16_t*)f.data);
    }

    vws.free(f.data);
    return code;
}

static vws_frame* frame_fin(cstr data, size_t size, unsigned char oc, int fin)
{
    vws_frame* f = vws_frame_new((ucstr)data, size, oc);
    f->fin       = fin;
    return f;
}

// A cnx on one end of a socketpair; bytes written to fds[1] are its input.
static vws_cnx* wire_cnx(int fds[2])
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
    {
        return NULL;
    }

    vws_cnx* c     = vws_cnx_new();
    c->base.sockfd = fds[0];
    vws_socket_set_timeout(&c->base, 1);
    return c;
}

CTEST(ws, frag_new_data_while_open)
{
    vws_cnx* c = vws_cnx_new();

    process_frame(c, frame_fin("AA", 2, TEXT_FRAME, 0));
    process_frame(c, frame_fin("BB", 2, TEXT_FRAME, 1));

    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(1, (int)sc_queue_size(&c->queue));
    ASSERT_FALSE(has_complete_message(c));
    ASSERT_NULL(vws_msg_pop(c));
    ASSERT_EQUAL(0, (int)c->msg_bytes);

    vws_cnx_free(c);
}

CTEST(ws, frag_new_opener_fin0_while_open)
{
    vws_cnx* c = vws_cnx_new();

    process_frame(c, frame_fin("aa", 2, TEXT_FRAME, 0));
    process_frame(c, frame_fin("bb", 2, BINARY_FRAME, 0));

    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(1, (int)sc_queue_size(&c->queue));

    vws_cnx_free(c);
}

CTEST(ws, frag_bare_continuation)
{
    vws_cnx* c = vws_cnx_new();

    process_frame(c, frame_fin("c", 1, CONTINUATION_FRAME, 1));

    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(0, (int)sc_queue_size(&c->queue));

    vws_cnx_free(c);
}

CTEST(ws, frag_bare_continuation_after_complete)
{
    vws_cnx* c = vws_cnx_new();

    process_frame(c, frame_fin("a", 1, TEXT_FRAME, 1));
    process_frame(c, frame_fin("b", 1, CONTINUATION_FRAME, 1));

    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(1, (int)sc_queue_size(&c->queue));

    vws_cnx_free(c);
}

CTEST(ws, frag_wire_merge)
{
    int fds[2];
    vws_cnx* c = wire_cnx(fds);
    ASSERT_NOT_NULL(c);
    last_write_reset();

    unsigned char bytes[] = { 0x02, 0x01, 0xAA, 0x81, 0x01, 0xBB };
    ASSERT_EQUAL((int)sizeof(bytes), (int)write(fds[1], bytes, sizeof(bytes)));

    vws_msg* m = vws_msg_recv(c);

    if (m != NULL)
    {
        printf("frag_wire_merge: opcode=%d size=%d\n", (int)m->opcode,
               (int)m->data->size);
        vws_msg_free(m);
    }

    ASSERT_NULL(m);
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());

    last_write_reset();
    close(fds[1]);
    vws_cnx_free(c);
}

CTEST(ws, frag_wire_bare_continuation)
{
    int fds[2];
    vws_cnx* c = wire_cnx(fds);
    ASSERT_NOT_NULL(c);
    last_write_reset();

    unsigned char bytes[] = { 0x80, 0x01, 0xBB };
    ASSERT_EQUAL((int)sizeof(bytes), (int)write(fds[1], bytes, sizeof(bytes)));

    vws_msg* m = vws_msg_recv(c);

    if (m != NULL)
    {
        printf("frag_wire_bare_continuation: opcode=%d size=%d\n",
               (int)m->opcode, (int)m->data->size);
        vws_msg_free(m);
    }

    ASSERT_NULL(m);
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());

    last_write_reset();
    close(fds[1]);
    vws_cnx_free(c);
}

CTEST(ws, frag_frame_api_split_reads)
{
    int fds[2];
    vws_cnx* c = wire_cnx(fds);
    ASSERT_NOT_NULL(c);

    unsigned char b1[] = { 0x01, 0x01, 0xAA };
    ASSERT_EQUAL((int)sizeof(b1), (int)write(fds[1], b1, sizeof(b1)));
    vws_frame* f1 = vws_frame_recv(c);
    ASSERT_NOT_NULL(f1);
    ASSERT_EQUAL(TEXT_FRAME, (int)f1->opcode);
    ASSERT_EQUAL(0, (int)f1->fin);
    vws_frame_free(f1);

    unsigned char b2[] = { 0x80, 0x01, 0xBB };
    ASSERT_EQUAL((int)sizeof(b2), (int)write(fds[1], b2, sizeof(b2)));
    vws_frame* f2 = vws_frame_recv(c);
    printf("frag_frame_api_split_reads: f2=%p closing=%d\n", (void*)f2,
           vws_is_flag(&c->flags, CNX_CLOSING) ? 1 : 0);
    ASSERT_NOT_NULL(f2);
    ASSERT_EQUAL(CONTINUATION_FRAME, (int)f2->opcode);
    ASSERT_EQUAL(1, (int)f2->fin);
    vws_frame_free(f2);

    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));

    last_write_reset();
    close(fds[1]);
    vws_cnx_free(c);
}

CTEST(ws, frag_frame_api_bare_continuation)
{
    int fds[2];
    vws_cnx* c = wire_cnx(fds);
    ASSERT_NOT_NULL(c);
    last_write_reset();

    unsigned char bytes[] = { 0x80, 0x01, 0xBB };
    ASSERT_EQUAL((int)sizeof(bytes), (int)write(fds[1], bytes, sizeof(bytes)));

    vws_frame* f = vws_frame_recv(c);

    if (f != NULL)
    {
        printf("frag_frame_api_bare_continuation: opcode=%d fin=%d\n",
               (int)f->opcode, (int)f->fin);
        vws_frame_free(f);
    }

    ASSERT_NULL(f);
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());

    last_write_reset();
    close(fds[1]);
    vws_cnx_free(c);
}

CTEST(ws, frag_control_frame_inside)
{
    vws_cnx* c = vws_cnx_new();

    process_frame(c, frame_fin("aa", 2, TEXT_FRAME, 0));
    process_frame(c, frame_fin("p", 1, PING_FRAME, 1));
    process_frame(c, frame_fin("bb", 2, CONTINUATION_FRAME, 1));

    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));
    vws_msg* m = vws_msg_pop(c);
    ASSERT_NOT_NULL(m);
    ASSERT_EQUAL(TEXT_FRAME, m->opcode);
    ASSERT_EQUAL(4, (int)m->data->size);
    ASSERT_DATA((const unsigned char*)"aabb", 4, m->data->data, 4);
    vws_msg_free(m);

    vws_cnx_free(c);
}

CTEST(ws, frag_two_complete_messages)
{
    vws_cnx* c = vws_cnx_new();

    process_frame(c, frame_fin("a", 1, TEXT_FRAME, 1));
    process_frame(c, frame_fin("b", 1, BINARY_FRAME, 1));

    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));

    vws_msg* m1 = vws_msg_pop(c);
    ASSERT_NOT_NULL(m1);
    ASSERT_EQUAL(TEXT_FRAME, m1->opcode);
    ASSERT_DATA((const unsigned char*)"a", 1, m1->data->data, m1->data->size);
    vws_msg_free(m1);

    vws_msg* m2 = vws_msg_pop(c);
    ASSERT_NOT_NULL(m2);
    ASSERT_EQUAL(BINARY_FRAME, m2->opcode);
    ASSERT_DATA((const unsigned char*)"b", 1, m2->data->data, m2->data->size);
    vws_msg_free(m2);

    vws_cnx_free(c);
}

CTEST(ws, frag_fragmented_then_new)
{
    vws_cnx* c = vws_cnx_new();

    process_frame(c, frame_fin("aa", 2, TEXT_FRAME, 0));
    process_frame(c, frame_fin("bb", 2, CONTINUATION_FRAME, 1));
    process_frame(c, frame_fin("cc", 2, BINARY_FRAME, 1));

    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));

    vws_msg* m1 = vws_msg_pop(c);
    ASSERT_NOT_NULL(m1);
    ASSERT_EQUAL(TEXT_FRAME, m1->opcode);
    ASSERT_DATA((const unsigned char*)"aabb", 4, m1->data->data, m1->data->size);
    vws_msg_free(m1);

    vws_msg* m2 = vws_msg_pop(c);
    ASSERT_NOT_NULL(m2);
    ASSERT_EQUAL(BINARY_FRAME, m2->opcode);
    ASSERT_DATA((const unsigned char*)"cc", 2, m2->data->data, m2->data->size);
    vws_msg_free(m2);

    vws_cnx_free(c);
}

//------------------------------------------------------------------------------
// frame header checks: reserved bits must be zero, the opcode must be a defined
// one, and a control frame must have FIN set and a payload of at most 125
// bytes. Otherwise the frame is malformed and the connection is failed with a
// 1002 close.
//------------------------------------------------------------------------------

typedef struct
{
    const unsigned char* bytes;
    size_t size;
    fs_t expect;
} hdr_case;

CTEST(ws, deserialize_header_checks)
{
    static const unsigned char rsv1[]     = { 0xC2, 0x00 };
    static const unsigned char rsv2[]     = { 0xA2, 0x00 };
    static const unsigned char rsv3[]     = { 0x92, 0x00 };
    static const unsigned char op3[]      = { 0x83, 0x00 };
    static const unsigned char op7[]      = { 0x87, 0x00 };
    static const unsigned char opB[]      = { 0x8B, 0x00 };
    static const unsigned char opF[]      = { 0x8F, 0x00 };
    static const unsigned char ping_f0[]  = { 0x09, 0x00 };
    static const unsigned char close_f0[] = { 0x08, 0x00 };
    static const unsigned char pong_f0[]  = { 0x0A, 0x00 };
    static const unsigned char ping_ext[] = { 0x89, 0x7E, 0x00, 0x7E };

    static const unsigned char cont[]     = { 0x80, 0x00 };
    static const unsigned char text[]     = { 0x81, 0x00 };
    static const unsigned char bin[]      = { 0x82, 0x00 };
    static const unsigned char text_f0[]  = { 0x01, 0x00 };
    static const unsigned char close_ok[] = { 0x88, 0x00 };
    static const unsigned char ping_ok[]  = { 0x89, 0x00 };
    static const unsigned char pong_ok[]  = { 0x8A, 0x00 };
    static const unsigned char masked[]   = { 0x82, 0x81, 0x00, 0x00, 0x00,
                                              0x00, 0x41 };

    unsigned char ping125[2 + 125];
    ping125[0] = 0x89;
    ping125[1] = 0x7D;
    memset(ping125 + 2, 'p', 125);

    hdr_case cases[] = {
        { rsv1,     sizeof(rsv1),     FRAME_ERROR },
        { rsv2,     sizeof(rsv2),     FRAME_ERROR },
        { rsv3,     sizeof(rsv3),     FRAME_ERROR },
        { op3,      sizeof(op3),      FRAME_ERROR },
        { op7,      sizeof(op7),      FRAME_ERROR },
        { opB,      sizeof(opB),      FRAME_ERROR },
        { opF,      sizeof(opF),      FRAME_ERROR },
        { ping_f0,  sizeof(ping_f0),  FRAME_ERROR },
        { close_f0, sizeof(close_f0), FRAME_ERROR },
        { pong_f0,  sizeof(pong_f0),  FRAME_ERROR },
        { ping_ext, sizeof(ping_ext), FRAME_ERROR },

        { cont,     sizeof(cont),     FRAME_COMPLETE },
        { text,     sizeof(text),     FRAME_COMPLETE },
        { bin,      sizeof(bin),      FRAME_COMPLETE },
        { text_f0,  sizeof(text_f0),  FRAME_COMPLETE },
        { close_ok, sizeof(close_ok), FRAME_COMPLETE },
        { ping_ok,  sizeof(ping_ok),  FRAME_COMPLETE },
        { pong_ok,  sizeof(pong_ok),  FRAME_COMPLETE },
        { ping125,  sizeof(ping125),  FRAME_COMPLETE },
        { masked,   sizeof(masked),   FRAME_COMPLETE },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        vws_frame g;
        memset(&g, 0, sizeof(g));
        size_t consumed = 0;

        fs_t rc = vws_deserialize(cases[i].bytes, cases[i].size, &g, &consumed);

        if (rc == FRAME_COMPLETE)
        {
            vws.free(g.data);
        }

        if (rc != cases[i].expect)
        {
            printf("deserialize_header_checks: case %d byte0=%02X rc=%d\n",
                   (int)i, cases[i].bytes[0], (int)rc);
        }

        ASSERT_EQUAL((int)cases[i].expect, (int)rc);
    }
}

// Write bytes to a fresh wire cnx and try to receive one message.
static vws_cnx* wire_feed(int fds[2], const unsigned char* bytes, size_t size,
                          vws_msg** m)
{
    vws_cnx* c = wire_cnx(fds);

    if (c == NULL)
    {
        return NULL;
    }

    last_write_reset();

    if (write(fds[1], bytes, size) != (ssize_t)size)
    {
        close(fds[1]);
        vws_cnx_free(c);
        return NULL;
    }

    *m = vws_msg_recv(c);

    if (*m != NULL)
    {
        printf("wire_feed: message opcode=%d size=%d\n", (int)(*m)->opcode,
               (int)(*m)->data->size);
    }

    return c;
}

static void wire_done(int fds[2], vws_cnx* c, vws_msg* m)
{
    if (m != NULL)
    {
        vws_msg_free(m);
    }

    last_write_reset();
    close(fds[1]);
    vws_cnx_free(c);
}

CTEST(ws, hdr_ping_oversize)
{
    unsigned char bytes[4 + 126];
    bytes[0] = 0x89;
    bytes[1] = 0x7E;
    bytes[2] = 0x00;
    bytes[3] = 0x7E;
    memset(bytes + 4, 'p', 126);

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

CTEST(ws, hdr_ping_fin0)
{
    unsigned char bytes[] = { 0x09, 0x01, 0xAA };

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

CTEST(ws, hdr_close_oversize)
{
    unsigned char bytes[4 + 126];
    bytes[0] = 0x88;
    bytes[1] = 0x7E;
    bytes[2] = 0x00;
    bytes[3] = 0x7E;
    bytes[4] = 0x03;
    bytes[5] = 0xE8;
    memset(bytes + 6, 'c', 124);

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

CTEST(ws, hdr_rsv1_text)
{
    unsigned char bytes[] = { 0xC1, 0x01, 0xAA };

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

CTEST(ws, hdr_rsv3_text)
{
    unsigned char bytes[] = { 0x91, 0x01, 0xAA };

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

CTEST(ws, hdr_unknown_data_op)
{
    unsigned char bytes[] = { 0x83, 0x00 };

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

CTEST(ws, hdr_unknown_ctl_op)
{
    unsigned char bytes[] = { 0x8B, 0x00 };

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(WS_CLOSE_PROTOCOL_ERROR, last_write_close_code());
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

CTEST(ws, hdr_ping_125_ok)
{
    unsigned char bytes[2 + 125];
    bytes[0] = 0x89;
    bytes[1] = 0x7D;
    memset(bytes + 2, 'p', 125);

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, bytes, sizeof(bytes), &m);
    ASSERT_NOT_NULL(c);

    ASSERT_NULL(m);
    ASSERT_EQUAL(-3, last_write_close_code());

    // The PONG carries the whole 125-byte payload.
    ASSERT_NOT_NULL(g_last_write);
    vws_frame f;
    memset(&f, 0, sizeof(f));
    size_t consumed = 0;
    ASSERT_EQUAL(FRAME_COMPLETE,
                 vws_deserialize(g_last_write, g_last_write_size, &f, &consumed));
    int opcode  = f.opcode;
    int size    = (int)f.size;
    vws.free(f.data);
    ASSERT_EQUAL(PONG_FRAME, opcode);
    ASSERT_EQUAL(125, size);

    ASSERT_FALSE(vws_is_flag(&c->flags, CNX_CLOSING));

    wire_done(fds, c, m);
}

//------------------------------------------------------------------------------
// control-frame generators + handshake key helpers
//------------------------------------------------------------------------------

CTEST(ws, generators)
{
    vws_buffer* close = vws_generate_close_frame();
    ASSERT_NOT_NULL(close);
    ASSERT_TRUE(close->size > 0);
    vws_buffer_free(close);

    vws_buffer* pong = vws_generate_pong_frame((ucstr)"ping", 4);
    ASSERT_NOT_NULL(pong);
    ASSERT_TRUE(pong->size > 0);
    vws_buffer_free(pong);
}

CTEST(ws, accept_key_verify)
{
    // RFC 6455 example: key dGhlIHNhbXBsZSBub25jZQ== -> accept
    // s3pPLMBiTxaQ9kYGzzhZRbK+xOo=
    cstr key = "dGhlIHNhbXBsZSBub25jZQ==";
    cstr expected = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

    cstr accept = vws_accept_key(key);
    ASSERT_NOT_NULL(accept);
    ASSERT_STR(expected, accept);
    vws.free((void*)accept);

    ASSERT_TRUE(verify_handshake(key, expected));        // match
    ASSERT_FALSE(verify_handshake(key, "wrong"));         // mismatch
}

CTEST(ws, generate_key)
{
    char* k = generate_websocket_key();
    ASSERT_NOT_NULL(k);
    vws.free(k);

    g_rand_fail = 1;
    char* fail = generate_websocket_key();   // RAND_bytes fails -> NULL
    g_rand_fail = 0;
    ASSERT_NULL(fail);
}

//------------------------------------------------------------------------------
// base64 BIO allocation failure: each BIO in its own suite so a case can be
// run alone (ctest suite-name prefix filter). Every case checks the wrap was
// consumed, so the NULL path really ran.
//------------------------------------------------------------------------------

CTEST(b64_enc_mem, null)
{
    g_bio_fail_at = 1;   // first BIO_new: the mem BIO
    char* e = vws_base64_encode((const unsigned char*)"abc", 3);
    ASSERT_EQUAL(0, g_bio_fail_at);
    ASSERT_NULL(e);
}

CTEST(b64_enc_b64, null)
{
    g_bio_fail_at = 2;   // second BIO_new: the base64 BIO (mem BIO is freed)
    char* e = vws_base64_encode((const unsigned char*)"abc", 3);
    ASSERT_EQUAL(0, g_bio_fail_at);
    ASSERT_NULL(e);
}

CTEST(b64_dec_mem, null)
{
    size_t n = 99;
    g_bio_fail_at = 1;   // BIO_new_mem_buf
    unsigned char* d = vws_base64_decode("YWJj", &n);
    ASSERT_EQUAL(0, g_bio_fail_at);
    ASSERT_NULL(d);
    ASSERT_EQUAL(0, (int)n);
}

CTEST(b64_dec_b64, null)
{
    size_t n = 99;
    g_bio_fail_at = 2;   // the base64 BIO (mem_buf BIO is freed)
    unsigned char* d = vws_base64_decode("YWJj", &n);
    ASSERT_EQUAL(0, g_bio_fail_at);
    ASSERT_NULL(d);
    ASSERT_EQUAL(0, (int)n);
}

CTEST(b64_key, null)
{
    g_bio_fail_at = 2;   // generate_websocket_key -> encode, base64 BIO
    char* k = generate_websocket_key();
    ASSERT_EQUAL(0, g_bio_fail_at);
    ASSERT_NULL(k);
}

// verify_handshake when the accept key cannot be computed: a BIO allocation
// failure inside vws_accept_key (N = 1 the mem BIO, N = 2 the base64 BIO)
// must fail the handshake. The counter is read and disarmed before any
// assert, so a failed assert cannot leave it armed for a later cell.
CTEST(verify_handshake_bio, null)
{
    cstr key    = "dGhlIHNhbXBsZSBub25jZQ==";
    cstr accept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

    for (int n = 1; n <= 2; n++)
    {
        g_bio_fail_at = n;
        int ok        = verify_handshake(key, accept);
        int left      = g_bio_fail_at;
        g_bio_fail_at = 0;

        ASSERT_FALSE(ok);
        ASSERT_EQUAL(0, left);
    }

    // Control, hook disarmed: the same key and accept value verify.
    ASSERT_TRUE(verify_handshake(key, accept));
}

CTEST(b64_roundtrip, ok)
{
    // Last: the wrap is disarmed and BIO_new reaches __real again.
    ASSERT_EQUAL(0, g_bio_fail_at);
    char* e = vws_base64_encode((const unsigned char*)"abc", 3);
    ASSERT_NOT_NULL(e);
    ASSERT_STR("YWJj", e);

    size_t n = 0;
    unsigned char* d = vws_base64_decode(e, &n);
    ASSERT_NOT_NULL(d);
    ASSERT_EQUAL(3, (int)n);
    ASSERT_DATA((const unsigned char*)"abc", 3, d, n);

    vws.free(e);
    vws.free(d);
}

CTEST(ws, send_wrappers)
{
    // The send wrappers serialize + write; fake "connected" (sockfd>=0) so the
    // path proceeds, and the wrapped vws_socket_write echoes the size (the real
    // socket write is transport, out of scope here).
    vws_cnx* c = vws_cnx_new();
    ((vws_socket*)c)->sockfd = 3;
    ASSERT_TRUE(vws_frame_send_text(c, "hi") > 0);
    ASSERT_TRUE(vws_frame_send_binary(c, (ucstr)"x", 1) > 0);
    ASSERT_TRUE(vws_msg_send_text(c, "hi") > 0);
    ASSERT_TRUE(vws_msg_send_binary(c, (ucstr)"x", 1) > 0);
    ASSERT_TRUE(vws_msg_send_data(c, (ucstr)"x", 1, TEXT_FRAME) > 0);
    ((vws_socket*)c)->sockfd = -1;   // restore so free() does not close fd 3
    vws_cnx_free(c);
}

CTEST(ws, dump_frame_extended)
{
    // 126 (2-byte) length branch.
    unsigned char* p = (unsigned char*)malloc(300);
    memset(p, 'x', 300);
    vws_frame* f = vws_frame_new((ucstr)p, 300, BINARY_FRAME);
    f->mask = 0;
    vws_buffer* b = vws_serialize(f);
    vws_dump_websocket_frame(b->data, b->size);
    vws_buffer_free(b);
    free(p);

    // 127 (8-byte) length branch.
    unsigned char* q = (unsigned char*)malloc(65536);
    memset(q, 'y', 65536);
    vws_frame* g = vws_frame_new((ucstr)q, 65536, BINARY_FRAME);
    g->mask = 0;
    vws_buffer* b2 = vws_serialize(g);
    vws_dump_websocket_frame(b2->data, b2->size);
    vws_buffer_free(b2);
    free(q);

    // truncated 126 (size<4) + truncated 127 (size<10) "Invalid" branches.
    unsigned char t126[] = { 0x82, 0x7e, 0x00 };
    vws_dump_websocket_frame(t126, 3);
    unsigned char t127[] = { 0x82, 0x7f, 0x00 };
    vws_dump_websocket_frame(t127, 3);

    // a MASKED frame (mask bit set) -> the masking-key dump branch.
    vws_frame* mf = vws_frame_new((ucstr)"hi", 2, TEXT_FRAME);
    vws_buffer* mb = vws_serialize(mf);
    vws_dump_websocket_frame(mb->data, mb->size);
    vws_buffer_free(mb);

    // masked header but truncated masking key (size < header+4) -> Invalid.
    unsigned char tmask[] = { 0x82, 0x82, 0x00 };
    vws_dump_websocket_frame(tmask, 3);
}

// NOTE: the vws_frame_send not-connected early-return (websocket.c:634-636) is
// NOT covered -- taking it LEAKS the frame vws_frame_new just allocated (the
// early return does not free it), candidate C-WS-1 (LOCAL send-side, batch); a
// clean cell cannot exercise it. Left as residual.
CTEST(ws, send_server_mode_and_trace)
{
    vws_cnx* c = vws_cnx_new();
    ((vws_socket*)c)->sockfd = 3;
    vws_cnx_set_server_mode(c);          // :640-643 server unmask
    int saved = vws.tracelevel;
    vws.tracelevel = VT_PROTOCOL;        // :648-658 trace-dump path
    ASSERT_TRUE(vws_frame_send_text(c, "hi") > 0);
    vws.tracelevel = saved;
    ((vws_socket*)c)->sockfd = -1;
    vws_cnx_free(c);
}

CTEST(ws, send_disconnect_after_write)
{
    vws_cnx* c = vws_cnx_new();
    ((vws_socket*)c)->sockfd = 3;
    g_disc_after_write = 1;
    ASSERT_EQUAL(-1, (int)vws_frame_send_text(c, "x"));   // :668-670
    vws_cnx_free(c);
}

//------------------------------------------------------------------------------
// cnx new/free + server mode + dump
//------------------------------------------------------------------------------

CTEST(ws, cnx_lifecycle)
{
    vws_cnx* c = vws_cnx_new();
    ASSERT_NOT_NULL(c);
    ASSERT_FALSE(vws_cnx_is_connected(c));
    vws_cnx_set_server_mode(c);
    ASSERT_TRUE(vws_is_flag(&c->flags, CNX_SERVER));
    vws_cnx_free(c);
}

CTEST(ws, dump_frame)
{
    // Build a real serialized frame + dump it (exercises the parse + print).
    vws_frame* f = vws_frame_new((ucstr)"hi", 2, TEXT_FRAME);
    f->mask = 0;
    vws_buffer* b = vws_serialize(f);
    vws_dump_websocket_frame(b->data, b->size);
    vws_buffer_free(b);

    unsigned char tiny[] = { 0x81 };
    vws_dump_websocket_frame(tiny, 1);   // < 2 -> "Invalid" branch
}

//------------------------------------------------------------------------------

static void* watchdog_thread(void* arg)
{
    (void)arg;
    sleep((unsigned int)WATCHDOG_SECONDS);
    fprintf(stderr, "test_ws_frame: watchdog deadline exceeded — abort\n");
    _Exit(99);
    return NULL;
}

//------------------------------------------------------------------------------
// Client frames stay masked (RFC 6455 5.1: a client must mask every frame it
// sends). The checks read the written bytes directly.
//------------------------------------------------------------------------------

// Unmask the payload of a masked frame with a 7-bit length into @p out.
// Returns the payload length, or -1 when the frame is not masked or short.
static int masked_payload(const unsigned char* b, size_t n,
                          unsigned char* out, size_t cap)
{
    if (n < 2 || (b[1] & 0x80) == 0)
    {
        return -1;
    }

    size_t len = b[1] & 0x7F;

    if (len > 125 || n != 2 + 4 + len || len > cap)
    {
        return -1;
    }

    for (size_t i = 0; i < len; i++)
    {
        out[i] = b[6 + i] ^ b[2 + (i % 4)];
    }

    return (int)len;
}

// A server PING (89 02 "hi", unmasked) to a client: the client's PONG is
// masked (8A 82 <key> <payload>) and carries "hi".
CTEST(ws, client_pong_stays_masked)
{
    unsigned char out[8];

    static const unsigned char ping[] = { 0x89, 0x02, 'h', 'i' };

    int fds[2];
    vws_msg* m = NULL;
    vws_cnx* c = wire_feed(fds, ping, sizeof(ping), &m);
    ASSERT_NOT_NULL(c);
    ASSERT_NULL(m);

    ASSERT_NOT_NULL(g_last_write);
    ASSERT_TRUE(g_last_write_size >= 2);
    ASSERT_EQUAL(0x8A, (int)g_last_write[0]);
    ASSERT_TRUE((g_last_write[1] & 0x80) != 0);              // mask bit
    ASSERT_EQUAL(2 + 4 + 2, (int)g_last_write_size);
    ASSERT_EQUAL(2, masked_payload(g_last_write, g_last_write_size,
                                   out, sizeof(out)));
    ASSERT_DATA((const unsigned char*)"hi", 2, out, 2);

    wire_done(fds, c, m);
}

// The client's own CLOSE (vws_disconnect) is masked (88 82 <key> <code>) and
// carries 1000.
CTEST(ws, client_close_stays_masked)
{
    unsigned char out[8];

    int fds[2];
    vws_cnx* c = wire_cnx(fds);
    ASSERT_NOT_NULL(c);

    last_write_reset();
    vws_disconnect(c);

    ASSERT_NOT_NULL(g_last_write);
    ASSERT_TRUE(g_last_write_size >= 2);
    ASSERT_EQUAL(0x88, (int)g_last_write[0]);
    ASSERT_TRUE((g_last_write[1] & 0x80) != 0);              // mask bit
    ASSERT_EQUAL(2 + 4 + 2, (int)g_last_write_size);
    ASSERT_EQUAL(2, masked_payload(g_last_write, g_last_write_size,
                                   out, sizeof(out)));
    const unsigned char normal[] = { 0x03, 0xE8 };
    ASSERT_DATA(normal, 2, out, 2);

    wire_done(fds, c, NULL);
}

// The public frame builders produce masked (client) frames.
CTEST(ws, generators_masked)
{
    unsigned char out[8];

    vws_buffer* close = vws_generate_close_frame_code(WS_CLOSE_TOO_BIG);
    ASSERT_NOT_NULL(close);
    ASSERT_EQUAL(0x88, (int)close->data[0]);
    ASSERT_TRUE((close->data[1] & 0x80) != 0);               // mask bit
    ASSERT_EQUAL(2, masked_payload(close->data, close->size, out, sizeof(out)));
    const unsigned char too_big[] = { 0x03, 0xF1 };
    ASSERT_DATA(too_big, 2, out, 2);
    vws_buffer_free(close);

    vws_buffer* pong = vws_generate_pong_frame((ucstr)"ping", 4);
    ASSERT_NOT_NULL(pong);
    ASSERT_EQUAL(0x8A, (int)pong->data[0]);
    ASSERT_TRUE((pong->data[1] & 0x80) != 0);                // mask bit
    ASSERT_EQUAL(4, masked_payload(pong->data, pong->size, out, sizeof(out)));
    ASSERT_DATA((const unsigned char*)"ping", 4, out, 4);
    vws_buffer_free(pong);
}

int main(int argc, const char* argv[])
{
    pthread_t watch;
    pthread_create(&watch, NULL, watchdog_thread, NULL);
    pthread_detach(watch);

    int rc = ctest_main(argc, argv);
    last_write_reset();
    return rc;
}
