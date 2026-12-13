// test_message.c — message.c coverage (item-4 BATCH-1, module 3).
//
// vrtql_msg MessagePack/JSON serialize + deserialize. #includes message.c
// (reaches the static mpack parsers + isolates coverage) + links clean libvws
// for the mpack/yyjson/buffer/kvs/vws deps (the #included message symbols shadow
// message.o, never pulled -> no dup, libs non-instrumented). Error arms are
// driven by hand-crafted MessagePack/JSON bytes where the input can force them,
// and by one-shot ld --wrap (mpack_writer_destroy / mpack_reader_destroy /
// yyjson_mut_write / vws_frame_send_binary / vws_msg_recv) where it cannot.
//
// SUBJECT, not modified: a real bug a cell surfaces is ESCALATED, not patched.
// SELF-BOUNDING: a wall-clock _Exit watchdog.

#define CTEST_MAIN
#include "ctest.h"

#include "common.h"
#include "message.h"
#include "mpack-writer.h"
#include "mpack-reader.h"
#include "util/yyjson.h"

#include <pthread.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

//------------------------------------------------------------------------------
// One-shot fault injection
//------------------------------------------------------------------------------

extern mpack_error_t __real_mpack_writer_destroy(mpack_writer_t* w);
extern mpack_error_t __real_mpack_reader_destroy(mpack_reader_t* r);
extern uint32_t __real_mpack_expect_array(mpack_reader_t* reader);

static int g_writer_destroy_fail = 0;
static int g_expect_array_fake   = 0;
static int g_reader_destroy_fail = 0;
static vws_msg* g_recv_msg       = NULL;

mpack_error_t __wrap_mpack_writer_destroy(mpack_writer_t* w)
{
    mpack_error_t r = __real_mpack_writer_destroy(w);
    if (g_writer_destroy_fail)
    {
        g_writer_destroy_fail = 0;
        return mpack_error_data;
    }
    return r;
}

mpack_error_t __wrap_mpack_reader_destroy(mpack_reader_t* r)
{
    mpack_error_t rc = __real_mpack_reader_destroy(r);
    if (g_reader_destroy_fail)
    {
        g_reader_destroy_fail = 0;
        return mpack_error_data;
    }
    return rc;
}

ssize_t __wrap_vws_frame_send_binary(vws_cnx* c, ucstr data, size_t size)
{
    (void)c; (void)data;
    return (ssize_t)size;   // pretend the frame was sent
}

vws_msg* __wrap_vws_msg_recv(vws_cnx* c)
{
    (void)c;
    vws_msg* m = g_recv_msg;
    g_recv_msg = NULL;
    return m;
}

uint32_t __wrap_mpack_expect_array(mpack_reader_t* reader)
{
    if (g_expect_array_fake)
    {
        g_expect_array_fake = 0;
        return 2;
    }
    return __real_mpack_expect_array(reader);
}

// message.c is the SUBJECT (statics + isolated coverage).
#include "../message.c"

static const int WATCHDOG_SECONDS = 60;

// vrtql_msg content is a binary buffer (NOT null-terminated); compare with the
// known length rather than ASSERT_STR (which would strcmp past the buffer).
#define ASSERT_CONTENT(m, lit) do {                                          \
    ASSERT_EQUAL((int)strlen(lit), (int)vrtql_msg_get_content_size(m));      \
    ASSERT_TRUE(memcmp(vrtql_msg_get_content(m), lit, strlen(lit)) == 0);    \
} while (0)

//------------------------------------------------------------------------------
// new / free / clear / copy
//------------------------------------------------------------------------------

CTEST(message, new_free)
{
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_NOT_NULL(m);
    ASSERT_TRUE(vws_is_flag(&m->flags, VM_MSG_VALID));
    vrtql_msg_free(m);
    vrtql_msg_free(NULL);   // NULL guard (104-107)
}

CTEST(message, copy)
{
    ASSERT_NULL(vrtql_msg_copy(NULL));   // NULL guard (64-67)

    vrtql_msg* m = vrtql_msg_new();
    vrtql_msg_set_routing(m, "to", "svc");
    vrtql_msg_set_header(m, "k", "v");
    vrtql_msg_set_content(m, "body");

    vrtql_msg* c = vrtql_msg_copy(m);
    ASSERT_NOT_NULL(c);
    ASSERT_STR("svc", vrtql_msg_get_routing(c, "to"));
    ASSERT_STR("v", vrtql_msg_get_header(c, "k"));
    ASSERT_CONTENT(c, "body");

    vrtql_msg_free(m);
    vrtql_msg_free(c);
}

