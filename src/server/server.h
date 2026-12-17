#ifndef MONO_NET_SERVER_H
#define MONO_NET_SERVER_H

// Non-blocking listener that speaks both raw TCP (length-prefixed messages)
// and WebSocket (binary frames), distinguished by the first bytes a client
// sends. The transport is hidden from the game session: callbacks always
// receive one protocol message at a time.

#include <stdint.h>
#include <stddef.h>
#include "../common/mono.h"

typedef struct NetServer NetServer;

typedef struct {
    void (*on_open)(void *ctx, uint32_t conn);
    void (*on_close)(void *ctx, uint32_t conn);
    void (*on_message)(void *ctx, uint32_t conn, const uint8_t *data, size_t len);
    void *ctx;
} ServerCallbacks;

// bind_addr is an IPv4/IPv6 literal or NULL to listen on all interfaces
// (dual-stack when available). port 0 picks an ephemeral port.
NetServer *net_server_create(const char *bind_addr, uint16_t port,
                             const ServerCallbacks *cbs, MonoStatus *err);
void       net_server_destroy(NetServer *s);

const char *net_server_backend(const NetServer *s);
uint16_t    net_server_port(const NetServer *s);
int         net_server_conn_count(const NetServer *s);

// Processes I/O for up to timeout_ms. Returns events handled, or -1.
int  net_server_poll(NetServer *s, int timeout_ms);

// Queues one protocol message for a connection (framed per transport).
void net_server_send(NetServer *s, uint32_t conn, const void *data, size_t len);

// Flushes pending output (closing afterwards for raw TCP, which has no
// close handshake) and drops the connection.
void net_server_kick(NetServer *s, uint32_t conn);

// 1 if the connection exists and still has queued/unflushed output.
int net_server_conn_out_pending(NetServer *s, uint32_t conn);

#endif
