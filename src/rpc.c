#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/rand.h>

#include "rpc.h"

//------------------------------------------------------------------------------
// Internal functions
//------------------------------------------------------------------------------

static bool reconnect(vrtql_rpc* rpc)
{
    // Try to reconnect
    if (vws_reconnect(rpc->cnx) == false)
    {
        return false;
    }

    if (rpc->reconnect != NULL)
    {
        if (rpc->reconnect(rpc) == false)
        {
            return false;
        }
    }

    return true;
}

//------------------------------------------------------------------------------
// Client-side Internal functions
//------------------------------------------------------------------------------

char* vrtql_rpc_tag(uint16_t length)
{
    char valid_chars[]  = "abcdefghijklmnopqrstuvwxyz0123456789";
    // [vws R4] vws.malloc (fail-fast + pluggable), not raw unchecked malloc --
    // an OOM NULL here fed RAND_bytes / the fill loop a NULL buffer.
    unsigned char* data = (unsigned char*)vws.malloc(length);
    unsigned char* tag  = (unsigned char*)vws.malloc(length + 1); // C-RPC-6: +NUL

    if (RAND_bytes(data, length) != 1)
    {
        // [vws R4] vws.free pairs the vws.malloc above (pluggable-allocator
        // symmetry).
        vws.free(data);
        vws.free(tag);

        return NULL;
    }

    uint16_t vc_len = strlen(valid_chars);
    for (uint16_t cnt = 0; cnt < length; cnt++)
    {
        uint16_t c = data[cnt] % vc_len;
        tag[cnt]   = valid_chars[c];
    }

    tag[length] = '\0';   // C-RPC-6: terminate so strlen(tag) (exec:174) is safe

    // [vws R4] vws.free pairs the vws.malloc above.
    vws.free(data);

    return (char*)tag;
}

bool vrtql_rpc_invoke(vrtql_rpc* rpc, vrtql_msg* req)
{
    // Clear previous response
    vws_buffer_clear(rpc->val);

    // Make the call
    vrtql_msg* reply = vrtql_rpc_exec(rpc, req);

    // If no response
    if (reply == NULL)
    {
        // [vws R1] Error already set by vrtql_rpc_exec. Free req here too:
        // vrtql_rpc_invoke takes ownership of req (it frees it on the success
        // path below), and vrtql_rpc_exec never frees it, so this failure exit
        // (send failure, retries exhausted, disconnect) must release it -- else
        // req leaks on every failed call and the caller, which cannot tell
        // whether ownership transferred, has no safe way to reclaim it.
        vrtql_msg_free(req);
        return false;
    }

    // If we received content
    if (reply->content->size > 0)   // C-RPC-3: gate on the REPLY size, not req
    {
        // Copy it
        vws_buffer_append(rpc->val, reply->content->data, reply->content->size);
    }

    // Translate response code and message
    cstr rc  = vrtql_msg_get_header(reply, "c");
    cstr msg = vrtql_msg_get_header(reply, "m");

    if ((rc != NULL) && (msg != NULL))
    {
        // Pass the peer-supplied message as a %s argument, not as the format
        // string: vws.error() is printf-style, so a reply whose "m" header
        // contains format specifiers must not be interpreted as a format.
        vws.error(atoi(rc), "%s", msg);
    }
    else
    {
        // C-RPC-1: rc is NULL when a peer reply has no "c" header; atoi(NULL)
        // would dereference NULL. Guard it.
        vws.e.code = (rc != NULL) ? atoi(rc) : 0;
    }

    // Cleanup
    vrtql_msg_free(req);
    vrtql_msg_free(reply);

    return true;
}

