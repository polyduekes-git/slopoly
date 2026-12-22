#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/game/rules.h"
#include "../src/game/snapshot.h"
#include "../src/server/proto.h"

static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)

typedef struct {
    Board *board;
    GameState *game;
} Fixture;

static Fixture make_fixture(int players, const GameRules *rules, uint32_t seed)
{
    Fixture f = { 0 };
    f.board = board_classic();
    if (!f.board) return f;
    MonoStatus st;
    f.game = game_new(f.board, rules, seed, &st);
    if (!f.game) return f;
    for (int i = 0; i < players; i++) {
        Action join = { .type = ACT_JOIN };
        snprintf(join.u.name, sizeof join.u.name, "P%d", i + 1);
        st = game_apply(f.game, &join);
        if (st != MONO_OK) {
            printf("join %d failed: %s\n", i, mono_status_str(st));
            break;
        }
    }
    Action start = { .type = ACT_START, .player = 0 };
    if (game_check(f.game, &start) == MONO_OK) game_apply(f.game, &start);
    return f;
}

static void free_fixture(Fixture *f)
{
    game_free(f->game);
    board_free(f->board);
}

// --- deterministic replay comparison ---------------------------------------

static int trade_equal(const StoredTrade *a, const StoredTrade *b)
{
    if (a->to != b->to || a->cash != b->cash || a->num_give != b->num_give ||
        a->num_want != b->num_want || a->give_jail != b->give_jail ||
        a->want_jail != b->want_jail) return 0;
    if (a->num_give && memcmp(a->give, b->give, a->num_give * sizeof(uint16_t))) return 0;
    if (a->num_want && memcmp(a->want, b->want, a->num_want * sizeof(uint16_t))) return 0;
    return 1;
}

static int same_state(const GameState *a, const GameState *b)
{
#define CMP(f) do { if ((a)->f != (b)->f) { \
    printf("  divergence at %s (%lld vs %lld)\n", #f, \
           (long long)(a)->f, (long long)(b)->f); return 0; } } while (0)
    CMP(rng); CMP(seq); CMP(phase); CMP(current); CMP(num_players);
    CMP(doubles); CMP(dice[0]); CMP(dice[1]); CMP(rolled); CMP(extra_turn);
    CMP(rent_mult);
    CMP(auction_sq); CMP(auction_high); CMP(auction_turn); CMP(auction_bid);
    CMP(card_deck); CMP(card_index); CMP(debtor); CMP(creditor); CMP(debt);
    CMP(debt_each); CMP(jail_move_pending); CMP(debt_value);
    CMP(deck_pos[0]); CMP(deck_pos[1]);
    CMP(houses_left); CMP(hotels_left); CMP(parking_pot); CMP(winner);
    CMP(num_trades); CMP(next_trade_id);
#undef CMP
    if (memcmp(a->players, b->players, (size_t)a->num_players * sizeof(Player)) != 0) {
        printf("  divergence in players\n");
        return 0;
    }
    if (memcmp(a->own, b->own, (size_t)a->board->num_squares * sizeof(Ownership)) != 0) {
        printf("  divergence in ownership\n");
        return 0;
    }
    for (int d = 0; d < DECK_COUNT; d++) {
        int n = a->board->num_cards[d];
        if (n && memcmp(a->deck_order[d], b->deck_order[d], (size_t)n * sizeof(uint32_t))) {
            printf("  divergence in deck %d order\n", d);
            return 0;
        }
    }
    for (uint16_t i = 0; i < a->num_trades; i++) {
        if (a->trades[i].id != b->trades[i].id ||
            a->trades[i].from != b->trades[i].from ||
            !trade_equal(&a->trades[i].offer, &b->trades[i].offer)) {
            printf("  divergence in trade %u\n", (unsigned)i);
            return 0;
        }
    }
    return 1;
}

// --- unit tests for the money math -----------------------------------------

static void test_rent_rules(void)
{
    GameRules r = game_rules_default();
    Fixture f = make_fixture(2, &r, 7);
    GameState *g = f.game;
    CHECK(g && g->phase == PH_ROLL, "fixture starts in ROLL");

    // own both browns (squares 1 and 3): bare rent doubles
    g->own[1].owner = 1;
    g->own[3].owner = 1;
    CHECK(game_rent(g, 1, 7) == 4, "doubled bare rent with full set");
    g->own[1].houses = 1;
    CHECK(game_rent(g, 1, 7) == 10, "house rent replaces doubled bare rent");

    // turning off the house rule reverts to single rent
    g->rules.double_rent_full = 0;
    g->own[1].houses = 0;
    CHECK(game_rent(g, 1, 7) == 2, "single rent when full-set doubling disabled");
    g->own[1].mortgaged = 1;
    CHECK(game_rent(g, 1, 7) == 0, "mortgaged property collects no rent");
    g->own[1].mortgaged = 0;

    // railroads scale with the count owned
    g->own[5].owner = 2;
    CHECK(game_rent(g, 5, 7) == 25, "one railroad rent");
    g->own[15].owner = 2;
    CHECK(game_rent(g, 5, 7) == 50, "two railroad rent");
    g->own[25].owner = 2;
    g->own[35].owner = 2;
    CHECK(game_rent(g, 5, 7) == 200, "four railroad rent");

    // utilities multiply the dice
    g->own[12].owner = 1;
    CHECK(game_rent(g, 12, 8) == 32, "one utility is 4x dice");
    g->own[28].owner = 1;
    CHECK(game_rent(g, 12, 8) == 80, "two utilities is 10x dice");

    free_fixture(&f);
}

static void test_build_rules(void)
{
    GameRules r = game_rules_default();
    Fixture f = make_fixture(2, &r, 9);
    GameState *g = f.game;

    g->own[1].owner = 1;
    g->own[3].owner = 1;
    CHECK(game_can_build(g, 0, 1), "can build when group is fully owned");
    CHECK(!game_can_build(g, 1, 1), "cannot build on someone else's lot");

    int32_t cash = g->players[0].cash;
    Action b = { .type = ACT_BUILD, .player = 0, .a = 1 };
    CHECK(game_check(g, &b) == MONO_OK, "build action is legal");
    CHECK(game_apply(g, &b) == MONO_OK, "build applies");
    CHECK(g->own[1].houses == 1, "house built");
    CHECK(g->players[0].cash == cash - 50, "house cost deducted");
    CHECK(!game_can_build(g, 0, 1), "even-build rule blocks the built lot");
    CHECK(game_can_build(g, 0, 3), "even-build rule allows the other lot");

    // mortgage blocked while the group has buildings
    CHECK(!game_can_mortgage(g, 0, 1), "cannot mortgage with houses in group");
    CHECK(!game_can_mortgage(g, 0, 3), "cannot mortgage sibling with houses in group");

    Action sell = { .type = ACT_SELL_BUILDING, .player = 0, .a = 1 };
    CHECK(game_apply(g, &sell) == MONO_OK, "sell applies");
    CHECK(g->own[1].houses == 0, "house sold");
    CHECK(game_can_mortgage(g, 0, 1), "mortgage allowed once group is clear");

    Action mort = { .type = ACT_MORTGAGE, .player = 0, .a = 1 };
    int32_t before = g->players[0].cash;
    CHECK(game_apply(g, &mort) == MONO_OK, "mortgage applies");
    CHECK(g->players[0].cash == before + 30, "mortgage pays half price");
    CHECK(!game_can_build(g, 0, 3), "cannot build in a mortgaged group");

    Action unmort = { .type = ACT_UNMORTGAGE, .player = 0, .a = 1 };
    int32_t cost = game_unmortgage_cost(g, 1);
    before = g->players[0].cash;
    CHECK(game_apply(g, &unmort) == MONO_OK, "unmortgage applies");
    CHECK(g->players[0].cash == before - cost, "unmortgage costs interest");
    CHECK(cost == 33, "unmortgage cost includes 10% interest");

    // no-mortgage host option
    g->rules.allow_mortgage = 0;
    CHECK(!game_can_mortgage(g, 0, 1), "host option can disable mortgages");

    free_fixture(&f);
}

