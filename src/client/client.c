#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "client.h"

#define MAX_MSG (8u * 1024u * 1024u)

static int parse_host_port(const char *host_port, char *host, size_t hcap,
                           uint16_t *port)
{
    const char *s = host_port;
    if (strncmp(s, "ws://", 5) == 0) s += 5;
    else if (strncmp(s, "wss://", 6) == 0) s += 6;
    else if (strncmp(s, "http://", 7) == 0) s += 7;
    else if (strncmp(s, "https://", 8) == 0) s += 8;

    char hp[256];
    size_t j = 0;
    for (const char *p = s; *p && *p != '/' && *p != '?' && *p != '#' &&
         j + 1 < sizeof hp; p++)
        hp[j++] = *p;
    hp[j] = '\0';

    const char *colon = strrchr(hp, ':');
    if (hp[0] == '[') {
        // [v6]:port
        const char *close = strchr(hp, ']');
        if (!close) return -1;
        size_t hlen = (size_t)(close - hp - 1);
        if (hlen + 1 > hcap) return -1;
        memcpy(host, hp + 1, hlen);
        host[hlen] = 0;
        if (close[1] == ':') *port = (uint16_t)strtol(close + 2, NULL, 10);
        else if (close[1] == 0) *port = 7777;
        else return -1;
        return 0;
    }
    if (colon && colon == strchr(hp, ':')) {
        // exactly one colon => host:port (a v6 literal has several)
        size_t hlen = (size_t)(colon - hp);
        if (hlen + 1 > hcap) return -1;
        memcpy(host, hp, hlen);
        host[hlen] = 0;
        *port = (uint16_t)strtol(colon + 1, NULL, 10);
        return 0;
    }
    // bare host or v6 literal: default port
    if (strlen(hp) + 1 > hcap) return -1;
    strcpy(host, hp);
    *port = 7777;
    return 0;
}

#if defined(PLATFORM_WEB)

#include <emscripten/emscripten.h>
#include <emscripten/websocket.h>

struct NetClient {
    EMSCRIPTEN_WEBSOCKET_T ws;
    NetClientState         state;
    ClientCallbacks        cbs;
};

static EM_BOOL ws_on_open(int eventType, const EmscriptenWebSocketOpenEvent *e,
                          void *userData)
{
    (void)eventType; (void)e;
    NetClient *c = userData;
    c->state = NC_CONNECTED;
    return EM_TRUE;
}

static EM_BOOL ws_on_message(int eventType, const EmscriptenWebSocketMessageEvent *e,
                             void *userData)
{
    (void)eventType;
    NetClient *c = userData;
    if (e->numBytes > 0 && c->cbs.on_message)
        c->cbs.on_message(c->cbs.ctx, e->data, (size_t)e->numBytes);
    return EM_TRUE;
}

static EM_BOOL ws_on_error(int eventType, const EmscriptenWebSocketErrorEvent *e,
                           void *userData)
{
    (void)eventType; (void)e;
    NetClient *c = userData;
    if (c->state != NC_CLOSED && c->state != NC_FAILED) {
        c->state = NC_FAILED;
        if (c->cbs.on_disconnect) c->cbs.on_disconnect(c->cbs.ctx);
    }
    return EM_TRUE;
}

static EM_BOOL ws_on_close(int eventType, const EmscriptenWebSocketCloseEvent *e,
                           void *userData)
{
    (void)eventType; (void)e;
    NetClient *c = userData;
    if (c->state != NC_CLOSED) {
        c->state = NC_CLOSED;
        if (c->cbs.on_disconnect) c->cbs.on_disconnect(c->cbs.ctx);
    }
    return EM_TRUE;
}

NetClient *net_client_connect(const char *host_port, const ClientCallbacks *cbs,
                              MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (!host_port || !cbs || !emscripten_websocket_is_supported()) {
        if (err) *err = MONO_ENOTSUP;
        return NULL;
    }

    char url[320];
    if (strncmp(host_port, "ws://", 5) == 0 || strncmp(host_port, "wss://", 6) == 0) {
        snprintf(url, sizeof url, "%s", host_port);
    } else if (strncmp(host_port, "https://", 8) == 0) {
        snprintf(url, sizeof url, "wss://%s", host_port + 8);
    } else if (strncmp(host_port, "http://", 7) == 0) {
        snprintf(url, sizeof url, "ws://%s", host_port + 7);
    } else {
        char host[256];
        uint16_t port;
        if (parse_host_port(host_port, host, sizeof host, &port) != 0) {
            if (err) *err = MONO_EINVAL;
            return NULL;
        }
        int is_https = emscripten_run_script_int("location.protocol === 'https:' ? 1 : 0");
        char host_part[300];
        if (strchr(host, ':'))
            snprintf(host_part, sizeof host_part, "[%s]", host);
        else
            mono_str_copy(host_part, sizeof host_part, host);
        if (is_https && strchr(host_port, ':') == NULL) {
            snprintf(url, sizeof url, "wss://%s/ws", host_part);
        } else {
            snprintf(url, sizeof url, "%s://%s:%u",
                     is_https ? "wss" : "ws", host_part, (unsigned)port);
        }
    }

    NetClient *c = calloc(1, sizeof *c);
    if (!c) {
        if (err) *err = MONO_ENOMEM;
        return NULL;
    }
    c->cbs = *cbs;
    c->state = NC_CONNECTING;

    EmscriptenWebSocketCreateAttributes attr = {
        .url = url,
        .protocols = NULL,
        .createOnMainThread = EM_TRUE,
    };
    c->ws = emscripten_websocket_new(&attr);
    if (c->ws <= 0) {
        free(c);
        if (err) *err = MONO_EIO;
        return NULL;
    }

    emscripten_websocket_set_onopen_callback(c->ws, c, ws_on_open);
    emscripten_websocket_set_onmessage_callback(c->ws, c, ws_on_message);
    emscripten_websocket_set_onerror_callback(c->ws, c, ws_on_error);
    emscripten_websocket_set_onclose_callback(c->ws, c, ws_on_close);
    return c;
}

