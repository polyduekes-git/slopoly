#include <stdio.h>
#include <string.h>

#include "../src/server/ws.h"

static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)

// --- test client frame builder (masked, as browsers send) -------------------

static size_t make_frame(uint8_t opcode, int fin, const char *text,
                         uint8_t *out, size_t cap)
{
    size_t len = strlen(text);
    uint8_t mask[4] = { 0x11, 0x22, 0x33, 0x44 };
    size_t n = 0;
    if (cap < len + 6) return 0;
    out[n++] = (uint8_t)((fin ? 0x80 : 0) | opcode);
    out[n++] = (uint8_t)(0x80 | len);   // masked, short length
    memcpy(out + n, mask, 4);
    n += 4;
    for (size_t i = 0; i < len; i++) out[n++] = (uint8_t)text[i] ^ mask[i & 3];
    return n;
}

typedef struct {
    char msgs[8][64];
    uint8_t ops[8];
    int n;
} Collected;

static int collect(void *ctx, uint8_t opcode, const uint8_t *data, size_t len)
{
    Collected *c = ctx;
    if (c->n >= 8 || len >= 64) return 1;
    memcpy(c->msgs[c->n], data, len);
    c->msgs[c->n][len] = 0;
    c->ops[c->n] = opcode;
    c->n++;
    return 1;
}

static int abort_on_first(void *ctx, uint8_t opcode, const uint8_t *data,
                          size_t len)
{
    Collected *c = ctx;
    (void)opcode; (void)data; (void)len;
    c->n++;
    return 0;
}

static void test_handshake(void)
{
    const char *req =
        "GET / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n";

    char accept[29];
    CHECK(ws_accept_key(req, strlen(req), accept) == 1, "accept key computed");
    CHECK(strcmp(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0,
          "RFC 6455 accept vector");

    char resp[256];
    int n = ws_handshake_response(accept, resp, sizeof resp);
    CHECK(n > 0 && strstr(resp, "101 Switching Protocols"), "101 response");
    CHECK(strstr(resp, accept) != NULL, "accept echoed");

    CHECK(ws_accept_key("GET / HTTP/1.1\r\n\r\n", 18, accept) == 0,
          "plain HTTP is not a websocket request");
}

static void test_frames(void)
{
    WsParser p;
    ws_parser_init(&p);
    Collected c = { 0 };
    uint8_t frame[256];

    size_t n = make_frame(WS_OPCODE_BINARY, 1, "hello", frame, sizeof frame);
    CHECK(n > 0, "frame built");
    int used = ws_parser_feed(&p, frame, n, collect, &c);
    CHECK(used == (int)n && !p.error, "frame consumed");
    CHECK(c.n == 1 && c.ops[0] == WS_OPCODE_BINARY && !strcmp(c.msgs[0], "hello"),
          "binary message delivered");

    // fragmented text: "he" + "llo", with a ping in the middle
    c.n = 0;
    uint8_t frag1[64], frag2[64], ping[64];
    size_t f1 = make_frame(WS_OPCODE_TEXT, 0, "he", frag1, sizeof frag1);
    size_t f2 = make_frame(WS_OPCODE_CONT, 1, "llo", frag2, sizeof frag2);
    size_t pg = make_frame(WS_OPCODE_PING, 1, "p", ping, sizeof ping);

    uint8_t stream[256];
    size_t m = 0;
    memcpy(stream + m, frag1, f1); m += f1;
    memcpy(stream + m, ping, pg);  m += pg;
    memcpy(stream + m, frag2, f2); m += f2;

    used = ws_parser_feed(&p, stream, m, collect, &c);
    CHECK(used == (int)m && !p.error, "fragmented stream consumed");
    CHECK(c.n == 2, "two messages delivered");
    CHECK(c.n == 2 && c.ops[0] == WS_OPCODE_PING && !strcmp(c.msgs[0], "p"),
          "ping delivered in order");
    CHECK(c.n == 2 && c.ops[1] == WS_OPCODE_TEXT && !strcmp(c.msgs[1], "hello"),
          "fragments assembled");

    // A callback abort (connection dropped) must stop the parser immediately.
    WsParser abp;
    ws_parser_init(&abp);
    Collected ab = { 0 };
    used = ws_parser_feed(&abp, stream, m, abort_on_first, &ab);
    CHECK(ab.n == 1 && used == (int)(f1 + pg) && !abp.error,
          "callback abort stops parser after delivered frame");
    ws_parser_free(&abp);

    // byte-at-a-time feeding must produce the same result; the parser may
    // consume 0 bytes when a header is split, so retain the leftovers
    c.n = 0;
    uint8_t pend[64];
    size_t pend_len = 0;
    int feed_error = 0;
    for (size_t i = 0; i < m && !feed_error; i++) {
        if (pend_len >= sizeof pend) { feed_error = 1; break; }
        pend[pend_len++] = stream[i];
        size_t off2 = 0;
        while (off2 < pend_len) {
            int k = ws_parser_feed(&p, pend + off2, pend_len - off2, collect, &c);
            if (k < 0) { feed_error = 1; break; }
            if (k == 0) break;
            off2 += (size_t)k;
        }
        if (off2 && !feed_error) {
            memmove(pend, pend + off2, pend_len - off2);
            pend_len -= off2;
        }
    }
    CHECK(!feed_error && !p.error, "byte-wise feeding succeeds");
    CHECK(c.n == 2 && !strcmp(c.msgs[1], "hello"), "byte-wise assembly");

    // unmasked client frame is a protocol error
    WsParser bad;
    ws_parser_init(&bad);
    uint8_t unmasked[4] = { 0x82, 0x02, 'h', 'i' };
    CHECK(ws_parser_feed(&bad, unmasked, 4, NULL, NULL) == -1, "unmasked rejected");
    CHECK(bad.error, "error flag set");

    ws_parser_free(&p);
    ws_parser_free(&bad);
}

static void test_server_frames(void)
{
    uint8_t out[256];
    size_t n = ws_frame_encode(WS_OPCODE_BINARY, (const uint8_t *)"abc", 3,
                               out, sizeof out);
    CHECK(n == 5, "small server frame length");
    CHECK(out[0] == 0x82 && out[1] == 3 && !memcmp(out + 2, "abc", 3),
          "small server frame layout");

    uint8_t big[300];
    memset(big, 'z', sizeof big);
    uint8_t enc[512];
    n = ws_frame_encode(WS_OPCODE_BINARY, big, sizeof big, enc, sizeof enc);
    CHECK(n == sizeof big + 4, "16-bit length header");
    CHECK(enc[1] == 126 && enc[2] == 0x01 && enc[3] == 0x2C, "length 300 encoded");
}

int main(void)
{
    test_handshake();
    test_frames();
    test_server_frames();
    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("websocket tests passed");
    return 0;
}