CTEST(message, clear)
{
    vrtql_msg* m = vrtql_msg_new();
    vrtql_msg_set_routing(m, "to", "svc");
    vrtql_msg_set_header(m, "k", "v");
    vrtql_msg_set_content(m, "body");
    vrtql_msg_clear(m);
    ASSERT_TRUE(vrtql_msg_is_empty(m));
    vrtql_msg_free(m);
}

//------------------------------------------------------------------------------
// serialize / deserialize round-trips
//------------------------------------------------------------------------------

CTEST(message, roundtrip_mpack)
{
    vrtql_msg* m = vrtql_msg_new();   // default VM_MPACK_FORMAT
    vrtql_msg_set_routing(m, "to", "svc");
    vrtql_msg_set_header(m, "type", "req");
    vrtql_msg_set_content(m, "payload");

    vws_buffer* b = vrtql_msg_serialize(m);
    ASSERT_NOT_NULL(b);

    vrtql_msg* d = vrtql_msg_new();
    ASSERT_TRUE(vrtql_msg_deserialize(d, b->data, b->size));
    ASSERT_STR("svc", vrtql_msg_get_routing(d, "to"));
    ASSERT_STR("req", vrtql_msg_get_header(d, "type"));
    ASSERT_CONTENT(d, "payload");
    ASSERT_EQUAL(VM_MPACK_FORMAT, d->format);

    vws_buffer_free(b);
    vrtql_msg_free(m);
    vrtql_msg_free(d);
}

CTEST(message, roundtrip_json)
{
    vrtql_msg* m = vrtql_msg_new();
    m->format = VM_JSON_FORMAT;
    // C-MSG-2: the JSON headers loop iterates routing->used + writes to the
    // routing object. Keep routing->used == headers->used (1 each) so the loop
    // does NOT read past headers->array (no OOB); the serialized headers are
    // still mis-placed (escalated), so only routing + content round-trip.
    vrtql_msg_set_routing(m, "to", "svc");
    vrtql_msg_set_header(m, "type", "req");
    vrtql_msg_set_content(m, "payload");

    vws_buffer* b = vrtql_msg_serialize(m);
    ASSERT_NOT_NULL(b);
    ASSERT_TRUE(b->size > 0);

    vrtql_msg* d = vrtql_msg_new();
    ASSERT_TRUE(vrtql_msg_deserialize(d, b->data, b->size));
    ASSERT_STR("svc", vrtql_msg_get_routing(d, "to"));
    ASSERT_CONTENT(d, "payload");
    ASSERT_EQUAL(VM_JSON_FORMAT, d->format);

    vws_buffer_free(b);
    vrtql_msg_free(m);
    vrtql_msg_free(d);
}

//------------------------------------------------------------------------------
// serialize error / edge arms
//------------------------------------------------------------------------------

CTEST(message, serialize_null)
{
    // C-MSG-1 FIXED: now returns NULL (was `false`) from the vws_buffer*-returning
    // function. Behavior-identical (false == NULL == 0); type-hygiene. Contract pinned.
    ASSERT_NULL(vrtql_msg_serialize(NULL));   // lines 120-122
}

CTEST(message, serialize_bad_format)
{
    vrtql_msg* m = vrtql_msg_new();
    m->format = 99;   // neither MPACK nor JSON -> fallthrough NULL (line 253)
    ASSERT_NULL(vrtql_msg_serialize(m));
    vrtql_msg_free(m);
}

CTEST(message, serialize_writer_destroy_fail)
{
    vrtql_msg* m = vrtql_msg_new();
    vrtql_msg_set_content(m, "x");
    g_writer_destroy_fail = 1;
    vws_buffer* b = vrtql_msg_serialize(m);   // lines 175-184 -> NULL
    g_writer_destroy_fail = 0;
    ASSERT_NULL(b);
    vrtql_msg_free(m);
}

//------------------------------------------------------------------------------
// deserialize error arms — hand-crafted MessagePack
//------------------------------------------------------------------------------

CTEST(message, deserialize_null)
{
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, NULL, 5));        // data NULL
    ASSERT_FALSE(vrtql_msg_deserialize(m, (ucstr)"x", 0));  // length 0
    vrtql_msg_free(m);
}

