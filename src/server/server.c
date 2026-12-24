#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <time.h>
#include <unistd.h>

#include "../net/loop.h"
#include "server.h"
#include "ws.h"

// --- connection -------------------------------------------------------------

typedef enum {
    CS_DETECTING,      // waiting for the first bytes to pick a transport
    CS_WS_HANDSHAKE,   // reading the HTTP upgrade request
    CS_WS_OPEN,
    CS_TCP_OPEN,
    CS_CLOSING,
} ConnState;

// Read buffer layout: [start, end) holds unconsumed bytes inside base[0..cap).
// recv() appends at end; parsers advance start; compaction happens when the
// tail no longer fits (and the dead prefix is large enough to be worth it).

typedef struct {
    uint32_t   id;
    ConnState  state;
    int        fd;
    int        opened;
    int        slot;            // index in NetServerImpl.conns
    uint64_t   created_ms;
    uint64_t   last_activity_ms;

    uint8_t   *base;
    size_t     cap;
    size_t     start, end;
    size_t     hdr_scan;        // HTTP handshake header scan cursor

    // TCP framing
    uint8_t    hdr[4];
    size_t     hdr_got;         // bytes of the current length prefix
    size_t     msg_need;        // payload bytes still expected (after header)
    int        in_header;       // 1 while reading the length prefix

    WsParser   ws;
    struct NetServer *srv;      // back-reference for ws callbacks

    // write buffer
    uint8_t   *out;
    size_t     out_len, out_cap, out_sent;
} Conn;

typedef struct {
    uint32_t id;   // 0 = empty, UINT32_MAX = tombstone
    Conn    *c;
} ConnSlot;

#define PTR_TOMB ((void *)(uintptr_t)1)

typedef struct NetServer {
    NetLoop         *loop;
    int              listen_fd;
    uint16_t         port;
    ServerCallbacks  cbs;
    Conn           **conns;
    int              n_conns, cap_conns;
    ConnSlot        *ht;
    size_t           ht_cap, ht_used;
    void           **ptr_ht;   // NULL = empty, PTR_TOMB = tombstone
    size_t           ptr_cap, ptr_used;
    uint32_t         next_id;
    size_t           mem_bytes;  // sum of conn read/write buffer capacities
    uint64_t         next_sweep_ms;
} NetServerImpl;

#define MAX_CONNS   4096
#define MAX_MSG     (1024u * 1024u)
#define MAX_OUT_BUF (2u * 1024u * 1024u)
#define MAX_TOTAL_BUF (64u * 1024u * 1024u)
#define HANDSHAKE_TIMEOUT_MS 10000u
#define IDLE_TIMEOUT_MS 60000u
#define SWEEP_INTERVAL_MS 1000u

static uint64_t server_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static size_t unread(const Conn *c) { return c->end - c->start; }
static const uint8_t *unread_ptr(const Conn *c) { return c->base + c->start; }

static void compact(Conn *c)
{
    if (c->start == 0) return;
    memmove(c->base, c->base + c->start, unread(c));
    c->end -= c->start;
    c->start = 0;
}

// Makes room for `need` more bytes. Returns 0 on OOM or memory budget hit.
static int reserve(NetServerImpl *s, Conn *c, size_t need)
{
    if (c->end + need <= c->cap) return 1;
    if (c->start > c->cap / 2) {
        compact(c);
        if (c->end + need <= c->cap) return 1;
    }
    size_t cap = c->cap ? c->cap : 8192;
    while (cap < c->end + need) cap *= 2;
    if (cap > MAX_MSG + 65536) return 0;    // hostile read flood
    size_t delta = cap > c->cap ? cap - c->cap : 0;
    if (delta > MAX_TOTAL_BUF ||
        s->mem_bytes > MAX_TOTAL_BUF - delta)
        return 0;
    uint8_t *p = realloc(c->base, cap);
    if (!p) return 0;
    c->base = p;
    c->cap = cap;
    s->mem_bytes += delta;
    return 1;
}

static void consume(Conn *c, size_t n)
{
    c->start += n;
    c->hdr_scan = (c->hdr_scan > n) ? (c->hdr_scan - n) : 0;
    if (c->start == c->end) { c->start = c->end = 0; c->hdr_scan = 0; }
}

// --- lookup / teardown ------------------------------------------------------

static size_t id_hash(uint32_t id)
{
    id ^= id >> 16;
    id *= 0x85ebca6bu;
    id ^= id >> 13;
    return (size_t)id;
}

