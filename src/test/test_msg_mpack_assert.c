// MessagePack content of either tag type must deserialize with the mpack
// asserts live.
//
// A MessagePack message is [routing map, header map, content]. The content
// may be a bin (what vrtql_msg_serialize writes) or a str (what other
// writers may send); msg_parse_content accepts both. Its length must be
// taken with the accessor for the tag's own type: mpack_tag_bin_length for a
// bin, mpack_tag_str_length for a str. The str accessor asserts that the tag
// is a str, so taking a bin length through it aborts in a build where the
// asserts are on.
//
// This target compiles message.c and the mpack sources itself with
// MPACK_DEBUG=1 (asserts on) and read/write tracking off (see the CMake
// entry), so the suite catches the accessor mismatch without a sanitizer.
//
// Expected with the str accessor taken on a bin: the first bin case aborts
// ("tag is not a str!"). Expected with the length taken by tag type: every
// case passes (exit 0).

#include <stdio.h>
#include <string.h>
#include "message.h"

// Deserialize the bytes and check the content that comes back. Returns 0 on
// success.
static int check(ucstr data, size_t size, cstr expect, cstr label)
{
    vrtql_msg* m = vrtql_msg_new();
    int rc       = 0;

    if (vrtql_msg_deserialize(m, data, size) == false)
    {
        printf("FAIL %s: deserialize rejected the bytes\n", label);
        rc = 1;
    }
    else
    {
        size_t n   = vrtql_msg_get_content_size(m);
        cstr   got = vrtql_msg_get_content(m);

        if (n != strlen(expect) || (n > 0 && memcmp(got, expect, n) != 0))
        {
            printf("FAIL %s: content is %zu bytes, expected '%s'\n",
                   label, n, expect);
            rc = 1;
        }
    }

    vrtql_msg_free(m);

    if (rc == 0)
    {
        printf("PASS %s\n", label);
    }

    fflush(stdout);

    return rc;
}

// Serialize a normal message with content (the writer emits a bin) and
// deserialize it again.
static int round_trip(cstr content, cstr label)
{
    vrtql_msg* m = vrtql_msg_new();
    m->format    = VM_MPACK_FORMAT;

    vrtql_msg_set_routing(m, "to", "svc");
    vrtql_msg_set_header(m, "type", "data");
    vrtql_msg_set_content(m, content);

    vws_buffer* b = vrtql_msg_serialize(m);
    int rc;

    if (b == NULL)
    {
        printf("FAIL %s: serialize returned NULL\n", label);
        rc = 1;
    }
    else
    {
        rc = check(b->data, b->size, content, label);
        vws_buffer_free(b);
    }

    vrtql_msg_free(m);

    return rc;
}

int main(void)
{
    int failures = 0;

    // str content "abc": fixstr 0xa3. Passes with either accessor.
    unsigned char str3[] = { 0x93, 0x80, 0x80, 0xa3, 'a', 'b', 'c' };
    failures += check(str3, sizeof(str3), "abc", "str-content");

    // empty str content: fixstr 0xa0.
    unsigned char str0[] = { 0x93, 0x80, 0x80, 0xa0 };
    failures += check(str0, sizeof(str0), "", "str-empty");

    // bin content "abc": bin8 0xc4 0x03.
    unsigned char bin3[] = { 0x93, 0x80, 0x80, 0xc4, 0x03, 'a', 'b', 'c' };
    failures += check(bin3, sizeof(bin3), "abc", "bin-content");

    // empty bin content: bin8 0xc4 0x00.
    unsigned char bin0[] = { 0x93, 0x80, 0x80, 0xc4, 0x00 };
    failures += check(bin0, sizeof(bin0), "", "bin-empty");

    // A normal message as vrtql_msg_serialize writes it (bin content).
    failures += round_trip("payload", "bin-round-trip");

    return failures;
}
