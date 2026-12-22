#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdlib.h>
#include <string.h>

#include "proto.h"

// --- tiny cursor helpers ----------------------------------------------------

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   n;
} W;

static int w_bytes(W *w, const void *p, size_t len)
{
    if (w->n + len > w->cap) return 0;
    if (len) memcpy(w->buf + w->n, p, len);
    w->n += len;
    return 1;
}

static int w8(W *w, uint8_t v) { return w_bytes(w, &v, 1); }

static int w16(W *w, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    return w_bytes(w, b, 2);
}

static int w32(W *w, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return w_bytes(w, b, 4);
}

static int w64(W *w, uint64_t v)
{
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (8 * i));
    return w_bytes(w, b, 8);
}

static int wi32(W *w, int32_t v) { return w32(w, (uint32_t)v); }

typedef struct {
    const uint8_t *buf;
    size_t         len;
    size_t         n;
    int            bad;
} R;

static void r_bytes(R *r, void *dst, size_t len)
{
    if (r->bad) return;
    if (r->n + len > r->len) { r->bad = 1; return; }
    if (dst) memcpy(dst, r->buf + r->n, len);
    r->n += len;
}

static uint8_t r8(R *r) { uint8_t v = 0; r_bytes(r, &v, 1); return v; }

static uint16_t r16(R *r)
{
    uint8_t b[2] = { 0 };
    r_bytes(r, b, 2);
    return (uint16_t)(b[0] | (b[1] << 8));
}

static uint32_t r32(R *r)
{
    uint8_t b[4] = { 0 };
    r_bytes(r, b, 4);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint64_t r64(R *r)
{
    uint8_t b[8] = { 0 };
    r_bytes(r, b, 8);
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | b[i];
    return v;
}

static int32_t ri32(R *r) { return (int32_t)r32(r); }

// --- actions ----------------------------------------------------------------

static int action_has_name(uint8_t type)
{
    return type == ACT_JOIN || type == ACT_ADD_BOT || type == ACT_RENAME;
}

size_t proto_action_size(const Action *a)
{
    size_t n = 1 + 2 + 4 + 4;
    if (action_has_name(a->type)) {
        size_t len = strnlen(a->u.name, MONO_NAME_LEN - 1);
        n += 1 + len;
    } else if (a->type == ACT_TRADE_OFFER) {
        n += 2 + 4 + 2 + 2 + 1 + 1;
        n += 2u * a->u.trade.num_give + 2u * a->u.trade.num_want;
    }
    return n;
}

MonoStatus proto_action_encode(const Action *a, uint8_t *buf, size_t cap,
                               size_t *written)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, a->type) || !w16(&w, a->player) || !wi32(&w, a->a) ||
        !w32(&w, a->outcome))
        return MONO_ELIMIT;

    if (action_has_name(a->type)) {
        size_t len = strnlen(a->u.name, MONO_NAME_LEN - 1);
        if (!w8(&w, (uint8_t)len) || !w_bytes(&w, a->u.name, len))
            return MONO_ELIMIT;
    } else if (a->type == ACT_TRADE_OFFER) {
        const TradeOffer *t = &a->u.trade;
        if (!w16(&w, t->to) || !wi32(&w, t->cash) ||
            !w16(&w, t->num_give) || !w16(&w, t->num_want) ||
            !w8(&w, t->give_jail) || !w8(&w, t->want_jail))
            return MONO_ELIMIT;
        for (uint16_t i = 0; i < t->num_give; i++)
            if (!w16(&w, t->give[i])) return MONO_ELIMIT;
        for (uint16_t i = 0; i < t->num_want; i++)
            if (!w16(&w, t->want[i])) return MONO_ELIMIT;
    }

    if (written) *written = w.n;
    return MONO_OK;
}