CTEST(message, mpack_routing_not_map)
{
    // 0x93 array3 ; 0xa1 'x' = routing is a str (not a map) -> msg_parse_map
    // returns false (644-646) -> deserialize false (303-306).
    unsigned char d[] = { 0x93, 0xa1, 'x', 0x80, 0xc4, 0x00 };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));
    vrtql_msg_free(m);
}

CTEST(message, mpack_headers_not_map)
{
    // routing empty map, headers a str -> 310-313.
    unsigned char d[] = { 0x93, 0x80, 0xa1, 'x', 0xc4, 0x00 };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));
    vrtql_msg_free(m);
}

CTEST(message, mpack_content_not_bin)
{
    // routing + headers empty maps, content an int -> msg_parse_content -1
    // (723-726) -> deserialize false (319-322).
    unsigned char d[] = { 0x93, 0x80, 0x80, 0x01 };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));
    vrtql_msg_free(m);
}

CTEST(message, mpack_key_not_str)
{
    // routing fixmap(1) with an int key -> msg_parse_map key-not-str (664-668).
    unsigned char d[] = { 0x93, 0x81, 0x01, 0xa1, 'v', 0x80, 0xc4, 0x00 };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));
    vrtql_msg_free(m);
}

// NOTE: the value-not-str branch (msg_parse_map :682-686) is NOT covered --
// taking it LEAKS the key malloc'd at :672 (the early return does not free it),
// candidate C-MSG-5; a clean cell cannot exercise it. Left as residual.
CTEST(message, mpack_content_len0)
{
    // content bin8 length 0 -> msg_parse_content returns 0 (730-733).
    unsigned char d[] = { 0x93, 0x80, 0x80, 0xc4, 0x00 };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_TRUE(vrtql_msg_deserialize(m, d, sizeof(d)));
    ASSERT_EQUAL(0, (int)vrtql_msg_get_content_size(m));
    vrtql_msg_free(m);
}

CTEST(message, mpack_reader_destroy_fail)
{
    unsigned char d[] = { 0x93, 0x80, 0x80, 0xc4, 0x00 };
    vrtql_msg* m = vrtql_msg_new();
    g_reader_destroy_fail = 1;
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));  // 335-343
    g_reader_destroy_fail = 0;
    vrtql_msg_free(m);
}

CTEST(message, json_deserialize_populated)
{
    // Hand-crafted JSON with NON-empty routing + headers objects exercises both
    // iteration bodies (the C-MSG-2 serialize bug leaves headers empty, so a
    // serialize round-trip can't reach the headers loop at :394-401).
    vrtql_msg* m = vrtql_msg_new();
    cstr j = "[{\"r\":\"1\"},{\"h\":\"2\"},\"content\"]";
    ASSERT_TRUE(vrtql_msg_deserialize(m, (ucstr)j, strlen(j)));
    ASSERT_STR("1", vrtql_msg_get_routing(m, "r"));
    ASSERT_STR("2", vrtql_msg_get_header(m, "h"));
    ASSERT_CONTENT(m, "content");
    vrtql_msg_free(m);
}

CTEST(message, mpack_routing_reader_error)
{
    // routing tag = a truncated map16 marker (needs 2 count bytes, EOF) ->
    // mpack_read_tag sets a reader error (msg_parse_map :639-641).
    unsigned char d[] = { 0x93, 0xde };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));
    vrtql_msg_free(m);
}

CTEST(message, mpack_content_reader_error)
{
    // empty routing + headers maps then EOF (no content tag) -> the content
    // read_tag sets a reader error (msg_parse_content :716-718).
    unsigned char d[] = { 0x93, 0x80, 0x80 };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));
    vrtql_msg_free(m);
}

//------------------------------------------------------------------------------
// deserialize error arms — JSON
//------------------------------------------------------------------------------

CTEST(message, json_garbage)
{
    // Not 0x93 + not valid JSON -> yyjson_read returns NULL -> root NULL ->
    // root-not-array error (356-362).
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, (ucstr)"not json {", 10));
    vrtql_msg_free(m);
}

CTEST(message, json_root_not_array)
{
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, (ucstr)"{}", 2));   // 356-362
    vrtql_msg_free(m);
}

CTEST(message, json_routing_not_obj)
{
    vrtql_msg* m = vrtql_msg_new();
    cstr j = "[\"x\",{},\"c\"]";   // routing is a string -> 384-390
    ASSERT_FALSE(vrtql_msg_deserialize(m, (ucstr)j, strlen(j)));
    vrtql_msg_free(m);
}