static void test_jail_and_cards(void)
{
    GameRules r = game_rules_default();
    Fixture f = make_fixture(2, &r, 11);
    GameState *g = f.game;

    // voluntary fine
    g->players[0].in_jail = 1;
    g->players[0].pos = 10;
    int32_t cash = g->players[0].cash;
    Action pay = { .type = ACT_PAY_JAIL, .player = 0 };
    CHECK(game_apply(g, &pay) == MONO_OK, "paying bail works");
    CHECK(!g->players[0].in_jail, "bail clears jail");
    CHECK(g->players[0].cash == cash - 50, "bail costs the fine");
    CHECK(g->current == 1, "paying bail ends the turn");

    // hand the turn back to seat 0 for the jail-card check
    g->current = 0;
    g->phase = PH_ROLL;

    // jail card
    g->players[0].in_jail = 1;
    g->players[0].jail_cards = 1;
    Action card = { .type = ACT_USE_JAIL_CARD, .player = 0 };
    CHECK(game_apply(g, &card) == MONO_OK, "using a jail card works");
    CHECK(!g->players[0].in_jail && g->players[0].jail_cards == 0,
          "jail card consumed");

    // go-to-jail square via a forced landing: put the player on 29, roll 1+1
    // is not controllable here, so verify the card path instead through the
    // deck: find the go-jail card in the treasury deck and invoke the draw.
    // (applying a card requires PH_CARD; the roll tests below cover movement)
    free_fixture(&f);
}

static void test_trade(void)
{
    GameRules r = game_rules_default();
    Fixture f = make_fixture(3, &r, 13);
    GameState *g = f.game;

    g->own[1].owner = 1;
    g->own[3].owner = 2;
    g->own[6].owner = 3;
    g->players[0].jail_cards = 1;

    uint16_t give[1] = { 1 };
    uint16_t want[1] = { 3 };
    Action offer = {
        .type = ACT_TRADE_OFFER, .player = 0,
        .u.trade = { .to = 1, .cash = 100, .num_give = 1, .num_want = 1,
                     .give = give, .want = want },
    };
    CHECK(game_check(g, &offer) == MONO_OK, "offer is legal");
    CHECK(game_apply(g, &offer) == MONO_OK, "offer applies");
    CHECK(g->num_trades == 1 && g->trades[0].offer.to == 1, "offer stored");
    uint32_t tid1 = g->trades[0].id;

    Action reject = { .type = ACT_TRADE_REJECT, .player = 1, .a = (int32_t)tid1 };
    CHECK(game_apply(g, &reject) == MONO_OK, "target can reject");
    CHECK(g->num_trades == 0, "rejection closes the offer");
    CHECK(g->own[1].owner == 1 && g->own[3].owner == 2, "rejected trade changes nothing");

    CHECK(game_apply(g, &offer) == MONO_OK, "offer again");
    uint32_t tid2 = g->trades[0].id;

    // Concurrent second trade from player 2 -> player 1
    uint16_t give2[1] = { 6 };
    Action offer2 = {
        .type = ACT_TRADE_OFFER, .player = 2,
        .u.trade = { .to = 1, .cash = 25, .num_give = 1, .give = give2 },
    };
    CHECK(game_apply(g, &offer2) == MONO_OK, "second concurrent trade applies");
    CHECK(g->num_trades == 2, "two open trades coexist");
    uint32_t tid3 = g->trades[1].id;

    // Ending turn is allowed while open trades are still undecided
    g->phase = PH_END_TURN;
    Action endt = { .type = ACT_END_TURN, .player = 0 };
    CHECK(game_apply(g, &endt) == MONO_OK, "end turn succeeds with pending trades");
    CHECK(g->num_trades == 2 && g->current == 1, "open trades survive turn end");

    // Proposer can withdraw trade #2 without affecting trade #1
    Action withdraw = { .type = ACT_TRADE_REJECT, .player = 2, .a = (int32_t)tid3 };
    CHECK(game_apply(g, &withdraw) == MONO_OK, "proposer withdraws trade");
    CHECK(g->num_trades == 1 && g->trades[0].id == tid2, "remaining trade preserved");

    int32_t cash0 = g->players[0].cash, cash1 = g->players[1].cash;
    Action accept = { .type = ACT_TRADE_ACCEPT, .player = 1, .a = (int32_t)tid2 };
    CHECK(game_apply(g, &accept) == MONO_OK, "target can accept by id");
    CHECK(g->num_trades == 0, "accepted trade removed");
    CHECK(g->own[1].owner == 2, "gave property to target");
    CHECK(g->own[3].owner == 1, "received property from target");
    CHECK(g->players[0].cash == cash0 - 100, "proposer paid cash");
    CHECK(g->players[1].cash == cash1 + 100, "target received cash");

    // Rejoin restores connected flag deterministically
    g->players[1].connected = 0;
    Action rej = { .type = ACT_REJOIN, .player = 1 };
    CHECK(game_apply(g, &rej) == MONO_OK && g->players[1].connected == 1,
          "rejoin restores connected state");

    // a trade with nothing in it is illegal
    Action empty = { .type = ACT_TRADE_OFFER, .player = 0 };
    empty.u.trade.to = 1;
    CHECK(game_check(g, &empty) == MONO_EILLEGAL, "empty trade rejected");

    // a bare property cannot be traded out of a group that has houses
    g->phase = PH_END_TURN;
    g->own[1].owner = 1;
    g->own[3].owner = 1;
    g->own[1].houses = 1;
    g->own[3].houses = 0;
    uint16_t group_give[1] = { 3 };
    Action group_offer = {
        .type = ACT_TRADE_OFFER, .player = 0,
        .u.trade = { .to = 1, .num_give = 1, .give = group_give },
    };
    CHECK(game_check(g, &group_offer) == MONO_EILLEGAL,
          "cannot trade property from group with houses");
    g->own[1].houses = 0;
    CHECK(game_check(g, &group_offer) == MONO_OK,
          "group trade allowed after houses sold");

    // 64 open trades per sender, independent of other senders
    g->phase = PH_END_TURN;
    g->players[0].cash = 1500;
    g->players[2].cash = 1500;
    Action spam = {
        .type = ACT_TRADE_OFFER, .player = 0,
        .u.trade = { .to = 1, .cash = 1 },
    };
    int sent0 = 0;
    for (int i = 0; i < 64; i++) {
        Action a = spam;
        if (game_apply(g, &a) == MONO_OK) sent0++;
    }
    CHECK(sent0 == 64, "sender can open 64 trades");
    CHECK(game_check(g, &spam) == MONO_ELIMIT,
          "65th trade from same sender rejected");
    Action other = {
        .type = ACT_TRADE_OFFER, .player = 2,
        .u.trade = { .to = 1, .cash = 1 },
    };
    CHECK(game_check(g, &other) == MONO_OK,
          "another sender can still open trades");

    free_fixture(&f);
}

