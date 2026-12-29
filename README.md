# VRTQL WebSockets Library

## Description

VRTQL WebSockets is a robust, performance-oriented WebSocket library written in
C. It provides a simple yet flexible API for building WebSocket **clients**, and
it supports all standard WebSocket features: text and binary messages, ping/pong
and control frames, and built-in OpenSSL (`wss://`) support.

The library is designed for single connections and operates synchronously
(blocking with an optional timeout), feeling like a traditional socket API. It
uses the operating system's native `poll()` and needs no library but OpenSSL.

On top of the client API there is also an optional **messaging** layer that adds
a structured message format with JSON and MessagePack serialization — a small
step toward AMQP/MQTT-style messaging without the heft.

### Why vws?

- **Portable C** — compiles and runs on Linux, FreeBSD, NetBSD, OpenBSD, OS X,
  Illumos/Solaris and Windows. The CMake build supports cross-compiling from
  Linux/BSD to Windows with MinGW.
- **MIT licensed** — usable in commercial, closed-source applications.
- **Optional messaging layer** — JSON and MessagePack over the same connection.
- **Hardened** — bounds and NULL guards on the wire-facing parser and a
  frame-size cap to resist wire-reachable denial-of-service inputs.

## Quick Start

The fastest path to a working client. The example is a complete, compilable
program; the fuller variants appear under [Usage](#usage).

### A minimal client

This connects, sends a text message, waits for a reply, and disconnects.

```c
// quickstart-client — minimal WebSocket client (subset of client-basic)
#include <vws/websocket.h>
#include <stdio.h>

int main(int argc, const char* argv[])
{
    // Create a connection object
    vws_cnx* cnx = vws_cnx_new();

    // Connect. TLS is used automatically if the "wss" scheme is given.
    if (vws_connect(cnx, "ws://localhost:8181/websocket") == false)
    {
        printf("Failed to connect\n");
        vws_cnx_free(cnx);
        return 1;
    }

    // Send a TEXT frame
    vws_frame_send_text(cnx, "Hello, world!");

    // Receive a message (returns NULL on timeout)
    vws_msg* reply = vws_msg_recv(cnx);
    if (reply != NULL)
    {
        printf("Received %zu bytes\n", reply->data->size);
        vws_msg_free(reply);
    }

    vws_disconnect(cnx);
    vws_cnx_free(cnx);

    return 0;
}
```

To see the library exercised end-to-end, build the project and step into the
`src/test` directory: run `./echo_server` to start a small echo server for
tests, then run `./test_websocket`.

## Concepts

Unlike traditional HTTP connections, which are stateless and unidirectional,
WebSocket connections are stateful and bidirectional. A connection is
established through an HTTP handshake (an HTTP Upgrade request), then upgraded to
a WebSocket connection if the server supports it, and remains open until
explicitly closed.

The protocol communicates through data units called **frames**. The protocol
permits a frame payload of up to 2^64 bytes, though the effective limit is
usually smaller due to network or system constraints. In addition, this library
caps a single frame at **64 MiB** (`VWS_MAX_FRAME_SIZE`): a frame whose payload
length exceeds that is rejected as a `FRAME_ERROR`. The cap is a compile-time
tunable defined in `src/websocket.c`.

While frames are the unit on the wire, applications generally work in terms of
**messages** — one or more frames terminated by a frame with the `FIN` bit set.
The deeper frame taxonomy (opcodes, masking, control frames) is covered under
[Advanced Topics](#advanced-topics). For the full reference, see the
[online documentation](https://vrtql.github.io/websockets/).

## Usage

The examples below are each complete, standalone programs. They progress from
the synchronous client API to the optional messaging layer.

### Client API

The client API is built solely on WebSocket constructs — frames, messages and
connections. The connection object (`vws_cnx`) embeds a `vws_socket` as its first
member, which is why socket-level calls such as `vws_socket_set_timeout()` and
`vws_socket_is_connected()` take the connection cast to `(vws_socket*)`.

```c
// client-basic.c — synchronous WebSocket client
#include <vws/websocket.h>
#include <stdio.h>

// Receive one message, print it and free it
static bool print_reply(vws_cnx* cnx, const char* what)
{
    // Blocks until a complete message arrives. Returns NULL on timeout or error.
    vws_msg* reply = vws_msg_recv(cnx);

    if (reply == NULL)
    {
        fprintf(stderr, "No reply to the %s message\n", what);
        return false;
    }

    // The payload is reply->data->data, its length is reply->data->size
    printf("%s reply: %zu bytes (opcode %u):",
           what, reply->data->size, (unsigned)reply->opcode);

    if (reply->opcode == TEXT_FRAME)
    {
        printf(" %.*s", (int)reply->data->size, (const char*)reply->data->data);
    }
    else
    {
        for (size_t i = 0; i < reply->data->size; i++)
        {
            printf(" %02x", reply->data->data[i]);
        }
    }

    printf("\n");
    vws_msg_free(reply);

    return true;
}

int main(void)
{
    int rc = 1;

    // Create connection object
    vws_cnx* cnx = vws_cnx_new();

    // Uncomment to print each frame as it is sent and received
    // vws.tracelevel = VT_PROTOCOL;

    // Connect. This will automatically use SSL if the "wss" scheme is used.
    if (vws_connect(cnx, "ws://localhost:8181/websocket") == false)
    {
        fprintf(stderr, "Failed to connect: %s\n", vws.e.text);
        vws_cnx_free(cnx);
        return 1;
    }

    // Set the timeout for sending and receiving to 2 seconds (the default is
    // 10). This needs an open connection. To limit the time that connecting
    // takes, use vws_connect_timeout().
    vws_socket_set_timeout((vws_socket*)cnx, 2);

    // Send a TEXT frame, then a BINARY message. The binary call takes a length,
    // so the payload may hold zero bytes. Both return < 0 on error.
    const unsigned char payload[] = { 0x01, 0x02, 0x00, 0x04 };

    if (vws_frame_send_text(cnx, "Hello, world!") < 0)
    {
        fprintf(stderr, "Failed to send text: %s\n", vws.e.text);
    }
    else if (print_reply(cnx, "text") == false)
    {
        // Already reported
    }
    else if (vws_msg_send_binary(cnx, (ucstr)payload, sizeof(payload)) < 0)
    {
        fprintf(stderr, "Failed to send binary: %s\n", vws.e.text);
    }
    else if (print_reply(cnx, "binary"))
    {
        rc = 0;
    }

    // Close the WebSocket, then release the connection
    vws_disconnect(cnx);
    vws_cnx_free(cnx);

    return rc;
}
```

With `echo_server` running (see [Running the examples](#running-the-examples)),
it prints:

```
text reply: 13 bytes (opcode 1): Hello, world!
binary reply: 4 bytes (opcode 2): 01 02 00 04
```

### Messaging API

The messaging API is built on top of the client API. WebSockets provide
real-time bidirectional communication but do not, by themselves, offer the
structure of heavier protocols like AMQP. The messaging layer adds a structured
message (`vrtql_msg`) with two string maps — `routing` (for routing information)
and `headers` (for application use) — plus a payload that can hold text or
binary data. It handles serialization automatically and can auto-detect each
incoming message's format, so JSON and MessagePack can be mixed on the same
connection.

```c
// client-message.c — structured messaging over a WebSocket connection
#include <vws/message.h>
#include <stdio.h>

int main(void)
{
    int rc = 1;

    // Create connection object
    vws_cnx* cnx = vws_cnx_new();

    // Connect. This will automatically use SSL if the "wss" scheme is used.
    if (vws_connect(cnx, "ws://localhost:8181/websocket") == false)
    {
        fprintf(stderr, "Failed to connect: %s\n", vws.e.text);
        vws_cnx_free(cnx);
        return 1;
    }

    // Create a message: routing and headers are optional, then the content
    vrtql_msg* request = vrtql_msg_new();
    vrtql_msg_set_routing(request, "key", "value");
    vrtql_msg_set_header(request, "action", "echo");
    vrtql_msg_set_content(request, "Hello in a message");

    // Send (returns < 0 on error). The request is still ours to free.
    if (vrtql_msg_send(cnx, request) < 0)
    {
        fprintf(stderr, "Failed to send: %s\n", vws.e.text);
    }
    else
    {
        // Receive (NULL on timeout or error)
        vrtql_msg* reply = vrtql_msg_recv(cnx);

        if (reply == NULL)
        {
            fprintf(stderr, "No reply\n");
        }
        else
        {
            printf("reply: %zu bytes, action=%s: %.*s\n",
                   vrtql_msg_get_content_size(reply),
                   vrtql_msg_get_header(reply, "action"),
                   (int)vrtql_msg_get_content_size(reply),
                   vrtql_msg_get_content(reply));
            vrtql_msg_free(reply);
            rc = 0;
        }
    }

    // Cleanup
    vrtql_msg_free(request);
    vws_disconnect(cnx);
    vws_cnx_free(cnx);

    return rc;
}
```

With `echo_server` running, it prints:

```
reply: 18 bytes, action=echo: Hello in a message
```

### Running the examples

Each example is one file. Save it, build it against the installed library, and
start the small echo server that the library's build makes in `src/test`:

```bash
$ cc -std=c11 -o client-basic client-basic.c -lvws
$ ./src/test/echo_server &
$ ./client-basic
```

## Error Handling

Error and tracing state live in a single thread-local global, `vws` (of type
`vws_env`). Because it is thread-local, each thread has its own independent copy
— consistent with the rule that each client connection is used only from the
thread that created it.

After a call fails, inspect `vws.e`, a `vws_error_value` with a numeric `code`
and a human-readable `text`:

```c
// vws.e.code is a uint64_t; printing it portably needs <inttypes.h> (PRIu64).
if (vws_connect(cnx, "ws://localhost:8181/websocket") == false)
{
    fprintf(stderr, "connect failed: [%" PRIu64 "] %s\n", vws.e.code, vws.e.text);
    vws_cnx_free(cnx);
    return 1;
}
```

The error codes are the `vws_error_code_t` values: `VE_SUCCESS`, `VE_TIMEOUT`,
`VE_WARN`, `VE_SOCKET`, `VE_SEND`, `VE_RECV`, `VE_SYS`, `VE_RT`, `VE_MEM` and
`VE_FATAL`.

**Return-value conventions.** The send functions (for example
`vws_frame_send_text()`, `vws_msg_send_binary()` and `vrtql_msg_send()`) return
an `ssize_t` and yield `-1` on error. The receive functions (`vws_msg_recv()`,
`vrtql_msg_recv()`) return `NULL` on timeout or error. `vws_connect()` returns a
`bool`.

**Tracing.** Set `vws.tracelevel` to a `vws_tl_t` value to control how much is
logged: `VT_OFF`, `VT_APPLICATION`, `VT_MODULE`, `VT_SERVICE`, `VT_PROTOCOL`,
`VT_THREAD`, `VT_TCPIP`, `VT_LOCK`, `VT_MEMORY` or `VT_ALL`. At `VT_PROTOCOL` and
above, frames are dumped to the console in human-readable form as they are sent
and received. Emit your own trace lines with `vws.trace(level, fmt, ...)`, where
`level` is a `vws_log_level_t` severity: `VL_DEBUG`, `VL_INFO`, `VL_WARN` or
`VL_ERROR`.

## Threading Model

The client API is synchronous and thread-affine: maintain each
`vws_cnx` in its own thread and do not share a connection across threads. All
common services (error reporting and tracing) use the thread-local `vws` global,
so each thread carries its own error and trace state.

## TLS / SSL

TLS is enabled automatically when a connection URI uses the `wss://` scheme; it
runs over the library's global OpenSSL context, `vws_ssl_ctx` (an `SSL_CTX*`).
OpenSSL is a build dependency.

This version exposes **no public API** for certificate configuration,
verification policy, or supplying a custom SSL context — `wss://` simply enables
TLS through the built-in context. For Windows builds, OpenSSL must be cross-built
and made available to the toolchain (see
[Cross-Compiling for Windows](#cross-compiling-for-windows)).

## Lifecycle and Teardown

```
vws_cnx_new()  →  vws_connect()  →  … send/recv …  →  vws_disconnect()  →  vws_cnx_free()
```

Call `vws_cleanup()` once at process exit to release global resources.

## Advanced Topics

### Experimental async reactor

The library additionally includes an experimental, non-blocking,
single-connection asynchronous reactor (`src/async.h`) for client-side use,
driven by `poll()`. It is currently low-level foundation; its ergonomic public
API arrives with a forthcoming C++ `Channel` wrapper and will be documented
then. It is not yet part of the supported public API.

### Frame taxonomy

On the wire, a message is a sequence of frames. The first frame of a message
carries its type (`TEXT` or `BINARY`); subsequent frames are `CONTINUATION`
frames, allowing a large message to be split into smaller chunks. The final
frame of a message has the `FIN` bit set. Control frames handle protocol-level
interactions: `CLOSE` terminates a connection, `PING` checks liveness, and
`PONG` answers a ping. Text frames carry Unicode text; binary frames carry
arbitrary bytes.

As noted under [Concepts](#concepts), the library rejects any single frame whose
payload exceeds `VWS_MAX_FRAME_SIZE` (64 MiB) as a `FRAME_ERROR`, before
allocating memory for it; the cap is a compile-time `#define` in
`src/websocket.c`.

## Installation

To build the code you need CMake version 3.15 or higher.

### C Library

Build as follows:

```bash
$ git clone https://github.com/vrtql/websockets.git
$ cd websockets
$ cmake .
$ make
$ sudo make install
```

The build recognizes these options (each passed as `-D<NAME>=<VALUE>` to
`cmake`):

- `ASAN` (default `OFF`) — build with AddressSanitizer.
- `VWS_TSAN` (default `OFF`) — build the library and tests with ThreadSanitizer
  for race detection.

### Cross-Compiling for Windows

You must have the requisite MinGW compiler and tools installed on your
system. For Debian/Devuan you would install these as follows:

```bash
$ apt-get install mingw-w64 mingw-w64-tools mingw-w64-common \
                  g++-mingw-w64-x86-64 mingw-w64-x86-64-dev
```

You will need to have OpenSSL for Windows on your system as well. If you don't
have it you can build as follows. First download the version you want to
build. Here we will use `openssl-1.1.1u.tar.gz` as an example. (The OpenSSL
`1.1.1` series has reached end of life; for new builds prefer a current
OpenSSL 3.x release and substitute the version accordingly.) Create the
install directory you intend to put OpenSSL in. For example:

```bash
$ mkdir ~/mingw
```

Build OpenSSL. You want to ensure you set the `--prefix` to the directory you
specified above. This is where OpenSSL will install to.

```bash
$ cd /tmp
$ tar xzvf openssl-1.1.1u.tar.gz
$ cd openssl-1.1.1u
$ ./Configure --cross-compile-prefix=x86_64-w64-mingw32- \
              --prefix=~/mingw shared mingw64 no-tests
$ make
$ make DESTDIR=~/mingw install
```

Now within the `websockets` project. Modify the `CMAKE_FIND_ROOT_PATH` in the
`config/windows-toolchain.cmake` file to point to where you installed
OpenSSL. In this example it would be `~/mingw/openssl` (you might want to use
full path). Then invoke CMake as follows:

```bash
$ cmake -DCMAKE_TOOLCHAIN_FILE=config/windows-toolchain.cmake
```

Then build as normal:

```bash
$ make
```

## Compatibility

| Aspect             | Support                                                              |
|--------------------|---------------------------------------------------------------------|
| Version            | 2.0.0                                                                |
| Operating systems  | Linux, FreeBSD, NetBSD, OpenBSD, OS X, Illumos/Solaris, Windows      |
| Build system       | CMake ≥ 3.15                                                         |
| Language standard  | C11 (uses C11 atomics)                                               |
| Compilers          | GCC, Clang; MinGW-w64 for Windows cross-compilation                  |
| TLS                | OpenSSL (via the `wss://` scheme)                                    |

## Documentation

Full documentation is located [here](https://vrtql.github.io/websockets/).

## Feature Summary

- Written in C for maximum portability
- Runs on all major operating systems
- OpenSSL support built in
- Thread safe
- Liberal license allowing use in closed-source applications
- Simple, intuitive API.
- Handles complicated tasks like socket-upgrade on connection, PING requests,
  proper shutdown, frame formatting/masking, message sending and receiving.
- Well tested with extensive unit tests, including a ThreadSanitizer race suite
- Hardened against wire-reachable denial-of-service inputs (frame-size cap,
  parser bounds and NULL guards)
- Well documented
- Provides a high-level API for messaging applications supporting both JSON and
  MessagePack serialization formats within the same connection.

## Contributing

We welcome contributions! Please fork this repository, make your changes, and
submit a pull request. We'll review your changes and merge them if they're a
good fit for the project.

## License

This project and all third party code used by it is licensed under the MIT
License. See the [LICENSE](LICENSE) file for details.