CTEST(message, json_headers_not_obj)
{
    vrtql_msg* m = vrtql_msg_new();
    cstr j = "[{},\"x\",\"c\"]";   // headers is a string -> 403-409
    ASSERT_FALSE(vrtql_msg_deserialize(m, (ucstr)j, strlen(j)));
    vrtql_msg_free(m);
}

CTEST(message, json_content_not_str)
{
    vrtql_msg* m = vrtql_msg_new();
    cstr j = "[{},{},5]";   // content is an int -> 411-421
    ASSERT_FALSE(vrtql_msg_deserialize(m, (ucstr)j, strlen(j)));
    vrtql_msg_free(m);
}

CTEST(message, f_c_msg_4_truncated_mpack)
{
    // C-MSG-4 (Mike-authorized HIGH, F-S2 model): a truncated MPACK str makes
    // mpack_read_bytes_inplace return NULL; msg_parse_map/_content then copy
    // from NULL -> SEGV/DoS on malformed input. Fork-repro over the key, value,
    // and content truncations: RED on current (child SIGSEGV), GREEN after the
    // NULL guards (each returns false/-1).
    unsigned char tkey[] = { 0x93, 0x81, 0xa5, 'k' };            // key str(5)
    unsigned char tval[] = { 0x93, 0x81, 0xa1, 'k', 0xa5, 'v' }; // value str(5)
    unsigned char tcon[] = { 0x93, 0x80, 0x80, 0xc4, 0x05, 'x' };
    pid_t pid = fork();
    if (pid == 0)
    {
        signal(SIGSEGV, SIG_DFL);
        signal(SIGABRT, SIG_DFL);
        vrtql_msg* a = vrtql_msg_new();
        vrtql_msg_deserialize(a, tkey, sizeof(tkey));
        vrtql_msg* b = vrtql_msg_new();
        vrtql_msg_deserialize(b, tval, sizeof(tval));
        vrtql_msg* c = vrtql_msg_new();
        vrtql_msg_deserialize(c, tcon, sizeof(tcon));
        _exit(0);   // reached only without a crash (all returned false/-1)
    }
    int status = 0;
    waitpid(pid, &status, 0);
    ASSERT_TRUE(WIFEXITED(status));   // RED: SIGSEGV on current message.c
}

CTEST(message, f_c_msg_2_json_headers)
{
    // C-MSG-2 (wire-reachable): the JSON-serialize headers loop iterates
    // routing->used (:219) + writes the routing object (:222), so with more
    // routing than headers it reads past headers->array (OOB) + misplaces them.
    // Fork: RED on current (OOB crash / header lost); GREEN after.
    pid_t pid = fork();
    if (pid == 0)
    {
        signal(SIGSEGV, SIG_DFL);
        vrtql_msg* m = vrtql_msg_new();
        m->format = VM_JSON_FORMAT;
        vrtql_msg_set_routing(m, "a", "1");
        vrtql_msg_set_routing(m, "b", "2");   // routing->used = 2
        vrtql_msg_set_header(m, "h", "v");     // headers->used = 1
        vrtql_msg_set_content(m, "body");      // 3-element array for round-trip
        vws_buffer* buf = vrtql_msg_serialize(m);
        vrtql_msg* d = vrtql_msg_new();
        vrtql_msg_deserialize(d, buf->data, buf->size);
        // Structural (RED on a NORMAL build, no ASan): the buggy routing->used
        // loop writes the header into the ROUTING object, so on the bug routing
        // gains the "h" key (used==3) and headers stays empty (used==0).
        if (d->routing->used != 2) _exit(3);   // buggy: 3 (h leaked to routing)
        if (d->headers->used != 1) _exit(4);   // buggy: 0 (headers empty)
        cstr h = vrtql_msg_get_header(d, "h");
        if (h == NULL || strcmp(h, "v") != 0) _exit(1);
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    ASSERT_TRUE(WIFEXITED(status));         // RED: OOB crash on current
    ASSERT_EQUAL(0, WEXITSTATUS(status));   // header recovered after the fix
}

CTEST(message, mpack_value_not_str)
{
    // routing fixmap(1) key "k" then int value -> value-not-str (682-686).
    // C-MSG-5: leaks the key on current; the fix frees it (valgrind-clean).
    unsigned char d[] = { 0x93, 0x81, 0xa1, 'k', 0x01, 0x80, 0xc4, 0x00 };
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));
    vrtql_msg_free(m);
}

