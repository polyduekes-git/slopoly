#include <stdlib.h>
#include <string.h>
#include "snapshot.h"

// --- writer -----------------------------------------------------------------
//
// A null buffer makes the writer a counting pass, so snapshot_size() and
// snapshot_write() can never disagree about the layout.

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   n;
    int      overflow;
    int      dynamic;       // grow buf as needed (single-pass encode)
} W;

static int w_reserve(W *w, size_t need)
{
    if (need <= w->cap) return 1;
    size_t cap = w->cap ? w->cap : 4096;
    while (cap < need) {
        if (cap > ((size_t)-1) / 2) { cap = need; break; }
        cap *= 2;
    }
    uint8_t *nb = realloc(w->buf, cap);
    if (!nb) return 0;
    w->buf = nb;
    w->cap = cap;
    return 1;
}

static void w_bytes(W *w, const void *src, size_t len)
{
    if (w->overflow) return;
    if (len > (size_t)-1 - w->n) { w->overflow = 1; return; }
    size_t need = w->n + len;
    if (w->dynamic) {
        if (!w_reserve(w, need)) { w->overflow = 1; return; }
        if (len) memcpy(w->buf + w->n, src, len);
        w->n = need;
        return;
    }
    if (need > w->cap) {
        if (w->buf) { w->overflow = 1; return; }
    } else if (w->buf) {
        memcpy(w->buf + w->n, src, len);
    }
    w->n = need;
}

static void w8(W *w, uint8_t v) { w_bytes(w, &v, 1); }

static void w16(W *w, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    w_bytes(w, b, 2);
}

static void w32(W *w, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    w_bytes(w, b, 4);
}

static void wi32(W *w, int32_t v) { w32(w, (uint32_t)v); }

// --- reader -----------------------------------------------------------------

typedef struct {
    const uint8_t *buf;
    size_t         len;
    size_t         n;
    int            error;
} R;

static void r_bytes(R *r, void *dst, size_t len)
{
    if (r->error) return;
    if (r->n + len > r->len) { r->error = 1; return; }
    if (dst) memcpy(dst, r->buf + r->n, len);
    r->n += len;
}

static uint8_t r8(R *r)
{
    uint8_t v = 0;
    r_bytes(r, &v, 1);
    return v;
}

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

static int32_t ri32(R *r) { return (int32_t)r32(r); }

// --- encode -----------------------------------------------------------------

static size_t deck_bytes(const GameState *g, int deck)
{
    return 4 + (size_t)g->board->num_cards[deck] * 4;
}