static void test_auction_and_bankruptcy(void)
{
    GameRules r = game_rules_default();
    r.start_cash = 10;     // nobody can afford a property: rolls go to auction
    Fixture f = make_fixture(3, &r, 17);
    GameState *g = f.game;

    // roll until someone lands on an unowned property
    int guard = 200;
    while (g->phase != PH_AUCTION && guard-- > 0) {
        Action a = { .player = g->current };
        switch (g->phase) {
        case PH_ROLL: a.type = ACT_ROLL; break;
        case PH_CARD: a.type = ACT_CARD_ACK; break;
        case PH_BUY:  a.type = ACT_DECLINE; break;
        case PH_DEBT: a.type = ACT_BANKRUPT; break;
        case PH_END_TURN: a.type = ACT_END_TURN; break;
        default: guard = 0; continue;
        }
        if (game_apply(g, &a) != MONO_OK) break;
    }
    CHECK(g->phase == PH_AUCTION, "auction reached when the buyer is broke");

    if (g->phase == PH_AUCTION) {
        // everyone passes: the property stays with the bank
        guard = 100;
        while (g->phase == PH_AUCTION && guard-- > 0) {
            Action pass = { .type = ACT_PASS_BID, .player = g->auction_turn };
            CHECK(game_apply(g, &pass) == MONO_OK, "pass bid applies");
        }
        CHECK(g->phase == PH_END_TURN, "auction ends");
        CHECK(g->own[g->auction_sq].owner == OWNER_NONE, "unsold lot stays unowned");
    }

    free_fixture(&f);
}

// --- randomized determinism fuzz -------------------------------------------

typedef struct {
    uint32_t s;
} Lcg;

static uint32_t lcg(Lcg *r)
{
    r->s = r->s * 1664525u + 1013904223u;
    return r->s;
}

#define MAX_CANDIDATES 512

typedef struct {
    Action a;
} Cand;

static int add_cand(Cand *c, int n, const GameState *g, Action a)
{
    if (n >= MAX_CANDIDATES) return n;
    if (game_check(g, &a) == MONO_OK) c[n++].a = a;
    return n;
}

static int gather(const GameState *g, Cand *c, int limit_joins)
{
    int n = 0;
    if (g->phase == PH_LOBBY) {
        if (limit_joins > 0) {
            Action j = { .type = ACT_JOIN };
            snprintf(j.u.name, sizeof j.u.name, "X%d", limit_joins);
            n = add_cand(c, n, g, j);
        }
        Action s = { .type = ACT_START, .player = 0 };
        n = add_cand(c, n, g, s);
        return n;
    }
    if (g->phase == PH_GAME_OVER) return 0;

    uint16_t sq_count = (uint16_t)g->board->num_squares;
    uint16_t cur = g->current;

    { Action a = { .type = ACT_ROLL, .player = cur }; n = add_cand(c, n, g, a); }
    { Action a = { .type = ACT_BUY, .player = cur }; n = add_cand(c, n, g, a); }
    { Action a = { .type = ACT_DECLINE, .player = cur }; n = add_cand(c, n, g, a); }
    { Action a = { .type = ACT_CARD_ACK, .player = cur }; n = add_cand(c, n, g, a); }
    { Action a = { .type = ACT_PAY_JAIL, .player = cur }; n = add_cand(c, n, g, a); }
    { Action a = { .type = ACT_USE_JAIL_CARD, .player = cur }; n = add_cand(c, n, g, a); }
    { Action a = { .type = ACT_END_TURN, .player = cur }; n = add_cand(c, n, g, a); }

    { Action a = { .type = ACT_BID, .player = g->auction_turn,
                   .a = g->auction_bid + 1 }; n = add_cand(c, n, g, a); }
    { Action a = { .type = ACT_PASS_BID, .player = g->auction_turn };
      n = add_cand(c, n, g, a); }

    { Action a = { .type = ACT_BANKRUPT, .player = g->debtor }; n = add_cand(c, n, g, a); }

    for (uint16_t sq = 0; sq < sq_count; sq++) {
        Action b = { .type = ACT_BUILD, .player = cur, .a = sq };
        n = add_cand(c, n, g, b);
        Action s = { .type = ACT_SELL_BUILDING, .player = cur, .a = sq };
        n = add_cand(c, n, g, s);
        Action m = { .type = ACT_MORTGAGE, .player = cur, .a = sq };
        n = add_cand(c, n, g, m);
        Action u = { .type = ACT_UNMORTGAGE, .player = cur, .a = sq };
        n = add_cand(c, n, g, u);
    }

    // cash-only trade offers to every other active player
    for (uint16_t to = 0; to < g->num_players && n < MAX_CANDIDATES; to++) {
        if (to == cur) continue;
        Action t = { .type = ACT_TRADE_OFFER, .player = cur };
        t.u.trade.to = to;
        t.u.trade.cash = g->players[cur].cash >= 5 ? 5 : -5;
        if (g->players[cur].cash < 5) t.u.trade.cash = 0;
        if (t.u.trade.cash == 0) continue;
        n = add_cand(c, n, g, t);
    }
    for (uint16_t i = 0; i < g->num_trades && n < MAX_CANDIDATES; i++) {
        const OpenTrade *tr = &g->trades[i];
        Action acc = { .type = ACT_TRADE_ACCEPT, .player = tr->offer.to,
                       .a = (int32_t)tr->id };
        n = add_cand(c, n, g, acc);
        Action rej = { .type = ACT_TRADE_REJECT, .player = tr->offer.to,
                       .a = (int32_t)tr->id };
        n = add_cand(c, n, g, rej);
        Action wdr = { .type = ACT_TRADE_REJECT, .player = tr->from,
                       .a = (int32_t)tr->id };
        n = add_cand(c, n, g, wdr);
    }
    return n;
}

static void snapshot_roundtrip(const GameState *g)
{
    size_t sz = snapshot_size(g);
    uint8_t *buf = malloc(sz);
    CHECK(buf != NULL, "snapshot buffer allocates");
    if (!buf) return;

    size_t written = 0;
    MonoStatus st = snapshot_write(g, buf, sz, &written);
    CHECK(st == MONO_OK && written == sz, "snapshot writes exactly its size");

    MonoStatus err;
    GameState *r = snapshot_read(g->board, buf, sz, &err);
    CHECK(r != NULL, "snapshot reads back");
    if (r) {
        CHECK(same_state(g, r), "snapshot roundtrip preserves state");
        CHECK(r->active_count == g->active_count,
              "snapshot preserves active_count");
        CHECK(r->auction_rem == g->auction_rem,
              "snapshot preserves auction_rem");
        for (uint16_t s = 0; s < g->num_players; s++)
            if (g->players[s].used)
                CHECK(game_find_seat_by_name(r, g->players[s].name) == s,
                      "snapshot rebuilds name hash");
        game_free(r);
    }

    GameState *t = snapshot_read(g->board, buf, sz - 1, &err);
    CHECK(t == NULL, "truncated snapshot rejected");
    game_free(t);

    if (sz > 0) {
        CHECK(snapshot_write(g, buf, sz - 1, NULL) == MONO_ELIMIT,
              "undersized snapshot buffer rejected");
    }

    uint8_t *abuf = NULL;
    size_t alen = 0;
    MonoStatus ast = snapshot_encode_alloc(g, &abuf, &alen);
    CHECK(ast == MONO_OK && abuf != NULL && alen == sz,
          "single-pass snapshot alloc matches size");
    if (abuf) {
        CHECK(memcmp(abuf, buf, sz) == 0,
              "single-pass snapshot matches two-pass bytes");
        GameState *ar = snapshot_read(g->board, abuf, alen, &err);
        CHECK(ar != NULL, "single-pass snapshot reads back");
        if (ar) {
            CHECK(same_state(g, ar), "single-pass snapshot preserves state");
            game_free(ar);
        }
        free(abuf);
    }
    CHECK(snapshot_encode_alloc(NULL, &abuf, &alen) == MONO_EINVAL,
          "single-pass snapshot rejects NULL game");
    CHECK(snapshot_encode_alloc(g, NULL, &alen) == MONO_EINVAL,
          "single-pass snapshot rejects NULL out_buf");
    CHECK(snapshot_encode_alloc(g, &abuf, NULL) == MONO_EINVAL,
          "single-pass snapshot rejects NULL out_len");
    free(buf);
}