CTEST(message, mpack_array_not_3)
{
    // :297 the array!=3 arm. The 0x93 magic byte IS a 3-array header, so
    // mpack_expect_array always returns 3 on the magic path; force a non-3
    // count via the one-shot wrap to reach the malformed-array error.
    unsigned char d[] = { 0x93, 0x80, 0x80, 0xc4, 0x00 };
    vrtql_msg* m = vrtql_msg_new();
    g_expect_array_fake = 1;
    ASSERT_FALSE(vrtql_msg_deserialize(m, d, sizeof(d)));   // 295-299
    g_expect_array_fake = 0;
    vrtql_msg_free(m);
}

//------------------------------------------------------------------------------
// is_empty / repr / dump / getters / send / recv
//------------------------------------------------------------------------------

CTEST(message, is_empty)
{
    vrtql_msg* m = vrtql_msg_new();
    ASSERT_TRUE(vrtql_msg_is_empty(m));        // all empty -> true
    vrtql_msg_set_content(m, "x");
    ASSERT_FALSE(vrtql_msg_is_empty(m));       // content>0 -> false (449)
    vrtql_msg_clear_content(m);
    vrtql_msg_set_routing(m, "a", "b");
    ASSERT_FALSE(vrtql_msg_is_empty(m));       // routing>0 -> false (434)
    vrtql_msg_clear_routings(m);
    vrtql_msg_set_header(m, "a", "b");
    // C-MSG-3: the surviving headers->used arm (the duplicate that sat behind it
    // was deleted in the fix). Behavior-identical; this pins no-regression.
    ASSERT_FALSE(vrtql_msg_is_empty(m));       // headers>0 -> false
    vrtql_msg_free(m);
}

CTEST(message, repr_dump)
{
    vrtql_msg* m = vrtql_msg_new();
    vrtql_msg_set_routing(m, "to", "svc");
    vrtql_msg_set_header(m, "k", "v");
    vrtql_msg_set_content(m, "body");   // content>0 branch (507-510)
    vws_buffer* r = vrtql_msg_repr(m);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->size > 0);
    vws_buffer_free(r);
    vrtql_msg_dump(m);                   // writes repr to stdout

    vrtql_msg* e = vrtql_msg_new();      // empty -> content<=0 skip
    vws_buffer* r2 = vrtql_msg_repr(e);
    ASSERT_NOT_NULL(r2);
    vws_buffer_free(r2);
    vrtql_msg_free(e);
    vrtql_msg_free(m);
}

CTEST(message, getters_setters)
{
    vrtql_msg* m = vrtql_msg_new();

    vrtql_msg_set_header(m, "h", "1");
    ASSERT_STR("1", vrtql_msg_get_header(m, "h"));
    vrtql_msg_clear_header(m, "h");
    ASSERT_NULL(vrtql_msg_get_header(m, "h"));
    vrtql_msg_set_header(m, "h2", "2");
    vrtql_msg_clear_headers(m);
    ASSERT_NULL(vrtql_msg_get_header(m, "h2"));

    vrtql_msg_set_routing(m, "r", "1");
    ASSERT_STR("1", vrtql_msg_get_routing(m, "r"));
    vrtql_msg_clear_routing(m, "r");
    ASSERT_NULL(vrtql_msg_get_routing(m, "r"));

    vrtql_msg_set_content_binary(m, "abc", 3);
    ASSERT_EQUAL(3, (int)vrtql_msg_get_content_size(m));

    vrtql_msg_free(m);
}

CTEST(message, send)
{
    // vrtql_msg_send serializes + vws_frame_send_binary (wrapped to echo size).
    vrtql_msg* m = vrtql_msg_new();
    vrtql_msg_set_content(m, "hello");
    ssize_t n = vrtql_msg_send(NULL, m);
    ASSERT_TRUE(n > 0);
    vrtql_msg_free(m);
}

CTEST(message, recv)
{
    // recv with no message -> NULL (606-608).
    g_recv_msg = NULL;
    ASSERT_NULL(vrtql_msg_recv(NULL));

    // recv a serialized message via the wrapped vws_msg_recv -> deserialized.
    vrtql_msg* src = vrtql_msg_new();
    vrtql_msg_set_routing(src, "to", "svc");
    vrtql_msg_set_content(src, "data");
    vws_buffer* b = vrtql_msg_serialize(src);

    vws_msg* wsm = vws_msg_new();
    vws_buffer_append(wsm->data, b->data, b->size);
    g_recv_msg = wsm;
    vrtql_msg* got = vrtql_msg_recv(NULL);
    ASSERT_NOT_NULL(got);
    ASSERT_STR("svc", vrtql_msg_get_routing(got, "to"));
    vrtql_msg_free(got);

    // recv with undecodable data -> deserialize fails -> NULL (615-621).
    vws_msg* bad = vws_msg_new();
    vws_buffer_append(bad->data, (ucstr)"not json {", 10);
    g_recv_msg = bad;
    ASSERT_NULL(vrtql_msg_recv(NULL));

    vws_buffer_free(b);
    vrtql_msg_free(src);
}