static void encode(const GameState *g, W *w, int redact)
{
    const Board *b = g->board;

    w8(w, SNAPSHOT_VERSION);
    w16(w, (uint16_t)b->num_squares);
    w16(w, (uint16_t)b->num_groups);
    w16(w, g->num_players);

    // rules
    wi32(w, g->rules.start_cash);
    wi32(w, g->rules.go_salary);
    wi32(w, g->rules.jail_fine);
    wi32(w, g->rules.house_supply);
    wi32(w, g->rules.hotel_supply);
    w8(w, g->rules.allow_mortgage);
    w8(w, g->rules.rent_in_jail);
    w8(w, g->rules.uneven_build);
    w8(w, g->rules.double_rent_full);
    w8(w, g->rules.auction_on_decline);
    w8(w, g->rules.vacation_pot);
    w8(w, g->rules.doubles_jail_limit);

    w32(w, redact ? 0u : g->rng);
    w32(w, g->seq);
    w8(w, g->phase);
    w16(w, g->current);
    w8(w, g->doubles);
    w8(w, g->dice[0]);
    w8(w, g->dice[1]);
    w8(w, g->rolled);
    w8(w, g->extra_turn);
    w8(w, g->rent_mult);

    wi32(w, g->auction_sq);
    w16(w, g->auction_high);
    w16(w, g->auction_turn);
    w_bytes(w, g->auction_passed, g->num_players);
    wi32(w, g->auction_bid);

    w8(w, g->card_deck);
    w16(w, g->card_index);

    w16(w, g->debtor);
    w16(w, g->creditor);
    wi32(w, g->debt);
    w8(w, g->debt_each);
    w8(w, g->jail_move_pending);
    wi32(w, g->debt_value);

    for (int d = 0; d < DECK_COUNT; d++) {
        int n = b->num_cards[d];
        w16(w, (uint16_t)n);
        w16(w, g->deck_pos[d]);
        for (int i = 0; i < n; i++)
            w32(w, redact ? (uint32_t)i : g->deck_order[d][i]);
    }

    wi32(w, g->houses_left);
    wi32(w, g->hotels_left);
    wi32(w, g->parking_pot);
    w16(w, g->winner);

    // pending trades
    w32(w, g->next_trade_id);
    w16(w, g->num_trades);
    for (uint16_t i = 0; i < g->num_trades; i++) {
        const OpenTrade *tr = &g->trades[i];
        w32(w, tr->id);
        w16(w, tr->from);
        w16(w, tr->offer.to);
        wi32(w, tr->offer.cash);
        w16(w, tr->offer.num_give);
        w16(w, tr->offer.num_want);
        w8(w, tr->offer.give_jail);
        w8(w, tr->offer.want_jail);
        for (uint16_t j = 0; j < tr->offer.num_give; j++) w16(w, tr->offer.give[j]);
        for (uint16_t j = 0; j < tr->offer.num_want; j++) w16(w, tr->offer.want[j]);
    }

    for (uint16_t s = 0; s < g->num_players; s++) {
        const Player *p = &g->players[s];
        w_bytes(w, p->name, MONO_NAME_LEN);
        wi32(w, p->cash);
        w16(w, p->pos);
        w8(w, p->token);
        w8(w, p->used);
        w8(w, p->is_bot);
        w8(w, p->connected);
        w8(w, p->bankrupt);
        w8(w, p->in_jail);
        w8(w, p->jail_turns);
        w8(w, p->jail_cards);
    }

    for (int sq = 0; sq < b->num_squares; sq++) {
        w16(w, g->own[sq].owner);
        w8(w, g->own[sq].houses);
        w8(w, g->own[sq].mortgaged);
    }
}

// `deck_bytes` is used by tests to keep the layout honest; the writer itself
// is self-consistent.
size_t snapshot_size(const GameState *g)
{
    W w = { .buf = NULL, .cap = (size_t)-1 };
    encode(g, &w, 0);
    (void)deck_bytes;
    return w.n;
}

MonoStatus snapshot_write(const GameState *g, uint8_t *buf, size_t cap,
                          size_t *written)
{
    if (!g || !buf) return MONO_EINVAL;
    W w = { .buf = buf, .cap = cap };
    encode(g, &w, 0);
    if (w.overflow) return MONO_ELIMIT;
    if (written) *written = w.n;
    return MONO_OK;
}

static MonoStatus encode_alloc(const GameState *g, uint8_t **out_buf,
                               size_t *out_len, int redact)
{
    if (!g || !out_buf || !out_len) return MONO_EINVAL;
    *out_buf = NULL;
    *out_len = 0;
    W w = { .buf = NULL, .cap = 0, .dynamic = 1 };
    encode(g, &w, redact);
    if (w.overflow || !w.buf) {
        free(w.buf);
        return MONO_ENOMEM;
    }
    *out_buf = w.buf;
    *out_len = w.n;
    return MONO_OK;
}

MonoStatus snapshot_encode_alloc(const GameState *g, uint8_t **out_buf,
                                 size_t *out_len)
{
    return encode_alloc(g, out_buf, out_len, 0);
}

MonoStatus snapshot_encode_alloc_client(const GameState *g, uint8_t **out_buf,
                                        size_t *out_len)
{
    return encode_alloc(g, out_buf, out_len, 1);
}

// --- decode -----------------------------------------------------------------

static void free_partial(GameState *g)
{
    if (!g) return;
    free(g->players);
    free(g->own);
    free(g->auction_passed);
    free(g->name_ht);
    free(g->deck_order[0]);
    free(g->deck_order[1]);
    for (uint16_t i = 0; i < g->num_trades; i++) {
        free(g->trades[i].offer.give);
        free(g->trades[i].offer.want);
    }
    free(g->trades);
    free(g->events);
    free(g);
}

