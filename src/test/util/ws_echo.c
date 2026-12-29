// ws_echo.c: a small WebSocket peer for the tests. See ws_echo.h.

// strcasestr
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/sha.h>

#include "ws_echo.h"

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

typedef struct
{
    ws_echo*  server;
    int       fd;
    SSL*      ssl;
    pthread_t tid;
} peer;

//------------------------------------------------------------------------------
// I/O: each call waits at most 50 ms (the socket's time limits), so that a stop
// is seen
//------------------------------------------------------------------------------

static bool again(peer* p, ssize_t n)
{
    if (atomic_load(&p->server->stop) != 0)
    {
        return false;
    }

    if (p->ssl != NULL)
    {
        int e = SSL_get_error(p->ssl, (int)n);

        return e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE;
    }

    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
}

static bool read_all(peer* p, void* data, size_t size)
{
    size_t got = 0;

    while (got < size)
    {
        char*   to = (char*)data + got;
        ssize_t n  = p->ssl != NULL ? SSL_read(p->ssl, to, (int)(size - got))
                                    : read(p->fd, to, size - got);

        if (n > 0)
        {
            got += (size_t)n;
        }
        else if (again(p, n) == false)
        {
            return false;
        }
    }

    return true;
}

static bool write_all(peer* p, const void* data, size_t size)
{
    size_t put = 0;

    while (put < size)
    {
        const char* from = (const char*)data + put;
        ssize_t     n    = p->ssl != NULL
                             ? SSL_write(p->ssl, from, (int)(size - put))
                             : write(p->fd, from, size - put);

        if (n > 0)
        {
            put += (size_t)n;
        }
        else if (again(p, n) == false)
        {
            return false;
        }
    }

    return true;
}

//------------------------------------------------------------------------------
// WebSocket
//------------------------------------------------------------------------------

static bool upgrade(peer* p)
{
    char   head[8192];
    size_t size = 0;

    // Byte by byte: what stands behind the head is a frame
    while (size < 4 || memcmp(head + size - 4, "\r\n\r\n", 4) != 0)
    {
        if (size == sizeof(head) - 1 || read_all(p, head + size, 1) == false)
        {
            return false;
        }

        size++;
    }

    head[size] = 0;

    char* key = strcasestr(head, "\r\nSec-WebSocket-Key:");

    if (strncmp(head, "GET /websocket ", 15) != 0 || key == NULL)
    {
        static const char no[] = "HTTP/1.1 404 Not Found\r\n"
                                 "Content-Length: 0\r\n\r\n";
        write_all(p, no, sizeof(no) - 1);

        return false;
    }

    key += strlen("\r\nSec-WebSocket-Key:");
    key += strspn(key, " ");

    char          text[128];
    unsigned char hash[SHA_DIGEST_LENGTH];
    char          accept[64];

    snprintf(text, sizeof(text), "%.*s" WS_GUID, (int)strcspn(key, " \r"), key);
    SHA1((unsigned char*)text, strlen(text), hash);
    EVP_EncodeBlock((unsigned char*)accept, hash, sizeof(hash));

    char reply[256];
    int  n = snprintf( reply, sizeof(reply),
                       "HTTP/1.1 101 Switching Protocols\r\n"
                       "Upgrade: websocket\r\n"
                       "Connection: Upgrade\r\n"
                       "Sec-WebSocket-Accept: %s\r\n\r\n", accept );

    return write_all(p, reply, (size_t)n);
}

static bool send_frame(peer* p, int opcode, const void* data, size_t size)
{
    unsigned char head[10] = { (unsigned char)(0x80 | opcode) };
    size_t        n        = 2;

    if (size < 126)
    {
        head[1] = (unsigned char)size;
    }
    else
    {
        size_t bytes = size < 65536 ? 2 : 8;
        head[1]      = size < 65536 ? 126 : 127;

        for (size_t i = 0; i < bytes; i++)
        {
            head[n++] = (unsigned char)((uint64_t)size >> (8 * (bytes - 1 - i)));
        }
    }

    return write_all(p, head, n) && write_all(p, data, size);
}

// Reads one frame. Its payload is appended to into.
static bool read_frame(peer* p, int* opcode, bool* fin, vws_buffer* into)
{
    unsigned char head[2];
    unsigned char mask[4] = { 0 };

    if (read_all(p, head, 2) == false)
    {
        return false;
    }

    uint64_t size = head[1] & 0x7f;

    if (size >= 126)
    {
        unsigned char ext[8];
        size_t        bytes = size == 126 ? 2 : 8;

        if (read_all(p, ext, bytes) == false)
        {
            return false;
        }

        size = 0;

        for (size_t i = 0; i < bytes; i++)
        {
            size = (size << 8) | ext[i];
        }
    }

    if ((head[1] & 0x80) != 0 && read_all(p, mask, 4) == false)
    {
        return false;
    }

    *opcode = head[0] & 0x0f;
    *fin    = (head[0] & 0x80) != 0;

    unsigned char part[4096];

    for (uint64_t at = 0; at < size; )
    {
        size_t n = size - at < sizeof(part) ? (size_t)(size - at) : sizeof(part);

        if (read_all(p, part, n) == false)
        {
            return false;
        }

        for (size_t i = 0; i < n; i++)
        {
            part[i] ^= mask[(at + i) % 4];
        }

        vws_buffer_append(into, part, n);
        at += n;
    }

    return true;
}

