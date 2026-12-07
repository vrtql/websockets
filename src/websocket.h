#ifndef VWS_WEBSOCKET_DECLARE
#define VWS_WEBSOCKET_DECLARE

#include <stdint.h>
#include <stddef.h>
#include <time.h>

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/crypto.h>

#include <stdbool.h>

#include "vws.h"
#include "socket.h"
#include "util/sc_queue.h"

#ifdef __cplusplus
extern "C" {
#endif

// Maximum accepted AGGREGATE size of one reassembled (multi-frame)
// message -- the sum of queued frame bytes for a single in-progress message.
// DISTINCT from VWS_MAX_FRAME_SIZE (which caps ONE frame, websocket.c): without
// this a peer streaming continuation frames (fin=0) that each pass the per-frame
// cap grows the reassembly queue without bound and exhausts memory. Compile-time
// default; overridable per connection via cnx->max_message_size (broker sets it
// from app.conf).
#define VWS_MAX_MESSAGE_SIZE (64u * 1024u * 1024u)  // 64 MiB

// Default limit on the number of frames in one fragmented message (see
// vws_cnx.max_message_frames, which holds the limit for each connection and
// can be changed at run time). Counted per frame, independent of payload size,
// so zero-length and tiny fragments are bounded as well as large ones.
#ifndef VWS_MAX_MESSAGE_FRAMES
#define VWS_MAX_MESSAGE_FRAMES 1024u
#endif

//------------------------------------------------------------------------------
// Connection state / close codes (public: server.c and callers reference these)
//------------------------------------------------------------------------------

/** @brief Defines the various states of a WebSocket connection */
typedef enum
{
    /** The connection with the client is closed. */
    CNX_CLOSED = 0,

    /** The connection with the client is established and open. */
    CNX_CONNECTED = (1 << 1),

    /** The connection with the client is in the process of being closed. */
    CNX_CLOSING = (1 << 2),

    /** The connection with the client is in the initial SSL handshake phase. */
    CNX_SSL_INIT = (1 << 3),

    /** The connection is in server mode. */
    CNX_SERVER = (1 << 4),

    /** The connection is closing because a frame announced a payload larger
        than the connection's max_frame_size. Set together with CNX_CLOSING;
        the close code for it is 1009 (Message Too Big). */
    CNX_TOO_BIG = (1 << 5)

} cnx_flags_t;

/** @brief Defines WebSocket close reason codes for CLOSE frames */
typedef enum
{
    /** Normal Closure. */
    WS_CLOSE_NORMAL = 1000,

    /** Going Away. */
    WS_CLOSE_GOING_AWAY = 1001,

    /** Protocol Error. */
    WS_CLOSE_PROTOCOL_ERROR = 1002,

    /** Unsupported Data. */
    WS_CLOSE_UNSUPPORTED = 1003,

    /** Reserved. */
    WS_CLOSE_RESERVED = 1004,

    /** No Status Received. */
    WS_CLOSE_NO_STATUS = 1005,

    /** Abnormal Closure. */
    WS_CLOSE_ABNORMAL = 1006,

    /** Invalid frame payload data. */
    WS_CLOSE_INVALID_PAYLOAD = 1007,

    /** Policy Violation. */
    WS_CLOSE_POLICY_VIOLATION = 1008,

    /** Message Too Big. The endpoint is terminating the connection because a
     * data frame (or reassembled message) was received that is too large. */
    WS_CLOSE_TOO_BIG = 1009,

    /** Missing Extension. */
    WS_CLOSE_MISSING_EXTENSION = 1010,

    /** Internal Error. */
    WS_CLOSE_INTERNAL_ERROR = 1011,

    /** Service Restart. */
    WS_CLOSE_SERVICE_RESTART = 1012,

    /** Try Again Later. */
    WS_CLOSE_TRY_AGAIN_LATER = 1013,

    /** Bad Gateway. */
    WS_CLOSE_BAD_GATEWAY = 1014,

    /** TLS handshake failure. */
    WS_CLOSE_TLS_HANDSHAKE = 1015

} ws_close_code_t;

//------------------------------------------------------------------------------
// Frame
//------------------------------------------------------------------------------

/** @brief Defines the states of a WebSocket frame. */
typedef enum
{
    /** Not all of the frame data has been received or processed. */
    FRAME_INCOMPLETE,

    /** All of the frame data has been received and processed. */
    FRAME_COMPLETE,

    /** There was an error in processing the frame data. */
    FRAME_ERROR

} fs_t;

/** @brief Defines the types of WebSocket frames */
typedef enum
{
    /** A continuation frame, data message split across multiple frames. */
    CONTINUATION_FRAME = 0x0,

    /** A text data frame. */
    TEXT_FRAME = 0x1,

    /** A binary data frame. */
    BINARY_FRAME = 0x2,

    /** A close control frame. */
    CLOSE_FRAME = 0x8,

    /** A ping control frame. */
    PING_FRAME = 0x9,

    /** A pong control frame, in response to a ping. */
    PONG_FRAME = 0xA

} frame_type_t;

/**
 * @brief Represents a Websocket frame.
 */
typedef struct vws_frame
{
    /**< Final frame in the message (1) or not (0). */
    unsigned char fin;

    /**< Defines the interpretation of the payload data. */
    unsigned char opcode;

    /**< Defines whether the payload is masked. */
    unsigned char mask;

    /**< Position of the data in the frame. */
    unsigned int offset;

    /**< The size of the payload data. */
    unsigned long long size;

    /**< The payload data for the frame. */
    unsigned char* data;

} vws_frame;

/**
 * @brief Instantiates a new websocket frame given some data, size, and opcode.
 *
 * @param data The data to be contained in the frame.
 * @param s The size of the data.
 * @param oc The opcode for the frame.
 * @return Returns a pointer to the new frame.
 */
vws_frame* vws_frame_new(ucstr data, size_t s, unsigned char oc);

/**
 * @brief Frees memory associated with a vws_frame object.
 *
 * @param frame The vws_frame object to free.
 * @return void
 *
 * @ingroup FrameFunctions
 */
void vws_frame_free(vws_frame* frame);

/**
 * @brief Serializes a vws_frame into a buffer that can be sent over the
 *        network.
 *
 * @param f The vws_frame to serialize.
 * @return A pointer to the serialized buffer.
 *
 * @ingroup FrameFunctions
 */
vws_buffer* vws_serialize(vws_frame* f);

/**
 * @brief Deserializes raw network data into a vws_frame, updating consumed
 *        with the number of bytes processed.
 *
 * @param data The raw network data.
 * @param size The size of the data.
 * @param f The vws_frame to deserialize into.
 * @param consumed Pointer to the number of bytes consumed during
 *        deserialization.
 * @return The status of the deserialization process, 0 if successful, an error
 *         code otherwise.
 *
 * @ingroup FrameFunctions
 */
fs_t vws_deserialize(ucstr data, size_t size, vws_frame* f, size_t* consumed);

/**
 * @brief Generates a close frame for a WebSocket connection.
 *
 * @return A pointer to the generated close frame.
 *
 * @ingroup FrameFunctions
 */
vws_buffer* vws_generate_close_frame();

/**
 * @brief Generates a CLOSE frame carrying a specific status code.
 *
 * @param code The WebSocket close status code (e.g. WS_CLOSE_TOO_BIG).
 * @return A serialized CLOSE frame buffer.
 */
vws_buffer* vws_generate_close_frame_code(int16_t code);

/**
 * @brief Generates a pong frame in response to a received ping frame.
 *
 * @param ping_data The data from the received ping frame.
 * @param s The size of the ping data.
 * @return A pointer to the generated pong frame.
 *
 * @ingroup FrameFunctions
 */
vws_buffer* vws_generate_pong_frame(ucstr ping_data, size_t s);

/**
 * @brief Generates a PING control frame for liveness probing.
 *
 * @return A serialized PING frame buffer.
 */
vws_buffer* vws_generate_ping_frame();

/**
 * @brief Returns a monotonic clock reading in milliseconds.
 *
 * Backed by a monotonic source (uv_hrtime), so the value never moves backward
 * and is unaffected by wall-clock/NTP adjustments. All heartbeat and liveness
 * deadlines are measured with this rather than wall-clock time() so a clock
 * step cannot spuriously trip a deadline (a false peer-down) or defer one.
 *
 * @return Monotonic milliseconds from an unspecified fixed origin.
 */
uint64_t vws_now_ms(void);

/**
 * @brief Test-only injection seam for vws_now_ms().
 *
 * When non-NULL, vws_now_ms() returns this function's value instead of the real
 * monotonic clock, letting tests drive liveness deadlines deterministically.
 * NULL (the default) uses the real monotonic clock. Not for production use.
 */
extern uint64_t (*vws_now_ms_fn)(void);

/**
 * @brief Dumps the contents of a WebSocket frame for debugging purposes.
 *
 * @param data The data of the WebSocket frame.
 * @param size The size of the WebSocket frame.
 *
 * @ingroup TraceFunctions
 */
void vws_dump_websocket_frame(const unsigned char* data, size_t size);

//------------------------------------------------------------------------------
// Message
//------------------------------------------------------------------------------

/**
 * @brief Represents a websocket message, which contains opcode and data.
 */
typedef struct vws_msg
{
    /**< Defines the interpretation of the payload data. */
    unsigned char opcode;

    /**< The payload data for the message. */
    vws_buffer* data;
} vws_msg;

/**
 * @brief Instantiates a new websocket message.
 *
 * @return Returns a pointer to the new message.
 */
vws_msg* vws_msg_new();

/**
 * @brief Deallocates a websocket message.
 *
 * @param msg The message to be deallocated.
 */
void vws_msg_free(vws_msg* msg);

//------------------------------------------------------------------------------
// Connection
//------------------------------------------------------------------------------

struct vws_cnx;

/**
 * @brief Callback for frame processing
 * @param cnx The connection instance
 * @param frame The frame to process
 */
typedef void (*vws_process_frame)(struct vws_cnx* cnx, vws_frame* frame);

typedef struct vws_url_data
{
  char* href;
  char* protocol;
  char* host;
  char* auth;
  char* hostname;
  char* pathname;
  char* search;
  char* path;
  char* hash;
  char* query;
  char* port;
} vws_url_data;

/**
 * @defgroup ConnectionFunctions
 *
 * @brief Functions that manage WebSocket connections
 *
 */

/**
 * @brief Callback for disconnect. This is called after socket disconnect. This
 * allows additional logic to be hooked into disconnect process.
 * @param cnx The connection instance
 * @return Returns true on successful reconnect, false otherwise.
 */
typedef void (*vws_cnx_disconnect)(struct vws_cnx* cnx);

/**
 * @brief A WebSocket connection.
 */
typedef struct vws_cnx
{
    /**< Base class */
    struct vws_socket base;

    /**< Connection state flags. */
    uint64_t flags;

    /**< The URL of the websocket server. */
    vws_url_data* url;

    /**< The websocket key. */
    char* key;

    /**< Queue for incoming frames. */
    struct sc_queue_ptr queue;

    /**< Frame processing callback. */
    vws_process_frame process;

    /**< Disconnect callback. */
    vws_cnx_disconnect disconnect;

    /**< User-defined data associated with the connection */
    char* data;

    /**< Aggregate bytes of the in-progress (multi-frame) message;
         accumulated as frames are queued, reset when a message completes
         (fin=1). */
    size_t msg_bytes;

    /**< Maximum aggregate bytes for one reassembled message. A peer
         whose in-progress message exceeds this is sent a 1009 close and the
         connection is closed instead of buffering without limit. Default
         VWS_MAX_MESSAGE_SIZE; settable (broker overrides from app.conf). */
    size_t max_message_size;

    /**< Heartbeat liveness state. True while a proactive PING is awaiting a
         PONG; set when the PING is sent, cleared on PONG receipt. */
    bool ping_outstanding;

    /**< Monotonic ms (vws_now_ms) the outstanding PING was sent (deadline
         base). uint64_t, same 8-byte width as the former time_t on LP64. */
    uint64_t ping_sent_ts;

    /**< Monotonic ms (vws_now_ms) of the last inbound activity (frame
         received). A connection idle longer than the server's ping_interval
         gets a proactive PING. */
    uint64_t last_active;

    /**< True while a fragmented message is open: a TEXT/BINARY frame
         with FIN=0 was queued and its FIN=1 continuation has not come. */
    bool msg_open;

    /**< Number of non-final (fin=0) frames queued for the in-progress
         message; reset when the message completes (fin=1). */
    size_t msg_frames;

    /**< Maximum number of frames in one message, the final frame included,
         so a message may have at most max_message_frames - 1 non-final
         frames. A non-final frame that would bring msg_frames to this value is
         not queued: the peer is sent a 1009 (Message Too Big) close and the
         connection is closed. 1 = no fragmented messages: the first non-final
         frame is refused, unfragmented messages are delivered. 0 = the default,
         VWS_MAX_MESSAGE_FRAMES (never unlimited). Default
         VWS_MAX_MESSAGE_FRAMES; settable at run time, like max_message_size. */
    size_t max_message_frames;

    /**< Maximum payload bytes of one inbound frame. A frame whose header
         announces more is refused from the header, before its payload is
         buffered: the connection is flagged CNX_TOO_BIG and CNX_CLOSING and
         the close code is 1009 (Message Too Big). 0 = the default, the
         built-in 64 MiB frame cap; a value above that cap has no effect.
         Settable at run time, like max_message_size. */
    size_t max_frame_size;

} vws_cnx;

/**
 * @brief Generates a WebSocket accept key from input.
 *
 * @param key The input key
 * @return Returns the accept key on the heap. Caller MUST call free() on return
 * value. Returns NULL on failure.
 *
 * @ingroup ConnectionFunctions
 */
cstr vws_accept_key(cstr key);

/**
 * @brief Connects to a specified host URL.
 *
 * @param c The websocket connection.
 * @param uri The URL of the host to connect to.
 * @return Returns true if the connection is successful, false otherwise.
 *
 * @ingroup ConnectionFunctions
 */
bool vws_connect(vws_cnx* c, cstr uri);

/**
 * @brief Connects to a specified host URL, giving up when a time limit has
 *        passed.
 *
 * The limit covers the TCP connect, the TLS handshake (wss) and the WebSocket
 * upgrade, as described for vws_socket_connect_timeout: name lookup is done
 * before the clock starts, and each upgrade read waits at most the time left
 * when the upgrade starts.
 *
 * @param c The websocket connection.
 * @param uri The URL of the host to connect to.
 * @param timeout_ms The time limit in milliseconds. 0 or less: no limit, the
 *        same as vws_connect.
 * @return Returns true if the connection is successful, false otherwise. On
 *         false, vws.e.code is VE_TIMEOUT if the time limit was reached.
 *
 * @ingroup ConnectionFunctions
 */
bool vws_connect_timeout(vws_cnx* c, cstr uri, int timeout_ms);

/**
 * @brief Attempts to reconnects based on previous URL. If no previous
 * connection was made, this function does nothing and returns false.
 *
 * @param c The websocket connection.
 * @return Returns true if the connection is successful, false otherwise.
 *
 * @ingroup ConnectionFunctions
 */
bool vws_reconnect(vws_cnx* c);

/**
 * @brief Closes the connection to the host.
 *
 * @param c The websocket connection.
 *
 * @ingroup ConnectionFunctions
 */
void vws_disconnect(vws_cnx* c);

/**
 * @brief Allocates a new websocket connection.
 *
 * @return A pointer to the new connection instance.
 *
 * @ingroup ConnectionFunctions
 */
vws_cnx* vws_cnx_new();

/**
 * @brief Constructs a websocket connection IN PLACE (no allocation), mirroring
 *        vws_socket_ctor. Lets an embedding type (e.g. async vws_acnx, which
 *        embeds vws_cnx as its first member) init the connection without a
 *        separate heap object. vws_cnx_new is alloc + this.
 *
 * @param c The connection storage to construct.
 * @return The same pointer, constructed.
 *
 * @ingroup ConnectionFunctions
 */
vws_cnx* vws_cnx_ctor(vws_cnx* c);

/**
 * @brief Deallocates a websocket connection.
 *
 * @param c The websocket connection.
 *
 * @ingroup ConnectionFunctions
 */
void vws_cnx_free(vws_cnx* c);

/**
 * @brief Destructs a websocket connection IN PLACE (frees its internals but NOT
 *        the connection object itself), mirroring the ctor for embedding. The
 *        symmetric teardown for vws_cnx_ctor; vws_cnx_free is this + the free.
 *
 * @param c The websocket connection.
 *
 * @ingroup ConnectionFunctions
 */
void vws_cnx_dtor(vws_cnx* c);

/**
 * @brief Checks connection state
 *
 * @param c The websocket connection.
 * @return Returns true if connection is established, false otherwise. If false,
 * sets vrtql.e to VE_SOCKET.
 *
 * @ingroup ConnectionFunctions
 */
bool vws_cnx_is_connected(vws_cnx* c);

/**
 * @brief Sets the connection to server mode. Outgoing frames are not masked.
 *
 * @param c The websocket connection.
 * @return Returns void.
 *
 * @ingroup ConnectionFunctions
 */
void vws_cnx_set_server_mode(vws_cnx* c);

/**
 * @brief Processes incoming data from a Socket.
 *
 * This function parses the data in the socket buffer and attempts to extract
 * complete WebSocket frames. It processes as many frames as possible and
 * calls the appropriate processing function for each frame. The consumed
 * data is then drained from the buffer.
 *
 * @param c The WebSocket connection.
 * @return The total number of bytes consumed from the socket buffer.
 *         If no complete frame is available or an error occurs, it returns 0.
 *
 * @ingroup ConnectionFunctions
 */
ssize_t vws_cnx_ingress(vws_cnx* c);

//------------------------------------------------------------------------------
// Messaging API
//------------------------------------------------------------------------------

/**
 * @brief Sends a TEXT frame
 *
 * @param c The connection.
 * @param string The text to send.

 * @return Returns the number of bytes sent or -1 on error. In the case of
 *         error, check vws.e for details, especially for VE_SOCKET.
 */
ssize_t vws_frame_send_text(vws_cnx* c, cstr string);

/**
 * @brief Sends a BINARY frame
 *
 * @param c The connection.
 * @param string The data to send.
 * @param size The size of the data in bytes.
 * @return Returns the number of bytes sent or -1 on error. In the case of
 *         error, check vws.e for details, especially for VE_SOCKET.
 */
ssize_t vws_frame_send_binary(vws_cnx* c, ucstr string, size_t size);

/**
 * @brief Sends custom frame containing data
 *
 * @param c The connection.
 * @param dataThe data to send.
 * @param size The size of the data in bytes.
 * @param oc The websocket opcode defining the frame type.
 * @return Returns the number of bytes sent or -1 on error. In the case of
 *         error, check vws.e for details, especially for VE_SOCKET.
 */
ssize_t vws_frame_send_data(vws_cnx* c, ucstr data, size_t size, int oc);

/**
 * @brief Sends a prebuilt websocket frame. This function will take ownership of
 * the frame and deallocate it for the caller.
 *
 * @param c The connection.
 * @param frame The frame to send. This function will take ownership of the
 *   frame and deallocate it for the caller.
 * @return Returns the number of bytes sent or -1 on error. In the case of
 *         error, check vws.e for details, especially for VE_SOCKET.
 */
ssize_t vws_frame_send(vws_cnx* c, vws_frame* frame);

/**
 * @brief Sends a TEXT message
 *
 * @param c The connection.
 * @param string The text to send.
 * @return Returns the number of bytes sent or -1 on error. In the case of
 *         error, check vws.e for details, especially for VE_SOCKET.
 */
ssize_t vws_msg_send_text(vws_cnx* c, cstr string);

/**
 * @brief Sends a BINARY message
 *
 * @param c The connection.
 * @param string The data to send.
 * @param size The size of the data in bytes.
 * @return Returns the number of bytes sent or -1 on error. In the case of
 *         error, check vws.e for details, especially for VE_SOCKET.
 */
ssize_t vws_msg_send_binary(vws_cnx* c, ucstr string, size_t size);

/**
 * @brief Sends custom message containing
 *
 * @param c The connection.
 * @param dataThe data to send.
 * @param size The size of the data in bytes.
 * @param oc The websocket opcode defining the frame type.
 * @return Returns the number of bytes sent or -1 on error. In the case of
 *         error, check vws.e for details, especially for VE_SOCKET.
 */
ssize_t vws_msg_send_data(vws_cnx* c, ucstr data, size_t size, int oc);

/**
 * @brief Receives a websocket message from the connection. If there are no
 *        messages in queue, it will call socket_wait_for_frame().
 *
 * @param c The connection.
 * @return Returns the most recent websocket message or NULL if the socket
 *   timed out without receiving a full message. If NULL, check for
 *   socket error (vws.e.code == VE_SOCKET or vws_cnx_is_connected()).
 */
vws_msg* vws_msg_recv(vws_cnx* c);

/**
 * @brief Removes and returns the first complete message from the connection's
 *         message queue.
 *
 * @param c The vws_cnx representing the WebSocket connection.
 * @return A pointer to the popped vws_msg object, or NULL if the queue is
 * empty.
 *
 * @ingroup MessageFunctions
 */
vws_msg* vws_msg_pop(vws_cnx* c);

/**
 * @brief Receives a websocket frame from the connection. If there are no
 *        frames in queue, it will call socket_wait_for_frame().
 *
 * @param c The connection.
 * @return Returns the most recent websocket frame or NULL if the socket timed
 *   out without receiving a full frame. If NULL, check for
 *   socket error (vws.e.code == VE_SOCKET or vws_cnx_is_connected()).
 */
vws_frame* vws_frame_recv(vws_cnx* c);

#ifdef __cplusplus
}
#endif

#endif /* VWS_WEBSOCKET_DECLARE */