GameState *snapshot_read(Board *board, const uint8_t *buf, size_t len,
                         MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (!board || !buf) {
        if (err) *err = MONO_EINVAL;
        return NULL;
    }

    R r = { .buf = buf, .len = len };
    if (r8(&r) != SNAPSHOT_VERSION) goto invalid;
    uint16_t nsq = r16(&r);
    uint16_t ngrp = r16(&r);
    uint16_t np = r16(&r);
    if (r.error || nsq != board->num_squares || ngrp != board->num_groups ||
        np > 65534)
        goto invalid;

    GameState *g = calloc(1, sizeof *g);
    if (!g) { if (err) *err = MONO_ENOMEM; return NULL; }
    g->board = board;
    g->num_players = np;
    g->cap_players = np;

    g->rules.start_cash = ri32(&r);
    g->rules.go_salary = ri32(&r);
    g->rules.jail_fine = ri32(&r);
    g->rules.house_supply = ri32(&r);
    g->rules.hotel_supply = ri32(&r);
    g->rules.allow_mortgage = r8(&r);
    g->rules.rent_in_jail = r8(&r);
    g->rules.uneven_build = r8(&r);
    g->rules.double_rent_full = r8(&r);
    g->rules.auction_on_decline = r8(&r);
    g->rules.vacation_pot = r8(&r);
    g->rules.doubles_jail_limit = r8(&r);
    if (r.error) goto invalid_free;

    g->rng = r32(&r);
    g->seq = r32(&r);
    g->phase = r8(&r);
    g->current = r16(&r);
    g->doubles = r8(&r);
    g->dice[0] = r8(&r);
    g->dice[1] = r8(&r);
    g->rolled = r8(&r);
    g->extra_turn = r8(&r);
    g->rent_mult = r8(&r);
    if (r.error || g->phase > PH_GAME_OVER || g->rent_mult > 10) goto invalid_free;
    if (g->phase != PH_LOBBY && (g->current >= np || !np)) goto invalid_free;

    g->auction_sq = ri32(&r);
    g->auction_high = r16(&r);
    g->auction_turn = r16(&r);
    if (np) {
        g->auction_passed = calloc(np, 1);
        if (!g->auction_passed) goto oom_free;
        r_bytes(&r, g->auction_passed, np);
    }
    g->auction_bid = ri32(&r);
    if (r.error || g->auction_sq < 0 || g->auction_sq >= (int32_t)nsq)
        goto invalid_free;

    g->card_deck = r8(&r);
    g->card_index = r16(&r);
    if (r.error) goto invalid_free;
    if (g->card_deck >= DECK_COUNT) goto invalid_free;
    if (g->phase == PH_CARD &&
        (board->num_cards[g->card_deck] <= 0 ||
         g->card_index >= (uint16_t)board->num_cards[g->card_deck]))
        goto invalid_free;

    g->debtor = r16(&r);
    g->creditor = r16(&r);
    g->debt = ri32(&r);
    g->debt_each = r8(&r);
    g->jail_move_pending = r8(&r);
    g->debt_value = ri32(&r);
    if (r.error) goto invalid_free;

    for (int d = 0; d < DECK_COUNT; d++) {
        uint16_t n = r16(&r);
        uint16_t pos = r16(&r);
        if (r.error || n != (uint16_t)board->num_cards[d] ||
            (n && pos >= n))
            goto invalid_free;
        g->deck_pos[d] = pos;
        if (n) {
            g->deck_order[d] = malloc((size_t)n * sizeof(uint32_t));
            if (!g->deck_order[d]) goto oom_free;
            for (uint16_t i = 0; i < n; i++) {
                uint32_t v = r32(&r);
                if (r.error || v >= n) goto invalid_free;
                g->deck_order[d][i] = v;
            }
        }
    }

    g->houses_left = ri32(&r);
    g->hotels_left = ri32(&r);
    g->parking_pot = ri32(&r);
    g->winner = r16(&r);
    if (r.error) goto invalid_free;

    g->next_trade_id = r32(&r);
    uint16_t nt = r16(&r);
    if (r.error) goto invalid_free;
    if (nt) {
        g->trades = calloc(nt, sizeof(OpenTrade));
        if (!g->trades) goto oom_free;
        g->cap_trades = nt;
    }
    for (uint16_t i = 0; i < nt; i++) {
        OpenTrade *tr = &g->trades[i];
        g->num_trades = (uint16_t)(i + 1);
        tr->id = r32(&r);
        tr->from = r16(&r);
        tr->offer.to = r16(&r);
        tr->offer.cash = ri32(&r);
        tr->offer.num_give = r16(&r);
        tr->offer.num_want = r16(&r);
        tr->offer.give_jail = r8(&r);
        tr->offer.want_jail = r8(&r);
        if (r.error || tr->id == 0 || tr->offer.num_give > nsq ||
            tr->offer.num_want > nsq)
            goto invalid_free;
        if (tr->offer.num_give) {
            tr->offer.give = malloc((size_t)tr->offer.num_give * sizeof(uint16_t));
            if (!tr->offer.give) goto oom_free;
            for (uint16_t j = 0; j < tr->offer.num_give; j++) {
                tr->offer.give[j] = r16(&r);
                if (r.error || tr->offer.give[j] >= nsq) goto invalid_free;
            }
        }
        if (tr->offer.num_want) {
            tr->offer.want = malloc((size_t)tr->offer.num_want * sizeof(uint16_t));
            if (!tr->offer.want) goto oom_free;
            for (uint16_t j = 0; j < tr->offer.num_want; j++) {
                tr->offer.want[j] = r16(&r);
                if (r.error || tr->offer.want[j] >= nsq) goto invalid_free;
            }
        }
    }

    if (np) {
        g->players = calloc(np, sizeof(Player));
        if (!g->players) goto oom_free;
    }
    for (uint16_t s = 0; s < np; s++) {
        Player *p = &g->players[s];
        r_bytes(&r, p->name, MONO_NAME_LEN);
        p->name[MONO_NAME_LEN - 1] = 0;
        p->cash = ri32(&r);
        p->pos = r16(&r);
        p->token = r8(&r);
        p->used = r8(&r);
        p->is_bot = r8(&r);
        p->connected = r8(&r);
        p->bankrupt = r8(&r);
        p->in_jail = r8(&r);
        p->jail_turns = r8(&r);
        p->jail_cards = r8(&r);
        if (r.error || p->pos >= nsq) goto invalid_free;
    }

    g->own = calloc(nsq, sizeof(Ownership));
    if (!g->own) goto oom_free;
    for (int sq = 0; sq < nsq; sq++) {
        g->own[sq].owner = r16(&r);
        g->own[sq].houses = r8(&r);
        g->own[sq].mortgaged = r8(&r);
        if (r.error || g->own[sq].owner > np || g->own[sq].houses > 5)
            goto invalid_free;
    }
    if (r.error) goto invalid_free;

    // every seat/name reference must be in range
    if (g->auction_high != SEAT_NONE && g->auction_high >= np) goto invalid_free;
    if (g->auction_turn != SEAT_NONE && g->auction_turn >= np) goto invalid_free;
    if (g->debtor != SEAT_NONE && g->debtor >= np) goto invalid_free;
    if (g->creditor != SEAT_NONE && g->creditor >= np) goto invalid_free;
    if (g->winner != SEAT_NONE && g->winner >= np) goto invalid_free;
    for (uint16_t i = 0; i < g->num_trades; i++) {
        if (g->trades[i].from >= np || g->trades[i].offer.to >= np)
            goto invalid_free;
    }

    game_rebuild_caches(g);

    if (err) *err = MONO_OK;
    return g;

invalid_free:
    if (err) *err = MONO_EINVAL;
    free_partial(g);
    return NULL;

oom_free:
    if (err) *err = MONO_ENOMEM;
    free_partial(g);
    return NULL;

invalid:
    if (err) *err = MONO_EINVAL;
    return NULL;
}
