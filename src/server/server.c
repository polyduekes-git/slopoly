#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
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

    uint8_t   *base;
    size_t     cap;
    size_t     start, end;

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

typedef struct NetServer {
    NetLoop         *loop;
    int              listen_fd;
    uint16_t         port;
    ServerCallbacks  cbs;
    Conn           **conns;
    int              n_conns, cap_conns;
    uint32_t         next_id;
} NetServerImpl;

#define MAX_CONNS   4096
#define MAX_MSG     (8u * 1024u * 1024u)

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

// Makes room for `need` more bytes. Returns 0 on OOM.
static int reserve(Conn *c, size_t need)
{
    if (c->end + need <= c->cap) return 1;
    if (c->start > c->cap / 2) {
        compact(c);
        if (c->end + need <= c->cap) return 1;
    }
    size_t cap = c->cap ? c->cap : 8192;
    while (cap < c->end + need) cap *= 2;
    if (cap > MAX_MSG + 65536) return 0;    // hostile read flood
    uint8_t *p = realloc(c->base, cap);
    if (!p) return 0;
    c->base = p;
    c->cap = cap;
    return 1;
}

static void consume(Conn *c, size_t n)
{
    c->start += n;
    if (c->start == c->end) c->start = c->end = 0;
}

// --- lookup / teardown ------------------------------------------------------

static Conn *find_conn(NetServerImpl *s, uint32_t id)
{
    for (int i = 0; i < s->n_conns; i++)
        if (s->conns[i]->id == id) return s->conns[i];
    return NULL;
}

static void drop_conn(NetServerImpl *s, Conn *c, int notify)
{
    for (int i = 0; i < s->n_conns; i++)
        if (s->conns[i] == c) {
            s->conns[i] = s->conns[s->n_conns - 1];
            s->n_conns--;
            break;
        }
    net_loop_del(s->loop, c->fd);
    close(c->fd);
    ws_parser_free(&c->ws);
    if (notify && c->opened && s->cbs.on_close)
        s->cbs.on_close(s->cbs.ctx, c->id);
    free(c->base);
    free(c->out);
    free(c);
}

// --- output -----------------------------------------------------------------

static int out_reserve(Conn *c, size_t need)
{
    if (c->out_len + need <= c->out_cap) return 1;
    size_t cap = c->out_cap ? c->out_cap : 4096;
    while (cap < c->out_len + need) cap *= 2;
    uint8_t *p = realloc(c->out, cap);
    if (!p) return 0;
    c->out = p;
    c->out_cap = cap;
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
    if (!out_reserve(c, flen)) { drop_conn(s, c, 1); return; }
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
        if (!out_reserve(c, 4 + len)) { drop_conn(s, c, 1); return; }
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
        if (out_reserve(c, flen)) {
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
            memcpy(c->hdr + c->hdr_got, unread_ptr(c), take);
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
        deliver(s, c, unread_ptr(c), c->msg_need);
        consume(c, c->msg_need);
        c->in_header = 1;
        if (!find_conn(s, c->id)) return;   // a message handler dropped us
        c = find_conn(s, c->id);
    }
}