//------------------------------------------------------------------------------
// Map-entry limit (vsa f6d6a9fc09). vrtql_msg_deserialize accepts at most
// VWS_MAX_MSG_ENTRIES (64) entries in the routing map and in the headers map,
// each; a message with more in either map is not decoded (false, vws error
// set, nothing of that map stored). Each cell prints one line
// "CELL <id> PASS|FAIL k=v ..." before its asserts. The messages are built by
// hand (not by vrtql_msg_serialize), so the counts are the cells' own.
//
// LIM_NO_FIELDS is set by hand on the compile line of the red build only (never
// in CMakeLists). With it the cells that read the new field are left out, so
// the file builds against the unchanged library. The plain build is the full
// file.
//------------------------------------------------------------------------------

// MessagePack: array of 3 = routing map32 (r entries) + headers map32 (h
// entries) + bin8 content of length 0. Keys "kNNNNN", values "v".
static unsigned char* lim_mpack(uint32_t r, uint32_t h, size_t* len)
{
    size_t         cap = 16 + ((size_t)r + h) * 10;
    unsigned char* b   = (unsigned char*)vws.malloc(cap);
    size_t         n   = 0;
    uint32_t       counts[2] = { r, h };

    b[n++] = 0x93;

    for (int m = 0; m < 2; m++)
    {
        uint32_t c = counts[m];

        b[n++] = 0xdf;
        b[n++] = (unsigned char)(c >> 24);
        b[n++] = (unsigned char)(c >> 16);
        b[n++] = (unsigned char)(c >> 8);
        b[n++] = (unsigned char)(c);

        for (uint32_t i = 0; i < c; i++)
        {
            char key[16];   // "k" + up to 10 digits; 6 bytes are used
            snprintf(key, sizeof(key), "k%05u", (unsigned)i);
            b[n++] = 0xa6;
            memcpy(b + n, key, 6);
            n += 6;
            b[n++] = 0xa1;
            b[n++] = 'v';
        }
    }

    b[n++] = 0xc4;
    b[n++] = 0x00;
    *len   = n;

    return b;
}

// JSON: [{routing: r entries}, {headers: h entries}, "c"].
static char* lim_json(uint32_t r, uint32_t h, size_t* len)
{
    size_t   cap = 16 + ((size_t)r + h) * 16;
    char*    b   = (char*)vws.malloc(cap);
    size_t   n   = 0;
    uint32_t counts[2] = { r, h };

    n += (size_t)snprintf(b + n, cap - n, "[");

    for (int m = 0; m < 2; m++)
    {
        n += (size_t)snprintf(b + n, cap - n, "%s{", m == 0 ? "" : ",");

        for (uint32_t i = 0; i < counts[m]; i++)
        {
            n += (size_t)snprintf(b + n, cap - n, "%s\"k%05u\":\"v\"",
                                  i == 0 ? "" : ",", (unsigned)i);
        }

        n += (size_t)snprintf(b + n, cap - n, "}");
    }

    n += (size_t)snprintf(b + n, cap - n, ",\"c\"]");
    *len = n;

    return b;
}

// The result of one decode into a new message.
typedef struct
{
    bool     ok;       // vrtql_msg_deserialize result
    size_t   routing;  // entries stored in routing
    size_t   headers;  // entries stored in headers
    uint64_t code;     // vws.e.code after the call (cleared before)
} lim_decode;

// Decode r routing + h header entries in the form (json false = MessagePack)
// into a new message. max_entries is set first when set_max is true.
static lim_decode lim_decode_set(bool json, uint32_t r, uint32_t h,
                                 bool set_max, size_t max)
{
    size_t     len;
    void*      b = json ? (void*)lim_json(r, h, &len)
                        : (void*)lim_mpack(r, h, &len);
    vrtql_msg* m = vrtql_msg_new();
    lim_decode d;

#ifndef LIM_NO_FIELDS
    if (set_max == true)
    {
        m->max_entries = max;
    }
#else
    (void)set_max;
    (void)max;
#endif

    vws.clear_error();
    d.ok      = vrtql_msg_deserialize(m, (ucstr)b, len);
    d.code    = vws.e.code;
    d.routing = vws_kvs_size(m->routing);
    d.headers = vws_kvs_size(m->headers);
    vws.clear_error();

    vrtql_msg_free(m);
    vws.free(b);

    return d;
}

