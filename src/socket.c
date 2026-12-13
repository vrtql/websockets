#if defined(__linux__) || defined(__bsd__) || defined(__sunos__)
#include <unistd.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#endif

#if defined(__windows__)
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601  // Windows 7 or later
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <time.h>

#include <openssl/rand.h>

#include "socket.h"

//------------------------------------------------------------------------------
// Internal functions
//------------------------------------------------------------------------------

/** @brief Defines the various states of a WebSocket connection */
typedef enum
{
    /** The connection with the client is in the initial SSL handshake phase. */
    CNX_SSL_INIT = (1 << 3),

} socket_flags_t;

#if defined(__linux__) || defined(__bsd__) || defined(__sunos__)
/* pthread_once guards the one-time SSL_library_init / SSL_CTX_new path
 * in vws_socket_connect. Without this, concurrent first-time connects
 * race on the global vws_ssl_ctx pointer (multiple SSL_CTX_new calls
 * each overwriting the global; concurrent SSL_new readers may see a
 * half-constructed or freed context -> segfault).
 *
 * Note: the existing vws_is_flag(&vws.state, CNX_SSL_INIT) check is
 * useless for this purpose because `vws` is __thread (thread-local) —
 * every thread observes the flag as unset on its first call. The flag
 * is left in place for any code that reads it, but the actual init
 * gate is pthread_once on a process-global state. */
static pthread_once_t vws_ssl_init_once = PTHREAD_ONCE_INIT;

static void vws_ssl_init_do(void)
{
    SSL_library_init();
    RAND_poll();
    SSL_load_error_strings();

    vws_ssl_ctx = SSL_CTX_new(TLS_method());

    if (vws_ssl_ctx == NULL)
    {
        return;
    }

    /* Require TLS 1.2+. A context without the floor is not used. */
    if (SSL_CTX_set_min_proto_version(vws_ssl_ctx, TLS1_2_VERSION) != 1)
    {
        SSL_CTX_free(vws_ssl_ctx);
        vws_ssl_ctx = NULL;
        return;
    }

    /* No TLS compression. The library already defaults to this; it is
     * stated here so that it does not depend on the library default. */
    SSL_CTX_set_options(vws_ssl_ctx, SSL_OP_NO_COMPRESSION);

    /* Load system trust store */
    if (SSL_CTX_set_default_verify_paths(vws_ssl_ctx) != 1)
    {
        SSL_CTX_free(vws_ssl_ctx);
        vws_ssl_ctx = NULL;
        return;
    }

    /* Verify peer certs */
    SSL_CTX_set_verify(vws_ssl_ctx, SSL_VERIFY_PEER, NULL);
}
#endif

/**
 * @brief Connects to a host at a specific port and returns the connection
 *        status.
 *
 * @param host The host to connect to.
 * @param port The port to connect to.
 * @return The connection status, 0 if successful, an error code otherwise.
 *
 * @ingroup ConnectionFunctions
 */
static vws_sockfd_t connect_to_host(const char* host, const char* port);

/**
 * @brief  Sets a timeout on a socket read/write operations.
 *
 * @param fd The socket file descriptor.
 * @param sec The timeout value in seconds.
 * @return True if successful, false otherwise.
 *
 * @ingroup SocketFunctions
 */
static bool socket_set_timeout(vws_sockfd_t fd, int sec);

/**
 * @brief Calls handler for unexpected socket closure.
 */
static void socket_abnormal_close(vws_socket* c);

/**
 * @brief Connects a socket, with an optional time limit (shared body of
 *        vws_socket_connect and vws_socket_connect_timeout).
 *
 * @param timeout_ms The time limit in milliseconds; <= 0 means no limit.
 */
static bool socket_connect( vws_socket* c, cstr host, int port, bool ssl,
                            int timeout_ms );

/**
 * @brief Resolves a host and connects to the first address that answers, in
 *        non-blocking mode, within a time limit. The clock starts after name
 *        lookup; the time left is shared out among the addresses not yet
 *        tried. The returned socket is left in non-blocking mode.
 *
 * @param timeout_ms The time limit in milliseconds (> 0).
 * @param deadline Out: the monotonic ms at which the limit ends.
 */
static vws_sockfd_t connect_to_host_timed( const char* host, const char* port,
                                           int timeout_ms, uint64_t* deadline );

/** @brief Monotonic clock in milliseconds. */
static uint64_t socket_now_ms(void);

/** @brief Milliseconds left until deadline; 0 once it has passed. */
static int socket_ms_left(uint64_t deadline);

/**
 * @brief Waits until fd is ready for events or the deadline passes.
 *
 * @return 1 if ready, 0 if the deadline passed, -1 on error.
 */
static int socket_wait_until(vws_sockfd_t fd, short events, uint64_t deadline);

/**
 * @brief Repeats SSL_connect on a non-blocking socket while it asks for more
 *        input or output, waiting for the socket up to the deadline.
 *
 * @param ret The return value of the first SSL_connect call.
 * @return The return value of the last SSL_connect call.
 */
static int socket_ssl_connect_wait(vws_socket* c, int ret, uint64_t deadline);

//------------------------------------------------------------------------------
//> Socket API
//------------------------------------------------------------------------------

vws_socket* vws_socket_new()
{
    vws_socket* c = (vws_socket*)vws.malloc(sizeof(vws_socket));
    memset(c, 0, sizeof(vws_socket));

    return vws_socket_ctor(c);
}

vws_socket* vws_socket_ctor(vws_socket* s)
{
    s->sockfd     = VWS_INVALID_SOCKET;
    s->buffer     = vws_buffer_new();
    s->ssl        = NULL;
    s->timeout    = 10000;
    s->data       = NULL;
    s->hs         = NULL;
    s->disconnect = NULL;
    s->flush      = true;

    return s;
}

void vws_socket_free(vws_socket* c)
{
    if (c == NULL)
    {
        return;
    }

    vws_socket_dtor(c);
}

void vws_socket_dtor(vws_socket* s)
{
    vws_socket_disconnect(s);

    // Free receive buffer
    vws_buffer_free(s->buffer);

    if (s->sockfd != VWS_INVALID_SOCKET)
    {
        #if defined(__windows__)
        closesocket(s->sockfd);
        #else
        close(s->sockfd);
        #endif
    }

    // Free connection
    vws.free(s);
}

//------------------------------------------------------------------------------
// Utility functions
//------------------------------------------------------------------------------