static bool answer(peer* p, int opcode, vws_buffer* msg)
{
    ws_echo* s   = p->server;
    int      out = s->opcode != 0 ? s->opcode : opcode;

    if (s->answer == NULL)
    {
        return send_frame(p, out, msg->data, msg->size);
    }

    vws_buffer* reply = s->answer(msg->data, msg->size, s->ctx);
    bool        ok    = true;

    if (reply != NULL)
    {
        ok = send_frame(p, out, reply->data, reply->size);
        vws_buffer_free(reply);
    }

    return ok;
}

static void serve(peer* p)
{
    vws_buffer* msg     = vws_buffer_new();
    vws_buffer* control = vws_buffer_new();
    int         kind    = 0;
    bool        go      = upgrade(p);

    while (go)
    {
        int  opcode;
        bool fin;

        // The kind of the frame is known behind its head, so read into the
        // control buffer and move the data of a message over
        vws_buffer_clear(control);
        go = read_frame(p, &opcode, &fin, control);

        if (go == false)
        {
            break;
        }

        if (opcode == 0x8)
        {
            send_frame(p, 0x8, control->data, control->size);
            break;
        }

        if (opcode == 0x9)
        {
            go = send_frame(p, 0xA, control->data, control->size);
        }
        else if (opcode < 0x8)
        {
            kind = opcode != 0 ? opcode : kind;

            if (control->size > 0)
            {
                vws_buffer_append(msg, control->data, control->size);
            }

            if (fin)
            {
                go = answer(p, kind, msg);
                vws_buffer_clear(msg);
            }
        }
    }

    vws_buffer_free(msg);
    vws_buffer_free(control);
}

//------------------------------------------------------------------------------
// Threads
//------------------------------------------------------------------------------

// A peer that is gone is an error of write, not a signal
static void no_sigpipe(void)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
}

static void* peer_thread(void* arg)
{
    peer* p  = (peer*)arg;
    bool  ok = true;

    no_sigpipe();

    if (p->server->ssl != NULL)
    {
        int n;

        p->ssl = SSL_new(p->server->ssl);
        SSL_set_fd(p->ssl, p->fd);

        while ((n = SSL_accept(p->ssl)) != 1 && (ok = again(p, n)))
        {
        }
    }

    if (ok)
    {
        serve(p);
    }

    SSL_free(p->ssl);
    close(p->fd);
    vws_cleanup();

    return NULL;
}

static void* accept_thread(void* arg)
{
    ws_echo* s = (ws_echo*)arg;
    peer     peers[WS_ECHO_MAX];
    int      count = 0;

    no_sigpipe();

    while (atomic_load(&s->stop) == 0)
    {
        fd_set         set;
        struct timeval wait = { 0, 50000 };

        FD_ZERO(&set);
        FD_SET(s->listenfd, &set);

        if (select(s->listenfd + 1, &set, NULL, NULL, &wait) != 1)
        {
            continue;
        }

        int fd = accept(s->listenfd, NULL, NULL);

        if (fd < 0)
        {
            continue;
        }

        if (count == WS_ECHO_MAX)
        {
            fprintf(stderr, "ws_echo: more than %d connections\n", count);
            close(fd);
            continue;
        }

        struct timeval limit = { 0, 50000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));

        peers[count] = (peer){ .server = s, .fd = fd };

        if (pthread_create(&peers[count].tid, NULL, peer_thread,
                           &peers[count]) == 0)
        {
            count++;
        }
        else
        {
            close(fd);
        }
    }

    for (int i = 0; i < count; i++)
    {
        pthread_join(peers[i].tid, NULL);
    }

    return NULL;
}

bool ws_echo_start(ws_echo* s)
{
    struct sockaddr_in at  = { 0 };
    socklen_t          len = sizeof(at);
    int                on  = 1;

    at.sin_family      = AF_INET;
    at.sin_port        = htons((uint16_t)s->port);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    atomic_store(&s->stop, 0);
    s->ssl      = NULL;
    s->listenfd = socket(AF_INET, SOCK_STREAM, 0);

    if (s->listenfd < 0)
    {
        return false;
    }

    setsockopt(s->listenfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    bool ok = bind(s->listenfd, (struct sockaddr*)&at, sizeof(at)) == 0
              && listen(s->listenfd, 16) == 0
              && getsockname(s->listenfd, (struct sockaddr*)&at, &len) == 0;

    if (ok && s->cert != NULL)
    {
        s->ssl = SSL_CTX_new(TLS_server_method());
        ok     = s->ssl != NULL
                 && SSL_CTX_use_certificate_file( s->ssl, s->cert,
                                                  SSL_FILETYPE_PEM ) == 1
                 && SSL_CTX_use_PrivateKey_file( s->ssl, s->key,
                                                 SSL_FILETYPE_PEM ) == 1;

        if (ok)
        {
            SSL_CTX_set_mode(s->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE
                                     | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        }
    }

    s->port = ntohs(at.sin_port);

    if (ok == false || pthread_create(&s->tid, NULL, accept_thread, s) != 0)
    {
        SSL_CTX_free(s->ssl);
        close(s->listenfd);

        return false;
    }

    return true;
}

void ws_echo_stop(ws_echo* s)
{
    atomic_store(&s->stop, 1);
    pthread_join(s->tid, NULL);

    SSL_CTX_free(s->ssl);
    close(s->listenfd);
}
