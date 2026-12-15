#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>

#include "loop_impl.h"

// Portable fallback for platforms without kqueue/epoll (Windows via WSAPoll,
// Solaris, etc.). O(n) per wait, fine for a lobby-sized player count.

typedef struct {
    int      fd;
    uint32_t events;
    void    *udata;
} PEntry;

typedef struct {
    PEntry     *ents;
    int         n, cap;
    struct pollfd *pfds;
    int         pfd_cap;
} Poll;

static MonoStatus po_add(void *impl, int fd, uint32_t events, void *udata)
{
    Poll *p = impl;
    if (p->n == p->cap) {
        int cap = p->cap ? p->cap * 2 : 32;
        PEntry *e = realloc(p->ents, (size_t)cap * sizeof *e);
        if (!e) return MONO_ENOMEM;
        p->ents = e;
        p->cap = cap;
    }
    p->ents[p->n++] = (PEntry){ fd, events, udata };
    return MONO_OK;
}

static MonoStatus po_mod(void *impl, int fd, uint32_t events, void *udata)
{
    Poll *p = impl;
    for (int i = 0; i < p->n; i++)
        if (p->ents[i].fd == fd) {
            p->ents[i].events = events;
            p->ents[i].udata = udata;
            return MONO_OK;
        }
    return po_add(impl, fd, events, udata);
}

static void po_del(void *impl, int fd)
{
    Poll *p = impl;
    for (int i = 0; i < p->n; i++)
        if (p->ents[i].fd == fd) {
            p->ents[i] = p->ents[p->n - 1];
            p->n--;
            return;
        }
}

static int po_wait(void *impl, NetEvent *out, int max, int timeout_ms)
{
    Poll *p = impl;
    if (p->n == 0) return 0;
    if (p->pfd_cap < p->n) {
        int cap = p->n;
        struct pollfd *pf = realloc(p->pfds, (size_t)cap * sizeof *pf);
        if (!pf) return -1;
        p->pfds = pf;
        p->pfd_cap = cap;
    }
    for (int i = 0; i < p->n; i++) {
        short ev = 0;
        if (p->ents[i].events & NET_READ) ev |= POLLIN;
        if (p->ents[i].events & NET_WRITE) ev |= POLLOUT;
        p->pfds[i].fd = p->ents[i].fd;
        p->pfds[i].events = ev;
        p->pfds[i].revents = 0;
    }

    int n;
    do {
        n = poll(p->pfds, (nfds_t)p->n, timeout_ms);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;

    int count = 0;
    for (int i = 0; i < p->n && count < max; i++) {
        short re = p->pfds[i].revents;
        if (!re) continue;
        uint32_t o = 0;
        if (re & (POLLIN | POLLHUP | POLLNVAL)) o |= NET_READ;
        if (re & POLLOUT) o |= NET_WRITE;
        if (re & (POLLERR | POLLNVAL)) o |= NET_ERR;
        out[count].fd = p->ents[i].fd;
        out[count].events = o;
        out[count].udata = p->ents[i].udata;
        count++;
    }
    return count;
}

static void po_destroy(void *impl)
{
    Poll *p = impl;
    if (!p) return;
    free(p->ents);
    free(p->pfds);
    free(p);
}

static const LoopOps PO_OPS = { po_add, po_mod, po_del, po_wait, po_destroy };

MonoStatus loop_poll_create(NetLoop *loop, MonoStatus *err)
{
    Poll *p = calloc(1, sizeof *p);
    if (!p) { if (err) *err = MONO_ENOMEM; return MONO_ENOMEM; }
    loop->ops = &PO_OPS;
    loop->impl = p;
    loop->name = "poll";
    if (err) *err = MONO_OK;
    return MONO_OK;
}