void socket_abnormal_close(vws_socket* c)
{
    // If disconnect callback is registered
    if (c->disconnect != NULL)
    {
        // Call it
        c->disconnect(c);
    }

    vws_socket_close(c);
}

bool vws_socket_set_timeout(vws_socket* s, int sec)
{
    if (socket_set_timeout(s->sockfd, sec) == false)
    {
        return false;
    }

    // Set socket attribute, this will apply to poll(). [vws S5] Normalize the
    // "no timeout" sentinel: sec == -1 previously became -1000, which poll()
    // treated as infinite only because ANY negative means infinite -- it worked
    // by accident and desynced from socket_set_timeout's own -1 -> 0 (blocking)
    // remap. Store the canonical -1 so every consumer sees the documented poll
    // sentinel (the write path additionally slices it -- see vws_socket_write).
    s->timeout = (sec == -1) ? -1 : sec * 1000;

    return true;
}

bool socket_set_timeout(vws_sockfd_t fd, int sec)
{
    #if defined(__linux__) || defined(__bsd__) || defined(__sunos__)

    if (fd == VWS_INVALID_SOCKET)
    {
        vws.error(VE_RT, "Invalid socket descriptor");
        return false;
    }

    if (sec == -1)
    {
        sec = 0;
    }

    struct timeval tm;
    tm.tv_sec  = sec;
    tm.tv_usec = 0;

    // Set the send timeout
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (char *)&tm, sizeof(tm)) < 0)
    {
        vws.error(VE_SYS, "setsockopt failed");

        return false;
    }

    // Set the receive timeout
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (char *)&tm, sizeof(tm)) < 0)
    {
        vws.error(VE_SYS, "setsockopt failed");

        return false;
    }

    #elif defined(__windows__)

    if (fd == VWS_INVALID_SOCKET)
    {
        vws.error(VE_RT, "Invalid socket descriptor");
        return false;
    }

    // [vws S6] Remap the -1 sentinel BEFORE computing tm: the old code
    // computed tm from sec first and then assigned the remap to `sec`, which
    // was never re-read -- tm stayed (DWORD)(-1000) instead of the intended
    // maximum. On Windows SO_*TIMEO of 0 means blocking (no timeout), which is
    // the -1 contract -- use that rather than a fake huge value.
    if (sec == -1)
    {
        sec = 0;
    }

    // Convert from sec to ms for Windows
    DWORD tm = sec * 1000;

    // Set the send timeout
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (cstr)&tm, sizeof(tm)) < 0)
    {
        vws.error(VE_SYS, "setsockopt failed");

        return false;
    }

    // Set the receive timeout
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (cstr)&tm, sizeof(tm)) < 0)
    {
        vws.error(VE_SYS, "setsockopt failed");

        return false;
    }

    #else
    #error Platform not supported
    #endif

    vws.success();

    return true;
}

bool vws_socket_set_nonblocking(vws_sockfd_t sockfd)
{
    #if defined(__linux__) || defined(__bsd__) || defined(__sunos__)

    int flags = fcntl(sockfd, F_GETFL, 0);

    if (flags == -1)
    {
        vws.error(VE_SYS, "fcntl(sockfd, F_GETFL, 0) failed");

        return false;
    }

    if (fcntl(sockfd, F_SETFL, flags | O_NONBLOCK) == -1)
    {
        vws.error(VE_SYS, "fcntl(sockfd, F_SETFL, flags | O_NONBLOCK) failed");

        return false;
    }

    #elif defined(__windows__)

    unsigned long arg = 1;
    if (ioctlsocket(sockfd, FIONBIO, &arg) == SOCKET_ERROR)
    {
        vws.error(VE_SYS, "ioctlsocket(sockfd, FIONBIO, &arg)");

        return false;
    }

    #else
    #error Platform not supported
    #endif

    vws.success();

    return true;
}

bool vws_socket_is_connected(vws_socket* c)
{
    if (c == NULL)
    {
        return false;
    }

    return c->sockfd != VWS_INVALID_SOCKET;
}

bool vws_socket_connect(vws_socket* c, cstr host, int port, bool ssl)
{
    return socket_connect(c, host, port, ssl, 0);
}

bool vws_socket_connect_timeout( vws_socket* c, cstr host, int port, bool ssl,
                                 int timeout_ms )
{
    return socket_connect(c, host, port, ssl, timeout_ms);
}