MonoStatus proto_action_decode(const uint8_t *buf, size_t len, Action *out,
                               size_t *consumed)
{
    memset(out, 0, sizeof *out);
    R r = { buf, len, 0, 0 };
    out->type = r8(&r);
    out->player = r16(&r);
    out->a = ri32(&r);
    out->outcome = r32(&r);
    if (r.bad || out->type >= ACT_COUNT) return MONO_EINVAL;

    if (action_has_name(out->type)) {
        uint8_t n = r8(&r);
        if (r.bad || n >= MONO_NAME_LEN) return MONO_EINVAL;
        r_bytes(&r, out->u.name, n);
        out->u.name[n] = 0;
    } else if (out->type == ACT_TRADE_OFFER) {
        TradeOffer *t = &out->u.trade;
        t->to = r16(&r);
        t->cash = ri32(&r);
        t->num_give = r16(&r);
        t->num_want = r16(&r);
        t->give_jail = r8(&r);
        t->want_jail = r8(&r);
        if (r.bad) return MONO_EINVAL;
        // counts are bounded by the remaining bytes: each square is 2 bytes
        if (t->num_give > (r.len - r.n) / 2 ||
            t->num_want > (r.len - r.n) / 2)
            return MONO_EINVAL;
        if (t->num_give) {
            uint16_t *give = malloc((size_t)t->num_give * sizeof(uint16_t));
            if (!give) return MONO_ENOMEM;
            for (uint16_t i = 0; i < t->num_give; i++) give[i] = r16(&r);
            if (r.bad) { free(give); return MONO_EINVAL; }
            t->give = give;
        }
        if (t->num_want) {
            uint16_t *want = malloc((size_t)t->num_want * sizeof(uint16_t));
            if (!want) { proto_action_free(out); return MONO_ENOMEM; }
            for (uint16_t i = 0; i < t->num_want; i++) want[i] = r16(&r);
            if (r.bad) { proto_action_free(out); return MONO_EINVAL; }
            t->want = want;
        }
    }
    if (r.bad) { proto_action_free(out); return MONO_EINVAL; }
    if (consumed) *consumed = r.n;
    return MONO_OK;
}

void proto_action_free(Action *a)
{
    if (!a) return;
    if (a->type == ACT_TRADE_OFFER) {
        free((void *)a->u.trade.give);
        free((void *)a->u.trade.want);
        a->u.trade.give = NULL;
        a->u.trade.want = NULL;
    }
}

// --- message builders -------------------------------------------------------

size_t proto_build_hello(uint8_t *buf, size_t cap, const char *name,
                         uint64_t resume_token, const char *room)
{
    size_t len = strnlen(name, MONO_NAME_LEN - 1);
    size_t rlen = room ? strnlen(room, MONO_ROOM_LEN - 1) : 0;
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_HELLO) || !w16(&w, PROTO_VERSION) ||
        !w8(&w, (uint8_t)len) || !w_bytes(&w, name, len) ||
        !w64(&w, resume_token) ||
        !w8(&w, (uint8_t)rlen) || !w_bytes(&w, room ? room : "", rlen))
        return 0;
    return w.n;
}

size_t proto_build_ping(uint8_t *buf, size_t cap, uint32_t nonce)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_PING) || !w32(&w, nonce)) return 0;
    return w.n;
}

size_t proto_build_resync(uint8_t *buf, size_t cap)
{
    if (cap < 1) return 0;
    buf[0] = MSG_RESYNC;
    return 1;
}

size_t proto_build_welcome(uint8_t *buf, size_t cap, uint16_t seat,
                           uint64_t token, int is_host)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_WELCOME) || !w16(&w, seat) || !w64(&w, token) ||
        !w8(&w, (uint8_t)(is_host ? 1 : 0)))
        return 0;
    return w.n;
}

size_t proto_build_board(uint8_t *buf, size_t cap, const char *text, size_t len)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_BOARD) || !w32(&w, (uint32_t)len) ||
        !w_bytes(&w, text, len))
        return 0;
    return w.n;
}

size_t proto_build_snapshot(uint8_t *buf, size_t cap, const void *data, size_t len)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_SNAPSHOT) || !w32(&w, (uint32_t)len) ||
        !w_bytes(&w, data, len))
        return 0;
    return w.n;
}

size_t proto_build_applied(uint8_t *buf, size_t cap, uint32_t seq,
                           const Action *a)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_APPLIED) || !w32(&w, seq)) return 0;
    size_t used = 0;
    if (proto_action_encode(a, buf + w.n, cap - w.n, &used) != MONO_OK)
        return 0;
    return w.n + used;
}

