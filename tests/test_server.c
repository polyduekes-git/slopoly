// Integration test: one server, one raw-TCP client and one WebSocket client
// built from our own frame code. Verifies transport detection, framing,
// broadcast delivery and clean disconnects.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/server/server.h"

static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)

// --- server side ------------------------------------------------------------

typedef struct {
    int    opened;
    int    closed;
    int    msgs;
    char   last[128];
    size_t last_len;
    uint32_t last_conn;
} ServerLog;

static void s_open(void *ctx, uint32_t conn) { ((ServerLog *)ctx)->opened++; (void)conn; }
static void s_close(void *ctx, uint32_t conn) { ((ServerLog *)ctx)->closed++; (void)conn; }
static void s_msg(void *ctx, uint32_t conn, const uint8_t *d, size_t n)
{
    ServerLog *log = ctx;
    log->msgs++;
    log->last_conn = conn;
    log->last_len = n < sizeof log->last ? n : sizeof log->last - 1;
    memcpy(log->last, d, log->last_len);
    log->last[log->last_len] = 0;
}

// --- helpers ----------------------------------------------------------------

static int set_nb(int fd)
{
    int f = fcntl(fd, F_GETFL, 0);
    return fcntl(fd, F_SETFL, f | O_NONBLOCK);
}

static int pump(NetServer *s, int ms)
{
    // polls in small slices for the whole budget, letting the server see
    // delayed client bytes that arrive over several wakeups
    int total = 0;
    for (int i = 0; i < ms / 5 + 1; i++)
        total += net_server_poll(s, 5);
    return total;
}

static int connect_local(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(0x7F000001);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        close(fd);
        return -1;
    }
    set_nb(fd);
    return fd;
}

// sends all bytes, tolerating EAGAIN by retrying briefly
static int send_all(int fd, const void *p, size_t n)
{
    const uint8_t *b = p;
    size_t off = 0;
    int tries = 100;
    while (off < n && tries--) {
        ssize_t k = send(fd, b + off, n - off, 0);
        if (k > 0) { off += (size_t)k; continue; }
        if (k < 0 && errno == EAGAIN) { usleep(1000); continue; }
        return -1;
    }
    return off == n ? 0 : -1;
}

// Reads from the test client socket until `needle` appears in the received
// bytes. Between read attempts it polls the server so the server can make
// progress (e.g. write the handshake response) while we wait. Returns 1 when
// found, 0 after `tries` attempts or on EOF.
static int recv_until(NetServer *s, int fd, const char *needle, int tries)
{
    char buf[4096];
    size_t got = 0;
    for (int i = 0; i < tries; i++) {
        ssize_t n = recv(fd, buf + got, sizeof buf - got - 1, 0);
        if (n > 0) {
            got += (size_t)n;
            buf[got] = 0;
            if (strstr(buf, needle)) return 1;
            if (got >= sizeof buf - 1) return 0;
            continue;
        }
        if (n == 0) break;
        net_server_poll(s, 2);
    }
    return 0;
}

// parses one [len:4] message from fd into out; blocks briefly
static int recv_msg_tcp(int fd, uint8_t *out, size_t cap, size_t *out_len)
{
    uint8_t hdr[4];
    size_t got = 0;
    int tries = 500;
    while (got < 4 && tries--) {
        ssize_t n = recv(fd, hdr + got, 4 - got, 0);
        if (n > 0) { got += (size_t)n; continue; }
        if (n < 0 && errno == EAGAIN) { usleep(2000); continue; }
        return 0;
    }
    size_t len = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                 ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (len > cap) return 0;
    got = 0;
    while (got < len && tries--) {
        ssize_t n = recv(fd, out + got, len - got, 0);
        if (n > 0) { got += (size_t)n; continue; }
        if (n < 0 && errno == EAGAIN) { usleep(2000); continue; }
        return 0;
    }
    *out_len = len;
    return 1;
}

static void send_msg_tcp(int fd, const void *data, size_t len)
{
    uint8_t buf[1024];
    buf[0] = (uint8_t)len;
    buf[1] = (uint8_t)(len >> 8);
    buf[2] = (uint8_t)(len >> 16);
    buf[3] = (uint8_t)(len >> 24);
    memcpy(buf + 4, data, len);
    CHECK(send_all(fd, buf, 4 + len) == 0, "tcp send");
}

