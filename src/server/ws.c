#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ws.h"

// --- SHA-1 (FIPS 180-1), compact reference implementation -------------------

typedef struct {
    uint32_t h[5];
    uint64_t total;
    uint8_t  block[64];
    size_t   fill;
} Sha1;

static uint32_t rol32(uint32_t v, int n)
{
    return (v << n) | (v >> (32 - n));
}

static void sha1_block(Sha1 *s, const uint8_t *b)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16) |
               ((uint32_t)b[i*4+2] << 8) | b[i*4+3];
    for (int i = 16; i < 80; i++)
        w[i] = rol32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

    uint32_t a = s->h[0], bb = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (bb & c) | ((~bb) & d);      k = 0x5A827999u; }
        else if (i < 40) { f = bb ^ c ^ d;                  k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (bb & c) | (bb & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = bb ^ c ^ d;                  k = 0xCA62C1D6u; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(bb, 30); bb = a; a = t;
    }
    s->h[0] += a; s->h[1] += bb; s->h[2] += c; s->h[3] += d; s->h[4] += e;
}

static void sha1_init(Sha1 *s)
{
    s->h[0] = 0x67452301u; s->h[1] = 0xEFCDAB89u; s->h[2] = 0x98BADCFEu;
    s->h[3] = 0x10325476u; s->h[4] = 0xC3D2E1F0u;
    s->total = 0;
    s->fill = 0;
}

static void sha1_update(Sha1 *s, const void *data, size_t len)
{
    const uint8_t *p = data;
    s->total += len;
    while (len) {
        size_t take = 64 - s->fill;
        if (take > len) take = len;
        memcpy(s->block + s->fill, p, take);
        s->fill += take;
        p += take;
        len -= take;
        if (s->fill == 64) {
            sha1_block(s, s->block);
            s->fill = 0;
        }
    }
}

static void sha1_final(Sha1 *s, uint8_t out[20])
{
    uint64_t bits = s->total * 8;
    uint8_t pad = 0x80;
    sha1_update(s, &pad, 1);
    uint8_t zero = 0;
    while (s->fill != 56) sha1_update(s, &zero, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8*i));
    sha1_update(s, lenb, 8);
    for (int i = 0; i < 5; i++) {
        out[i*4]   = (uint8_t)(s->h[i] >> 24);
        out[i*4+1] = (uint8_t)(s->h[i] >> 16);
        out[i*4+2] = (uint8_t)(s->h[i] >> 8);
        out[i*4+3] = (uint8_t)s->h[i];
    }
}

// --- base64 -----------------------------------------------------------------

