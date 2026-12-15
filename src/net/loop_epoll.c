#include "loop_impl.h"

#if defined(__linux__)

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <unistd.h>

// epoll events carry data.ptr. Each registration gets its own heap node so
// growing the index array never invalidates pointers the kernel holds.

typedef struct {
    int   fd;
    void *udata;
} EpEntry;

typedef struct {
    int       epfd;
    EpEntry **ents;
    int       n, cap;
} Epoll;

static EpEntry *ep_find(Epoll *e, int fd)
{
    for (int i = 0; i < e->n; i++)
        if (e->ents[i]->fd == fd) return e->ents[i];
    return NULL;
}

static EpEntry *ep_insert(Epoll *e, int fd, void *udata)
{
    EpEntry *found = ep_find(e, fd);
    if (found) { found->udata = udata; return found; }

    EpEntry *ent = malloc(sizeof *ent);
    if (!ent) return NULL;
    ent->fd = fd;
    ent->udata = udata;

    if (e->n == e->cap) {
        int cap = e->cap ? e->cap * 2 : 32;
        EpEntry **p = realloc(e->ents, (size_t)cap * sizeof *p);
        if (!p) { free(ent); return NULL; }
        e->ents = p;
        e->cap = cap;
    }
    e->ents[e->n++] = ent;
    return ent;
}

static void ep_remove(Epoll *e, int fd)
{
    for (int i = 0; i < e->n; i++) {
        if (e->ents[i]->fd != fd) continue;
        free(e->ents[i]);
        e->ents[i] = e->ents[e->n - 1];
        e->n--;
        return;
    }
}

static uint32_t to_epoll(uint32_t events)
{
    uint32_t e = 0;
    if (events & NET_READ) e |= EPOLLIN;
    if (events & NET_WRITE) e |= EPOLLOUT;
#ifdef EPOLLRDHUP
    e |= EPOLLRDHUP;
#endif
    return e;
}

static MonoStatus ep_add(void *impl, int fd, uint32_t events, void *udata)
{
    Epoll *e = impl;
    EpEntry *ent = ep_insert(e, fd, udata);
    if (!ent) return MONO_ENOMEM;
    struct epoll_event ev = { .events = to_epoll(events), .data.ptr = ent };
    if (epoll_ctl(e->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        ep_remove(e, fd);
        return MONO_EIO;
    }
    return MONO_OK;
}

static MonoStatus ep_mod(void *impl, int fd, uint32_t events, void *udata)
{
    Epoll *e = impl;
    EpEntry *ent = ep_insert(e, fd, udata);
    if (!ent) return MONO_ENOMEM;
    struct epoll_event ev = { .events = to_epoll(events), .data.ptr = ent };
    if (epoll_ctl(e->epfd, EPOLL_CTL_MOD, fd, &ev) < 0) return MONO_EIO;
    return MONO_OK;
}

static void ep_del(void *impl, int fd)
{
    Epoll *e = impl;
    epoll_ctl(e->epfd, EPOLL_CTL_DEL, fd, NULL);
    ep_remove(e, fd);
}

static int ep_wait(void *impl, NetEvent *out, int max, int timeout_ms)
{
    Epoll *e = impl;
    struct epoll_event evs[64];
    int cap = max < 64 ? max : 64;

    int n;
    do {
        n = epoll_wait(e->epfd, evs, cap, timeout_ms);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;

    int count = 0;
    for (int i = 0; i < n; i++) {
        EpEntry *ent = evs[i].data.ptr;
        if (!ent) continue;
        uint32_t ev = evs[i].events;
        uint32_t o = 0;
        if (ev & (EPOLLIN | EPOLLHUP
#ifdef EPOLLRDHUP
                  | EPOLLRDHUP
#endif
            )) o |= NET_READ;
        if (ev & EPOLLOUT) o |= NET_WRITE;
        if (ev & EPOLLERR) o |= NET_ERR;
        if (!o) o = NET_READ;

        int merged = 0;
        for (int j = 0; j < count; j++)
            if (out[j].fd == ent->fd) { out[j].events |= o; merged = 1; break; }
        if (!merged && count < max) {
            out[count].fd = ent->fd;
            out[count].events = o;
            out[count].udata = ent->udata;
            count++;
        }
    }
    return count;
}

static void ep_destroy(void *impl)
{
    Epoll *e = impl;
    if (!e) return;
    if (e->epfd >= 0) close(e->epfd);
    for (int i = 0; i < e->n; i++) free(e->ents[i]);
    free(e->ents);
    free(e);
}

static const LoopOps EP_OPS = { ep_add, ep_mod, ep_del, ep_wait, ep_destroy };

MonoStatus loop_epoll_create(NetLoop *loop, MonoStatus *err)
{
    Epoll *e = calloc(1, sizeof *e);
    if (!e) { if (err) *err = MONO_ENOMEM; return MONO_ENOMEM; }
    e->epfd = epoll_create1(0);
    if (e->epfd < 0) {
        free(e);
        if (err) *err = MONO_EIO;
        return MONO_EIO;
    }
    loop->ops = &EP_OPS;
    loop->impl = e;
    loop->name = "epoll";
    if (err) *err = MONO_OK;
    return MONO_OK;
}

#endif  // __linux__
