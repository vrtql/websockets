// echo_server.c: a WebSocket echo server on ws://localhost:8181/websocket, for
// test_websocket and test_example. Runs until it is stopped (Ctrl-C).

#include <stdio.h>
#include <unistd.h>

#include "util/ws_echo.h"

int main(void)
{
    ws_echo server = { .port = 8181 };

    if (ws_echo_start(&server) == false)
    {
        fprintf(stderr, "Cannot listen on port %d\n", server.port);
        return 1;
    }

    printf("Listening on ws://localhost:%d/websocket\n", server.port);

    for (;;)
    {
        pause();
    }
}
