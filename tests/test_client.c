// End-to-end: real server + real client, message exchange both directions,
// coalesced messages, and disconnect propagation.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/server/server.h"
#include "../src/client/client.h"

static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)

typedef struct {
    char msgs[8][64];
    int  n;
} Log;

static void s_msg(void *ctx, uint32_t c, const uint8_t *d, size_t n)
{
    Log *l = ctx;
    (void)c;
    if (l->n < 8 && n < 64) { memcpy(l->msgs[l->n], d, n); l->msgs[l->n][n] = 0; l->n++; }
}
static void c_msg(void *ctx, const uint8_t *d, size_t n)
{
    Log *l = ctx;
    if (l->n < 8 && n < 64) { memcpy(l->msgs[l->n], d, n); l->msgs[l->n][n] = 0; l->n++; }
}
static int c_discs;
static void c_disc(void *ctx) { (void)ctx; c_discs++; }

static void pump(NetServer *s, NetClient *c, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        net_client_poll(c);
        net_server_poll(s, 5);
    }
}

int main(void)
{
    Log slog = { 0 }, clog = { 0 };
    ServerCallbacks scbs = { NULL, NULL, s_msg, &slog };
    MonoStatus err;
    NetServer *s = net_server_create("127.0.0.1", 0, &scbs, &err);
    CHECK(s != NULL, "server creates");
    uint16_t port = net_server_port(s);

    char hp[64];
    snprintf(hp, sizeof hp, "127.0.0.1:%u", port);
    ClientCallbacks ccbs = { c_msg, c_disc, &clog };
    NetClient *c = net_client_connect(hp, &ccbs, &err);
    CHECK(c != NULL, "client object created");
    if (!c) return 1;

    pump(s, c, 200);
    CHECK(net_client_state(c) == NC_CONNECTED, "client connects");
    if (net_client_state(c) != NC_CONNECTED) return 1;

    CHECK(net_client_send(c, "client-hello", 12) == MONO_OK, "send ok");
    pump(s, c, 50);
    CHECK(slog.n == 1 && !strcmp(slog.msgs[0], "client-hello"), "server got message");

    net_server_send(s, 1, "server-hello", 12);
    pump(s, c, 50);
    CHECK(clog.n == 1 && !strcmp(clog.msgs[0], "server-hello"), "client got message");

    // two messages coalesced into one burst
    net_server_send(s, 1, "m1", 2);
    net_server_send(s, 1, "m2", 2);
    pump(s, c, 50);
    CHECK(clog.n == 3 && !strcmp(clog.msgs[1], "m1") && !strcmp(clog.msgs[2], "m2"),
          "coalesced messages split correctly");

    // oversized message is rejected client-side
    uint8_t *big = malloc(9u * 1024u * 1024u);
    CHECK(big != NULL, "oversize test buffer allocates");
    if (big) {
        CHECK(net_client_send(c, big, 9u * 1024u * 1024u) == MONO_ELIMIT, "oversize rejected");
        free(big);
    }

    net_server_kick(s, 1);
    pump(s, c, 50);
    CHECK(c_discs == 1, "disconnect propagated to client");
    CHECK(net_client_state(c) == NC_CLOSED, "client reports closed");

    net_client_destroy(c);
    net_server_destroy(s);

    // IPv6 loopback (bracketed bind literal) when the host supports it.
    slog = (Log){ 0 };
    clog = (Log){ 0 };
    NetServer *s6 = net_server_create("[::1]", 0, &scbs, &err);
    if (s6) {
        uint16_t port6 = net_server_port(s6);
        char hp6[64];
        snprintf(hp6, sizeof hp6, "[::1]:%u", port6);
        ClientCallbacks ccbs6 = { c_msg, c_disc, &clog };
        NetClient *c6 = net_client_connect(hp6, &ccbs6, &err);
        CHECK(c6 != NULL, "IPv6 client object created");
        if (c6) {
            pump(s6, c6, 200);
            CHECK(net_client_state(c6) == NC_CONNECTED, "IPv6 client connects");
            CHECK(net_client_send(c6, "v6-hello", 8) == MONO_OK, "IPv6 send ok");
            pump(s6, c6, 50);
            CHECK(slog.n == 1 && !strcmp(slog.msgs[0], "v6-hello"),
                  "IPv6 server got message");
            net_server_send(s6, 1, "v6-reply", 8);
            pump(s6, c6, 50);
            CHECK(clog.n == 1 && !strcmp(clog.msgs[0], "v6-reply"),
                  "IPv6 client got message");
            net_client_destroy(c6);
        }
        net_server_destroy(s6);
    } else {
        printf("ipv6 loopback unavailable, skipped\n");
    }

    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("client tests passed");
    return 0;
}