size_t proto_build_error(uint8_t *buf, size_t cap, uint8_t code, const char *text)
{
    size_t len = strnlen(text, 200);
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_ERROR) || !w8(&w, code) || !w8(&w, (uint8_t)len) ||
        !w_bytes(&w, text, len))
        return 0;
    return w.n;
}

size_t proto_build_pong(uint8_t *buf, size_t cap, uint32_t nonce)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_PONG) || !w32(&w, nonce)) return 0;
    return w.n;
}

size_t proto_build_timer(uint8_t *buf, size_t cap, int32_t turn_rem_ms,
                         int32_t turn_limit_ms, int32_t bid_rem_ms)
{
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_TIMER) || !wi32(&w, turn_rem_ms) ||
        !wi32(&w, turn_limit_ms) || !wi32(&w, bid_rem_ms))
        return 0;
    return w.n;
}

// --- message parsing --------------------------------------------------------

int proto_parse(const uint8_t *buf, size_t len, ProtoMsg *out)
{
    if (!buf || len < 1) return 0;
    out->type = buf[0];
    out->body = buf + 1;
    out->body_len = len - 1;
    return 1;
}

MonoStatus proto_read_hello(const ProtoMsg *m, uint16_t *version, char *name,
                            uint64_t *resume_token, char *room, size_t room_cap)
{
    R r = { m->body, m->body_len, 0, 0 };
    uint16_t ver = r16(&r);
    uint8_t n = r8(&r);
    if (r.bad || n >= MONO_NAME_LEN) return MONO_EINVAL;
    char tmp[MONO_NAME_LEN];
    r_bytes(&r, tmp, n);
    tmp[n] = 0;
    uint64_t tok = r64(&r);
    uint8_t rn = r8(&r);
    if (r.bad || rn >= MONO_ROOM_LEN) return MONO_EINVAL;
    char rtmp[MONO_ROOM_LEN];
    r_bytes(&r, rtmp, rn);
    rtmp[rn] = 0;
    if (r.bad) return MONO_EINVAL;

    if (version) *version = ver;
    if (name) memcpy(name, tmp, (size_t)n + 1);
    if (resume_token) *resume_token = tok;
    if (room && room_cap) mono_str_copy(room, room_cap, rtmp);
    return MONO_OK;
}

MonoStatus proto_read_applied(const ProtoMsg *m, uint32_t *seq, Action *a)
{
    R r = { m->body, m->body_len, 0, 0 };
    uint32_t s = r32(&r);
    if (r.bad) return MONO_EINVAL;
    size_t used = 0;
    MonoStatus st = proto_action_decode(m->body + 4, m->body_len - 4, a, &used);
    if (st != MONO_OK) return st;
    if (seq) *seq = s;
    return MONO_OK;
}

MonoStatus proto_read_error(const ProtoMsg *m, uint8_t *code, char *text,
                            size_t text_cap)
{
    R r = { m->body, m->body_len, 0, 0 };
    uint8_t c = r8(&r);
    uint8_t n = r8(&r);
    if (r.bad) return MONO_EINVAL;
    if (n > m->body_len - 2) return MONO_EINVAL;
    if (code) *code = c;
    if (text && text_cap) {
        size_t take = n < text_cap - 1 ? n : text_cap - 1;
        memcpy(text, m->body + 2, take);
        text[take] = 0;
    }
    return MONO_OK;
}

MonoStatus proto_read_u32(const ProtoMsg *m, uint32_t *v)
{
    if (m->body_len < 4) return MONO_EINVAL;
    *v = (uint32_t)m->body[0] | ((uint32_t)m->body[1] << 8) |
         ((uint32_t)m->body[2] << 16) | ((uint32_t)m->body[3] << 24);
    return MONO_OK;
}

MonoStatus proto_read_timer(const ProtoMsg *m, int32_t *turn_rem_ms,
                            int32_t *turn_limit_ms, int32_t *bid_rem_ms)
{
    R r = { m->body, m->body_len, 0, 0 };
    int32_t tr = ri32(&r);
    int32_t tl = ri32(&r);
    int32_t br = ri32(&r);
    if (r.bad) return MONO_EINVAL;
    if (turn_rem_ms) *turn_rem_ms = tr;
    if (turn_limit_ms) *turn_limit_ms = tl;
    if (bid_rem_ms) *bid_rem_ms = br;
    return MONO_OK;
}

