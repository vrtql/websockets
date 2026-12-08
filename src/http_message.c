#include <ctype.h>
#include <limits.h>   // [vws H3] INT_MAX for the parse-size guard
#include <stdio.h>

#include "http_message.h"

//------------------------------------------------------------------------------
// Internal functions
//------------------------------------------------------------------------------

/**
 * @brief Callback for HTTP parser's on_message_begin event.
 * @param p The HTTP parser instance.
 * @return 0 to continue parsing.
 */
static int on_message_begin(llhttp_t* p);

/**
 * @brief Callback for HTTP parser's on_headers_complete event.
 * @param p The HTTP parser instance.
 * @return 0 to continue parsing.
 */
static int on_headers_complete(llhttp_t* p);

/**
 * @brief Callback for HTTP parser's on_message_complete event.
 * @param p The HTTP parser instance.
 * @return HPE_PAUSED to stop parsing.
 */
static int on_message_complete(llhttp_t* p);

/**
 * @brief Callback for HTTP parser's on_url event.
 * @param p The HTTP parser instance.
 * @param at Pointer to the URL data.
 * @param l Length of the URL data.
 * @return 0 to continue parsing.
 */
static int on_url(llhttp_t* p, cstr at, size_t l);

/**
 * @brief Callback for HTTP parser's on_header_field event.
 * @param p The HTTP parser instance.
 * @param at Pointer to the header field data.
 * @param l Length of the header field data.
 * @return 0 to continue parsing.
 */
static int on_header_field(llhttp_t* p, cstr at, size_t l);

/**
 * @brief Callback for HTTP parser's on_header_value event.
 * @param p The HTTP parser instance.
 * @param at Pointer to the header value data.
 * @param l Length of the header value data.
 * @return 0 to continue parsing.
 */
static int on_header_value(llhttp_t* p, cstr at, size_t l);

/**
 * @brief Callback for HTTP parser's on_body event.
 * @param p The HTTP parser instance.
 * @param at Pointer to the body data.
 * @param l Length of the body data.
 * @return 0 to continue parsing.
 */
static int on_body(llhttp_t* p, cstr at, size_t l);

//------------------------------------------------------------------------------
// HTTP Request
//------------------------------------------------------------------------------

/**
 * @brief Converts a string to lowercase.
 * @param s The string to convert.
 * @return The converted lowercase string.
 */
ucstr lcase(char* s)
{
    for(int i = 0; s[i]; i++)
    {
        // [vws H2] tolower's contract takes an int representable as unsigned
        // char (or EOF); a plain (signed) char with the high bit set -- a raw
        // header byte -- is UB per ctype. Cast through unsigned char.
        s[i] = (char)tolower((unsigned char)s[i]);
    }

    return (ucstr)s;
}

// The limit on header lines in force for this message: max_headers, or the
// default for the kind of message when it is 0.
static size_t http_header_limit(vws_http_msg* req)
{
    if (req->max_headers != 0)
    {
        return req->max_headers;
    }

    if (req->parser->type == HTTP_RESPONSE)
    {
        return VWS_MAX_HTTP_RESPONSE_HEADERS;
    }

    return VWS_MAX_HTTP_HEADERS;
}

static void process_header(vws_http_msg* req)
{
    // Emit the accumulated field/value pair and ALWAYS clear both buffers. The
    // value may be empty (an empty-valued header is stored as ""). Callers gate
    // this on req->in_value, so it is only reached once a value callback has
    // completed the pair. Keying the emit on value->size instead would skip the
    // clear for an empty-valued header, leaving the field buffer to concatenate
    // onto the next field name (header smuggling / loss).
    vws_buffer_append(req->field, (ucstr)"\0", 1);
    vws_buffer_append(req->value, (ucstr)"\0", 1);

    ucstr field = lcase((cstr)req->field->data);
    ucstr data  = req->value->data;
    vws_kvs_set_cstring(req->headers, (cstr)field, (cstr)data);

    // Reset for the next field-value pair.
    vws_buffer_clear(req->field);
    vws_buffer_clear(req->value);
}