static void test_derived_caches(void)
{
    GameRules r = game_rules_default();
    MonoStatus st;
    Board *b = board_classic();
    GameState *g = game_new(b, &r, 5, &st);
    CHECK(g != NULL, "cache fixture allocates");
    if (!g) { board_free(b); return; }

    Action j = { .type = ACT_JOIN };
    snprintf(j.u.name, sizeof j.u.name, "Alice");
    CHECK(game_apply(g, &j) == MONO_OK, "Alice joins");
    snprintf(j.u.name, sizeof j.u.name, "Bob");
    CHECK(game_apply(g, &j) == MONO_OK, "Bob joins");
    snprintf(j.u.name, sizeof j.u.name, "Carol");
    CHECK(game_apply(g, &j) == MONO_OK, "Carol joins");
    CHECK(g->active_count == 3, "joins update active_count");
    CHECK(game_find_seat_by_name(g, "alice") == 0, "name hash ci lookup");
    CHECK(game_find_seat_by_name(g, "BOB") == 1, "name hash upper lookup");
    CHECK(game_find_seat_by_name(g, "nobody") == SEAT_NONE,
          "name hash miss returns SEAT_NONE");

    Action ren = { .type = ACT_RENAME, .player = 1 };
    snprintf(ren.u.name, sizeof ren.u.name, "Bobby");
    CHECK(game_apply(g, &ren) == MONO_OK, "rename applies");
    CHECK(game_find_seat_by_name(g, "Bob") == SEAT_NONE,
          "old name removed from hash");
    CHECK(game_find_seat_by_name(g, "bobby") == 1, "new name in hash");
    Action ren_dup = { .type = ACT_RENAME, .player = 2 };
    snprintf(ren_dup.u.name, sizeof ren_dup.u.name, "ALICE");
    CHECK(game_check(g, &ren_dup) == MONO_EILLEGAL,
          "duplicate rename rejected via hash");

    Action leave = { .type = ACT_LEAVE, .player = 1 };
    CHECK(game_apply(g, &leave) == MONO_OK, "lobby leave applies");
    CHECK(g->num_players == 2 && g->active_count == 2,
          "lobby leave compacts and decrements active_count");
    CHECK(game_find_seat_by_name(g, "Carol") == 1,
          "name hash rebuilt after compaction");
    CHECK(game_find_seat_by_name(g, "Bobby") == SEAT_NONE,
          "left player absent from rebuilt hash");
    snapshot_roundtrip(g);

    Action start = { .type = ACT_START, .player = 0 };
    CHECK(game_apply(g, &start) == MONO_OK, "game starts");
    CHECK(g->active_count == 2, "start sets active_count");
    Action bank = { .type = ACT_BANKRUPT, .player = 0 };
    CHECK(game_apply(g, &bank) == MONO_OK, "voluntary bankruptcy applies");
    CHECK(g->active_count == 1, "bankruptcy decrements active_count");
    game_free(g);

    // Auction pass/bankruptcy cache updates.
    GameRules ar = game_rules_default();
    ar.start_cash = 10;
    Fixture f = make_fixture(3, &ar, 17);
    g = f.game;
    CHECK(g != NULL, "auction cache fixture allocates");
    if (!g) { free_fixture(&f); board_free(b); return; }
    int guard = 200;
    while (g->phase != PH_AUCTION && guard-- > 0) {
        Action a = { .player = g->current };
        switch (g->phase) {
        case PH_ROLL:     a.type = ACT_ROLL; break;
        case PH_CARD:     a.type = ACT_CARD_ACK; break;
        case PH_BUY:      a.type = ACT_DECLINE; break;
        case PH_DEBT:     a.type = ACT_BANKRUPT; break;
        case PH_END_TURN: a.type = ACT_END_TURN; break;
        default: guard = 0; continue;
        }
        if (game_apply(g, &a) != MONO_OK) break;
    }
    CHECK(g->phase == PH_AUCTION, "auction reached for cache test");
    if (g->phase == PH_AUCTION) {
        CHECK(g->auction_rem == g->active_count,
              "auction_rem initialised to active_count");
        uint16_t first_turn = g->auction_turn;
        Action pass = { .type = ACT_PASS_BID, .player = first_turn };
        CHECK(game_apply(g, &pass) == MONO_OK, "auction pass applies");
        CHECK(g->auction_rem == g->active_count - 1,
              "pass decrements auction_rem");
        snapshot_roundtrip(g);
        if (g->phase == PH_AUCTION) {
            uint16_t victim = SEAT_NONE;
            for (uint16_t s = 0; s < g->num_players; s++)
                if (s != first_turn && g->players[s].used &&
                    !g->players[s].bankrupt && !g->auction_passed[s]) {
                    victim = s;
                    break;
                }
            if (victim != SEAT_NONE) {
                int ac = g->active_count, ar2 = g->auction_rem;
                Action bk = { .type = ACT_BANKRUPT, .player = victim };
                CHECK(game_apply(g, &bk) == MONO_OK,
                      "bankruptcy during auction applies");
                CHECK(g->active_count == ac - 1,
                      "auction bankruptcy decrements active_count");
                CHECK(g->auction_rem == ar2 - 1,
                      "auction bankruptcy decrements auction_rem");
            }
        }
        snapshot_roundtrip(g);
    }
    free_fixture(&f);
    board_free(b);
}