static lim_decode lim_decode_one(bool json, uint32_t r, uint32_t h)
{
    return lim_decode_set(json, r, h, false, 0);
}

static void lim_mprint(cstr id, bool pass, cstr half, lim_decode d)
{
    printf("CELL %s %s %s ok=%d routing=%zu headers=%zu code=%llu\n", id,
           pass ? "PASS" : "FAIL", half, (int)d.ok, d.routing, d.headers,
           (unsigned long long)d.code);
    fflush(stdout);
}

// One map at the limit and one over: routing (headers == false, headers of 0)
// or headers (routing of 1).
static void lim_map_cell(cstr id, bool json, bool headers)
{
    uint32_t   r64 = headers ? 1 : 64, h64 = headers ? 64 : 0;
    uint32_t   r65 = headers ? 1 : 65, h65 = headers ? 65 : 0;
    lim_decode a   = lim_decode_one(json, r64, h64);
    lim_decode o   = lim_decode_one(json, r65, h65);

    size_t a_n = headers ? a.headers : a.routing;
    size_t o_n = headers ? o.headers : o.routing;
    bool   pa  = (a.ok == true && a_n == 64);
    bool   po  = (o.ok == false && o_n == 0);

    lim_mprint(id, pa, "n=64", a);
    lim_mprint(id, po, "n=65", o);

    ASSERT_TRUE(pa);
    ASSERT_TRUE(po);
}

CTEST(message, M1_mpack_routing_64_65)
{
    lim_map_cell("M1", false, false);
}

CTEST(message, M2_mpack_headers_64_65)
{
    lim_map_cell("M2", false, true);
}

CTEST(message, M3_json_routing_64_65)
{
    lim_map_cell("M3", true, false);
}

CTEST(message, M4_json_headers_64_65)
{
    lim_map_cell("M4", true, true);
}

CTEST(message, M5_refusal_sets_error)
{
    lim_decode mr = lim_decode_one(false, 65, 0);
    lim_decode mh = lim_decode_one(false, 1, 65);
    lim_decode jr = lim_decode_one(true, 65, 0);
    lim_decode jh = lim_decode_one(true, 1, 65);

    bool p1 = (mr.ok == false && mr.code == VE_RT);
    bool p2 = (mh.ok == false && mh.code == VE_RT);
    bool p3 = (jr.ok == false && jr.code == VE_RT);
    bool p4 = (jh.ok == false && jh.code == VE_RT);

    lim_mprint("M5", p1, "mpack routing n=65", mr);
    lim_mprint("M5", p2, "mpack headers n=65", mh);
    lim_mprint("M5", p3, "json routing n=65", jr);
    lim_mprint("M5", p4, "json headers n=65", jh);

    ASSERT_TRUE(p1);
    ASSERT_TRUE(p2);
    ASSERT_TRUE(p3);
    ASSERT_TRUE(p4);
}

// The descending input of the cost probe (park probe kvs_cost_probe.c): equal
// width lower-case keys, empty values, in the routing map.
static void lim_name_of(size_t i, size_t width, char* out)
{
    for (size_t k = 0; k < width; k++)
    {
        out[width - 1 - k] = (char)('a' + (i % 26));
        i /= 26;
    }
}

static size_t lim_width_for(size_t n)
{
    size_t width = 1;
    size_t span  = 26;

    while (span < n)
    {
        span *= 26;
        width++;
    }

    return width;
}

static double lim_cpu_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);

    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