vws_http_msg* vws_http_msg_new(int mode)
{
    vws_http_msg* req     = vws.malloc(sizeof(vws_http_msg));
    req->parser           = vws.malloc(sizeof(llhttp_t));
    req->settings         = vws.malloc(sizeof(llhttp_settings_t));
    req->url              = vws_buffer_new();
    req->body             = vws_buffer_new();
    req->field            = vws_buffer_new();
    req->value            = vws_buffer_new();
    req->headers_complete = false;
    req->done             = false;
    req->in_value         = false;
    req->request_bytes    = 0;
    req->max_request_size = VWS_MAX_HTTP_REQUEST_SIZE;
    req->oversize_status  = 0;
    req->header_count     = 0;
    req->max_headers      = (mode == HTTP_RESPONSE)
                                ? VWS_MAX_HTTP_RESPONSE_HEADERS
                                : VWS_MAX_HTTP_HEADERS;
    req->headers          = vws_kvs_new(10, false); // Case-insensitive headers

    llhttp_settings_init(req->settings);

    req->settings->on_message_begin     = on_message_begin;
    req->settings->on_headers_complete  = on_headers_complete;
    req->settings->on_message_complete  = on_message_complete;
    req->settings->on_url               = on_url;
    req->settings->on_header_field      = on_header_field;
    req->settings->on_header_value      = on_header_value;
    req->settings->on_body              = on_body;

    llhttp_init(req->parser, mode, req->settings);
    req->parser->data = req;

    return req;
}

void vws_http_msg_free(vws_http_msg* req)
{
    if (req == NULL)
    {
        return;
    }

    vws_kvs_free(req->headers);
    vws_buffer_free(req->url);
    vws_buffer_free(req->body);
    vws_buffer_free(req->field);
    vws_buffer_free(req->value);
    vws.free(req->parser);
    vws.free(req->settings);
    vws.free(req);
}

int on_message_begin(llhttp_t* p)
{
    return 0;
}

int on_headers_complete(llhttp_t* p)
{
    vws_http_msg* req     = p->data;
    req->headers_complete = true;

    // Emit the final field/value pair, if a value callback completed it.
    if (req->in_value)
    {
        process_header(req);
        req->in_value = false;
    }

    return 0;
}

int on_message_complete(llhttp_t* p)
{
    vws_http_msg* req = p->data;
    req->done         = true;

    // We have a complete message. Pause the parser.
    return HPE_PAUSED;
}

int on_url(llhttp_t* p, cstr at, size_t l)
{
    vws_http_msg* req = p->data;

    // Bound the total request size (url + headers + body). Fail the parse before
    // appending so an enormous request-line cannot grow req->url without limit.
    // The URL is parsed before any header, so this is the first guard to fire.
    req->request_bytes += l;
    if (req->request_bytes > req->max_request_size)
    {
        req->oversize_status = 414;   // URI Too Long
        return -1;
    }

    vws_buffer_append(req->url, (ucstr)at, l);

    return 0;
}

int on_header_field(llhttp_t* p, cstr at, size_t l)
{
    vws_http_msg* req = p->data;

    // Bound the total request size (url + headers + body). Fail the parse before
    // appending so a client streaming many headers -- or one enormous header --
    // cannot grow the buffers without limit during the upgrade handshake. A
    // non-zero return makes llhttp_execute fail, so vws_http_msg_parse returns
    // -1 and the server replies 431 and closes.
    req->request_bytes += l;
    if (req->request_bytes > req->max_request_size)
    {
        req->oversize_status = 431;   // Request Header Fields Too Large
        return -1;
    }

    // Count the header lines. A new line begins here when the previous pair is
    // complete (in_value) or no field name has been started yet (the first
    // line); a further piece of a field name that llhttp splits across
    // callbacks is the same line. The line that would pass the limit fails the
    // parse as the size bound above does.
    if (req->in_value || req->field->size == 0)
    {
        if (req->header_count >= http_header_limit(req))
        {
            req->oversize_status = 431;   // Request Header Fields Too Large
            return -1;
        }

        req->header_count++;
    }

    // A new field name begins. If a value callback completed the previous pair,
    // emit and clear it first. Gating on in_value (not field->size) preserves a
    // field name that llhttp splits across multiple on_header_field callbacks.
    if (req->in_value)
    {
        process_header(req);
        req->in_value = false;
    }

    // Start new field
    vws_buffer_append(req->field, (ucstr)at, l);

    return 0;
}