static size_t ptr_hash(const void *p)
{
    uintptr_t v = (uintptr_t)p;
    v ^= v >> 16;
    v *= (uintptr_t)0x9e3779b1u;
    v ^= v >> 13;
    return (size_t)v;
}

static int ht_rehash(NetServerImpl *s, size_t new_cap)
{
    ConnSlot *nt = calloc(new_cap, sizeof *nt);
    if (!nt) return 0;
    size_t mask = new_cap - 1;
    for (int i = 0; i < s->n_conns; i++) {
        Conn *c = s->conns[i];
        size_t idx = id_hash(c->id) & mask;
        while (nt[idx].id != 0) idx = (idx + 1) & mask;
        nt[idx].id = c->id;
        nt[idx].c = c;
    }
    free(s->ht);
    s->ht = nt;
    s->ht_cap = new_cap;
    s->ht_used = (size_t)s->n_conns;
    return 1;
}

static int ptr_rehash(NetServerImpl *s, size_t new_cap)
{
    void **nt = calloc(new_cap, sizeof *nt);
    if (!nt) return 0;
    size_t mask = new_cap - 1;
    for (int i = 0; i < s->n_conns; i++) {
        size_t idx = ptr_hash(s->conns[i]) & mask;
        while (nt[idx] != NULL) idx = (idx + 1) & mask;
        nt[idx] = s->conns[i];
    }
    free(s->ptr_ht);
    s->ptr_ht = nt;
    s->ptr_cap = new_cap;
    s->ptr_used = (size_t)s->n_conns;
    return 1;
}

static int ht_insert(NetServerImpl *s, Conn *c)
{
    if (s->ht_cap == 0 || (s->ht_used + 1) * 10 >= s->ht_cap * 7) {
        size_t cap = s->ht_cap ? s->ht_cap : 64;
        while (cap < (size_t)s->n_conns * 2 + 32) cap *= 2;
        if (!ht_rehash(s, cap)) return 0;
    }
    if (s->ptr_cap == 0 || (s->ptr_used + 1) * 10 >= s->ptr_cap * 7) {
        size_t cap = s->ptr_cap ? s->ptr_cap : 64;
        while (cap < (size_t)s->n_conns * 2 + 32) cap *= 2;
        if (!ptr_rehash(s, cap)) return 0;
    }

    size_t mask = s->ht_cap - 1, idx = id_hash(c->id) & mask, tomb = (size_t)-1;
    for (;;) {
        uint32_t k = s->ht[idx].id;
        if (k == 0) {
            size_t put = (tomb != (size_t)-1) ? tomb : idx;
            if (s->ht[put].id == 0) s->ht_used++;
            s->ht[put].id = c->id;
            s->ht[put].c = c;
            break;
        }
        if (k == UINT32_MAX && tomb == (size_t)-1) tomb = idx;
        idx = (idx + 1) & mask;
    }

    size_t pmask = s->ptr_cap - 1, pidx = ptr_hash(c) & pmask;
    size_t ptomb = (size_t)-1;
    for (;;) {
        void *k = s->ptr_ht[pidx];
        if (k == NULL) {
            size_t put = (ptomb != (size_t)-1) ? ptomb : pidx;
            if (s->ptr_ht[put] == NULL) s->ptr_used++;
            s->ptr_ht[put] = c;
            break;
        }
        if (k == PTR_TOMB && ptomb == (size_t)-1) ptomb = pidx;
        pidx = (pidx + 1) & pmask;
    }
    return 1;
}

static void ht_remove(NetServerImpl *s, Conn *c, uint32_t id)
{
    if (s->ht_cap) {
        size_t mask = s->ht_cap - 1, idx = id_hash(id) & mask;
        for (;;) {
            uint32_t k = s->ht[idx].id;
            if (k == 0) break;
            if (k == id) { s->ht[idx].id = UINT32_MAX; s->ht[idx].c = NULL; break; }
            idx = (idx + 1) & mask;
        }
    }
    if (s->ptr_cap) {
        size_t pmask = s->ptr_cap - 1, pidx = ptr_hash(c) & pmask;
        for (;;) {
            void *k = s->ptr_ht[pidx];
            if (k == NULL) break;
            if (k == c) { s->ptr_ht[pidx] = PTR_TOMB; break; }
            pidx = (pidx + 1) & pmask;
        }
    }
}

