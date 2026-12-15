#include <stdlib.h>

#include "loop_impl.h"

// Backend selection. MONO_FORCE_POLL is useful for testing the portable path
// on a platform that also has kqueue/epoll.

static MonoStatus create_backend(NetLoop *loop, MonoStatus *err)
{
#if defined(MONO_FORCE_POLL)
    return loop_poll_create(loop, err);
#elif defined(__FreeBSD__) || defined(__APPLE__)
    return loop_kqueue_create(loop, err);
#elif defined(__linux__)
#if defined(MONO_WITH_IO_URING) && defined(MONO_HAVE_LIBURING)
    MonoStatus st = loop_uring_create(loop, err);
    if (st == MONO_OK) return st;
    // runtime fallback (old kernel, seccomp, container without io_uring)
#endif
    return loop_epoll_create(loop, err);
#else
    return loop_poll_create(loop, err);
#endif
}

NetLoop *net_loop_create(MonoStatus *err)
{
    NetLoop *loop = calloc(1, sizeof *loop);
    if (!loop) {
        if (err) *err = MONO_ENOMEM;
        return NULL;
    }
    MonoStatus st = create_backend(loop, err);
    if (st != MONO_OK) {
        free(loop);
        return NULL;
    }
    return loop;
}

void net_loop_destroy(NetLoop *loop)
{
    if (!loop) return;
    if (loop->ops && loop->ops->destroy) loop->ops->destroy(loop->impl);
    free(loop);
}

MonoStatus net_loop_add(NetLoop *loop, int fd, uint32_t events, void *udata)
{
    if (!loop || !loop->ops) return MONO_EINVAL;
    return loop->ops->add(loop->impl, fd, events, udata);
}

MonoStatus net_loop_mod(NetLoop *loop, int fd, uint32_t events, void *udata)
{
    if (!loop || !loop->ops) return MONO_EINVAL;
    return loop->ops->mod(loop->impl, fd, events, udata);
}

void net_loop_del(NetLoop *loop, int fd)
{
    if (!loop || !loop->ops) return;
    loop->ops->del(loop->impl, fd);
}

int net_loop_wait(NetLoop *loop, NetEvent *out, int max, int timeout_ms)
{
    if (!loop || !loop->ops || !out || max <= 0) return -1;
    return loop->ops->wait(loop->impl, out, max, timeout_ms);
}

const char *net_loop_backend(const NetLoop *loop)
{
    return (loop && loop->name) ? loop->name : "none";
}