MonoStatus net_client_poll(NetClient *c)
{
    if (!c) return MONO_EINVAL;
    return (c->state == NC_CLOSED || c->state == NC_FAILED) ? MONO_EIO : MONO_OK;
}

MonoStatus net_client_send(NetClient *c, const void *data, size_t len)
{
    if (!c || !data) return MONO_EINVAL;
    if (c->state != NC_CONNECTED) return MONO_EIO;
    if (len > MAX_MSG) return MONO_ELIMIT;
    EMSCRIPTEN_RESULT rc = emscripten_websocket_send_binary(c->ws, (void *)data, (uint32_t)len);
    return (rc == EMSCRIPTEN_RESULT_SUCCESS) ? MONO_OK : MONO_EIO;
}

void net_client_close(NetClient *c)
{
    if (!c) return;
    if (c->ws > 0 && c->state != NC_CLOSED) {
        emscripten_websocket_close(c->ws, 1000, "closed");
    }
    c->state = NC_CLOSED;
}

void net_client_destroy(NetClient *c)
{
    if (!c) return;
    if (c->ws > 0) {
        emscripten_websocket_close(c->ws, 1000, "destroy");
        emscripten_websocket_delete(c->ws);
    }
    free(c);
}

NetClientState net_client_state(const NetClient *c)
{
    return c ? c->state : NC_CLOSED;
}

#else

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

struct NetClient {
    int              fd;
    NetClientState   state;
    ClientCallbacks   cbs;

    // read side: [start,end) inside base[0..cap)
    uint8_t         *base;
    size_t           cap, start, end;
    uint8_t          hdr[4];
    size_t           hdr_got;
    size_t           msg_need;
    int              in_header;

    // write side
    uint8_t         *out;
    size_t           out_len, out_cap, out_sent;
};

static int set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static size_t unread(const NetClient *c) { return c->end - c->start; }
static const uint8_t *unread_ptr(const NetClient *c) { return c->base + c->start; }

static void consume(NetClient *c, size_t n)
{
    c->start += n;
    if (c->start == c->end) c->start = c->end = 0;
}

static int reserve(NetClient *c, size_t need)
{
    if (c->end + need <= c->cap) return 1;
    if (c->start > c->cap / 2) {
        memmove(c->base, c->base + c->start, unread(c));
        c->end -= c->start;
        c->start = 0;
        if (c->end + need <= c->cap) return 1;
    }
    size_t cap = c->cap ? c->cap : 8192;
    while (cap < c->end + need) cap *= 2;
    if (cap > MAX_MSG + 65536) return 0;
    uint8_t *p = realloc(c->base, cap);
    if (!p) return 0;
    c->base = p;
    c->cap = cap;
    return 1;
}

// --- framing ----------------------------------------------------------------

static void deliver_message(NetClient *c, const uint8_t *data, size_t len)
{
    if (c->cbs.on_message) c->cbs.on_message(c->cbs.ctx, data, len);
}

static void fail(NetClient *c)
{
    if (c->state == NC_CLOSED || c->state == NC_FAILED) return;
    c->state = NC_CLOSED;
    if (c->cbs.on_disconnect) c->cbs.on_disconnect(c->cbs.ctx);
}

static void feed(NetClient *c)
{
    if (unread(c) == 0) return;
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
            if (c->msg_need > MAX_MSG) { fail(c); return; }
            if (c->msg_need == 0) { c->in_header = 1; continue; }
        }
        if (unread(c) < c->msg_need) return;
        deliver_message(c, unread_ptr(c), c->msg_need);
        consume(c, c->msg_need);
        c->in_header = 1;
    }
}

// --- connect ----------------------------------------------------------------

