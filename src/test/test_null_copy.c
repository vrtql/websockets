// Empty payloads must be copied without passing a NULL pointer to memcpy.
//
// An empty frame (vws_frame_new with size 0), an empty message content
// buffer and a new vws_buffer all hold data == NULL. memcpy takes no NULL
// pointer even when the count is 0, and NULL + 0 is not allowed either, so
// the copy of an empty payload must be skipped or given a valid pointer.
// Four cases:
//
//   1. An unmasked empty frame through vws_serialize. This is the frame the
//      server builds for its pong reply to an empty ping.
//   2. A MessagePack message with no content through vrtql_msg_serialize
//      (the content is written with mpack_write_bin).
//   3. A zero-length vws_buffer_append onto a new, empty buffer, then a
//      non-empty append as a control.
//   4. A JSON message with empty content through vrtql_msg_deserialize, the
//      production caller of case 3.
//
// This target compiles websocket.c, message.c, vws.c and the mpack sources
// itself with -fsanitize=undefined -fno-sanitize-recover=undefined where the
// compiler supports it (see the CMake entry), so the first report aborts the
// run.
//
// Expected with the unguarded copies: UBSan reports "null pointer passed as
// argument 2, which is declared to never be null" (cases 1 and 2) or a NULL
// argument / "applying zero offset to null pointer" in vws_buffer_append
// (cases 3 and 4), and the run aborts.
// Expected with the guards: all cases pass (exit 0).
//
// Usage: test_null_copy [case]. With no argument all four cases run; with a
// case number (1-4) only that case runs.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "websocket.h"
#include "message.h"

static int expect_bytes(vws_buffer* b, const unsigned char* want, size_t n,
                        cstr label)
{
    int rc = 0;

    if (b == NULL)
    {
        printf("FAIL %s: serialize returned NULL\n", label);
        rc = 1;
    }
    else if (b->size != n || memcmp(b->data, want, n) != 0)
    {
        printf("FAIL %s: got %zu bytes:", label, b->size);

        for (size_t i = 0; i < b->size; i++)
        {
            printf(" %02x", b->data[i]);
        }

        printf("\n");
        rc = 1;
    }
    else
    {
        printf("PASS %s\n", label);
    }

    fflush(stdout);

    return rc;
}

// Case 1: unmasked empty PONG frame, as svr_reply_frame builds it.
static int empty_frame(void)
{
    vws_frame* f = vws_frame_new(NULL, 0, PONG_FRAME);
    f->mask      = 0;

    // vws_serialize consumes the frame.
    vws_buffer* b = vws_serialize(f);

    // FIN set, opcode 0xA, no mask, length 0.
    const unsigned char want[] = {0x8a, 0x00};
    int rc = expect_bytes(b, want, sizeof(want), "empty unmasked frame");

    vws_buffer_free(b);

    return rc;
}

// Case 2: MessagePack message with empty routing, headers and content.
static int empty_content(void)
{
    vrtql_msg* m = vrtql_msg_new();
    m->format    = VM_MPACK_FORMAT;

    vws_buffer* b = vrtql_msg_serialize(m);

    // array(3), map(0), map(0), bin8 of length 0.
    const unsigned char want[] = {0x93, 0x80, 0x80, 0xc4, 0x00};
    int rc = expect_bytes(b, want, sizeof(want), "empty mpack content");

    vws_buffer_free(b);
    vrtql_msg_free(m);

    return rc;
}

// Case 3: zero-length append onto a new buffer, then a non-empty append.
static int empty_append(void)
{
    int rc        = 0;
    vws_buffer* b = vws_buffer_new();

    vws_buffer_append(b, (ucstr)"", 0);

    if (b->size != 0 || b->data != NULL)
    {
        printf("FAIL empty append: size %zu, data %s\n", b->size,
               b->data == NULL ? "NULL" : "allocated");
        rc = 1;
    }
    else
    {
        printf("PASS empty append\n");
    }

    fflush(stdout);

    // Control: a non-empty append still copies.
    vws_buffer_append(b, (ucstr)"ab", 2);

    const unsigned char want[] = {0x61, 0x62};
    rc |= expect_bytes(b, want, sizeof(want), "append after empty append");

    vws_buffer_free(b);

    return rc;
}

// Case 4: JSON message with empty content, through the deserializer.
static int empty_json_content(void)
{
    int rc       = 0;
    vrtql_msg* m = vrtql_msg_new();

    if (vrtql_msg_deserialize(m, (ucstr)"[{},{},\"\"]", 10) == false)
    {
        printf("FAIL empty json content: deserialize returned false\n");
        rc = 1;
    }
    else if (vrtql_msg_get_content_size(m) != 0)
    {
        printf("FAIL empty json content: content size %zu\n",
               vrtql_msg_get_content_size(m));
        rc = 1;
    }
    else
    {
        printf("PASS empty json content\n");
    }

    fflush(stdout);
    vrtql_msg_free(m);

    return rc;
}

int main(int argc, char** argv)
{
    int rc    = 0;
    int which = (argc > 1) ? atoi(argv[1]) : 0;

    if (which < 0 || which > 4)
    {
        printf("usage: %s [case 1-4]\n", argv[0]);
        return 2;
    }

    if (which == 0 || which == 1) rc |= empty_frame();
    if (which == 0 || which == 2) rc |= empty_content();
    if (which == 0 || which == 3) rc |= empty_append();
    if (which == 0 || which == 4) rc |= empty_json_content();

    return rc;
}
