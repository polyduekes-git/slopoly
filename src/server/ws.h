#ifndef MONO_NET_WS_H
#define MONO_NET_WS_H

// Server-side WebSocket support (RFC 6455), enough to exchange binary game
// messages with browser clients. Browsers cannot open raw TCP sockets, so the
// host listens for both: a first byte of 'G' (GET) selects the HTTP/WS
// handshake, anything else is treated as a length-prefixed TCP stream.

#include <stdint.h>
#include <stddef.h>

#define WS_OPCODE_CONT   0x0
#define WS_OPCODE_TEXT   0x1
#define WS_OPCODE_BINARY 0x2
#define WS_OPCODE_CLOSE  0x8
#define WS_OPCODE_PING   0x9
#define WS_OPCODE_PONG   0xA

#define WS_MAX_MESSAGE (1024u * 1024u)

// Computes the Sec-WebSocket-Accept value for a complete HTTP request.
// Returns 1 if the request carries a Sec-WebSocket-Key, 0 otherwise.
int ws_accept_key(const char *request, size_t len, char accept_out[29]);

// Writes the 101 response. Returns the response length.
int ws_handshake_response(const char *accept, char *out, size_t cap);

// Length of the frame header an unmasked server frame needs.
size_t ws_frame_header_len(size_t payload_len);

// Encodes one unmasked binary/text frame. Returns total bytes written, 0 if
// cap is too small.
size_t ws_frame_encode(uint8_t opcode, const uint8_t *payload, size_t len,
                       uint8_t *out, size_t cap);

// --- incremental parser -----------------------------------------------------

// Return 0 to abort parsing (e.g. the connection was dropped by the handler).
typedef int (*ws_msg_cb)(void *ctx, uint8_t opcode, const uint8_t *data,
                         size_t len);

typedef struct {
    uint8_t  state;
    uint8_t  opcode;
    uint8_t  fin;
    uint8_t  masked;
    uint8_t  mask[4];
    uint8_t  msg_opcode;
    uint8_t  in_fragment;
    uint64_t payload_len;
    uint64_t got;
    uint8_t *msg;           // data-frame assembly
    size_t   msg_len;
    size_t   msg_cap;
    uint8_t  ctl[128];      // control-frame payload (<=125 bytes)
    size_t   ctl_len;
    int      error;
    size_t  *mem_used;      // optional global buffer budget
    size_t   mem_limit;
} WsParser;

void ws_parser_init(WsParser *p);
void ws_parser_free(WsParser *p);

// Consumes bytes. Returns the number of bytes consumed, or -1 on a protocol
// error (the connection should then be closed). Complete messages and control
// frames are delivered through cb.
int ws_parser_feed(WsParser *p, const uint8_t *buf, size_t len,
                   ws_msg_cb cb, void *ctx);

#endif