static Conn *find_conn(NetServerImpl *s, uint32_t id)
{
    if (!s || !s->ht_cap || id == 0 || id == UINT32_MAX) return NULL;
    size_t mask = s->ht_cap - 1, idx = id_hash(id) & mask;
    for (;;) {
        uint32_t k = s->ht[idx].id;
        if (k == 0) return NULL;
        if (k == id) return s->ht[idx].c;
        idx = (idx + 1) & mask;
    }
}

static int conn_alive(const NetServerImpl *s, const Conn *c)
{
    // Never dereferences c: hashes the pointer address only.
    if (!s || !s->ptr_cap || !c || c == PTR_TOMB) return 0;
    size_t pmask = s->ptr_cap - 1, pidx = ptr_hash(c) & pmask;
    for (;;) {
        const void *k = s->ptr_ht[pidx];
        if (k == NULL) return 0;
        if (k == c) return 1;
        pidx = (pidx + 1) & pmask;
    }
}

static void drop_conn(NetServerImpl *s, Conn *c, int notify)
{
    int slot = c->slot;
    if (slot >= 0 && slot < s->n_conns && s->conns[slot] == c) {
        Conn *last = s->conns[--s->n_conns];
        s->conns[slot] = last;
        last->slot = slot;
    }
    ht_remove(s, c, c->id);
    net_loop_del(s->loop, c->fd);
    close(c->fd);
    ws_parser_free(&c->ws);
    if (notify && c->opened && s->cbs.on_close)
        s->cbs.on_close(s->cbs.ctx, c->id);
    size_t held = c->cap + c->out_cap;
    s->mem_bytes = s->mem_bytes > held ? s->mem_bytes - held : 0;
    free(c->base);
    free(c->out);
    free(c);
}

// --- output -----------------------------------------------------------------

static int out_reserve(NetServerImpl *s, Conn *c, size_t need)
{
    if (need > MAX_OUT_BUF || c->out_len > MAX_OUT_BUF - need) return 0;
    if (c->out_len + need <= c->out_cap) return 1;
    size_t target = c->out_len + need;
    size_t cap = c->out_cap ? c->out_cap : 4096;
    while (cap < target) {
        if (cap > MAX_OUT_BUF / 2) { cap = MAX_OUT_BUF; break; }
        cap *= 2;
    }
    if (cap > MAX_OUT_BUF) cap = MAX_OUT_BUF;
    if (cap < target) return 0;
    size_t delta = cap > c->out_cap ? cap - c->out_cap : 0;
    if (delta > MAX_TOTAL_BUF || s->mem_bytes > MAX_TOTAL_BUF - delta)
        return 0;
    uint8_t *p = realloc(c->out, cap);
    if (!p) return 0;
    c->out = p;
    c->out_cap = cap;
    s->mem_bytes += delta;
    return 1;
}

// Attempts to flush; drops the connection on hard error or after a
// delayed-close flush finishes.
static void flush_out(NetServerImpl *s, Conn *c)
{
    while (c->out_sent < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_sent, c->out_len - c->out_sent,
                         MSG_NOSIGNAL);
        if (n > 0) {
            c->out_sent += (size_t)n;
            c->last_activity_ms = server_now_ms();
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            net_loop_mod(s->loop, c->fd, NET_READ | NET_WRITE, c);
            return;
        }
        drop_conn(s, c, 1);
        return;
    }
    c->out_sent = c->out_len = 0;
    if (c->state == CS_CLOSING) {
        drop_conn(s, c, 1);
        return;
    }
    net_loop_mod(s->loop, c->fd, NET_READ, c);
}

static void queue_frame(NetServerImpl *s, Conn *c, const void *data, size_t len)
{
    size_t flen = ws_frame_header_len(len) + len;
    if (!out_reserve(s, c, flen)) { drop_conn(s, c, 1); return; }
    size_t n = ws_frame_encode(WS_OPCODE_BINARY, data, len,
                               c->out + c->out_len, flen);
    if (!n) { drop_conn(s, c, 1); return; }
    c->out_len += n;
}

void net_server_send(NetServer *srv, uint32_t conn, const void *data, size_t len)
{
    NetServerImpl *s = (NetServerImpl *)srv;
    if (!s || len > MAX_MSG) return;
    Conn *c = find_conn(s, conn);
    if (!c || c->state == CS_CLOSING) return;

    if (c->state == CS_WS_OPEN) {
        queue_frame(s, c, data, len);
    } else if (c->state == CS_TCP_OPEN) {
        if (!out_reserve(s, c, 4 + len)) { drop_conn(s, c, 1); return; }
        uint8_t *o = c->out + c->out_len;
        o[0] = (uint8_t)len;
        o[1] = (uint8_t)(len >> 8);
        o[2] = (uint8_t)(len >> 16);
        o[3] = (uint8_t)(len >> 24);
        if (len) memcpy(o + 4, data, len);
        c->out_len += 4 + len;
    } else {
        return;     // transport not established yet; the session retries
    }
    if (s->n_conns && find_conn(s, conn) == c) flush_out(s, c);
}