static void fuzz_seed(uint32_t seed, int players)
{
    GameRules r = game_rules_default();
    r.vacation_pot = (uint8_t)(seed & 1);
    r.uneven_build = (uint8_t)((seed >> 1) & 1);
    r.auction_on_decline = (uint8_t)((seed >> 2) & 1);
    r.doubles_jail_limit = (uint8_t)((seed >> 3) & 1 ? 3 : 0);

    Fixture a = make_fixture(players, &r, seed);
    Fixture b = make_fixture(players, &r, seed);
    CHECK(a.game && b.game, "fixture allocates");
    if (!a.game || !b.game) { free_fixture(&a); free_fixture(&b); return; }

    Lcg rng = { seed ^ 0xA5A5A5A5u };
    Cand cands[MAX_CANDIDATES];
    int joins = 3;

    for (int step = 0; step < 1500; step++) {
        int n = gather(a.game, cands, joins);
        if (n == 0) break;

        int pick = (int)(lcg(&rng) % (uint32_t)n);
        Action act = cands[pick].a;

        MonoStatus ra = game_apply(a.game, &act);
        MonoStatus rb = game_apply(b.game, &act);
        if (ra != rb) {
            printf("seed %u step %d: status diverged (%s vs %s)\n",
                   seed, step, mono_status_str(ra), mono_status_str(rb));
            failures++;
            break;
        }
        if (ra != MONO_OK) continue;
        if (act.type == ACT_JOIN && a.game->phase == PH_LOBBY) joins--;

        if (!same_state(a.game, b.game)) {
            printf("seed %u step %d: state diverged after action %d\n",
                   seed, step, act.type);
            failures++;
            break;
        }
        if (step % 100 == 0) snapshot_roundtrip(a.game);
        if (a.game->phase == PH_GAME_OVER) break;
    }
    snapshot_roundtrip(a.game);

    free_fixture(&a);
    free_fixture(&b);
}

static void test_determinism(void)
{
    for (uint32_t seed = 1; seed <= 40; seed++)
        fuzz_seed(seed, 2 + (int)(seed % 4));
}

// --- scale test: many players, larger board --------------------------------

static void test_scale(void)
{
    // build a 128-square board: GO, then 62 properties across 31 groups,
    // three railroads, two utilities, tax and special squares sprinkled in
    char text[8192];
    int n = 0;
    n += snprintf(text + n, sizeof text - n, "name | Big Board\n");
    for (int g = 0; g < 31; g++)
        n += snprintf(text + n, sizeof text - n, "group | G%d | 0x%06X\n", g,
                      (unsigned)(0x204060 + g * 0x040408) & 0xFFFFFF);
    n += snprintf(text + n, sizeof text - n, "go | GO\n");
    int squares = 1;
    for (int g = 0; g < 31 && squares + 4 < 120; g++) {
        for (int i = 0; i < 2; i++) {
            n += snprintf(text + n, sizeof text - n,
                          "property | G%d-%d | %d | %d | 50 | 2,10,30,90,160,250\n",
                          g, i, g, 60 + g * 10);
            squares++;
        }
        const char *special[] = { "fortune | Luck", "treasury | Vault",
                                  "tax | Toll | 100", "railroad | Line | 200 | 25,50,100,200",
                                  "utility | Grid | 150 | 4,10" };
        n += snprintf(text + n, sizeof text - n, "%s\n", special[g % 5]);
        squares++;
    }
    n += snprintf(text + n, sizeof text - n, "jail | Jail\n");
    squares++;
    while (squares < 128) {
        n += snprintf(text + n, sizeof text - n, "parking | Rest\n");
        squares++;
    }
    n += snprintf(text + n, sizeof text - n,
                  "card | fortune | money | 50 | 0 | Win\n"
                  "card | treasury | money | -25 | 0 | Lose\n");

    char err[160];
    Board *board = board_parse(text, err, sizeof err);
    CHECK(board != NULL, "large board parses");
    if (!board) { printf("  error: %s\n", err); return; }
    CHECK(board->num_squares == 128, "128 squares");
    CHECK(board->num_groups == 31, "31 groups");

    GameRules rules = game_rules_default();
    MonoStatus st;
    GameState *g = game_new(board, &rules, 123, &st);
    CHECK(g != NULL, "game allocates on the large board");
    if (!g) { board_free(board); return; }

    for (int i = 0; i < 200; i++) {
        Action join = { .type = ACT_JOIN };
        snprintf(join.u.name, sizeof join.u.name, "Player%d", i);
        CHECK(game_apply(g, &join) == MONO_OK, "200th player joins");
    }
    CHECK(g->num_players == 200, "200 players seated");

    Action start = { .type = ACT_START, .player = 0 };
    CHECK(game_apply(g, &start) == MONO_OK, "game starts with 200 players");

    // every player takes a turn
    int turns = 0;
    int guard = 5000;
    while (turns < 200 && guard-- > 0) {
        Action roll = { .type = ACT_ROLL, .player = g->current };
        if (game_check(g, &roll) != MONO_OK) break;
        CHECK(game_apply(g, &roll) == MONO_OK, "roll applies");
        turns++;
        while (g->phase == PH_CARD) {
            Action ack = { .type = ACT_CARD_ACK, .player = g->current };
            CHECK(game_apply(g, &ack) == MONO_OK, "card ack applies");
        }
        while (g->phase == PH_BUY) {
            Action d = { .type = ACT_DECLINE, .player = g->current };
            CHECK(game_apply(g, &d) == MONO_OK, "decline applies");
        }
        while (g->phase == PH_AUCTION) {
            Action pass = { .type = ACT_PASS_BID, .player = g->auction_turn };
            CHECK(game_apply(g, &pass) == MONO_OK, "auction pass applies");
        }
        while (g->phase == PH_DEBT) {
            Action b = { .type = ACT_BANKRUPT, .player = g->current };
            CHECK(game_apply(g, &b) == MONO_OK, "bankrupt applies");
        }
        if (g->phase == PH_END_TURN) {
            Action end = { .type = ACT_END_TURN, .player = g->current };
            CHECK(game_apply(g, &end) == MONO_OK, "end turn applies");
        }
    }
    CHECK(turns == 200, "all 200 players rolled at least once");

    game_free(g);
    board_free(board);
}