bool socket_connect(vws_socket* c, cstr host, int port, bool ssl, int timeout_ms)
{
    if (c == NULL)
    {
        // Return early if failed to create a connection.
        vws.error(VE_RT, "Invalid connection pointer()");
        return false;
    }

    // Clear socket buffer in case it was previously used in other connection.
    vws_buffer_clear(c->buffer);

    if (ssl == true)
    {
        // A TLS connect needs a host name: it is the server name sent in
        // the hello and the name the certificate is checked against. An
        // empty name can be neither, so it is refused here, before
        // anything is allocated or connected.
        if (host == NULL || host[0] == '\0')
        {
            vws.error(VE_RT, "TLS connect requires a host name");
            return false;
        }

#if defined(__linux__) || defined(__bsd__) || defined(__sunos__)
        /* pthread_once: exactly one thread runs vws_ssl_init_do across
         * the entire process; all other concurrent first callers block
         * until it completes; subsequent calls return immediately. */
        pthread_once(&vws_ssl_init_once, vws_ssl_init_do);

        if (vws_ssl_ctx == NULL)
        {
            vws.error(VE_SYS, "SSL init failed (vws_ssl_ctx is NULL)");
            return false;
        }
#else
        /* Non-POSIX path: keep the original (racy under threads) init.
         * Windows/etc. callers should not concurrently first-init. */
        if (vws_is_flag(&vws.state, CNX_SSL_INIT) == false)
        {
            SSL_library_init();
            RAND_poll();
            SSL_load_error_strings();

            vws_ssl_ctx = SSL_CTX_new(TLS_method());

            if (vws_ssl_ctx == NULL)
            {
                vws.error(VE_SYS, "Failed to create new SSL context");
                return false;
            }

            if (SSL_CTX_set_min_proto_version(vws_ssl_ctx, TLS1_2_VERSION) != 1)
            {
                SSL_CTX_free(vws_ssl_ctx);
                vws_ssl_ctx = NULL;
                vws.error(VE_SYS, "SSL_CTX_set_min_proto_version failed");
                return false;
            }

            SSL_CTX_set_options(vws_ssl_ctx, SSL_OP_NO_COMPRESSION);

            if (SSL_CTX_set_default_verify_paths(vws_ssl_ctx) != 1)
            {
                vws.error(VE_SYS, "SSL_CTX_set_default_verify_paths failed");
                return false;
            }

            SSL_CTX_set_verify(vws_ssl_ctx, SSL_VERIFY_PEER, NULL);
        }
#endif

        c->ssl = SSL_new(vws_ssl_ctx);

        if (c->ssl == NULL)
        {
            vws.error(VE_SYS, "Failed to create new SSL object");
            vws_socket_close(c);
            return false;
        }

        vws_set_flag(&vws.state, CNX_SSL_INIT);
    }

    char port_str[20];
    sprintf(port_str, "%d", port);

    // Monotonic ms at which the time limit ends (timed connect only).
    uint64_t deadline = 0;

    if (timeout_ms > 0)
    {
        c->sockfd = connect_to_host_timed(host, port_str, timeout_ms, &deadline);
    }
    else
    {
        c->sockfd = connect_to_host(host, port_str);
    }

    if (c->sockfd == VWS_INVALID_SOCKET)
    {
        if (timeout_ms > 0 && socket_ms_left(deadline) == 0)
        {
            // Close first: closing can report its own error (VE_WARN).
            vws_socket_close(c);
            vws.error(VE_TIMEOUT, "Connect timed out");
            return false;
        }

        vws.error(VE_SYS, "Connection failed");
        vws_socket_close(c);
        return false;
    }

    // Set default timeout
    if (socket_set_timeout(c->sockfd, c->timeout/1000) == false)
    {
        // Error already set
        vws_socket_close(c);
        return false;
    }

    if (c->ssl != NULL)
    {
        SSL_set_fd(c->ssl, c->sockfd);

        /* SNI. No handshake without it. Close first: closing the
         * unfinished TLS object can report its own error (VE_WARN). */
        if (SSL_set_tlsext_host_name(c->ssl, host) != 1)
        {
            vws_socket_close(c);
            vws.error(VE_SYS, "Failed to set TLS server name");
            return false;
        }

        /* Hostname verification (OpenSSL 1.1.0+) */
        X509_VERIFY_PARAM *param = SSL_get0_param(c->ssl);
        #ifdef X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        #endif

        /* No handshake unless the name to check is in place. */
        if (X509_VERIFY_PARAM_set1_host(param, host, 0) != 1)
        {
            vws_socket_close(c);
            vws.error(VE_SYS, "Failed to set TLS host name check");
            return false;
        }

        int ret = SSL_connect(c->ssl);

        if (timeout_ms > 0)
        {
            // Non-blocking socket: finish the TLS handshake by the deadline.
            ret = socket_ssl_connect_wait(c, ret, deadline);
        }

        if (ret <= 0)
        {
            if (timeout_ms > 0 && socket_ms_left(deadline) == 0)
            {
                // Close first: SSL_shutdown on the unfinished handshake
                // reports its own error (VE_WARN) in vws_socket_close.
                vws_socket_close(c);
                vws.error(VE_TIMEOUT, "Connect timed out");
                return false;
            }

            char err_msg[128];
            int ssl_err = SSL_get_error(c->ssl, ret);
            snprintf( err_msg,
                      sizeof(err_msg),
                      "SSL_connect failed: %s (error %d)",
                      ssl_err == SSL_ERROR_SYSCALL ? "System call" :
                      ssl_err == SSL_ERROR_SSL ? "SSL protocol" : "Other",
                      ssl_err );
            vws.error(VE_SYS, "%s", err_msg);

            vws_socket_close(c);
            return false;
        }
    }

    #if defined(__bsd__)

    // Disable SIGPIPE
    int val = 1;
    setsockopt(c->sockfd, SOL_SOCKET, SO_NOSIGPIPE, &val, sizeof(val));

    #endif

    // Go into non-blocking mode as we are using poll() for socket_read() and
    // socket_write().
    if (vws_socket_set_nonblocking(c->sockfd) == false)
    {
        // Error already set
        vws_socket_close(c);
        return false;
    }

    // Check if handshake handler is registered
    if (c->hs != NULL)
    {
        if (timeout_ms > 0)
        {
            // Each handshake read and write waits at most the time left; the
            // socket's own timeout is restored afterwards.
            int saved_timeout = c->timeout;
            int left          = socket_ms_left(deadline);

            if (left > 0 && (c->timeout < 0 || c->timeout > left))
            {
                c->timeout = left;
            }

            bool hs_ok = (left > 0) && c->hs(c);
            c->timeout = saved_timeout;

            if (hs_ok == false)
            {
                if (socket_ms_left(deadline) == 0)
                {
                    // Close first: closing can report its own error.
                    vws_socket_close(c);
                    vws.error(VE_TIMEOUT, "Connect timed out");
                    return false;
                }

                vws.error(VE_SYS, "Handshake failed");
                vws_socket_close(c);
                return false;
            }
        }
        else if (c->hs(c) == false)
        {
            vws.error(VE_SYS, "Handshake failed");
            vws_socket_close(c);
            return false;
        }
    }

    vws.success();

    return true;
}

void vws_socket_disconnect(vws_socket* c)
{
    if (vws_socket_is_connected(c) == false)
    {
        return;
    }

    vws_socket_close(c);

    vws.success();
}