// WebSocket parser callback
static void ws_msg(void *ctx, uint8_t opcode, const uint8_t *data, size_t len)
{
    Conn *c = ctx;
    NetServerImpl *s = (NetServerImpl *)c->srv;

    switch (opcode) {
    case WS_OPCODE_BINARY:
    case WS_OPCODE_TEXT:
        deliver(s, c, data, len);
        break;
    case WS_OPCODE_PING: {
        size_t flen = ws_frame_header_len(len) + len;
        if (flen <= 256 && out_reserve(c, flen)) {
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
}

static void feed_ws_open(NetServerImpl *s, Conn *c)
{
    int used = ws_parser_feed(&c->ws, unread_ptr(c), unread(c), ws_msg, c);
    if (used < 0) {
        drop_conn(s, c, 1);
        return;
    }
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

static int send_http_file(NetServerImpl *s, Conn *c, const char *path,
                          const char *ctype)
{
    char full[256];
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        snprintf(full, sizeof full, "monopoly/%s", path);
        fp = fopen(full, "rb");
    }
    if (!fp) return 0;

    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
    long fsz = ftell(fp);
    if (fsz < 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return 0; }
    size_t blen = (size_t)fsz;

    char hdr[256];
    int hlen = snprintf(hdr, sizeof hdr,
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-cache\r\n"
                        "Connection: close\r\n\r\n",
                        ctype, blen);
    if (hlen <= 0 || !out_reserve(c, (size_t)hlen + blen)) {
        fclose(fp);
        return 0;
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
    if (hlen > 0 && out_reserve(c, (size_t)hlen + sizeof(msg) - 1)) {
        memcpy(c->out + c->out_len, hdr, (size_t)hlen);
        c->out_len += (size_t)hlen;
        memcpy(c->out + c->out_len, msg, sizeof(msg) - 1);
        c->out_len += sizeof(msg) - 1;
    }
    c->state = CS_CLOSING;
    flush_out(s, c);
}

static void handle_http_get(NetServerImpl *s, Conn *c, const char *url)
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
            if (send_http_file(s, c, routes[i].file, routes[i].ctype))
                return;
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
        for (size_t i = 0; i + 4 <= n; i++)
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
                        handle_http_get(s, c, url);
                        return;
                    }
                    drop_conn(s, c, 1);
                    return;
                }
                char resp[256];
                int rn = ws_handshake_response(accept, resp, sizeof resp);
                if (rn <= 0 || !out_reserve(c, (size_t)rn)) {
                    drop_conn(s, c, 1);
                    return;
                }
                memcpy(c->out + c->out_len, resp, (size_t)rn);
                c->out_len += (size_t)rn;
                consume(c, i + 4);

                ws_parser_init(&c->ws);
                c->state = CS_WS_OPEN;
                c->opened = 1;
                // note: c->ws was initialized; parser reinit is safe here
                if (s->cbs.on_open) s->cbs.on_open(s->cbs.ctx, c->id);
                if (!find_conn(s, c->id)) return;   // on_open dropped us
                flush_out(s, c);
                if (!find_conn(s, c->id)) return;
                if (unread(c)) feed_ws_open(s, c);
                return;
            }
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
    if (!reserve(c, (size_t)n)) { drop_conn(s, c, 1); return; }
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
        c->id = ++s->next_id;
        c->fd = fd;
        c->state = CS_DETECTING;
        c->in_header = 1;
        c->srv = (NetServer *)s;

        if (s->n_conns == s->cap_conns) {
            int cap = s->cap_conns ? s->cap_conns * 2 : 32;
            Conn **p = realloc(s->conns, (size_t)cap * sizeof *p);
            if (!p) { free(c); close(fd); continue; }
            s->conns = p;
            s->cap_conns = cap;
        }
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

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    if (bind_addr && !strchr(bind_addr, ':')) {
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

    if (bind_addr) {
        struct sockaddr_in6 a6;
        struct sockaddr_in  a4;
        if (strchr(bind_addr, ':')) {
            memset(&a6, 0, sizeof a6);
            a6.sin6_family = AF_INET6;
            a6.sin6_port = htons(port);
            if (inet_pton(AF_INET6, bind_addr, &a6.sin6_addr) != 1) {
                close(fd); net_loop_destroy(s->loop); free(s);
                if (err) *err = MONO_EINVAL;
                return NULL;
            }
            if (bind(fd, (struct sockaddr *)&a6, sizeof a6) < 0) goto bindfail;
        } else {
            memset(&a4, 0, sizeof a4);
            a4.sin_family = AF_INET;
            a4.sin_port = htons(port);
            if (inet_pton(AF_INET, bind_addr, &a4.sin_addr) != 1) {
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
    free(s);
}

int net_server_poll(NetServer *s, int timeout_ms)
{
    NetServerImpl *srv = (NetServerImpl *)s;
    if (!srv) return -1;

    NetEvent evs[64];
    int n = net_loop_wait(srv->loop, evs, 64, timeout_ms);
    if (n < 0) return -1;

    for (int i = 0; i < n; i++) {
        if (evs[i].udata == srv) {
            accept_new(srv);
        } else {
            Conn *c = evs[i].udata;
            // stale events after a drop are filtered by the id lookup
            if (!find_conn(srv, c->id) || c->fd != evs[i].fd) continue;
            if (evs[i].events & NET_READ) conn_readable(srv, c);
            if (find_conn(srv, c->id) && c->fd == evs[i].fd &&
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
