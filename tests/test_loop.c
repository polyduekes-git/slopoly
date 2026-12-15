#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/net/loop.h"

static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)

int main(void)
{
    MonoStatus err;
    NetLoop *loop = net_loop_create(&err);
    CHECK(loop != NULL, "loop creates");
    if (!loop) return 1;
    printf("backend: %s\n", net_loop_backend(loop));

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");

    CHECK(net_loop_add(loop, sv[0], NET_READ, (void *)0x1) == MONO_OK, "add read");
    CHECK(write(sv[1], "x", 1) == 1, "write byte");

    NetEvent evs[8];
    int n = net_loop_wait(loop, evs, 8, 1000);
    CHECK(n >= 1, "readiness reported");
    int seen = 0;
    for (int i = 0; i < n; i++)
        if (evs[i].fd == sv[0] && (evs[i].events & NET_READ) &&
            evs[i].udata == (void *)0x1)
            seen = 1;
    CHECK(seen, "read event carries fd and udata");

    char buf[1];
    CHECK(read(sv[0], buf, 1) == 1, "drain byte");

    // no data: wait must time out cleanly
    n = net_loop_wait(loop, evs, 8, 50);
    CHECK(n == 0, "idle wait times out");

    CHECK(net_loop_mod(loop, sv[0], NET_WRITE, (void *)0x2) == MONO_OK, "mod to write");
    n = net_loop_wait(loop, evs, 8, 1000);
    CHECK(n >= 1 && (evs[0].events & NET_WRITE), "writable reported");
    CHECK(evs[0].udata == (void *)0x2, "mod updates udata");

    net_loop_del(loop, sv[0]);
    n = net_loop_wait(loop, evs, 8, 50);
    CHECK(n == 0, "deleted fd no longer reported");

    // closing the peer makes the fd readable (EOF) in every backend
    CHECK(net_loop_add(loop, sv[0], NET_READ, (void *)0x3) == MONO_OK, "re-add read");
    write(sv[1], "y", 1);
    close(sv[1]);
    n = net_loop_wait(loop, evs, 8, 1000);
    CHECK(n >= 1 && (evs[0].events & NET_READ), "EOF/readable after peer close");

    close(sv[0]);
    net_loop_destroy(loop);

    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("loop tests passed");
    return 0;
}