void net_server_kick(NetServer *srv, uint32_t conn)
{
    NetServerImpl *s = (NetServerImpl *)srv;
    if (!s) return;
    Conn *c = find_conn(s, conn);
    if (!c) return;
    if (c->state == CS_WS_OPEN) {
        // best-effort close frame before dropping
        static const uint8_t empty[0];
        size_t flen = ws_frame_header_len(0);
        if (out_reserve(s, c, flen)) {
            size_t n = ws_frame_encode(WS_OPCODE_CLOSE, empty, 0,
                                       c->out + c->out_len, flen);
            if (n) c->out_len += n;
        }
    }
    c->state = CS_CLOSING;
    flush_out(s, c);
}

// --- input ------------------------------------------------------------------

static void deliver(NetServerImpl *s, Conn *c, const uint8_t *data, size_t len)
{
    if (s->cbs.on_message) s->cbs.on_message(s->cbs.ctx, c->id, data, len);
}

static void feed_ws_handshake(NetServerImpl *s, Conn *c);

// [len:4][payload] framing for raw TCP
static void feed_tcp(NetServerImpl *s, Conn *c)
{
    for (;;) {
        if (c->in_header) {
            size_t need = 4 - c->hdr_got;
            size_t take = need < unread(c) ? need : unread(c);
            if (take) memcpy(c->hdr + c->hdr_got, unread_ptr(c), take);
            c->hdr_got += take;
            consume(c, take);
            if (c->hdr_got < 4) return;
            c->msg_need = (uint32_t)c->hdr[0] | ((uint32_t)c->hdr[1] << 8) |
                          ((uint32_t)c->hdr[2] << 16) | ((uint32_t)c->hdr[3] << 24);
            c->hdr_got = 0;
            c->in_header = 0;
            if (c->msg_need > MAX_MSG) { drop_conn(s, c, 1); return; }
            if (c->msg_need == 0) { c->in_header = 1; continue; }
        }
        if (unread(c) < c->msg_need) return;
        size_t need = c->msg_need;
        uint32_t id = c->id;
        deliver(s, c, unread_ptr(c), need);
        c = find_conn(s, id);
        if (!c) return;                     // a message handler dropped us
        consume(c, need);
        c->in_header = 1;
    }
}

// WebSocket parser callback
static int ws_msg(void *ctx, uint8_t opcode, const uint8_t *data, size_t len)
{
    Conn *c = ctx;
    NetServerImpl *s = (NetServerImpl *)c->srv;

    switch (opcode) {
    case WS_OPCODE_BINARY:
    case WS_OPCODE_TEXT:
        deliver(s, c, data, len);
        return conn_alive(s, c) ? 1 : 0;
    case WS_OPCODE_PING: {
        size_t flen = ws_frame_header_len(len) + len;
        if (flen <= 256 && out_reserve(s, c, flen)) {
            size_t n = ws_frame_encode(WS_OPCODE_PONG, data, len,
                                       c->out + c->out_len, flen);
            if (n) c->out_len += n;
        }
        break;
    }
    case WS_OPCODE_CLOSE:
        c->state = CS_CLOSING;
        break;
    default:
        break;
    }
    return 1;
}

static void feed_ws_open(NetServerImpl *s, Conn *c)
{
    uint32_t id = c->id;
    int used = ws_parser_feed(&c->ws, unread_ptr(c), unread(c), ws_msg, c);
    if (used < 0) {
        drop_conn(s, c, 1);
        return;
    }
    c = find_conn(s, id);
    if (!c) return;                         // a message handler dropped us
    consume(c, (size_t)used);
    if (c->state == CS_CLOSING && find_conn(s, c->id)) {
        net_server_kick((NetServer *)s, c->id);
    }
}