static const char B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t b64_encode(const uint8_t *in, size_t len, char *out)
{
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i+1] << 8;
        if (i + 2 < len) v |= in[i+2];
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? B64[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? B64[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

// --- handshake --------------------------------------------------------------

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

static int header_value(const char *req, size_t len, const char *name,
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
            while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            size_t n = (size_t)(ve - v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            return 1;
        }
        p = line_end + (line_end < end ? 1 : 0);
    }
    return 0;
}

int ws_accept_key(const char *request, size_t len, char accept_out[29])
{
    char key[128];
    if (!header_value(request, len, "Sec-WebSocket-Key", key, sizeof key))
        return 0;

    Sha1 s;
    sha1_init(&s);
    sha1_update(&s, key, strlen(key));
    sha1_update(&s, WS_GUID, strlen(WS_GUID));
    uint8_t digest[20];
    sha1_final(&s, digest);
    b64_encode(digest, 20, accept_out);
    return 1;
}

int ws_handshake_response(const char *accept, char *out, size_t cap)
{
    int n = snprintf(out, cap,
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n"
        "\r\n", accept);
    return (n < 0 || (size_t)n >= cap) ? -1 : n;
}

// --- framing ----------------------------------------------------------------

size_t ws_frame_header_len(size_t payload_len)
{
    if (payload_len < 126) return 2;
    if (payload_len <= 0xFFFF) return 4;
    return 10;
}

size_t ws_frame_encode(uint8_t opcode, const uint8_t *payload, size_t len,
                       uint8_t *out, size_t cap)
{
    if (!out) return 0;
    size_t hdr = ws_frame_header_len(len);
    if (hdr > cap || len > cap - hdr) return 0;
    if (len && !payload) return 0;
    out[0] = (uint8_t)(0x80 | opcode);     // FIN + opcode
    if (len < 126) {
        out[1] = (uint8_t)len;
    } else if (len <= 0xFFFF) {
        out[1] = 126;
        out[2] = (uint8_t)(len >> 8);
        out[3] = (uint8_t)len;
    } else {
        out[1] = 127;
        for (int i = 0; i < 8; i++) out[2+i] = (uint8_t)((uint64_t)len >> (56 - 8*i));
    }
    if (len) memcpy(out + hdr, payload, len);
    return hdr + len;
}

// --- parser -----------------------------------------------------------------

enum {
    WS_ST_HEADER = 0,
    WS_ST_EXT16,
    WS_ST_EXT64,
    WS_ST_MASK,
    WS_ST_PAYLOAD,
};

void ws_parser_init(WsParser *p)
{
    memset(p, 0, sizeof *p);
}

void ws_parser_free(WsParser *p)
{
    if (!p) return;
    if (p->mem_used && p->msg_cap) {
        if (*p->mem_used > p->msg_cap) *p->mem_used -= p->msg_cap;
        else *p->mem_used = 0;
    }
    free(p->msg);
    p->msg = NULL;
    p->msg_len = p->msg_cap = 0;
}

static int ws_append(WsParser *p, const uint8_t *data, size_t n)
{
    if (p->msg_len + n > WS_MAX_MESSAGE || p->msg_len + n > p->msg_cap) {
        if (p->msg_len + n > WS_MAX_MESSAGE) return -1;
        size_t cap = p->msg_cap ? p->msg_cap : 1024;
        while (cap < p->msg_len + n) cap *= 2;
        if (cap > WS_MAX_MESSAGE) cap = WS_MAX_MESSAGE;
        size_t delta = cap > p->msg_cap ? cap - p->msg_cap : 0;
        if (p->mem_used &&
            (delta > p->mem_limit || *p->mem_used > p->mem_limit - delta))
            return -1;
        uint8_t *m = realloc(p->msg, cap);
        if (!m) return -1;
        p->msg = m;
        if (p->mem_used) *p->mem_used += delta;
        p->msg_cap = cap;
    }
    memcpy(p->msg + p->msg_len, data, n);
    p->msg_len += n;
    return 0;
}

static int deliver(uint8_t opcode, const uint8_t *data, size_t len,
                   ws_msg_cb cb, void *ctx)
{
    if (!cb) return 1;
    return cb(ctx, opcode, data, len);
}

int ws_parser_feed(WsParser *p, const uint8_t *buf, size_t len,
                   ws_msg_cb cb, void *ctx)
{
    size_t off = 0;

    while (off < len) {
        if (p->error) return -1;

        switch (p->state) {
        case WS_ST_HEADER: {
            if (len - off < 2) {
                // need more bytes; stash nothing (caller keeps unread bytes)
                return (int)off;
            }
            uint8_t b0 = buf[off], b1 = buf[off + 1];
            off += 2;
            p->ctl_len = 0;
            p->fin = (b0 & 0x80) != 0;
            p->opcode = b0 & 0x0F;
            p->masked = (b1 & 0x80) != 0;
            uint64_t l = b1 & 0x7F;

            // clients must mask; control frames must be <=125 bytes
            if (!p->masked) { p->error = 1; return -1; }
            if ((p->opcode & 0x08) && (l > 125 || !p->fin)) {
                p->error = 1;
                return -1;
            }

            if (l == 126) p->state = WS_ST_EXT16;
            else if (l == 127) p->state = WS_ST_EXT64;
            else {
                p->payload_len = l;
                p->state = WS_ST_MASK;
            }
            break;
        }

        case WS_ST_EXT16: {
            if (len - off < 2) return (int)off;
            p->payload_len = ((uint64_t)buf[off] << 8) | buf[off + 1];
            off += 2;
            p->state = WS_ST_MASK;
            break;
        }

        case WS_ST_EXT64: {
            if (len - off < 8) return (int)off;
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) v = (v << 8) | buf[off + i];
            off += 8;
            if (v > WS_MAX_MESSAGE) { p->error = 1; return -1; }
            p->payload_len = v;
            p->state = WS_ST_MASK;
            break;
        }

        case WS_ST_MASK:
            if (len - off < 4) return (int)off;
            memcpy(p->mask, buf + off, 4);
            off += 4;
            p->got = 0;
            p->state = WS_ST_PAYLOAD;
            break;

        case WS_ST_PAYLOAD: {
            uint64_t need = p->payload_len - p->got;
            size_t avail = len - off;
            size_t take = (size_t)(need < avail ? need : avail);

            int is_ctl = (p->opcode & 0x08) != 0;
            if (take) {
                uint8_t tmp[256];
                const uint8_t *src = buf + off;
                size_t done = 0;
                while (done < take) {
                    size_t chunk = take - done;
                    if (chunk > sizeof tmp) chunk = sizeof tmp;
                    for (size_t i = 0; i < chunk; i++)
                        tmp[i] = src[done + i] ^ p->mask[(p->got + done + i) & 3];
                    if (is_ctl) {
                        if (p->ctl_len + chunk > sizeof p->ctl) {
                            p->error = 1;
                            return -1;
                        }
                        memcpy(p->ctl + p->ctl_len, tmp, chunk);
                        p->ctl_len += chunk;
                    } else if (ws_append(p, tmp, chunk) != 0) {
                        p->error = 1;
                        return -1;
                    }
                    done += chunk;
                }
                off += take;
                p->got += take;
            }

            if (p->got < p->payload_len) return (int)off;   // wait for more

            // complete frame
            if (is_ctl) {
                int cont = deliver(p->opcode, p->ctl, p->ctl_len, cb, ctx);
                if (!cont) return (int)off;
                p->ctl_len = 0;
            } else if (p->opcode == WS_OPCODE_CONT) {
                if (!p->in_fragment) { p->error = 1; return -1; }
                if (p->fin) {
                    int cont = deliver(p->msg_opcode, p->msg, p->msg_len, cb, ctx);
                    if (!cont) return (int)off;
                    p->msg_len = 0;
                    p->in_fragment = 0;
                }
            } else if (p->opcode == WS_OPCODE_TEXT || p->opcode == WS_OPCODE_BINARY) {
                if (p->in_fragment) { p->error = 1; return -1; }
                if (p->fin) {
                    int cont = deliver(p->opcode, p->msg, p->msg_len, cb, ctx);
                    if (!cont) return (int)off;
                    p->msg_len = 0;
                } else {
                    p->in_fragment = 1;
                    p->msg_opcode = p->opcode;
                }
            } else {
                p->error = 1;
                return -1;
            }
            p->state = WS_ST_HEADER;
            break;
        }

        default:
            p->error = 1;
            return -1;
        }
    }
    return (int)off;
}