static void test_bot_ai(void)
{
    GameRules r = game_rules_default();
    Fixture f = make_fixture(3, &r, 42);
    GameState *g = f.game;
    CHECK(g != NULL, "bot fixture allocates");
    if (!g) { free_fixture(&f); return; }

    // Monopoly completion: seat 0 owns sq 1 (brown), lands on sq 3 (brown, $60)
    // with only $65 cash (below normal reserve, but completes a monopoly).
    g->own[1].owner = 1;
    g->players[0].cash = 65;
    g->players[0].pos = 3;
    g->phase = PH_BUY;
    g->current = 0;
    Action act;
    CHECK(bot_choose(g, 0, &act) && act.type == ACT_BUY,
          "bot buys monopoly-completing property even with low cash");

    // Mortgage ordering: seat 0 owns sq 1+3 (monopoly) and sq 6 (singleton).
    // In debt, bot must mortgage singleton sq 6 before touching monopoly.
    g->own[3].owner = 1;
    g->own[6].owner = 1;
    g->players[0].cash = 10;
    g->phase = PH_DEBT;
    g->debtor = 0;
    g->debt = 50;
    CHECK(bot_choose(g, 0, &act) && act.type == ACT_MORTGAGE && act.a == 6,
          "bot mortgages singleton before monopoly");

    // Trade response: seat 1 rejects a bad trade (gives away monopoly-completer for $10)
    g->phase = PH_END_TURN;
    g->own[6].owner = 2; // seat 1
    g->own[8].owner = 1;
    g->own[9].owner = 1;
    uint16_t want_sq = 6;
    Action offer = { .type = ACT_TRADE_OFFER, .player = 0 };
    offer.u.trade.to = 1;
    offer.u.trade.cash = 10;
    offer.u.trade.num_want = 1;
    offer.u.trade.want = &want_sq;
    CHECK(game_apply(g, &offer) == MONO_OK, "trade offer applies");
    CHECK(bot_choose(g, 1, &act) && act.type == ACT_TRADE_REJECT,
          "bot rejects lopsided monopoly-completing trade");
    CHECK(game_apply(g, &act) == MONO_OK, "bot reject clears offer");

    // Mortgaged property valuation: Royal Flush (sq 39, $400) mortgaged by
    // seat 0 must not be valued at full price after paying $399; the bot
    // would also owe the $220 unmortgage cost.
    g->own[39].owner = 1;
    g->own[39].mortgaged = 1;
    uint16_t give_sq = 39;
    Action moffer = { .type = ACT_TRADE_OFFER, .player = 0 };
    moffer.u.trade.to = 1;
    moffer.u.trade.cash = -399;
    moffer.u.trade.num_give = 1;
    moffer.u.trade.give = &give_sq;
    CHECK(game_apply(g, &moffer) == MONO_OK, "mortgaged trade offer applies");
    CHECK(bot_choose(g, 1, &act) && act.type == ACT_TRADE_REJECT,
          "bot rejects overpriced mortgaged property trade");
    CHECK(game_apply(g, &act) == MONO_OK, "bot reject clears mortgaged offer");

    // Full bot-vs-bot simulation: deterministic across two runs, no infinite loops
    Fixture a = make_fixture(4, &r, 99);
    Fixture b = make_fixture(4, &r, 99);
    for (int step = 0; step < 2500; step++) {
        if (a.game->phase == PH_GAME_OVER) break;
        uint16_t actor = a.game->num_trades > 0 ? a.game->trades[0].offer.to
                       : (a.game->phase == PH_AUCTION) ? a.game->auction_turn
                       : (a.game->phase == PH_DEBT) ? a.game->debtor
                       : a.game->current;
        Action ba, bb;
        int ok_a = bot_choose(a.game, actor, &ba);
        int ok_b = bot_choose(b.game, actor, &bb);
        CHECK(ok_a == ok_b && ok_a == 1, "bot_choose deterministic");
        if (!ok_a || !ok_b) break;
        CHECK(game_apply(a.game, &ba) == MONO_OK, "bot action A legal");
        CHECK(game_apply(b.game, &bb) == MONO_OK, "bot action B legal");
        if (failures > 5) break;
    }
    CHECK(same_state(a.game, b.game), "bot-vs-bot simulation stays bit-identical");

    // Out-of-turn trade & negotiation counter-offer + duplicate name check
    {
        MonoStatus st2;
        GameState *lg = game_new(f.board, &r, 7, &st2);
        Action j1 = { .type = ACT_JOIN };
        snprintf(j1.u.name, sizeof j1.u.name, "Alice");
        CHECK(game_apply(lg, &j1) == MONO_OK, "first player joins");
        Action j2 = { .type = ACT_JOIN };
        snprintf(j2.u.name, sizeof j2.u.name, "alice");
        CHECK(game_check(lg, &j2) == MONO_EILLEGAL, "duplicate name rejected");
        game_free(lg);
    }

    // seat 1 proposes out-of-turn while g->current == 0 in PH_ROLL
    g->phase = PH_ROLL;
    g->current = 0;
    g->own[6].owner = 2; // seat 1 owns 6
    g->own[8].owner = 1; // seat 0 owns 8
    uint16_t g_sq = 6, w_sq = 8;
    Action oot = { .type = ACT_TRADE_OFFER, .player = 1 };
    oot.u.trade.to = 0;
    oot.u.trade.cash = 10;
    oot.u.trade.num_give = 1;
    oot.u.trade.num_want = 1;
    oot.u.trade.give = &g_sq;
    oot.u.trade.want = &w_sq;
    CHECK(game_apply(g, &oot) == MONO_OK, "out-of-turn trade offer succeeds");

    // seat 0 negotiates by sending a counter-offer back to seat 1
    uint32_t oot_id = g->trades[0].id;
    Action cnt = { .type = ACT_TRADE_OFFER, .player = 0, .a = (int32_t)oot_id };
    cnt.u.trade.to = 1;
    cnt.u.trade.cash = -25;
    cnt.u.trade.num_give = 1;
    cnt.u.trade.num_want = 1;
    cnt.u.trade.give = &w_sq;
    cnt.u.trade.want = &g_sq;
    CHECK(game_apply(g, &cnt) == MONO_OK, "trade negotiation counter-offer succeeds");
    CHECK(g->num_trades == 1 && g->trades[0].id == oot_id &&
          g->trades[0].from == 0 && g->trades[0].offer.to == 1 &&
          g->trades[0].offer.cash == -25,
          "counter-offer updated active trade");
    Action acc = { .type = ACT_TRADE_ACCEPT, .player = 1, .a = (int32_t)oot_id };
    CHECK(game_apply(g, &acc) == MONO_OK, "counter-offer accepted");

    free_fixture(&a);
    free_fixture(&b);
    free_fixture(&f);
}