ssize_t vws_socket_read(vws_socket* c)
{
    // Default success unless error
    vws.success();

    // Validate input parameters (F-S1: the NULL guard MUST precede the
    // is_connected() check, which dereferences nothing but returns false for
    // NULL — leaving this block unreachable if it came second).
    if (c == NULL)
    {
        vws.error(VE_WARN, "Invalid parameters");
        return -1;
    }

    if (vws_socket_is_connected(c) == false)
    {
        vws.error(VE_SOCKET, "vws_socket_read()");
        return -1;
    }

    #if defined(__windows__)
    WSAPOLLFD fds;
    #else
    struct pollfd fds;
    #endif
    int poll_events = POLLIN;

openssl_reread:

    #if defined(__linux__) || defined(__bsd__) || defined(__sunos__)

    fds.fd     = c->sockfd;
    fds.events = poll_events;

    // [vws V-12] Retry poll() on EINTR (a delivered signal) instead of treating
    // the interrupt as a hard failure that tears the connection down.
    int rc;
    do
    {
        rc = poll(&fds, 1, c->timeout);
    }
    while (rc == -1 && errno == EINTR);

    // [vws V-12] poll() failure (rc < 0) leaves revents UNDEFINED
    // (POSIX) -- inspecting it read stack garbage that, with a stray POLLERR
    // bit, abnormal-closed a HEALTHY connection on any interrupting signal.
    // Only inspect revents when poll actually reported events (rc > 0); the
    // rc <= 0 cases fall to the rc checks below.
    if ((rc > 0) && (fds.revents & (POLLERR | POLLHUP | POLLNVAL)))
    {
        vws.error(VE_SOCKET, "Socket error during poll()");
        socket_abnormal_close(c);
        return -1;
    }

    #elif defined(__windows__)

    fds.fd     = c->sockfd;
    fds.events = POLLIN;

    int rc = WSAPoll(&fds, 1, c->timeout);

    if (rc == SOCKET_ERROR)
    {
        vws.error(VE_SOCKET, "Socket error during WSAPoll()");
        socket_abnormal_close(c);

        return -1;
    }

    #else
    #error Platform not supported
    #endif

    if (rc == -1)
    {
        vws.error(VE_RT, "poll() failed");
        return -1;
    }

    if (rc == 0)
    {
        vws.error(VE_TIMEOUT, "poll()");
        return 0;
    }

    ssize_t      n = 0;
    ucstr data   = &vws.sslbuf[0];
    ssize_t size = sizeof(vws.sslbuf);

    if (fds.revents & poll_events)
    {
        if (c->ssl != NULL)
        {
            // We need running total bc we may make multiple SSL_read() calls.
            int total = 0;

            // Drain all data from SSL buffer
            while ((n = ssl_read_nosigpipe(c->ssl, data, (int)size)) > 0)
            {
                // Process received data stored in buf
                total += n;
                vws_buffer_append(c->buffer, data, n);

                if (n < size && SSL_pending(c->ssl) == 0)
                {
                    // A short read alone does NOT mean the socket is drained:
                    // OpenSSL can still hold decrypted application data from an
                    // already-received TLS record (SSL_pending() > 0), and that
                    // data is invisible to poll() on the raw fd. Stopping here
                    // would leave it unread until a subsequent clean close
                    // (SSL_ERROR_ZERO_RETURN) surfaces as a read error and the
                    // pending bytes are discarded — truncating a large response
                    // body. Only break once OpenSSL has nothing buffered.
                    break;
                }
            }

            // Check for error conditions
            if (n <= 0)
            {
                int err = SSL_get_error(c->ssl, n);

                if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ)
                {
                    // SSL needs to do something on socket in order to continue.

                    // If it wants to read data
                    if (err == SSL_ERROR_WANT_READ)
                    {
                        // [vws S1] If we decrypted at least one byte this call,
                        // that is a normal data return. But total == 0 means only
                        // a PARTIAL TLS record has arrived (no application bytes
                        // yet) -- routine mid-handshake and mid-record. Returning a
                        // bare 0 was ambiguous: socket_wait_for_frame (websocket.c)
                        // read it as a clean EOF and returned NULL mid-record on a
                        // healthy link. Do NOT return 0, and do NOT flag VE_TIMEOUT
                        // either -- socket_handshake treats VE_TIMEOUT as a FATAL
                        // handshake failure, so flagging it here breaks every wss
                        // handshake. Instead poll for the rest of the record and
                        // retry the read (exactly as the WANT_WRITE arm below does
                        // for POLLOUT). Only a genuine poll timeout inside
                        // openssl_reread surfaces VE_TIMEOUT+0, which both callers
                        // correctly treat as "no data".
                        if (total == 0)
                        {
                            poll_events = POLLIN;
                            goto openssl_reread;
                        }

                        return total;
                    }

                    // If it wants to write data
                    if (err == SSL_ERROR_WANT_WRITE)
                    {
                        // It's doing some internal negotiation and we need to
                        // help it along by running poll() for writes. Then we
                        // will return to SSL_read() in which SSL will send out
                        // the data it needs to.
                        poll_events = POLLOUT;
                        goto openssl_reread;
                    }
                }
                else if (err == SSL_ERROR_SYSCALL)
                {
                    #if defined(__windows__)

                    int err = WSAGetLastError();

                    if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)
                    {
                        vws.error(VE_TIMEOUT, "SSL_read()");
                        return 0;
                    }

                    #else

                    if ((errno == EWOULDBLOCK) || (errno == EAGAIN))
                    {
                        vws.error(VE_TIMEOUT, "SSL_read()");
                        return 0;
                    }

                    #endif
                }

                // Get the latest OpenSSL error
                char buf[256];
                unsigned long ssl_err = ERR_get_error();
                ERR_error_string_n(ssl_err, buf, sizeof(buf));
                vws.error(VE_SOCKET, "SSL_read() failed: %s", buf);

                // Close socket
                socket_abnormal_close(c);

                return -1;
            }

            // [vws S4] The drain loop exited via the short-read break with
            // n > 0: return the RUNNING TOTAL appended to the buffer, not the
            // final chunk's count -- falling through to the tail `return n`
            // under-reported a multi-chunk drain. (All current callers only
            // test the sign, so this corrects the contract, not behavior.)
            return total;
        }
        else
        {
            // Non-SSL socket is readable, perform recv() operation
            #if defined(__linux__) || defined(__sunos__)
            n = recv(c->sockfd, data, size, MSG_NOSIGNAL);
            #else
            n = recv(c->sockfd, data, size, 0);
            #endif

            if (n == 0)
            {
                vws.error(VE_SOCKET, "disconnect");

                // Close socket
                socket_abnormal_close(c);

                return -1;
            }

            if (n <= -1)
            {
                #if defined(__windows__)
                int err = WSAGetLastError();

                if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)
                {
                    vws.error(VE_TIMEOUT, "recv()");
                    return 0;
                }
                else
                {
                    // [vws S6] Mirror the POSIX arm: a genuine recv() error
                    // previously FELL THROUGH here -- returning -1 with no
                    // error set and the socket left open (half-dead cnx).
                    vws.error(VE_WARN, "recv() failed: WSA error %d", err);

                    // Close socket
                    socket_abnormal_close(c);

                    return -1;
                }

                #else

                if ((errno == EWOULDBLOCK) || (errno == EAGAIN))
                {
                    vws.error(VE_TIMEOUT, "recv()");
                    return 0;
                }
                else
                {
                    // Error
                    char buf[256];
                    strerror_r(errno, buf, sizeof(buf));
                    vws.error(VE_WARN, "recv() failed: %s", buf);

                    // Close socket
                    socket_abnormal_close(c);

                    return -1;
                }
                #endif
            }

            // Should always be true if we get here
            if (n > 0)
            {
                vws_buffer_append(c->buffer, data, n);
            }
        }
    }

    return n;
}

