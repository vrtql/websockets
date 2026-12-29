#ifndef VWS_TEST_WS_ECHO_H
#define VWS_TEST_WS_ECHO_H

#include <stdatomic.h>
#include <stdbool.h>
#include <pthread.h>

#include <openssl/ssl.h>

#include "vws.h"

//------------------------------------------------------------------------------
// A small WebSocket peer for the tests of the client. TEST-ONLY.
//
// It listens on 127.0.0.1, takes an upgrade on the path /websocket, and answers
// each message with the same bytes, or with what the answer function makes of
// them. It serves up to WS_ECHO_MAX connections, each on a thread of its own.
// It is no general server: it has no limits on what a peer may ask of it.
//
// It does its I/O with read, write and select, and never calls calloc, recv,
// send, poll or socketpair: tests that replace those (ld --wrap) to make them
// fail once must not have the failure used up here.
//------------------------------------------------------------------------------

#define WS_ECHO_MAX 32

/**
 * @brief Makes the answer to a message. Called on a server thread.
 *
 * @param data The message
 * @param size Its size
 * @param ctx The ctx of the server
 * @return The bytes to send, freed by the server, or NULL for no answer
 */
typedef vws_buffer* (*ws_echo_fn)(ucstr data, size_t size, void* ctx);

typedef struct ws_echo
{
    // Set before the start; zero for the default

    int         port;      /**< 0: the system gives one, and it stands here */
    cstr        cert;      /**< Certificate file; NULL: no TLS              */
    cstr        key;       /**< Its key file                                */
    int         opcode;    /**< Opcode of the answers; 0: that of the message */
    ws_echo_fn  answer;    /**< NULL: echo                                  */
    void*       ctx;       /**< For answer                                  */

    // Internal

    SSL_CTX*    ssl;
    int         listenfd;
    atomic_int  stop;
    pthread_t   tid;
} ws_echo;

/**
 * @brief Starts the server. It listens when this returns.
 *
 * @param s The server, zeroed but for its settings
 * @return False if it could not listen
 */
bool ws_echo_start(ws_echo* s);

/**
 * @brief Stops the server: drops its connections, without a CLOSE frame, and
 *        joins its threads.
 */
void ws_echo_stop(ws_echo* s);

#endif