CTEST(message, MT_time_25000_desc)
{
    size_t         n     = 25000;
    size_t         width = lim_width_for(n);
    size_t         cap   = 16 + n * (width + 2);
    unsigned char* buf   = (unsigned char*)vws.malloc(cap);
    size_t         len   = 0;

    buf[len++] = 0x93;
    buf[len++] = 0xdf;
    buf[len++] = (unsigned char)(n >> 24);
    buf[len++] = (unsigned char)(n >> 16);
    buf[len++] = (unsigned char)(n >> 8);
    buf[len++] = (unsigned char)(n);

    for (size_t i = 0; i < n; i++)
    {
        buf[len++] = (unsigned char)(0xa0 | width);
        lim_name_of(n - 1 - i, width, (char*)buf + len);
        len += width;
        buf[len++] = 0xa0;
    }

    buf[len++] = 0x80;
    buf[len++] = 0xc4;
    buf[len++] = 0x00;

    vrtql_msg* m  = vrtql_msg_new();
    double     t0 = lim_cpu_ms();
    bool       ok = vrtql_msg_deserialize(m, buf, len);
    double     ms = lim_cpu_ms() - t0;
    bool       p  = (ok == false && ms < 1000.0);

    printf("CELL MT %s n=25000 ok=%d cpu_ms=%.1f\n", p ? "PASS" : "FAIL",
           (int)ok, ms);
    fflush(stdout);

    vrtql_msg_free(m);
    vws.free(buf);
    vws.clear_error();

    ASSERT_FALSE(ok);
    ASSERT_TRUE(ms < 1000.0);
}

// Group 2: the new field. Left out of the red build (LIM_NO_FIELDS).
#ifndef LIM_NO_FIELDS

CTEST(message, MF1_default_and_zero)
{
    vrtql_msg* m   = vrtql_msg_new();
    size_t     def = m->max_entries;
    vrtql_msg_free(m);

    lim_decode a  = lim_decode_set(false, 64, 0, true, 0);
    lim_decode o  = lim_decode_set(false, 65, 0, true, 0);
    lim_decode ja = lim_decode_set(true, 64, 0, true, 0);
    lim_decode jo = lim_decode_set(true, 65, 0, true, 0);

    bool p0 = (def == VWS_MAX_MSG_ENTRIES);
    bool p1 = (a.ok == true && a.routing == 64);
    bool p2 = (o.ok == false && o.routing == 0);
    bool p3 = (ja.ok == true && ja.routing == 64);
    bool p4 = (jo.ok == false && jo.routing == 0);

    printf("CELL MF1 %s default max_entries=%zu\n", p0 ? "PASS" : "FAIL",
           def);
    lim_mprint("MF1", p1, "mpack n=64 max=0", a);
    lim_mprint("MF1", p2, "mpack n=65 max=0", o);
    lim_mprint("MF1", p3, "json n=64 max=0", ja);
    lim_mprint("MF1", p4, "json n=65 max=0", jo);

    ASSERT_TRUE(p0);
    ASSERT_TRUE(p1);
    ASSERT_TRUE(p2);
    ASSERT_TRUE(p3);
    ASSERT_TRUE(p4);
}

CTEST(message, MF2_changed_field_obeyed)
{
    lim_decode a = lim_decode_set(false, 3, 0, true, 3);
    lim_decode o = lim_decode_set(false, 4, 0, true, 3);
    lim_decode w = lim_decode_set(false, 200, 0, true, 200);

    bool p1 = (a.ok == true && a.routing == 3);
    bool p2 = (o.ok == false && o.routing == 0);
    bool p3 = (w.ok == true && w.routing == 200);

    lim_mprint("MF2", p1, "n=3 max=3", a);
    lim_mprint("MF2", p2, "n=4 max=3", o);
    lim_mprint("MF2", p3, "n=200 max=200", w);

    ASSERT_TRUE(p1);
    ASSERT_TRUE(p2);
    ASSERT_TRUE(p3);
}

CTEST(message, MF3_copy_carries)
{
    vrtql_msg* m   = vrtql_msg_new();
    m->max_entries = 3;
    vrtql_msg* c   = vrtql_msg_copy(m);
    bool       p   = (c != NULL && c->max_entries == 3);

    printf("CELL MF3 %s copy max_entries=%zu\n", p ? "PASS" : "FAIL",
           c != NULL ? c->max_entries : (size_t)0);
    fflush(stdout);

    vrtql_msg_free(m);
    vrtql_msg_free(c);

    ASSERT_TRUE(p);
}

#endif // LIM_NO_FIELDS

//------------------------------------------------------------------------------

static void* watchdog_thread(void* arg)
{
    (void)arg;
    sleep((unsigned int)WATCHDOG_SECONDS);
    fprintf(stderr, "test_message: watchdog deadline exceeded — abort\n");
    _Exit(99);
    return NULL;
}

int main(int argc, const char* argv[])
{
    pthread_t watch;
    pthread_create(&watch, NULL, watchdog_thread, NULL);
    pthread_detach(watch);

    return ctest_main(argc, argv);
}
