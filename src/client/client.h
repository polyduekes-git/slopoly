#ifndef MONO_NET_CLIENT_H
#define MONO_NET_CLIENT_H

// Client-side connection to a host. On native platforms this is a
// non-blocking raw-TCP socket with [len:4] framing, polled from the game
// loop. The browser build (Emscripten) uses emscripten_websocket instead and
// shares the same message-driven state machine via the callbacks.

#include <stdint.h>
#include <stddef.h>
#include "../common/mono.h"

typedef struct NetClient NetClient;

typedef struct {
    // A full protocol message arrived (already de-framed).
    void (*on_message)(void *ctx, const uint8_t *data, size_t len);
    // Socket closed or connect failed; ctx cleanup decides whether to retry.
    void (*on_disconnect)(void *ctx);
    void *ctx;
} ClientCallbacks;

// host may be "ip:port", "ipv6:port" with brackets, "host" (default port),
// or "host:port". Returns NULL on DNS/parse failure.
NetClient *net_client_connect(const char *host_port, const ClientCallbacks *cbs,
                              MonoStatus *err);
void       net_client_destroy(NetClient *s);

// connect status for the UI
typedef enum { NC_CONNECTING, NC_CONNECTED, NC_FAILED, NC_CLOSED } NetClientState;
NetClientState net_client_state(const NetClient *c);

// Processes socket readiness. Call each frame; cheap when idle. For a
// connecting socket, completes the non-blocking connect.
MonoStatus net_client_poll(NetClient *c);

// Queues one message (frames it); returns MONO_OK, MONO_ELIMIT if oversized.
MonoStatus net_client_send(NetClient *c, const void *data, size_t len);

// Closes the connection (after flushing what it can immediately).
void net_client_close(NetClient *c);

#endif