// --- room browser / creation ------------------------------------------------

static uint8_t room_rule_flags(uint8_t allow_mortgage, uint8_t rent_in_jail,
                               uint8_t auction_on_decline, uint8_t vacation_pot)
{
    return (uint8_t)((allow_mortgage ? 1u : 0u) |
                     (rent_in_jail ? 2u : 0u) |
                     (auction_on_decline ? 4u : 0u) |
                     (vacation_pot ? 8u : 0u));
}

size_t proto_build_room_list_req(uint8_t *buf, size_t cap)
{
    if (!buf || cap < 1) return 0;
    buf[0] = MSG_ROOM_LIST;
    return 1;
}

size_t proto_build_room_list(uint8_t *buf, size_t cap,
                             const RoomListEntry *rooms, int count)
{
    if (!buf) return 0;
    if (count < 0) count = 0;
    if (count > PROTO_ROOM_LIST_MAX) count = PROTO_ROOM_LIST_MAX;
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_ROOM_LIST) || !w16(&w, (uint16_t)count)) return 0;
    for (int i = 0; i < count; i++) {
        const RoomListEntry *e = &rooms[i];
        size_t clen = strnlen(e->code, MONO_ROOM_LEN - 1);
        size_t nlen = strnlen(e->name, PROTO_ROOM_NAME_LEN - 1);
        size_t blen = strnlen(e->board, BOARD_NAME_LEN - 1);
        uint8_t flags = room_rule_flags(e->allow_mortgage, e->rent_in_jail,
                                        e->auction_on_decline, e->vacation_pot);
        if (!w8(&w, (uint8_t)clen) || !w_bytes(&w, e->code, clen) ||
            !w8(&w, (uint8_t)nlen) || !w_bytes(&w, e->name, nlen) ||
            !w8(&w, (uint8_t)blen) || !w_bytes(&w, e->board, blen) ||
            !w16(&w, e->players) || !w16(&w, e->max_players) ||
            !w8(&w, e->phase) || !wi32(&w, e->start_cash) ||
            !w8(&w, flags))
            return 0;
    }
    return w.n;
}

int proto_read_room_list(const ProtoMsg *m, RoomListEntry *out, int max)
{
    if (!m) return -1;
    R r = { m->body, m->body_len, 0, 0 };
    uint16_t count = r16(&r);
    if (r.bad || count > PROTO_ROOM_LIST_MAX) return -1;
    int n = 0;
    for (uint16_t i = 0; i < count; i++) {
        char code[MONO_ROOM_LEN], name[PROTO_ROOM_NAME_LEN],
             board[BOARD_NAME_LEN];
        uint8_t clen = r8(&r);
        if (r.bad || clen >= MONO_ROOM_LEN) return -1;
        r_bytes(&r, code, clen);
        code[clen] = '\0';
        uint8_t nlen = r8(&r);
        if (r.bad || nlen >= PROTO_ROOM_NAME_LEN) return -1;
        r_bytes(&r, name, nlen);
        name[nlen] = '\0';
        uint8_t blen = r8(&r);
        if (r.bad || blen >= BOARD_NAME_LEN) return -1;
        r_bytes(&r, board, blen);
        board[blen] = '\0';
        uint16_t players = r16(&r);
        uint16_t max_players = r16(&r);
        uint8_t phase = r8(&r);
        int32_t cash = ri32(&r);
        uint8_t flags = r8(&r);
        if (r.bad) return -1;
        if (out && n < max) {
            RoomListEntry *e = &out[n];
            memset(e, 0, sizeof *e);
            mono_str_copy(e->code, sizeof e->code, code);
            mono_str_copy(e->name, sizeof e->name, name);
            mono_str_copy(e->board, sizeof e->board, board);
            e->players = players;
            e->max_players = max_players;
            e->phase = phase;
            e->start_cash = cash;
            e->allow_mortgage = (flags & 1u) ? 1 : 0;
            e->rent_in_jail = (flags & 2u) ? 1 : 0;
            e->auction_on_decline = (flags & 4u) ? 1 : 0;
            e->vacation_pot = (flags & 8u) ? 1 : 0;
        }
        n++;
    }
    return n > max ? max : n;
}