// SSL_read and SSL_write both go via OpenSSL's socket
// BIO, which calls write() WITHOUT MSG_NOSIGNAL (SSL_read writes during a
// renegotiation), so a broken-pipe op raises SIGPIPE and -- under the default
// disposition -- terminates the process. libvai is EMBEDDED, so we must NOT
// change the process-wide signal disposition. Instead block SIGPIPE on THIS
// thread for the duration of the op and drain a SIGPIPE we generated before
// restoring the mask. Windows has no SIGPIPE, so the guards compile to a bare
// SSL op. These are the SHARED guards: the sync Client (vws_socket_read/write)
// AND the async reactor (async_read/async_write) route every SSL op through
// them, so there are NO raw SSL_read/SSL_write on the SSL path (enforced by the
// ssl_sigpipe_guard regression gate).

ssize_t ssl_read_nosigpipe(SSL* ssl, ucstr data, int len)
{
#if !defined(__windows__)

    sigset_t block, oldmask, pending;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);

    // Was a SIGPIPE already pending before our op? If the query fails, assume
    // pending (conservative: never drain a signal we may not have generated).
    int was_pending = 1;
    if (sigpending(&pending) == 0)
    {
        was_pending = sigismember(&pending, SIGPIPE);
    }

    // Block SIGPIPE on THIS thread. If the mask call fails we did not block,
    // so we must neither drain nor restore below.
    int blocked = (pthread_sigmask(SIG_BLOCK, &block, &oldmask) == 0);

#endif

    ssize_t n = SSL_read(ssl, data, len);

#if !defined(__windows__)

    // Preserve the SSL op's errno across the sigmask/drain calls so the
    // caller's SSL_get_error + errno (SYSCALL arm) classification holds.
    int saved_errno = errno;

    if (blocked)
    {
        if (n <= 0 && was_pending == 0)
        {
            if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE))
            {
                // Drain the SIGPIPE our op generated so it does not fire on
                // restore (non-blocking: it is already pending).
                struct timespec zero = { 0, 0 };
                sigtimedwait(&block, NULL, &zero);
            }
        }

        pthread_sigmask(SIG_SETMASK, &oldmask, NULL);
    }

    errno = saved_errno;

#endif

    return n;
}

ssize_t ssl_write_nosigpipe(SSL* ssl, const ucstr data, int len)
{
#if !defined(__windows__)

    sigset_t block, oldmask, pending;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);

    // Was a SIGPIPE already pending before our op? If the query fails, assume
    // pending (conservative: never drain a signal we may not have generated).
    int was_pending = 1;
    if (sigpending(&pending) == 0)
    {
        was_pending = sigismember(&pending, SIGPIPE);
    }

    // Block SIGPIPE on THIS thread. If the mask call fails we did not block,
    // so we must neither drain nor restore below.
    int blocked = (pthread_sigmask(SIG_BLOCK, &block, &oldmask) == 0);

#endif

    ssize_t n = SSL_write(ssl, data, len);

#if !defined(__windows__)

    // Preserve the SSL op's errno across the sigmask/drain calls so the
    // caller's SSL_get_error + errno (SYSCALL arm) classification holds.
    int saved_errno = errno;

    if (blocked)
    {
        if (n <= 0 && was_pending == 0)
        {
            if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE))
            {
                // Drain the SIGPIPE our op generated so it does not fire on
                // restore (non-blocking: it is already pending).
                struct timespec zero = { 0, 0 };
                sigtimedwait(&block, NULL, &zero);
            }
        }

        pthread_sigmask(SIG_SETMASK, &oldmask, NULL);
    }

    errno = saved_errno;

#endif

    return n;
}

