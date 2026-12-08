#ifndef VWS_HTTP_REQUEST_DECLARE
#define VWS_HTTP_REQUEST_DECLARE

#include "vws.h"
#include "llhttp/llhttp.h"

#ifdef __cplusplus
extern "C" {
#endif

// Maximum accepted total size of a single HTTP request -- the sum of the
// request-line (URL), all header field-name and value bytes, and the body.
// Bounds the request during the upgrade handshake so a client cannot grow the
// url/header/body buffers without limit and exhaust memory before the request
// completes. Compile-time default; overridable per message via
// vws_http_msg.max_request_size.
#define VWS_MAX_HTTP_REQUEST_SIZE (128u * 1024u)  // 128 KiB

// Default limit on the number of header lines in one HTTP request (see
// vws_http_msg.max_headers, which holds the limit for each message). Every
// header line counts, a repeated name too, and so does a trailer line.
#ifndef VWS_MAX_HTTP_HEADERS
#define VWS_MAX_HTTP_HEADERS 100u
#endif

// The same limit for one HTTP response: the default of a vws_http_msg made
// with HTTP_RESPONSE.
#ifndef VWS_MAX_HTTP_RESPONSE_HEADERS
#define VWS_MAX_HTTP_RESPONSE_HEADERS 1000u
#endif

/**
 * @struct vws_http_msg
 * @brief Structure representing an HTTP request
 */
typedef struct vws_http_msg
{
    /**< The parser */
    llhttp_t* parser;

    /**< The parser settings */
    llhttp_settings_t* settings;

    /**< A map storing header fields. */
    vws_kvs* headers;

    /**< The url */
    vws_buffer* url;

    /**< The body */
    vws_buffer* body;

    /**< Placeholder for header field */
    vws_buffer* field;

    /**< Placeholder for header value */
    vws_buffer* value;

    /** Flag indicates headers have been parsed. */
    bool headers_complete;

    /** Flag indicates a complete message has been parsed. */
    bool done;

    /** True once a value callback has fired for the current header, i.e. the
     *  field/value pair is complete and ready to emit. Set in on_header_value
     *  (which llhttp fires even for an empty value) and consulted by the next
     *  on_header_field / on_headers_complete. Distinguishes a completed pair
     *  from a field name still being accumulated across split callbacks. */
    bool in_value;

    /** Running total request size seen so far: URL + header field-name/value +
     *  body bytes. */
    size_t request_bytes;

    /** Maximum accepted total request size. A request whose url/headers/body
     *  together exceed this fails the parse (the callback returns an error).
     *  Default VWS_MAX_HTTP_REQUEST_SIZE; settable (config-overridable). */
    size_t max_request_size;

    /** When the size cap is exceeded, the HTTP status the server should reply
     *  before closing: 414 (URI Too Long) if the request-line tripped it, 431
     *  (Request Header Fields Too Large) if a header or the body did; 0 if not
     *  tripped. */
    int oversize_status;

    /** Number of header lines begun so far. */
    size_t header_count;

    /** Maximum number of header lines. The header line that would pass it
     *  fails the parse like a header over the size limit: the callback
     *  returns an error and oversize_status is 431. 0 = the default (never
     *  unlimited): VWS_MAX_HTTP_HEADERS for a request,
     *  VWS_MAX_HTTP_RESPONSE_HEADERS for a response. Set to that default by
     *  vws_http_msg_new(); may be changed before the parse. */
    size_t max_headers;
} vws_http_msg;

/**
 * @brief Creates a new instance of vws_http_msg.
 * @param mode Must be one of HTTP_REQUEST or HTTP_RESPONSE depending on the
 *        message to parse.
 * @return The newly created vws_http_msg instance.
 */
vws_http_msg* vws_http_msg_new(int mode);

/**
 * @brief Parses the provided data as an HTTP request.
 * @param req The vws_http_msg instance.
 * @param data The data to parse.
 * @param size The size of the data.
 * @return The number of bytes parsed, or a negative value on error.
 */
int vws_http_msg_parse(vws_http_msg* req, cstr data, size_t size);

/**
 * @brief Frees the resources associated with the vws_http_msg instance.
 * @param req The vws_http_msg instance to free.
 */
void vws_http_msg_free(vws_http_msg* req);

/**
 * @brief Get the content length from the HTTP message.
 *
 * This function retrieves the content length of the HTTP message.
 *
 * @param m Pointer to the HTTP message.
 * @return The content length as a 64-bit unsigned integer.
 */
uint64_t vws_http_msg_content_length(vws_http_msg* m);

/**
 * @brief Get the major version number of the HTTP message.
 *
 * This function retrieves the major version number of the HTTP message.
 *
 * @param m Pointer to the HTTP message.
 * @return The major version number as a 64-bit unsigned integer.
 */
uint64_t vws_http_msg_version_major(vws_http_msg* m);

/**
 * @brief Get the minor version number of the HTTP message.
 *
 * This function retrieves the minor version number of the HTTP message.
 *
 * @param m Pointer to the HTTP message.
 * @return The minor version number as a 64-bit unsigned integer.
 */
uint64_t vws_http_msg_version_minor(vws_http_msg* m);

/**
 * @brief Get the error number of the HTTP message.
 *
 * This function retrieves the error number of the HTTP message.
 *
 * @param m Pointer to the HTTP message.
 * @return The error number as a 64-bit unsigned integer.
 */
uint64_t vws_http_msg_errno(vws_http_msg* m);

/**
 * @brief Get the status code of the HTTP message.
 *
 * This function retrieves the status code of the HTTP message.
 *
 * @param m Pointer to the HTTP message.
 * @return The status code as an int (full HTTP status range).
 */
int vws_http_msg_status_code(vws_http_msg* m);

/**
 * @brief Get the status string of the HTTP message.
 *
 * This function retrieves the status string of the HTTP message.
 *
 * @param m Pointer to the HTTP message.
 * @return The status string as a cstr.
 */
cstr vws_http_msg_status_string(vws_http_msg* m);

/**
 * @brief Get the method string of the HTTP message.
 *
 * This function retrieves the method string of the HTTP message.
 *
 * @param m Pointer to the HTTP message.
 * @return The method string as a cstr.
 */
cstr vws_http_msg_method_string(vws_http_msg* m);

#ifdef __cplusplus
}
#endif

#endif /* VWS_HTTP_MSG_DECLARE */
