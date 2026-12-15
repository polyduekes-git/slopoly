#ifndef MONO_NET_LOOP_IMPL_H
#define MONO_NET_LOOP_IMPL_H

#include "loop.h"

// Backend vtable. Each backend owns an opaque impl pointer; the public
// NetLoop is a thin dispatcher so callers never see platform types.

typedef struct LoopOps {
    MonoStatus (*add)(void *impl, int fd, uint32_t events, void *udata);
    MonoStatus (*mod)(void *impl, int fd, uint32_t events, void *udata);
    void       (*del)(void *impl, int fd);
    int        (*wait)(void *impl, NetEvent *out, int max, int timeout_ms);
    void       (*destroy)(void *impl);
} LoopOps;

struct NetLoop {
    const LoopOps *ops;
    void          *impl;
    const char    *name;
};

MonoStatus loop_kqueue_create(NetLoop *loop, MonoStatus *err);
MonoStatus loop_epoll_create(NetLoop *loop, MonoStatus *err);
MonoStatus loop_poll_create(NetLoop *loop, MonoStatus *err);
MonoStatus loop_uring_create(NetLoop *loop, MonoStatus *err);

#endif
