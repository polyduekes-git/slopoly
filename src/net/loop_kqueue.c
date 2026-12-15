#include "loop_impl.h"

// FreeBSD / macOS backend. Read interest is registered for every fd; write
// interest is added only while a connection has queued output, so idle
// connections cost one filter each.

#if defined(__FreeBSD__) || defined(__APPLE__)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

typedef struct {
    int kq;
} Kq;

// One filter per kevent call: a failing change (e.g. EV_DELETE on a filter
// that is not registered) aborts the whole changelist otherwise, silently
// leaving the other filter in place.
static MonoStatus kq_change(Kq *k, int fd, int16_t filter, uint16_t flags,
                            void *udata)
{
    struct kevent ch;
    EV_SET(&ch, fd, filter, flags, 0, 0, udata);
    if (kevent(k->kq, &ch, 1, NULL, 0, NULL) < 0) {
        if (errno == ENOENT) return MONO_OK;
        return MONO_EIO;
    }
    return MONO_OK;
}

static MonoStatus kq_set(void *impl, int fd, uint32_t events, void *udata)
{
    Kq *k = impl;
    MonoStatus st = kq_change(k, fd, EVFILT_READ,
                              (events & NET_READ) ? (EV_ADD | EV_ENABLE) : EV_DELETE,
                              udata);
    if (st != MONO_OK) return st;
    return kq_change(k, fd, EVFILT_WRITE,
                     (events & NET_WRITE) ? (EV_ADD | EV_ENABLE) : EV_DELETE,
                     udata);
}

static MonoStatus kq_add(void *impl, int fd, uint32_t events, void *udata)
{
    return kq_set(impl, fd, events, udata);
}

static MonoStatus kq_mod(void *impl, int fd, uint32_t events, void *udata)
{
    return kq_set(impl, fd, events, udata);
}

static void kq_del(void *impl, int fd)
{
    Kq *k = impl;
    // filters may or may not be registered; delete them independently
    kq_change(k, fd, EVFILT_READ, EV_DELETE, NULL);
    kq_change(k, fd, EVFILT_WRITE, EV_DELETE, NULL);
}

static int kq_wait(void *impl, NetEvent *out, int max, int timeout_ms)
{
    Kq *k = impl;
    struct kevent evs[64];
    int cap = max < 64 ? max : 64;
    struct timespec ts, *tsp = NULL;

    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        tsp = &ts;
    }

    int n;
    do {
        n = kevent(k->kq, NULL, 0, evs, cap, tsp);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;

    int count = 0;
    for (int i = 0; i < n; i++) {
        int fd = (int)evs[i].ident;
        uint32_t e = 0;
        if (evs[i].filter == EVFILT_READ) e = NET_READ;
        else if (evs[i].filter == EVFILT_WRITE) e = NET_WRITE;
        if (evs[i].flags & EV_EOF) e |= NET_READ;
        if (evs[i].flags & EV_ERROR) e |= NET_ERR;

        int merged = 0;
        for (int j = 0; j < count; j++)
            if (out[j].fd == fd) { out[j].events |= e; merged = 1; break; }
        if (!merged && count < max) {
            out[count].fd = fd;
            out[count].events = e;
            out[count].udata = evs[i].udata;
            count++;
        }
    }
    return count;
}

static void kq_destroy(void *impl)
{
    Kq *k = impl;
    if (!k) return;
    if (k->kq >= 0) close(k->kq);
    free(k);
}

static const LoopOps KQ_OPS = { kq_add, kq_mod, kq_del, kq_wait, kq_destroy };

MonoStatus loop_kqueue_create(NetLoop *loop, MonoStatus *err)
{
    Kq *k = calloc(1, sizeof *k);
    if (!k) { if (err) *err = MONO_ENOMEM; return MONO_ENOMEM; }
    k->kq = kqueue();
    if (k->kq < 0) {
        free(k);
        if (err) *err = MONO_EIO;
        return MONO_EIO;
    }
    loop->ops = &KQ_OPS;
    loop->impl = k;
    loop->name = "kqueue";
    if (err) *err = MONO_OK;
    return MONO_OK;
}

#endif  // __FreeBSD__ || __APPLE__