ssize_t vws_socket_write(vws_socket* c, const ucstr data, size_t size)
{
    // Default success unless error
    vws.success();

    // Validate input parameters (F-S1: the NULL guard MUST precede the
    // is_connected() check, which returns false for NULL — leaving this block
    // unreachable if it came second).
    if (c == NULL || data == NULL || size == 0)
    {
        vws.error(VE_WARN, "Invalid parameters");
        return -1;
    }

    if (vws_socket_is_connected(c) == false)
    {
        vws.error(VE_SOCKET, "vws_socket_write()");
        return -1;
    }

    // But default we will keep looping until we have sent all the data
    size_t sent     = 0;
    int poll_events = POLLOUT;
    int iterations  = 0;

    // [vws S2] Bound a stalled-peer write. c->timeout bounds each poll(), but in
    // flush mode (c->flush == true) a rc==0 timeout used to `continue`
    // unconditionally -- so a peer that never drained its receive window wedged
    // this writer FOREVER. Track accumulated zero-progress stall time and give up
    // past a budget, returning what we managed to send with VE_TIMEOUT set. A
    // successful send resets it, so a merely slow-but-advancing transfer is never
    // falsely cut off.
    const int64_t write_stall_budget_ms = 60000;
    int64_t stall_ms = 0;

    // [vws S5/S2] Bound each WRITE poll to a finite slice. With the timeout
    // sentinel -1 (no timeout) poll() blocks forever, so the zero-progress
    // budget above could never advance and a stalled peer still wedged this
    // writer. Slice the infinite wait into 1s polls: a healthy peer's POLLOUT
    // wakes the poll immediately (no added latency), and only the genuinely
    // stalled case accumulates toward the budget. timeout == 0 (non-blocking
    // probe) and timeout > 0 keep their exact prior poll behavior.
    int poll_ms;

    if (c->timeout >= 0)
    {
        poll_ms = c->timeout;
    }
    else
    {
        poll_ms = 1000;
    }

    while (sent < size)
    {
        // If we attempted at least one poll()/send()
        if (iterations++ > 0)
        {
            // And we are not set to flush mode, then we will return here,
            // sending back how much data we sent. The caller will need to
            // adjust the buffer accordingly.
            if (c->flush == false)
            {
                break;
            }
        }

        #if defined(__linux__) || defined(__bsd__) || defined(__sunos__)

        struct pollfd fds;
        fds.fd     = c->sockfd;
        fds.events = poll_events;

        // [vws V-12] retry on EINTR (see the read path).
        // [vws S5/S2] poll_ms, not c->timeout: the sliced wait (see above).
        int rc;
        do
        {
            rc = poll(&fds, 1, poll_ms);
        }
        while (rc == -1 && errno == EINTR);

        // [vws V-12] see the read path: revents is UNDEFINED on rc < 0,
        // so only inspect it when poll reported events (rc > 0).
        if ((rc > 0) && (fds.revents & (POLLERR | POLLHUP | POLLNVAL)))
        {
            vws.error(VE_SOCKET, "Socket error during poll()");
            socket_abnormal_close(c);
            return -1;
        }

        #elif defined(__windows__)

        WSAPOLLFD fds;
        fds.fd     = c->sockfd;
        fds.events = poll_events;

        // [vws S5/S2] poll_ms, not c->timeout: the sliced wait (see above).
        int rc = WSAPoll(&fds, 1, poll_ms);

        if (rc == SOCKET_ERROR)
        {
            vws.error(VE_SOCKET, "Socket error during WSAPoll()");
            socket_abnormal_close(c);
            return -1;
        }

        #else
        #error Platform not supported
        #endif

        if (rc == -1)
        {
            vws.error(VE_SYS, "poll() failed");
            return -1;
        }

        // There was a timeout. Restart loop. Sends are all or nothing: we keep
        // pushing until either all the data goes or the connection
        // drops. Anything else is inconsistent state.
        if (rc == 0)
        {
            // [vws S2] ...but not forever. Charge this timed-out, still-not-
            // writable poll against the zero-progress stall budget; a peer that
            // never drains its receive window would otherwise spin here.
            // [vws S5/S2] Charge the actual sliced wait; the 1ms floor bounds
            // the non-blocking (poll_ms == 0) probe case.
            stall_ms += (poll_ms > 0) ? poll_ms : 1;

            if (stall_ms >= write_stall_budget_ms)
            {
                vws.error(VE_TIMEOUT,
                          "vws_socket_write(): peer stalled, no progress "
                          "within budget");
                return (ssize_t)sent;
            }

            // Keep going.
            continue;
        }

        ssize_t n = 0;
        if (fds.revents & poll_events)
        {
            if (c->ssl != NULL)
            {
                // SSL socket is writable, perform SSL_write() operation
                // (F-S2: SIGPIPE-guarded; see ssl_write_nosigpipe).
                n = ssl_write_nosigpipe(c->ssl, data + sent,
                                        (int)(size - sent));

                if (n <= 0)
                {
                    int err = SSL_get_error(c->ssl, n);

                    if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ)
                    {
                        // The SSL socket is still open but would block on write

                        if (err == SSL_ERROR_WANT_READ)
                        {
                            poll_events = POLLIN;
                        }
                        else
                        {
                            poll_events = POLLOUT;
                        }

                        // Keep going
                        continue;
                    }
                    else if (err == SSL_ERROR_SYSCALL)
                    {
                        #if defined(__windows__)

                        int err = WSAGetLastError();

                        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)
                        {
                            // Timeout. Keep going.
                            continue;
                        }

                        #else

                        if ((errno == EWOULDBLOCK) || (errno == EAGAIN))
                        {
                            // Timeout. Keep going.
                            continue;
                        }

                        #endif
                    }

                    // Get the latest OpenSSL error
                    char buf[256];
                    unsigned long ssl_err = ERR_get_error();
                    ERR_error_string_n(ssl_err, buf, sizeof(buf));
                    vws.error(VE_SOCKET, "SSL_write() failed: %s", buf);

                    // Close socket
                    socket_abnormal_close(c);

                    return -1;
                }

                // Reset
                poll_events = POLLOUT;
            }
            else
            {
                // Non-SSL socket is writable, perform send() operation
                #if defined(__linux__) || defined(__sunos__)

                n = send(c->sockfd, data + sent, size - sent, MSG_NOSIGNAL);

                #else

                n = send(c->sockfd, data + sent, size - sent, 0);

                #endif

                if (n <= -1)
                {
                    #if defined(__windows__)
                    int err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS)
                    {
                        // The socket is still open but would block on send
                        continue;
                    }
                    #else
                    if (errno == EWOULDBLOCK || errno == EAGAIN)
                    {
                        // The socket is still open but would block on send
                        continue;
                    }
                    #endif

                    // An error occurred, and the socket might be closed
                    vws.error(VE_SYS, "send() error");

                    // Close socket
                    socket_abnormal_close(c);

                    return -1;
                }
            }

            if (n > 0)
            {
                sent += n;

                // [vws S2] Forward progress: reset the stall budget so only a
                // truly stuck peer (zero bytes across the whole budget) trips it.
                stall_ms = 0;
            }
        }
    }

    return sent;
}

void vws_socket_close(vws_socket* c)
{
    if (c->ssl != NULL)
    {
        // Unidirectional shutdown
        int rc = SSL_shutdown(c->ssl);

        if (rc < 0)
        {
            // Get the latest OpenSSL error
            char buf[256];
            unsigned long ssl_err = ERR_get_error();
            ERR_error_string_n(ssl_err, buf, sizeof(buf));
            vws.error(VE_WARN, "SSL_shutdown failed: %s", buf);
        }

        SSL_free(c->ssl);
        c->ssl = NULL;
    }

    if (c->sockfd != VWS_INVALID_SOCKET)
    {
        #if defined(__windows__)
        if (closesocket(c->sockfd) == SOCKET_ERROR)
        #else
        if (close(c->sockfd) == -1)
        #endif
        {
            char buf[256];
            #if defined(__windows__)
            strerror_s(buf, sizeof(buf), errno);
            #else
            strerror_r(errno, buf, sizeof(buf));
            #endif
            vws.error(VE_WARN, "Socket close failed: %s", buf);
        }
        #if defined(__windows__)
        // [vws S6] WSAStartup/WSACleanup are REF-COUNTED by Winsock: this
        // per-close WSACleanup pairs against the per-connect WSAStartup, so
        // the balance holds only while every socket that WSAStartup'd also
        // reaches this close exactly once. Audit the pairing (and consider a
        // process-level init) when the Windows arm unparks; until then this
        // marker documents the fragility flagged in the review ledger.
        WSACleanup();
        #endif

        c->sockfd = VWS_INVALID_SOCKET;
    }
}