// minimal masked-frame builder for the client side (servers must unmask)
static size_t ws_frame_client(uint8_t opcode, const void *payload, size_t len,
                              uint8_t *out)
{
    const uint8_t *p = payload;
    uint8_t mask[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    size_t n = 0;
    out[n++] = (uint8_t)(0x80 | opcode);
    out[n++] = (uint8_t)(0x80 | len);
    memcpy(out + n, mask, 4);
    n += 4;
    for (size_t i = 0; i < len; i++) out[n++] = p[i] ^ mask[i & 3];
    return n;
}

static int recv_msg_ws(int fd, uint8_t *out, size_t cap, size_t *out_len)
{
    // server frames are unmasked: [b0][b1][payload...]
    uint8_t h[2];
    size_t got = 0;
    int tries = 500;
    while (got < 2 && tries--) {
        ssize_t n = recv(fd, h + got, 2 - got, 0);
        if (n > 0) { got += (size_t)n; continue; }
        if (n < 0 && errno == EAGAIN) { usleep(2000); continue; }
        return 0;
    }
    if ((h[1] & 0x80) || (h[1] & 0x7F) != h[1]) return 0;
    size_t len = h[1] & 0x7F;
    if (len > cap) return 0;
    got = 0;
    while (got < len && tries--) {
        ssize_t n = recv(fd, out + got, len - got, 0);
        if (n > 0) { got += (size_t)n; continue; }
        if (n < 0 && errno == EAGAIN) { usleep(2000); continue; }
        return 0;
    }
    *out_len = len;
    return (h[0] & 0x0F) == 0x2;   // binary
}

int main(void)
{
    MonoStatus err;
    ServerLog log = { 0 };
    ServerCallbacks cbs = { s_open, s_close, s_msg, &log };
    NetServer *s = net_server_create(NULL, 0, &cbs, &err);
    CHECK(s != NULL, "server creates");
    if (!s) return 1;
    uint16_t port = net_server_port(s);
    CHECK(port != 0, "ephemeral port assigned");
    printf("backend=%s port=%u\n", net_server_backend(s), port);

    // --- TCP client -----------------------------------------------------
    int tcp = connect_local(port);
    CHECK(tcp >= 0, "tcp client connects");
    send_msg_tcp(tcp, "ping-from-tcp", 13);
    pump(s, 300);
    CHECK(log.msgs == 1 && !strcmp(log.last, "ping-from-tcp"),
          "tcp message delivered");
    uint32_t tcp_conn = log.last_conn;

    // --- WebSocket client -----------------------------------------------
    int wsfd = connect_local(port);
    CHECK(wsfd >= 0, "ws client connects");
    const char *hs =
        "GET /game HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n";
    CHECK(send_all(wsfd, hs, strlen(hs)) == 0, "handshake sent");
    CHECK(recv_until(s, wsfd, "101 Switching Protocols", 200), "101 received");
    pump(s, 100);
    // one open for the TCP transport detection + one for the WS handshake
    CHECK(log.opened == 2, "both connections got open callbacks");

    uint8_t frame[128];
    size_t flen = ws_frame_client(0x2, "ping-from-ws", 12, frame);
    CHECK(send_all(wsfd, frame, flen) == 0, "ws frame sent");
    pump(s, 300);
    CHECK(log.msgs == 2 && !strcmp(log.last, "ping-from-ws"),
          "ws message delivered");
    uint32_t ws_conn = log.last_conn;

    // --- broadcast reaches both transports ------------------------------
    send_msg_tcp(tcp, "A", 1);
    pump(s, 100);
    net_server_send(s, tcp_conn, "hello-all", 9);
    net_server_send(s, ws_conn, "hello-all", 9);

    uint8_t out[256];
    size_t olen = 0;
    CHECK(recv_msg_tcp(tcp, out, sizeof out, &olen), "tcp client got reply");
    CHECK(olen == 9 && !memcmp(out, "hello-all", 9), "tcp reply content");
    CHECK(recv_msg_ws(wsfd, out, sizeof out, &olen), "ws client got reply");
    CHECK(olen == 9 && !memcmp(out, "hello-all", 9), "ws reply content");

    // --- browser HTTP GET serves the WebSocket HTML client ----------------
    int httpfd = connect_local(port);
    CHECK(httpfd >= 0, "http client connects");
    const char *req = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    CHECK(send_all(httpfd, req, strlen(req)) == 0, "http GET sent");
    CHECK(recv_until(s, httpfd, "200 OK", 200), "http GET receives 200 OK");
    close(httpfd);

    // --- kick closes both ------------------------------------------------
    net_server_kick(s, tcp_conn);
    net_server_kick(s, ws_conn);
    pump(s, 200);
    CHECK(log.closed == 2, "both connections reported closed");
    CHECK(net_server_conn_count(s) == 0, "connection list drained");

    close(tcp);
    close(wsfd);
    net_server_destroy(s);

    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("server tests passed");
    return 0;
}