static void feed_ws_detect(NetServerImpl *s, Conn *c)
{
    if (unread(c) == 0) return;
    if (unread_ptr(c)[0] == 'G') {
        c->state = CS_WS_HANDSHAKE;
        feed_ws_handshake(s, c);
    } else {
        // raw TCP has no handshake: the transport is open as soon as it is
        // detected, so announce it before delivering any message
        c->state = CS_TCP_OPEN;
        c->in_header = 1;
        c->opened = 1;
        uint32_t id = c->id;
        if (s->cbs.on_open) s->cbs.on_open(s->cbs.ctx, id);
        if (find_conn(s, id) != c) return;   // on_open dropped us
        feed_tcp(s, c);
    }
}

static int http_header_value(const char *req, size_t len, const char *name,
                             char *out, size_t cap)
{
    size_t name_len = strlen(name);
    const char *p = req;
    const char *end = req + len;
    while (p < end) {
        const char *line_end = memchr(p, '\n', (size_t)(end - p));
        if (!line_end) line_end = end;
        if ((size_t)(line_end - p) > name_len &&
            strncasecmp(p, name, name_len) == 0 && p[name_len] == ':') {
            const char *v = p + name_len + 1;
            while (v < line_end && (*v == ' ' || *v == '\t')) v++;
            const char *ve = line_end;
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t'))
                ve--;
            size_t n = (size_t)(ve - v);
            if (n >= cap) n = cap ? cap - 1 : 0;
            if (cap) {
                memcpy(out, v, n);
                out[n] = '\0';
            }
            return 1;
        }
        if (line_end == end) break;
        p = line_end + 1;
    }
    return 0;
}

static int send_http_file(NetServerImpl *s, Conn *c, const char *path,
                          const char *ctype, const char *req, size_t req_len)
{
    char full[256];
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        snprintf(full, sizeof full, "monopoly/%s", path);
        fp = fopen(full, "rb");
    }
    if (!fp) return 0;

    struct stat st;
    if (fstat(fileno(fp), &st) != 0) { fclose(fp); return 0; }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
    long fsz = ftell(fp);
    if (fsz < 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return 0; }
    size_t blen = (size_t)fsz;

    char etag[80];
    snprintf(etag, sizeof etag, "\"%llx-%llx-%llx\"",
             (unsigned long long)st.st_size,
             (unsigned long long)st.st_mtim.tv_sec,
             (unsigned long long)st.st_mtim.tv_nsec);
    struct tm tmv;
    char lmod[64] = "";
    if (gmtime_r(&st.st_mtime, &tmv))
        strftime(lmod, sizeof lmod, "%a, %d %b %Y %H:%M:%S GMT", &tmv);

    int not_modified = 0;
    char hval[256];
    if (req && req_len &&
        http_header_value(req, req_len, "If-None-Match", hval, sizeof hval)) {
        if (strstr(hval, etag)) not_modified = 1;
    } else if (req && req_len &&
               http_header_value(req, req_len, "If-Modified-Since",
                                 hval, sizeof hval)) {
        if (lmod[0] && strcmp(hval, lmod) == 0) not_modified = 1;
    }

    if (not_modified) {
        char hdr[512];
        int hlen = snprintf(hdr, sizeof hdr,
                            "HTTP/1.1 304 Not Modified\r\n"
                            "ETag: %s\r\n"
                            "Last-Modified: %s\r\n"
                            "Cache-Control: no-cache\r\n"
                            "Connection: close\r\n\r\n",
                            etag, lmod);
        if (hlen <= 0 || !out_reserve(s, c, (size_t)hlen)) {
            fclose(fp);
            return -1;
        }
        memcpy(c->out + c->out_len, hdr, (size_t)hlen);
        c->out_len += (size_t)hlen;
        fclose(fp);
        c->state = CS_CLOSING;
        flush_out(s, c);
        return 1;
    }

    char hdr[512];
    int hlen = snprintf(hdr, sizeof hdr,
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-cache\r\n"
                        "ETag: %s\r\n"
                        "Last-Modified: %s\r\n"
                        "Connection: close\r\n\r\n",
                        ctype, blen, etag, lmod);
    if (hlen <= 0 || !out_reserve(s, c, (size_t)hlen + blen)) {
        fclose(fp);
        return -1;
    }
    memcpy(c->out + c->out_len, hdr, (size_t)hlen);
    c->out_len += (size_t)hlen;
    if (blen > 0) {
        size_t got = fread(c->out + c->out_len, 1, blen, fp);
        if (got != blen) {
            c->out_len -= (size_t)hlen;
            fclose(fp);
            return 0;
        }
        c->out_len += blen;
    }
    fclose(fp);
    c->state = CS_CLOSING;
    flush_out(s, c);
    return 1;
}