vws_sockfd_t connect_to_host(const char* host, const char* port)
{
    vws_sockfd_t sockfd = VWS_INVALID_SOCKET;

    if (vws.tracelevel >= VT_SERVICE)
    {
        vws.trace(VL_INFO, "connect_to_host(): enter");
    }

    #if defined(__linux__) || defined(__bsd__) || defined(__sunos__)

    // Resolve the host
    struct addrinfo hints, *res, *res0;
    int error;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = PF_UNSPEC; // Accept any family (IPv4 or IPv6)
    hints.ai_socktype = SOCK_STREAM;

    error = getaddrinfo(host, port, &hints, &res0);

    if (error)
    {
        if (vws.tracelevel > 0)
        {
            cstr msg = gai_strerror(error);
            vws.trace(VL_ERROR, "getaddrinfo failed: %s: %s", host, msg);
        }

        vws.error(VE_SYS, "getaddrinfo() failed");

        return VWS_INVALID_SOCKET;
    }

    for (res = res0; res; res = res->ai_next)
    {
        sockfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);

        if (sockfd == VWS_INVALID_SOCKET)
        {
            vws.error(VE_SYS, "Failed to create socket");
            continue;
        }

        if (connect(sockfd, res->ai_addr, res->ai_addrlen) == -1)
        {
            close(sockfd);
            sockfd = VWS_INVALID_SOCKET;

            vws.error(VE_SYS, "Failed to connect");
            continue;
        }

        break; // If we get here, we must have connected successfully
    }

    freeaddrinfo(res0); // Free the addrinfo structure for this host

    #elif defined(__windows__)

    // Windows specific implementation
    // Please refer to Windows Socket programming guide

    WSADATA wsaData;
    struct addrinfo *result = NULL, *ptr = NULL, hints;
    sockfd = VWS_INVALID_SOCKET;

    // Initialize Winsock
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0)
    {
        vws.error(VE_SYS, "WSAStartup failed");
        return VWS_INVALID_SOCKET;
    }

    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    // Resolve the server address and port
    if (getaddrinfo(host, port, &hints, &result) != 0)
    {
        vws.error(VE_SYS, "getaddrinfo failed\n");
        return VWS_INVALID_SOCKET;
    }

    // Attempt to connect to an address until one succeeds
    for (ptr = result; ptr != NULL; ptr =ptr->ai_next)
    {
        // Create a SOCKET for connecting to server
        sockfd = socket(ptr->ai_family, ptr->ai_socktype, ptr->ai_protocol);

        if (sockfd == VWS_INVALID_SOCKET)
        {
            char buf[256];
            int e = WSAGetLastError();
            snprintf(buf, sizeof(buf), "socket failed with error: %ld", e);
            vws.error(VE_RT, "%s", buf);

            WSACleanup();
            return VWS_INVALID_SOCKET;
        }

        // Connect to server.
        if (connect(sockfd, ptr->ai_addr, (int)ptr->ai_addrlen) == SOCKET_ERROR)
        {
            closesocket(sockfd);
            sockfd = VWS_INVALID_SOCKET;
            continue;
        }

        break;
    }

    freeaddrinfo(result);

    if (sockfd == VWS_INVALID_SOCKET)
    {
        vws.error(VE_SYS, "Unable to connect to host");
        WSACleanup();
        return VWS_INVALID_SOCKET;
    }

    #else
    #error Platform not supported
    #endif

    vws.success();

    if (vws.tracelevel >= VT_SERVICE)
    {
        vws.trace(VL_INFO, "connect_to_host(): leave");
    }

    return sockfd;
}

uint64_t socket_now_ms(void)
{
    #if defined(__windows__)

    return (uint64_t)GetTickCount64();

    #else

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;

    #endif
}

int socket_ms_left(uint64_t deadline)
{
    uint64_t now = socket_now_ms();

    if (now >= deadline)
    {
        return 0;
    }

    uint64_t left = deadline - now;

    return (left > (uint64_t)INT_MAX) ? INT_MAX : (int)left;
}

int socket_wait_until(vws_sockfd_t fd, short events, uint64_t deadline)
{
    while (true)
    {
        int left = socket_ms_left(deadline);

        if (left == 0)
        {
            return 0;
        }

        #if defined(__windows__)

        WSAPOLLFD pfd;
        pfd.fd      = fd;
        pfd.events  = events;
        pfd.revents = 0;

        int rc = WSAPoll(&pfd, 1, left);

        if (rc == SOCKET_ERROR)
        {
            return -1;
        }

        #else

        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = events;
        pfd.revents = 0;

        int rc = poll(&pfd, 1, left);

        if (rc == -1)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return -1;
        }

        #endif

        if (rc > 0)
        {
            return 1;
        }

        // rc == 0: loop and check the deadline again.
    }
}

int socket_ssl_connect_wait(vws_socket* c, int ret, uint64_t deadline)
{
    while (ret <= 0)
    {
        int   err = SSL_get_error(c->ssl, ret);
        short events;

        if (err == SSL_ERROR_WANT_READ)
        {
            events = POLLIN;
        }
        else if (err == SSL_ERROR_WANT_WRITE)
        {
            events = POLLOUT;
        }
        else
        {
            break;
        }

        if (socket_wait_until(c->sockfd, events, deadline) != 1)
        {
            break;
        }

        ret = SSL_connect(c->ssl);
    }

    return ret;
}

// Returns the pending error of a non-blocking connect (0 = connected), or -1 if
// it cannot be read.
static int socket_connect_error(vws_sockfd_t fd)
{
    int       err = 0;
    socklen_t len = sizeof(err);

    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&err, &len) != 0)
    {
        return -1;
    }

    return err;
}

