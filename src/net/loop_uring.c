#include "loop_impl.h"

// Linux io_uring backend using IORING_OP_POLL_ADD in single-shot mode: each
// waiting fd gets one poll request, re-armed after it fires. This keeps the
// epoll-style readiness semantics the rest of the networking code expects.
//
// Built only with -DMONO_WITH_IO_URING and liburing present; otherwise the
// build uses epoll (see loop.c). Experimental: the completion path is not
// exercised by the test suite on this platform.

#if defined(__linux__) && defined(MONO_WITH_IO_URING) && defined(MONO_HAVE_LIBURING)

#include <errno.h>
#include <liburing.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int      fd;          // -1 = tombstone
    uint32_t events;
    void    *udata;
    uint32_t gen;
    int      armed;
} UEntry;

typedef struct {
    struct io_uring ring;
    UEntry *ents;
    int     n, cap;
} Uring;

static UEntry *ur_find(Uring *u, int fd)
{
    for (int i = 0; i < u->n; i++)
        if (u->ents[i].fd == fd) return &u->ents[i];
    return NULL;
}

// user_data packs the slot index and a generation counter; a stale poll
// completion (fd closed and reused) carries an old generation and is ignored.
static uint64_t ur_tag(int idx, uint32_t gen)
{
    return ((uint64_t)gen << 32) | (uint32_t)idx;
}

static UEntry *ur_slot(Uring *u, int fd, int create)
{
    UEntry *e = ur_find(u, fd);
    if (e) return e;
    if (!create) return NULL;
    for (int i = 0; i < u->n; i++)
        if (u->ents[i].fd < 0) {
            UEntry *t = &u->ents[i];
            t->fd = fd;
            t->gen++;
            t->armed = 0;
            return t;
        }
    if (u->n == u->cap) {
        int cap = u->cap ? u->cap * 2 : 32;
        UEntry *p = realloc(u->ents, (size_t)cap * sizeof *p);
        if (!p) return NULL;
        u->ents = p;
        u->cap = cap;
    }
    e = &u->ents[u->n];
    e->fd = fd;
    e->gen = 1;
    e->armed = 0;
    e->events = 0;
    e->udata = NULL;
    u->n++;
    return e;
}

static MonoStatus ur_add(void *impl, int fd, uint32_t events, void *udata)
{
    Uring *u = impl;
    UEntry *e = ur_slot(u, fd, 1);
    if (!e) return MONO_ENOMEM;
    e->events = events;
    e->udata = udata;
    return MONO_OK;
}

static MonoStatus ur_mod(void *impl, int fd, uint32_t events, void *udata)
{
    return ur_add(impl, fd, events, udata);
}

static void ur_del(void *impl, int fd)
{
    Uring *u = impl;
    UEntry *e = ur_find(u, fd);
    if (!e) return;
    e->fd = -1;
    e->events = 0;
    e->armed = 0;
}

static int ur_wait(void *impl, NetEvent *out, int max, int timeout_ms)
{
    Uring *u = impl;

    for (int i = 0; i < u->n; i++) {
        UEntry *e = &u->ents[i];
        if (e->fd < 0 || !e->events || e->armed) continue;
        struct io_uring_sqe *sqe = io_uring_get_sqe(&u->ring);
        if (!sqe) break;
        int mask = 0;
        if (e->events & NET_READ) mask |= POLLIN;
        if (e->events & NET_WRITE) mask |= POLLOUT;
        io_uring_prep_poll_add(sqe, e->fd, mask);
        io_uring_sqe_set_data64(sqe, ur_tag(i, e->gen));
        e->armed = 1;
    }
    io_uring_submit(&u->ring);

    struct io_uring_cqe *cqe;
    if (timeout_ms == 0) {
        if (io_uring_peek_cqe(&u->ring, &cqe) < 0) return 0;
    } else if (timeout_ms < 0) {
        int r = io_uring_wait_cqe(&u->ring, &cqe);
        if (r < 0) return (r == -EINTR) ? 0 : -1;
    } else {
        struct __kernel_timespec ts = {
            .tv_sec = timeout_ms / 1000,
            .tv_nsec = (long)(timeout_ms % 1000) * 1000000L,
        };
        int r = io_uring_wait_cqe_timeout(&u->ring, &cqe, &ts);
        if (r == -ETIME || r == -EINTR) return 0;
        if (r < 0) return -1;
    }

    int count = 0;
    while (count < max && io_uring_peek_cqe(&u->ring, &cqe) == 0) {
        uint64_t tag = io_uring_cqe_get_data64(cqe);
        int idx = (int)(tag & 0xFFFFFFFFu);
        uint32_t gen = (uint32_t)(tag >> 32);
        short revents = (short)cqe->res;
        io_uring_cqe_seen(&u->ring, cqe);

        if (idx < 0 || idx >= u->n) continue;
        UEntry *e = &u->ents[idx];
        if (e->fd < 0 || e->gen != gen) continue;
        e->armed = 0;

        uint32_t o = 0;
        if (revents & (POLLIN | POLLHUP | POLLNVAL)) o |= NET_READ;
        if (revents & POLLOUT) o |= NET_WRITE;
        if (revents & (POLLERR | POLLNVAL)) o |= NET_ERR;
        if (!o) o = NET_READ;

        int merged = 0;
        for (int j = 0; j < count; j++)
            if (out[j].fd == e->fd) { out[j].events |= o; merged = 1; break; }
        if (!merged) {
            out[count].fd = e->fd;
            out[count].events = o;
            out[count].udata = e->udata;
            count++;
        }
    }
    return count;
}

static void ur_destroy(void *impl)
{
    Uring *u = impl;
    if (!u) return;
    io_uring_queue_exit(&u->ring);
    free(u->ents);
    free(u);
}

static const LoopOps UR_OPS = { ur_add, ur_mod, ur_del, ur_wait, ur_destroy };

MonoStatus loop_uring_create(NetLoop *loop, MonoStatus *err)
{
    Uring *u = calloc(1, sizeof *u);
    if (!u) { if (err) *err = MONO_ENOMEM; return MONO_ENOMEM; }
    if (io_uring_queue_init(256, &u->ring, 0) < 0) {
        free(u);
        if (err) *err = MONO_ENOTSUP;
        return MONO_ENOTSUP;
    }
    loop->ops = &UR_OPS;
    loop->impl = u;
    loop->name = "io_uring";
    if (err) *err = MONO_OK;
    return MONO_OK;
}

#endif  // __linux__ && MONO_WITH_IO_URING && MONO_HAVE_LIBURING