static void send_http_404(NetServerImpl *s, Conn *c)
{
    static const char msg[] = "Not Found";
    char hdr[160];
    int hlen = snprintf(hdr, sizeof hdr,
                        "HTTP/1.1 404 Not Found\r\n"
                        "Content-Type: text/plain\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        sizeof(msg) - 1);
    if (hlen > 0 && out_reserve(s, c, (size_t)hlen + sizeof(msg) - 1)) {
        memcpy(c->out + c->out_len, hdr, (size_t)hlen);
        c->out_len += (size_t)hlen;
        memcpy(c->out + c->out_len, msg, sizeof(msg) - 1);
        c->out_len += sizeof(msg) - 1;
    }
    c->state = CS_CLOSING;
    flush_out(s, c);
}

static void handle_http_get(NetServerImpl *s, Conn *c, const char *url,
                            const char *req, size_t req_len)
{
    static const struct {
        const char *url;
        const char *file;
        const char *ctype;
    } routes[] = {
        { "/",           "web/index.html", "text/html; charset=utf-8" },
        { "/index.html", "web/index.html", "text/html; charset=utf-8" },
        { "/mono.js",    "web/mono.js",    "application/javascript; charset=utf-8" },
        { "/mono.wasm",  "web/mono.wasm",  "application/wasm" },
        { "/mono.data",  "web/mono.data",  "application/octet-stream" },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        if (strcmp(url, routes[i].url) == 0) {
            int r = send_http_file(s, c, routes[i].file, routes[i].ctype,
                                   req, req_len);
            if (r > 0) return;
            if (r < 0) { drop_conn(s, c, 1); return; }
            break;
        }
    }
    send_http_404(s, c);
}

static void feed_ws_handshake(NetServerImpl *s, Conn *c)
{
    if (unread(c) >= 4) {
        const uint8_t *p = unread_ptr(c);
        size_t n = unread(c);
        size_t start_i = c->hdr_scan >= 3 ? c->hdr_scan - 3 : 0;
        for (size_t i = start_i; i + 4 <= n; i++)
            if (p[i] == '\r' && p[i+1] == '\n' && p[i+2] == '\r' && p[i+3] == '\n') {
                char accept[29];
                if (!ws_accept_key((const char *)p, i + 4, accept)) {
                    // Plain browser GET (no Sec-WebSocket-Key): serve the
                    // static web client. Extract the URL before consume():
                    // flush_out may close the connection synchronously.
                    if (n >= 4 && memcmp(p, "GET ", 4) == 0) {
                        char url[128];
                        const char *start = (const char *)p + 4;
                        const char *end = (const char *)p + i + 4;
                        size_t ulen = 0;
                        while (start + ulen < end && ulen + 1 < sizeof url &&
                               start[ulen] != ' ' && start[ulen] != '\r' &&
                               start[ulen] != '\n' && start[ulen] != '?') {
                            url[ulen] = start[ulen];
                            ulen++;
                        }
                        url[ulen] = '\0';
                        consume(c, i + 4);
                        handle_http_get(s, c, url, (const char *)p, i + 4);
                        return;
                    }
                    drop_conn(s, c, 1);
                    return;
                }
                char resp[256];
                int rn = ws_handshake_response(accept, resp, sizeof resp);
                if (rn <= 0 || !out_reserve(s, c, (size_t)rn)) {
                    drop_conn(s, c, 1);
                    return;
                }
                memcpy(c->out + c->out_len, resp, (size_t)rn);
                c->out_len += (size_t)rn;
                consume(c, i + 4);

                ws_parser_init(&c->ws);
                c->ws.mem_used = &s->mem_bytes;
                c->ws.mem_limit = MAX_TOTAL_BUF;
                c->state = CS_WS_OPEN;
                c->opened = 1;
                // note: c->ws was initialized; parser reinit is safe here
                uint32_t id = c->id;
                if (s->cbs.on_open) s->cbs.on_open(s->cbs.ctx, id);
                c = find_conn(s, id);
                if (!c) return;                     // on_open dropped us
                flush_out(s, c);
                c = find_conn(s, id);
                if (!c) return;                     // flush dropped us
                if (unread(c)) feed_ws_open(s, c);
                return;
            }
        c->hdr_scan = n;
    }
    if (unread(c) > 16384) drop_conn(s, c, 1);   // header flood
}

static void conn_readable(NetServerImpl *s, Conn *c)
{
    uint8_t tmp[16384];
    ssize_t n = recv(c->fd, tmp, sizeof tmp, 0);
    if (n == 0) { drop_conn(s, c, 1); return; }
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        drop_conn(s, c, 1);
        return;
    }
    c->last_activity_ms = server_now_ms();
    if (!reserve(s, c, (size_t)n)) { drop_conn(s, c, 1); return; }
    memcpy(c->base + c->end, tmp, (size_t)n);
    c->end += (size_t)n;

    switch (c->state) {
    case CS_DETECTING:    feed_ws_detect(s, c); break;
    case CS_WS_HANDSHAKE: feed_ws_handshake(s, c); break;
    case CS_WS_OPEN:      feed_ws_open(s, c); break;
    case CS_TCP_OPEN:     feed_tcp(s, c); break;
    default: break;       // closing: ignore
    }
}