NetClient *net_client_connect(const char *host_port, const ClientCallbacks *cbs,
                              MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (!host_port || !cbs) {
        if (err) *err = MONO_EINVAL;
        return NULL;
    }

    char host[256];
    uint16_t port;
    if (parse_host_port(host_port, host, sizeof host, &port) != 0) {
        if (err) *err = MONO_EINVAL;
        return NULL;
    }

    struct addrinfo hints = { 0 };
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        if (err) *err = MONO_EIO;
        return NULL;
    }

    NetClient *c = calloc(1, sizeof *c);
    if (!c) {
        freeaddrinfo(res);
        if (err) *err = MONO_ENOMEM;
        return NULL;
    }
    c->cbs = *cbs;
    c->in_header = 1;
    c->fd = -1;

    // use the first address; try each in turn until connect() starts
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;

        // embed the port
        if (ai->ai_family == AF_INET6)
            ((struct sockaddr_in6 *)ai->ai_addr)->sin6_port = htons(port);
        else
            ((struct sockaddr_in *)ai->ai_addr)->sin_port = htons(port);

        if (set_nonblock(fd) < 0) { close(fd); continue; }
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            c->fd = fd;
            c->state = NC_CONNECTED;
            break;
        }
        if (rc < 0 && (errno == EINPROGRESS || errno == EWOULDBLOCK)) {
            c->fd = fd;
            c->state = NC_CONNECTING;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);

    if (c->fd < 0) {
        free(c);
        if (err) *err = MONO_EIO;
        return NULL;
    }
    return c;
}

// --- poll / send ------------------------------------------------------------

static int out_reserve(NetClient *c, size_t need)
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

static void flush_out(NetClient *c)
{
    while (c->out_sent < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_sent, c->out_len - c->out_sent, 0);
        if (n > 0) { c->out_sent += (size_t)n; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        fail(c);
        return;
    }
    c->out_sent = c->out_len = 0;
}

MonoStatus net_client_poll(NetClient *c)
{
    if (!c) return MONO_EINVAL;
    if (c->state == NC_CLOSED || c->state == NC_FAILED) return MONO_OK;

    if (c->state == NC_CONNECTING) {
        fd_set wf, ef;
        FD_ZERO(&wf);
        FD_ZERO(&ef);
        FD_SET(c->fd, &wf);
        FD_SET(c->fd, &ef);
        struct timeval tv = { 0, 0 };
        int rc = select(c->fd + 1, NULL, &wf, &ef, &tv);
        if (rc < 0) { fail(c); return MONO_EIO; }
        if (rc > 0 && FD_ISSET(c->fd, &wf)) {
            int soerr = 0;
            socklen_t len = sizeof soerr;
            getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
            if (soerr == 0) c->state = NC_CONNECTED;
            else { c->state = NC_FAILED; return MONO_EIO; }
        }
        if (rc > 0 && FD_ISSET(c->fd, &ef)) {
            c->state = NC_FAILED;
            return MONO_EIO;
        }
        return MONO_OK;
    }

    // flush any pending output first
    flush_out(c);
    if (c->state == NC_CLOSED) return MONO_EIO;

    // read whatever is ready; a closed socket shows as readable with 0 bytes
    for (;;) {
        uint8_t tmp[16384];
        ssize_t n = recv(c->fd, tmp, sizeof tmp, 0);
        if (n == 0) { fail(c); return MONO_EIO; }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            fail(c);
            return MONO_EIO;
        }
        if (!reserve(c, (size_t)n)) { fail(c); return MONO_ENOMEM; }
        memcpy(c->base + c->end, tmp, (size_t)n);
        c->end += (size_t)n;
    }
    feed(c);
    return MONO_OK;
}

MonoStatus net_client_send(NetClient *c, const void *data, size_t len)
{
    if (!c || !data) return MONO_EINVAL;
    if (c->state != NC_CONNECTED) return MONO_EIO;
    if (len > MAX_MSG) return MONO_ELIMIT;
    if (!out_reserve(c, 4 + len)) return MONO_ENOMEM;
    uint8_t *o = c->out + c->out_len;
    o[0] = (uint8_t)len;
    o[1] = (uint8_t)(len >> 8);
    o[2] = (uint8_t)(len >> 16);
    o[3] = (uint8_t)(len >> 24);
    if (len) memcpy(o + 4, data, len);
    c->out_len += 4 + len;
    flush_out(c);
    return (c->state == NC_CLOSED) ? MONO_EIO : MONO_OK;
}

void net_client_close(NetClient *c)
{
    if (!c) return;
    if (c->state == NC_CONNECTED) flush_out(c);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->state = NC_CLOSED;
}

void net_client_destroy(NetClient *c)
{
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    free(c->base);
    free(c->out);
    free(c);
}

NetClientState net_client_state(const NetClient *c)
{
    return c ? c->state : NC_CLOSED;
}

#endif  // PLATFORM_WEB
