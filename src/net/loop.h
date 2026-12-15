#ifndef MONO_NET_LOOP_H
#define MONO_NET_LOOP_H

// Readiness event loop with per-platform backends:
//   FreeBSD / macOS : kqueue
//   Linux           : epoll, or io_uring (poll_add) when built with
//                     -DMONO_WITH_IO_URING and liburing is available
//   everything else : poll(2)
// Backends are chosen at compile time; net_loop_backend() reports which one
// a binary is using (shown on the connection screen and in server logs).

#include <stdint.h>
#include "../common/mono.h"

#define NET_READ   0x1u
#define NET_WRITE  0x2u
#define NET_ERR    0x4u

typedef struct {
    int      fd;
    uint32_t events;    // NET_READ | NET_WRITE | NET_ERR
    void    *udata;
} NetEvent;

typedef struct NetLoop NetLoop;

NetLoop   *net_loop_create(MonoStatus *err);
void       net_loop_destroy(NetLoop *loop);
MonoStatus net_loop_add(NetLoop *loop, int fd, uint32_t events, void *udata);
MonoStatus net_loop_mod(NetLoop *loop, int fd, uint32_t events, void *udata);
void       net_loop_del(NetLoop *loop, int fd);

// Waits up to timeout_ms. Returns the number of events written to out, or -1
// on error. Events sharing an fd are merged.
int        net_loop_wait(NetLoop *loop, NetEvent *out, int max, int timeout_ms);

const char *net_loop_backend(const NetLoop *loop);

#endif