// --- listener ---------------------------------------------------------------

static void accept_new(NetServerImpl *s)
{
    for (;;) {
        int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (errno == EINTR) continue;
            return;
        }
        if (s->n_conns >= MAX_CONNS) { close(fd); continue; }
        if (set_nonblock(fd) < 0) { close(fd); continue; }

        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

        Conn *c = calloc(1, sizeof *c);
        if (!c) { close(fd); continue; }
        do { s->next_id++; } while (s->next_id == 0 || s->next_id == UINT32_MAX);
        c->id = s->next_id;
        c->fd = fd;
        c->state = CS_DETECTING;
        c->in_header = 1;
        c->srv = (NetServer *)s;
        c->created_ms = server_now_ms();
        c->last_activity_ms = c->created_ms;

        if (s->n_conns == s->cap_conns) {
            int cap = s->cap_conns ? s->cap_conns * 2 : 32;
            Conn **p = realloc(s->conns, (size_t)cap * sizeof *p);
            if (!p) { free(c); close(fd); continue; }
            s->conns = p;
            s->cap_conns = cap;
        }
        if (!ht_insert(s, c)) { free(c); close(fd); continue; }
        c->slot = s->n_conns;
        s->conns[s->n_conns++] = c;
        net_loop_add(s->loop, fd, NET_READ, c);
    }
}

// --- public -----------------------------------------------------------------

NetServer *net_server_create(const char *bind_addr, uint16_t port,
                             const ServerCallbacks *cbs, MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (!cbs) { if (err) *err = MONO_EINVAL; return NULL; }

    NetServerImpl *s = calloc(1, sizeof *s);
    if (!s) { if (err) *err = MONO_ENOMEM; return NULL; }
    s->cbs = *cbs;

    s->loop = net_loop_create(err);
    if (!s->loop) { free(s); return NULL; }

    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    int v6only = 0;
    if (fd >= 0) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof v6only);
    } else {
        fd = socket(AF_INET, SOCK_STREAM, 0);
    }
    if (fd < 0) {
        net_loop_destroy(s->loop);
        free(s);
        if (err) *err = MONO_EIO;
        return NULL;
    }

    char bind_lit[128];
    const char *bind_str = bind_addr;
    if (bind_str && bind_str[0] == '[') {
        size_t n = strlen(bind_str);
        if (n > 2 && bind_str[n - 1] == ']' && n - 2 < sizeof bind_lit) {
            memcpy(bind_lit, bind_str + 1, n - 2);
            bind_lit[n - 2] = '\0';
            bind_str = bind_lit;
        }
    }

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    if (bind_str && !strchr(bind_str, ':')) {
        // IPv4 literal: force a v4 socket
        close(fd);
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            net_loop_destroy(s->loop);
            free(s);
            if (err) *err = MONO_EIO;
            return NULL;
        }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    }

    if (bind_str) {
        struct sockaddr_in6 a6;
        struct sockaddr_in  a4;
        if (strchr(bind_str, ':')) {
            memset(&a6, 0, sizeof a6);
            a6.sin6_family = AF_INET6;
            a6.sin6_port = htons(port);
            if (inet_pton(AF_INET6, bind_str, &a6.sin6_addr) != 1) {
                close(fd); net_loop_destroy(s->loop); free(s);
                if (err) *err = MONO_EINVAL;
                return NULL;
            }
            if (bind(fd, (struct sockaddr *)&a6, sizeof a6) < 0) goto bindfail;
        } else {
            memset(&a4, 0, sizeof a4);
            a4.sin_family = AF_INET;
            a4.sin_port = htons(port);
            if (inet_pton(AF_INET, bind_str, &a4.sin_addr) != 1) {
                close(fd); net_loop_destroy(s->loop); free(s);
                if (err) *err = MONO_EINVAL;
                return NULL;
            }
            if (bind(fd, (struct sockaddr *)&a4, sizeof a4) < 0) goto bindfail;
        }
    } else {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_any;
        a6.sin6_port = htons(port);
        if (bind(fd, (struct sockaddr *)&a6, sizeof a6) < 0) {
            // some environments cannot do dual-stack; fall back to v4
            close(fd);
            fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                net_loop_destroy(s->loop);
                free(s);
                if (err) *err = MONO_EIO;
                return NULL;
            }
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            struct sockaddr_in a4;
            memset(&a4, 0, sizeof a4);
            a4.sin_family = AF_INET;
            a4.sin_addr.s_addr = htonl(INADDR_ANY);
            a4.sin_port = htons(port);
            if (bind(fd, (struct sockaddr *)&a4, sizeof a4) < 0) goto bindfail;
        }
    }

    if (listen(fd, 128) < 0) goto bindfail;
    if (set_nonblock(fd) < 0) goto bindfail;

    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    if (getsockname(fd, (struct sockaddr *)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET6)
            s->port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
        else
            s->port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
    } else {
        s->port = port;
    }

    s->listen_fd = fd;
    net_loop_add(s->loop, fd, NET_READ, s);
    return (NetServer *)s;