size_t proto_build_room_create(uint8_t *buf, size_t cap,
                               const RoomSettings *rs, const char *board_text,
                               size_t board_len)
{
    if (!buf || !rs || board_len > PROTO_MAX_ROOM_BOARD) return 0;
    size_t nlen = strnlen(rs->name, PROTO_ROOM_NAME_LEN - 1);
    uint8_t flags = room_rule_flags(rs->allow_mortgage, rs->rent_in_jail,
                                    rs->auction_on_decline, rs->vacation_pot);
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_ROOM_CREATE) ||
        !w8(&w, (uint8_t)nlen) || !w_bytes(&w, rs->name, nlen) ||
        !w16(&w, rs->max_players) ||
        !w8(&w, rs->is_private ? 1u : 0u) ||
        !w8(&w, flags) ||
        !wi32(&w, rs->start_cash) ||
        !w32(&w, (uint32_t)board_len) ||
        !w_bytes(&w, board_text ? board_text : "", board_len))
        return 0;
    return w.n;
}

MonoStatus proto_read_room_create(const ProtoMsg *m, RoomSettings *out,
                                  char **board_text, size_t *board_len)
{
    if (!m || !out) return MONO_EINVAL;
    if (board_text) *board_text = NULL;
    if (board_len) *board_len = 0;
    memset(out, 0, sizeof *out);
    R r = { m->body, m->body_len, 0, 0 };
    uint8_t nlen = r8(&r);
    if (r.bad || nlen >= PROTO_ROOM_NAME_LEN) return MONO_EINVAL;
    char name[PROTO_ROOM_NAME_LEN];
    r_bytes(&r, name, nlen);
    name[nlen] = '\0';
    uint16_t max_players = r16(&r);
    uint8_t priv = r8(&r);
    uint8_t flags = r8(&r);
    int32_t cash = ri32(&r);
    uint32_t blen = r32(&r);
    if (r.bad || blen > PROTO_MAX_ROOM_BOARD) return MONO_EINVAL;
    if ((size_t)blen > r.len - r.n) return MONO_EINVAL;
    char *bt = NULL;
    if (blen) {
        bt = malloc((size_t)blen + 1);
        if (!bt) return MONO_ENOMEM;
        memcpy(bt, m->body + r.n, blen);
        bt[blen] = '\0';
    }
    mono_str_copy(out->name, sizeof out->name, name);
    out->max_players = max_players;
    out->is_private = priv ? 1 : 0;
    out->allow_mortgage = (flags & 1u) ? 1 : 0;
    out->rent_in_jail = (flags & 2u) ? 1 : 0;
    out->auction_on_decline = (flags & 4u) ? 1 : 0;
    out->vacation_pot = (flags & 8u) ? 1 : 0;
    out->start_cash = cash;
    if (board_text) *board_text = bt; else free(bt);
    if (board_len) *board_len = (size_t)blen;
    return MONO_OK;
}

size_t proto_build_room_created(uint8_t *buf, size_t cap, const char *code)
{
    if (!buf || !code) return 0;
    size_t clen = strnlen(code, MONO_ROOM_LEN - 1);
    W w = { buf, cap, 0 };
    if (!w8(&w, MSG_ROOM_CREATED) || !w8(&w, (uint8_t)clen) ||
        !w_bytes(&w, code, clen))
        return 0;
    return w.n;
}

MonoStatus proto_read_room_created(const ProtoMsg *m, char *code, size_t cap)
{
    if (!m || !code || !cap) return MONO_EINVAL;
    code[0] = '\0';
    R r = { m->body, m->body_len, 0, 0 };
    uint8_t clen = r8(&r);
    if (r.bad || clen >= MONO_ROOM_LEN) return MONO_EINVAL;
    if ((size_t)clen > r.len - r.n) return MONO_EINVAL;
    char tmp[MONO_ROOM_LEN];
    r_bytes(&r, tmp, clen);
    tmp[clen] = '\0';
    if (r.bad) return MONO_EINVAL;
    mono_str_copy(code, cap, tmp);
    return MONO_OK;
}