vws_sockfd_t connect_to_host_timed( const char* host, const char* port,
                                    int timeout_ms, uint64_t* deadline )
{
    vws_sockfd_t sockfd = VWS_INVALID_SOCKET;

    if (vws.tracelevel >= VT_SERVICE)
    {
        vws.trace(VL_INFO, "connect_to_host_timed(): enter");
    }

    #if defined(__linux__) || defined(__bsd__) || defined(__sunos__)

    // Resolve the host (outside the time limit)
    struct addrinfo hints, *res, *res0;
    int error;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = PF_UNSPEC; // Accept any family (IPv4 or IPv6)
    hints.ai_socktype = SOCK_STREAM;

    error = getaddrinfo(host, port, &hints, &res0);

    // The clock starts now.
    *deadline = socket_now_ms() + (uint64_t)timeout_ms;

    if (error)
    {
        if (vws.tracelevel > 0)
        {
            cstr msg = gai_strerror(error);
            vws.trace(VL_ERROR, "getaddrinfo failed: %s: %s", host, msg);
        }

        vws.error(VE_SYS, "getaddrinfo() failed");

        return VWS_INVALID_SOCKET;
    }

    size_t n = 0;
    for (res = res0; res; res = res->ai_next)
    {
        n++;
    }

    size_t i = 0;
    for (res = res0; res; res = res->ai_next, i++)
    {
        int left = socket_ms_left(*deadline);

        if (left == 0)
        {
            break;
        }

        // Share the time left among the addresses not yet tried, so one
        // address that does not answer cannot use all of it.
        int share = left / (int)(n - i);
        uint64_t until = socket_now_ms() + (uint64_t)(share > 0 ? share : 1);

        sockfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);

        if (sockfd == VWS_INVALID_SOCKET)
        {
            vws.error(VE_SYS, "Failed to create socket");
            continue;
        }

        if (vws_socket_set_nonblocking(sockfd) == false)
        {
            close(sockfd);
            sockfd = VWS_INVALID_SOCKET;
            continue;
        }

        if (connect(sockfd, res->ai_addr, res->ai_addrlen) == 0)
        {
            break;
        }

        if ( (errno == EINPROGRESS || errno == EINTR) &&
             socket_wait_until(sockfd, POLLOUT, until) == 1 &&
             socket_connect_error(sockfd) == 0 )
        {
            break; // Connected
        }

        close(sockfd);
        sockfd = VWS_INVALID_SOCKET;

        vws.error(VE_SYS, "Failed to connect");
    }

    freeaddrinfo(res0); // Free the addrinfo structure for this host

    #elif defined(__windows__)

    WSADATA wsaData;
    struct addrinfo *result = NULL, *ptr = NULL, hints;
    sockfd = VWS_INVALID_SOCKET;

    // Initialize Winsock
    if (WSAStartup(MAKEWORD(2,2), &wsaData) != 0)
    {
        *deadline = socket_now_ms() + (uint64_t)timeout_ms;
        vws.error(VE_SYS, "WSAStartup failed");
        return VWS_INVALID_SOCKET;
    }

    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    // Resolve the server address and port (outside the time limit)
    int error = getaddrinfo(host, port, &hints, &result);

    // The clock starts now.
    *deadline = socket_now_ms() + (uint64_t)timeout_ms;

    if (error != 0)
    {
        vws.error(VE_SYS, "getaddrinfo failed\n");
        return VWS_INVALID_SOCKET;
    }

    size_t n = 0;
    for (ptr = result; ptr != NULL; ptr = ptr->ai_next)
    {
        n++;
    }

    size_t i = 0;
    for (ptr = result; ptr != NULL; ptr = ptr->ai_next, i++)
    {
        int left = socket_ms_left(*deadline);

        if (left == 0)
        {
            break;
        }

        // Share the time left among the addresses not yet tried.
        int share = left / (int)(n - i);
        uint64_t until = socket_now_ms() + (uint64_t)(share > 0 ? share : 1);

        // Create a SOCKET for connecting to server
        sockfd = socket(ptr->ai_family, ptr->ai_socktype, ptr->ai_protocol);

        if (sockfd == VWS_INVALID_SOCKET)
        {
            char buf[256];
            int e = WSAGetLastError();
            snprintf(buf, sizeof(buf), "socket failed with error: %ld", e);
            vws.error(VE_RT, "%s", buf);

            freeaddrinfo(result);
            WSACleanup();
            return VWS_INVALID_SOCKET;
        }

        if (vws_socket_set_nonblocking(sockfd) == false)
        {
            closesocket(sockfd);
            sockfd = VWS_INVALID_SOCKET;
            continue;
        }

        if (connect(sockfd, ptr->ai_addr, (int)ptr->ai_addrlen) == 0)
        {
            break;
        }

        if ( WSAGetLastError() == WSAEWOULDBLOCK &&
             socket_wait_until(sockfd, POLLOUT, until) == 1 &&
             socket_connect_error(sockfd) == 0 )
        {
            break; // Connected
        }

        closesocket(sockfd);
        sockfd = VWS_INVALID_SOCKET;
    }

    freeaddrinfo(result);

    if (sockfd == VWS_INVALID_SOCKET)
    {
        vws.error(VE_SYS, "Unable to connect to host");
        WSACleanup();
        return VWS_INVALID_SOCKET;
    }

    #else
    #error Platform not supported
    #endif

    vws.success();

    if (vws.tracelevel >= VT_SERVICE)
    {
        vws.trace(VL_INFO, "connect_to_host_timed(): leave");
    }

    return sockfd;
}

bool vws_socket_addr_info(const struct sockaddr* addr, cstr* host, int* port)
{
    char hoststr[512];
    char portstr[24];
    int addrlen = 0;

    *host = NULL;
    *port = -1;

    switch (addr->sa_family)
    {
        case AF_INET:
        {
            addrlen = sizeof (struct sockaddr_in);
            break;
        }
        case AF_INET6:
        {
            addrlen = sizeof (struct sockaddr_in6);
            break;
        }
        default:
        {
            return false;
        }
    }

    int rc = getnameinfo( addr, addrlen,
                          hoststr, sizeof(hoststr),
                          portstr, sizeof(portstr),
                          NI_NUMERICHOST | NI_NUMERICSERV );

    if (rc == 0)
    {
        *host = strdup(hoststr);
        *port = atoi(portstr);
    }

    // [vws S3] Return the ACTUAL result. On getnameinfo failure *host stays NULL
    // and *port stays -1, but the old unconditional `return true` told callers
    // those out-params were valid -- so vws.trace("%s", host) ran with a NULL
    // host (undefined; benign on glibc, a crash on some libcs -- illumos-
    // relevant, and this is called on every server-side connect/trace). Callers
    // already gate on the bool; give them the truth.
    return rc == 0;
}