int on_header_value(llhttp_t* p, cstr at, size_t l)
{
    vws_http_msg* req = p->data;

    // Same bound as on_header_field (see there): fail before appending.
    req->request_bytes += l;
    if (req->request_bytes > req->max_request_size)
    {
        req->oversize_status = 431;   // Request Header Fields Too Large
        return -1;
    }

    vws_buffer_append(req->value, (ucstr)at, l);

    // Mark the pair complete-and-ready-to-emit. llhttp fires this callback even
    // for an empty value, so this is set for every header including empty-valued
    // ones -- which is what lets the next field / headers_complete emit + clear.
    req->in_value = true;

    return 0;
}

int on_body(llhttp_t* p, cstr at, size_t l)
{
    vws_http_msg* req = p->data;

    // Same total-request bound as the url/header callbacks: fail before
    // appending so an enormous body cannot grow req->body without limit.
    req->request_bytes += l;
    if (req->request_bytes > req->max_request_size)
    {
        req->oversize_status = 431;   // headers/body over-size
        return -1;
    }

    vws_buffer_append(req->body, (ucstr)at, l);

    return 0;
}

int vws_http_msg_parse(vws_http_msg* req, cstr data, size_t size)
{
    // [vws H3] The return type is int (consumed byte count) but the input
    // length is size_t: a feed larger than INT_MAX would truncate -- or go
    // negative -- at the `return size` below and misreport consumption to the
    // drain logic. No current caller feeds anywhere near that (reads are
    // socket-buffer sized and request-capped upstream), so refuse outright
    // rather than mangle: callers already treat -1 as a fatal parse error.
    if (size > (size_t)INT_MAX)
    {
        return -1;
    }

    // [vws H1] A message that already completed leaves llhttp PAUSED with its
    // error_pos pointing into the PREVIOUS buffer. Re-executing on a NEW buffer
    // would fall through to the done-branch below and compute
    // llhttp_get_error_pos(parser) - data across two unrelated allocations -- a
    // wild, often negative "consumed" count. A done message must never be
    // re-parsed (allocate a fresh vws_http_msg instead); refuse it explicitly
    // rather than return garbage, consistent with the -1 error returns below.
    if (req->done == true)
    {
        return -1;
    }

    enum llhttp_errno rc = llhttp_execute(req->parser, data, size);

    if (rc != HPE_OK)
    {
        // If paused
        if ((rc == HPE_PAUSED) || (rc == HPE_PAUSED_UPGRADE))
        {
            // Only legit reason to pause is on_message_complete() and therefore
            // done() will be set to true. If we pause for any other reason this
            // is error.
            if (req->done == false)
            {
                // Fatal error. Message is messed up somehow.
                return -1;
            }
        }
        else
        {
            // All other errors. Message is messed up somehow.
            return -1;
        }
    }

    // If the HTTP message was fully parsed
    if (req->done == true)
    {
        // llhttp_execute() internal cursor stops at the end of first http
        // message. We compute the amount of data consumed by using
        // llhttp_get_error_pos() to get the position of the last parsed byte
        // and subtract from that address the start address of "data". This is
        // the number of bytes consumed by the completed message out of the
        // total bytes in "data". Note that if data consists of only a single
        // HTTP message, then there will be zero bytes left. If however there is
        // another request, or data from from UPGRADE, then there can be
        // additional data

        return llhttp_get_error_pos(req->parser) - data;
    }

    // The HTTP message is not completely parsed and therefore all data provided
    // was consumed in message parsing.
    return size;
}

uint64_t vws_http_msg_content_length(vws_http_msg* m)
{
    return m->parser->content_length;
}

uint64_t vws_http_msg_version_major(vws_http_msg* m)
{
    return m->parser->http_major;
}

uint64_t vws_http_msg_version_minor(vws_http_msg* m)
{
    return m->parser->http_minor;
}

uint64_t vws_http_msg_errno(vws_http_msg* m)
{
    return llhttp_get_errno(m->parser);
}

int vws_http_msg_status_code(vws_http_msg* m)
{
    return llhttp_get_status_code(m->parser);
}

cstr vws_http_msg_status_string(vws_http_msg* m)
{
    int code = vws_http_msg_status_code(m);

    return (cstr)llhttp_status_name(code);
}

cstr vws_http_msg_method_string(vws_http_msg* m)
{
    llhttp_method_t method = (llhttp_method_t)llhttp_get_method(m->parser);
    return llhttp_method_name(method);
}