static void test_security_and_replay(void)
{
    GameRules r = game_rules_default();
    MonoStatus err;

    // Host dice outcome captured and replayed without consuming client RNG.
    Fixture a = make_fixture(2, &r, 123);
    GameState *g = a.game;
    CHECK(g != NULL, "replay fixture allocates");
    if (g) {
        Action roll = { .type = ACT_ROLL, .player = 0 };
        CHECK(game_apply(g, &roll) == MONO_OK, "host roll applies");
        uint32_t outcome = game_capture_outcome(g);
        CHECK(action_outcome_has_dice(outcome), "roll captures dice outcome");
        int d0 = 0, d1 = 0;
        action_outcome_get_dice(outcome, &d0, &d1);
        CHECK(d0 == g->dice[0] && d1 == g->dice[1],
              "captured dice match rolled dice");

        Fixture b = make_fixture(2, &r, 123);
        GameState *gb = b.game;
        CHECK(gb != NULL, "replay fixture 2 allocates");
        if (gb) {
            gb->rng = 0x12345678u;
            Action replay = roll;
            replay.outcome = outcome;
            CHECK(game_apply(gb, &replay) == MONO_OK, "replayed roll applies");
            CHECK(gb->dice[0] == g->dice[0] && gb->dice[1] == g->dice[1],
                  "replay uses host dice");
            CHECK(gb->rng == 0x12345678u, "replay did not consume client rng");
        }
        free_fixture(&b);
    }
    free_fixture(&a);

    // Card outcome replay with a different client deck order.
    Fixture c = make_fixture(2, &r, 42);
    GameState *gc = c.game;
    CHECK(gc != NULL, "card fixture allocates");
    if (gc) {
        Action forced = { .type = ACT_ROLL, .player = 0,
                          .outcome = action_outcome_dice(1, 1) };
        CHECK(game_apply(gc, &forced) == MONO_OK,
              "forced roll lands on card square");
        uint32_t cout = game_capture_outcome(gc);
        CHECK(action_outcome_has_card(cout), "card draw captured");
        int cdeck = 0, cidx = 0;
        action_outcome_get_card(cout, &cdeck, &cidx);
        CHECK(cdeck == gc->card_deck && cidx == gc->card_index,
              "captured card matches state");

        Fixture d = make_fixture(2, &r, 42);
        GameState *gd = d.game;
        CHECK(gd != NULL, "card replay fixture allocates");
        if (gd) {
            gd->rng = 0xABCDEF01u;
            for (int deck = 0; deck < DECK_COUNT; deck++) {
                int n = gd->board->num_cards[deck];
                for (int i = 0; i < n; i++)
                    gd->deck_order[deck][i] = (uint32_t)(n - 1 - i);
            }
            Action replay = forced;
            replay.outcome = cout;
            CHECK(game_apply(gd, &replay) == MONO_OK, "card replay applies");
            CHECK(gd->card_deck == gc->card_deck &&
                  gd->card_index == gc->card_index,
                  "replay uses host card");
            CHECK(gd->deck_pos[gc->card_deck] == gc->deck_pos[gc->card_deck],
                  "replay advances deck position identically");
            CHECK(gd->rng == 0xABCDEF01u, "card replay did not consume rng");
        }
        free_fixture(&d);

        // Redacted snapshot hides RNG/deck order; full snapshot keeps both.
        uint8_t *full = NULL, *red = NULL;
        size_t flen = 0, rlen = 0;
        CHECK(snapshot_encode_alloc(gc, &full, &flen) == MONO_OK,
              "full snapshot encodes");
        CHECK(snapshot_encode_alloc_client(gc, &red, &rlen) == MONO_OK,
              "client snapshot encodes");
        CHECK(flen == rlen, "redacted snapshot keeps same wire size");
        GameState *dfull = snapshot_read(gc->board, full, flen, &err);
        GameState *dred = snapshot_read(gc->board, red, rlen, &err);
        CHECK(dfull != NULL && dred != NULL, "both snapshots decode");
        if (dfull) {
            CHECK(dfull->rng == gc->rng, "full snapshot preserves rng");
            int same = 1;
            for (int deck = 0; deck < DECK_COUNT; deck++) {
                int n = gc->board->num_cards[deck];
                for (int i = 0; i < n; i++)
                    if (dfull->deck_order[deck][i] != gc->deck_order[deck][i])
                        same = 0;
            }
            CHECK(same, "full snapshot preserves deck order");
            game_free(dfull);
        }
        if (dred) {
            CHECK(dred->rng == 0, "redacted snapshot zeros rng");
            int identity = 1;
            for (int deck = 0; deck < DECK_COUNT; deck++) {
                int n = gc->board->num_cards[deck];
                for (int i = 0; i < n; i++)
                    if (dred->deck_order[deck][i] != (uint32_t)i)
                        identity = 0;
            }
            CHECK(identity, "redacted snapshot uses identity deck order");
            game_free(dred);
        }
        free(full);
        free(red);
    }
    free_fixture(&c);

    // Malicious snapshot fields are rejected.
    Fixture bad = make_fixture(2, &r, 7);
    GameState *gx = bad.game;
    CHECK(gx != NULL, "malicious snapshot fixture allocates");
    if (gx) {
        uint8_t *buf = NULL;
        size_t len = 0;
        gx->card_deck = 191;
        CHECK(snapshot_encode_alloc(gx, &buf, &len) == MONO_OK,
              "encode bad card deck");
        CHECK(snapshot_read(gx->board, buf, len, &err) == NULL,
              "snapshot rejects out-of-range card_deck");
        free(buf);
        buf = NULL; len = 0;

        gx->card_deck = 0;
        gx->phase = PH_CARD;
        gx->card_index = 60000;
        CHECK(snapshot_encode_alloc(gx, &buf, &len) == MONO_OK,
              "encode bad card index");
        CHECK(snapshot_read(gx->board, buf, len, &err) == NULL,
              "snapshot rejects out-of-range card_index");
        free(buf);
        buf = NULL; len = 0;

        gx->card_index = 0;
        gx->phase = PH_AUCTION;
        gx->auction_sq = 100000;
        CHECK(snapshot_encode_alloc(gx, &buf, &len) == MONO_OK,
              "encode bad auction_sq");
        CHECK(snapshot_read(gx->board, buf, len, &err) == NULL,
              "snapshot rejects out-of-range auction_sq");
        free(buf);
    }
    free_fixture(&bad);

    // More than 64 total trades must still round-trip through snapshots.
    Fixture tr = make_fixture(3, &r, 13);
    GameState *gt = tr.game;
    CHECK(gt != NULL, "trade snapshot fixture allocates");
    if (gt) {
        gt->phase = PH_END_TURN;
        Action spam = {
            .type = ACT_TRADE_OFFER, .player = 0,
            .u.trade = { .to = 1, .cash = 1 },
        };
        int made = 0;
        for (int i = 0; i < 64; i++) {
            Action x = spam;
            if (game_apply(gt, &x) == MONO_OK) made++;
        }
        CHECK(made == 64, "64 trades from first sender");
        Action other = {
            .type = ACT_TRADE_OFFER, .player = 2,
            .u.trade = { .to = 1, .cash = 1 },
        };
        CHECK(game_apply(gt, &other) == MONO_OK, "65th trade from second sender");
        CHECK(gt->num_trades == 65, "65 open trades total");
        snapshot_roundtrip(gt);
    }
    free_fixture(&tr);

    // Auction never selects the high bidder after a mid-auction bankruptcy.
    Fixture au = make_fixture(3, &r, 11);
    GameState *ga = au.game;
    CHECK(ga != NULL, "auction fixture allocates");
    if (ga) {
        ga->phase = PH_AUCTION;
        ga->auction_sq = 1;
        ga->auction_high = SEAT_NONE;
        ga->auction_turn = 0;
        ga->auction_bid = 0;
        ga->auction_rem = ga->active_count;
        if (ga->auction_passed)
            memset(ga->auction_passed, 0, ga->num_players);
        Action b0 = { .type = ACT_BID, .player = 0, .a = 10 };
        CHECK(game_apply(ga, &b0) == MONO_OK, "seat 0 bids");
        CHECK(ga->auction_high == 0 && ga->auction_turn == 1,
              "auction moves to seat 1");
        Action bk1 = { .type = ACT_BANKRUPT, .player = 1 };
        CHECK(game_apply(ga, &bk1) == MONO_OK, "seat 1 bankrupt during auction");
        CHECK(ga->phase != PH_AUCTION ||
              (ga->auction_turn != ga->auction_high && ga->auction_turn == 2),
              "auction skips bankrupt seat and high bidder");
        if (ga->phase == PH_AUCTION) {
            Action b2 = { .type = ACT_BID, .player = 2, .a = 20 };
            CHECK(game_apply(ga, &b2) == MONO_OK, "seat 2 bids");
            CHECK(ga->auction_turn != ga->auction_high &&
                  ga->auction_turn == 0, "auction moves to seat 0");
            Action b0b = { .type = ACT_BID, .player = 0, .a = 30 };
            CHECK(game_apply(ga, &b0b) == MONO_OK, "seat 0 bids again");
            CHECK(ga->auction_turn != ga->auction_high &&
                  ga->auction_turn == 2, "auction skips high bidder");
            Action p2 = { .type = ACT_PASS_BID, .player = 2 };
            CHECK(game_apply(ga, &p2) == MONO_OK, "seat 2 passes");
        }
    }
    free_fixture(&au);

    // Short protocol reads fail cleanly (zero-initialized reader buffers).
    uint8_t short_body[2] = { 1, 0 };
    ProtoMsg sm = { .type = MSG_HELLO, .body = short_body, .body_len = sizeof short_body };
    uint16_t ver = 0;
    char name[MONO_NAME_LEN];
    char room[MONO_ROOM_LEN];
    uint64_t tok = 0;
    CHECK(proto_read_hello(&sm, &ver, name, &tok, room, sizeof room) == MONO_EINVAL,
          "short HELLO read rejected");

    // Room codes + HELLO room field roundtrip.
    char nrm[MONO_ROOM_LEN];
    mono_normalize_room("ab c-1_?Z", nrm, sizeof nrm);
    CHECK(strcmp(nrm, "ABC-1_Z") == 0, "room code normalization");
    mono_normalize_room("", nrm, sizeof nrm);
    CHECK(nrm[0] == '\0', "empty room code");
    char clean[96], rroom[MONO_ROOM_LEN];
    mono_split_room_target("127.0.0.1:7777/room-a", clean, sizeof clean,
                           rroom, sizeof rroom);
    CHECK(strcmp(clean, "127.0.0.1:7777") == 0 &&
          strcmp(rroom, "ROOM-A") == 0, "room split host:port/room");
    mono_split_room_target("ws://[::1]:7777/ws?room=abc", clean, sizeof clean,
                           rroom, sizeof rroom);
    CHECK(strcmp(clean, "ws://[::1]:7777/ws?room=abc") == 0 &&
          strcmp(rroom, "ABC") == 0, "room split ws query");
    mono_split_room_target("127.0.0.1:7777", clean, sizeof clean,
                           rroom, sizeof rroom);
    CHECK(strcmp(clean, "127.0.0.1:7777") == 0 && rroom[0] == '\0',
          "room split plain target");
    uint8_t hbuf[128];
    size_t hn = proto_build_hello(hbuf, sizeof hbuf, "Alice", 0x123456789ULL,
                                  "room-x");
    CHECK(hn > 0, "HELLO with room builds");
    ProtoMsg hm;
    CHECK(proto_parse(hbuf, hn, &hm) == 1, "HELLO parses");
    char hname[MONO_NAME_LEN], hroom[MONO_ROOM_LEN];
    uint16_t hver = 0;
    uint64_t htok = 0;
    CHECK(proto_read_hello(&hm, &hver, hname, &htok,
                           hroom, sizeof hroom) == MONO_OK, "HELLO with room reads");
    CHECK(hver == PROTO_VERSION && strcmp(hname, "Alice") == 0 &&
          htok == 0x123456789ULL && strcmp(hroom, "room-x") == 0,
          "HELLO with room fields match");
    CHECK(proto_parse(hbuf, hn - 1, &hm) == 1 &&
          proto_read_hello(&hm, &hver, hname, &htok,
                           hroom, sizeof hroom) == MONO_EINVAL,
          "truncated HELLO rejected");

    // Room browser / room creation protocol roundtrips.
    uint8_t rlbuf[512];
    RoomListEntry rl[2];
    memset(rl, 0, sizeof rl);
    mono_str_copy(rl[0].code, sizeof rl[0].code, "ABCDEFGHJKLM");
    mono_str_copy(rl[0].name, sizeof rl[0].name, "Public Party");
    mono_str_copy(rl[0].board, sizeof rl[0].board, "Neon Circuit");
    rl[0].players = 3; rl[0].max_players = 12; rl[0].phase = PH_LOBBY;
    rl[0].allow_mortgage = 0; rl[0].rent_in_jail = 1;
    rl[0].auction_on_decline = 0; rl[0].vacation_pot = 1;
    rl[0].start_cash = 2000;
    mono_str_copy(rl[1].code, sizeof rl[1].code, "ZYXWVUTSRQPN");
    mono_str_copy(rl[1].name, sizeof rl[1].name, "Second");
    mono_str_copy(rl[1].board, sizeof rl[1].board, "Classic");
    rl[1].players = 1; rl[1].max_players = 8; rl[1].phase = PH_ROLL;
    rl[1].start_cash = 1500;
    size_t rln = proto_build_room_list(rlbuf, sizeof rlbuf, rl, 2);
    CHECK(rln > 0, "room list builds");
    ProtoMsg rlm;
    CHECK(proto_parse(rlbuf, rln, &rlm) == 1, "room list parses");
    RoomListEntry rlo[4];
    CHECK(proto_read_room_list(&rlm, rlo, 4) == 2, "room list reads two entries");
    CHECK(strcmp(rlo[0].code, "ABCDEFGHJKLM") == 0 &&
          strcmp(rlo[0].name, "Public Party") == 0 &&
          strcmp(rlo[0].board, "Neon Circuit") == 0 &&
          rlo[0].players == 3 && rlo[0].max_players == 12 &&
          rlo[0].phase == PH_LOBBY && rlo[0].start_cash == 2000 &&
          rlo[0].allow_mortgage == 0 && rlo[0].rent_in_jail == 1 &&
          rlo[0].auction_on_decline == 0 && rlo[0].vacation_pot == 1,
          "room list entry fields roundtrip");
    CHECK(proto_read_room_list(&rlm, rlo, 1) == 1, "room list read clamped to max");

    RoomSettings crs;
    memset(&crs, 0, sizeof crs);
    mono_str_copy(crs.name, sizeof crs.name, "My Room");
    crs.max_players = 10; crs.is_private = 1; crs.start_cash = 1800;
    crs.allow_mortgage = 1; crs.rent_in_jail = 0;
    crs.auction_on_decline = 1; crs.vacation_pot = 0;
    const char *bt = "name | Custom\n";
    uint8_t crbuf[256];
    size_t crn = proto_build_room_create(crbuf, sizeof crbuf, &crs, bt, strlen(bt));
    CHECK(crn > 0, "room create builds");
    ProtoMsg crm;
    CHECK(proto_parse(crbuf, crn, &crm) == 1, "room create parses");
    RoomSettings crs2;
    char *bt2 = NULL;
    size_t bl2 = 0;
    CHECK(proto_read_room_create(&crm, &crs2, &bt2, &bl2) == MONO_OK,
          "room create reads");
    CHECK(strcmp(crs2.name, "My Room") == 0 && crs2.max_players == 10 &&
          crs2.is_private == 1 && crs2.start_cash == 1800 &&
          crs2.allow_mortgage == 1 && crs2.rent_in_jail == 0 &&
          crs2.auction_on_decline == 1 && crs2.vacation_pot == 0,
          "room create settings roundtrip");
    CHECK(bt2 && bl2 == strlen(bt) && memcmp(bt2, bt, bl2) == 0,
          "room create board text roundtrip");
    free(bt2);
    CHECK(proto_parse(crbuf, crn - 2, &crm) == 1 &&
          proto_read_room_create(&crm, &crs2, &bt2, &bl2) != MONO_OK,
          "truncated room create rejected");

    uint8_t rc_buf[64];
    size_t rc_n = proto_build_room_created(rc_buf, sizeof rc_buf, "ABCDEFGHJKLM");
    CHECK(rc_n > 0, "room created builds");
    ProtoMsg rcm;
    char rc_code[MONO_ROOM_LEN];
    CHECK(proto_parse(rc_buf, rc_n, &rcm) == 1 &&
          proto_read_room_created(&rcm, rc_code, sizeof rc_code) == MONO_OK &&
          strcmp(rc_code, "ABCDEFGHJKLM") == 0,
          "room created roundtrip");
}

int main(void)
{
    test_rent_rules();
    test_build_rules();
    test_jail_and_cards();
    test_trade();
    test_auction_and_bankruptcy();
    test_determinism();
    test_scale();
    test_derived_caches();
    test_security_and_replay();
    test_bot_ai();

    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("rules tests passed");
    return 0;
}