vrtql_msg* vrtql_rpc_exec(vrtql_rpc* rpc, vrtql_msg* req)
{
    //> Send request

    // Assign a tag to verify response. The routing key is "t", the key
    // that the peer echoes in its reply.
    cstr tag = vrtql_rpc_tag(7);

    // [vws R2] vrtql_rpc_tag returns NULL on a RAND_bytes failure; the old
    // unguarded path passed NULL into vrtql_msg_set_routing (strlen(NULL) in
    // set_cstring) and later strncmp'd it. Fail the exec instead -- the caller
    // (vrtql_rpc_invoke) already handles a NULL reply and frees the request.
    if (tag == NULL)
    {
        vws.error(VE_RT, "vrtql_rpc_exec: tag generation failed");
        return NULL;
    }

    vrtql_msg_set_routing(req, "t", tag);

    if (vws.tracelevel >= VT_SERVICE)
    {
        vws_trace_lock();
        printf("\n\n");
        printf("+----------------------------------------------------+\n");
        printf("| vrtql_rpc_exec(): Message Sent                     |\n");
        printf("+----------------------------------------------------+\n");
        vrtql_msg_dump(req);
        printf("------------------------------------------------------\n");
        vws_trace_unlock();
    }

    // Loop until message sent or fatal error. Timeouts are ignored: keeps
    // grinding until message is fully sent or error.
    while (true)
    {
        if (vrtql_msg_send(rpc->cnx, req) > 0)
        {
            // Message successfully sent
            break;
        }

        // If connection dropped
        if (vws.e.code == VE_SOCKET)
        {
            // Try to reconnect
            if (reconnect(rpc) == true)
            {
                // Reconnect worked. Try again.
                continue;
            }

            // Failed to reconnect. Modify error to indicate the failure was on
            // send so the caller knows the message was not sent. Error will
            // have both bits set: VE_SOCKET and VE_SEND.
            vws_set_flag(&vws.e.code, VE_SEND);
        }

        // Hand error back to caller.
        // [vws R4] vws.free pairs vrtql_rpc_tag's vws.malloc.
        vws.free((void*)tag);
        return NULL;
    }

    //> Wait for response

    int retries      = 0;
    vrtql_msg* reply = NULL;

    while (retries < rpc->retries)
    {
        reply = vrtql_msg_recv(rpc->cnx);

        // If we have a message
        if (reply != NULL)
        {
            // Get message tag (routing key "t", matching the request above and
            // the reply builder).
            cstr t = vrtql_msg_get_routing(reply, "t");

            // If there is no tag, or the tags do not match, this is not our
            // response. t is NULL when a reply carries no "t"
            // routing entry (a malformed or unrelated peer message); the old
            // code passed NULL straight to strncmp() and crashed. Guard it and
            // route the message to the out-of-band handler.
            // [vws R3] strcmp, not strncmp(.., strlen(tag)): the prefix
            // compare accepted any reply tag that merely STARTED with ours.
            // Tags are fixed-length so a mismatch required a prefix collision
            // anyway -- exactness for free.
            if (t == NULL || strcmp(tag, t) != 0)
            {
                // This is not response message. Send to handler.
                rpc->out_of_band(rpc, reply);

                // Keep waiting for response.
                continue;
            }

            vws.success();

            break;
        }

        if (vws.e.code == VE_TIMEOUT)
        {
            retries++;
            continue;
        }
        else
        {
            if (vws.e.code == VE_SOCKET)
            {
                // Modify error to indicate the failure was on recv, so the
                // caller knows the message was sent. Error will have both bits
                // set: VE_SOCKET and VE_RECV.
                vws_set_flag(&vws.e.code, VE_RECV);
            }

            // Something unexpected happend. We expect vrtql_msg_recv() to set
            // appropriate error. Even if disconenct (VE_SOCKET) there is no
            // point in reconnecting because we have lost our response no matter
            // what. We will leave error as it is and hand back to caller.
            break;
        }
    }

    // [vws R4] vws.free pairs vrtql_rpc_tag's vws.malloc.
    vws.free((void*)tag);

    if ((vws.tracelevel >= VT_SERVICE) && (reply != NULL))
    {
        vws_trace_lock();
        printf("\n\n");
        printf("+----------------------------------------------------+\n");
        printf("| vrtql_rpc_exec(): Message Recived                  |\n");
        printf("+----------------------------------------------------+\n");
        vrtql_msg_dump(reply);
        printf("------------------------------------------------------\n");
        vws_trace_unlock();
    }

    return reply;
}

void out_of_band_default(vrtql_rpc* rpc, vrtql_msg* m)
{
    if (m != NULL)
    {
        vrtql_msg_free(m);
    }
}

//------------------------------------------------------------------------------
// Client-side API
//------------------------------------------------------------------------------

vrtql_rpc* vrtql_rpc_new(vws_cnx* cnx)
{
    vrtql_rpc* rpc   = (vrtql_rpc*)vws.malloc(sizeof(vrtql_rpc));
    rpc->cnx         = cnx;
    rpc->retries     = 5;
    rpc->out_of_band = out_of_band_default;
    rpc->reconnect   = NULL;
    rpc->data        = NULL;
    rpc->val         = vws_buffer_new();

    return rpc;
}

void vrtql_rpc_free(vrtql_rpc* rpc)
{
    if (rpc != NULL)
    {
        vws_buffer_free(rpc->val);   // C-RPC-2: was vws_buffer_new (leaked val)
        vws.free(rpc);
    }
}