bindfail:
    close(fd);
    net_loop_destroy(s->loop);
    free(s);
    if (err) *err = MONO_EIO;
    return NULL;
}

void net_server_destroy(NetServer *srv)
{
    NetServerImpl *s = (NetServerImpl *)srv;
    if (!s) return;
    while (s->n_conns) drop_conn(s, s->conns[0], 0);
    if (s->listen_fd >= 0) {
        net_loop_del(s->loop, s->listen_fd);
        close(s->listen_fd);
    }
    net_loop_destroy(s->loop);
    free(s->conns);
    free(s->ht);
    free(s->ptr_ht);
    free(s);
}

int net_server_poll(NetServer *s, int timeout_ms)
{
    NetServerImpl *srv = (NetServerImpl *)s;
    if (!srv) return -1;

    NetEvent evs[64];
    int n = net_loop_wait(srv->loop, evs, 64, timeout_ms);
    if (n < 0) return -1;

    uint64_t now = server_now_ms();
    if (now >= srv->next_sweep_ms) {
        srv->next_sweep_ms = now + SWEEP_INTERVAL_MS;
        for (int i = srv->n_conns - 1; i >= 0; i--) {
            Conn *c = srv->conns[i];
            int handshaking = (c->state == CS_DETECTING ||
                               c->state == CS_WS_HANDSHAKE);
            if (handshaking && now > c->created_ms &&
                now - c->created_ms > HANDSHAKE_TIMEOUT_MS) {
                drop_conn(srv, c, 1);
            } else if (!handshaking && now > c->last_activity_ms &&
                       now - c->last_activity_ms > IDLE_TIMEOUT_MS) {
                drop_conn(srv, c, 1);
            }
        }
    }

    for (int i = 0; i < n; i++) {
        if (evs[i].udata == srv) {
            accept_new(srv);
        } else {
            Conn *c = evs[i].udata;
            // stale events after a drop are filtered by pointer membership
            if (!conn_alive(srv, c) || c->fd != evs[i].fd) continue;
            if (evs[i].events & NET_READ) conn_readable(srv, c);
            if (!conn_alive(srv, c)) continue;
            if (c->fd == evs[i].fd &&
                (evs[i].events & (NET_WRITE | NET_ERR)) &&
                (c->out_sent < c->out_len || evs[i].events & NET_ERR))
                flush_out(srv, c);
        }
    }
    return n;
}

const char *net_server_backend(const NetServer *s)
{
    NetServerImpl *srv = (NetServerImpl *)s;
    return srv ? net_loop_backend(srv->loop) : "none";
}

uint16_t net_server_port(const NetServer *s)
{
    NetServerImpl *srv = (NetServerImpl *)s;
    return srv ? srv->port : 0;
}

int net_server_conn_count(const NetServer *s)
{
    NetServerImpl *srv = (NetServerImpl *)s;
    return srv ? srv->n_conns : 0;
}

int net_server_conn_out_pending(NetServer *srv, uint32_t conn)
{
    NetServerImpl *s = (NetServerImpl *)srv;
    if (!s) return 0;
    Conn *c = find_conn(s, conn);
    return (c && c->out_sent < c->out_len) ? 1 : 0;
}
