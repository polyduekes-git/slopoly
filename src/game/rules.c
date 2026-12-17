#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rules.h"

// Protocol ceiling: seats travel as uint16 on the wire (65535 reserved for
// SEAT_NONE). This is not a game-design limit.
#define MAX_SEATS 65534

static int count_trades_from(const GameState *g, uint16_t seat);

// --- small helpers ----------------------------------------------------------

static int seat_used(const GameState *g, uint16_t s)
{
    return s < g->num_players && g->players[s].used;
}

static int seat_active(const GameState *g, uint16_t s)
{
    return seat_used(g, s) && !g->players[s].bankrupt;
}

static uint32_t rng_next(GameState *g)
{
    uint32_t x = g->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g->rng = x ? x : 0x9E3779B9u;   // xorshift never emits 0 from a nonzero seed
    return g->rng;
}

static int rng_below(GameState *g, int n)
{
    return (int)(rng_next(g) % (uint32_t)n);
}

static void ev(GameState *g, EventType type, uint16_t player, uint16_t other,
               int32_t value)
{
    if (g->num_events == g->cap_events) {
        int cap = g->cap_events ? g->cap_events * 2 : 8;
        Event *e = realloc(g->events, (size_t)cap * sizeof *e);
        if (!e) return;          // events are advisory; never fail the action
        g->events = e;
        g->cap_events = cap;
    }
    g->events[g->num_events++] = (Event){
        .type = (uint8_t)type, .player = player, .other = other, .value = value
    };
}

static void ev_cash(GameState *g, uint16_t seat, int32_t delta)
{
    ev(g, EV_CASH, seat, 0, delta);
}

static void replay_load(GameState *g, uint32_t outcome)
{
    g->replay_has_dice = 0;
    g->replay_dice[0] = 0;
    g->replay_dice[1] = 0;
    g->replay_has_card = 0;
    g->replay_card_deck = 0;
    g->replay_card_index = 0;
    if (!outcome) return;
    if (action_outcome_has_dice(outcome)) {
        int d0 = 0, d1 = 0;
        action_outcome_get_dice(outcome, &d0, &d1);
        if (d0 >= 1 && d0 <= 6 && d1 >= 1 && d1 <= 6) {
            g->replay_has_dice = 1;
            g->replay_dice[0] = (uint8_t)d0;
            g->replay_dice[1] = (uint8_t)d1;
        }
    }
    if (action_outcome_has_card(outcome)) {
        int deck = 0, idx = 0;
        action_outcome_get_card(outcome, &deck, &idx);
        if (deck >= 0 && deck < DECK_COUNT && idx >= 0 && idx <= 0xFFFF) {
            g->replay_has_card = 1;
            g->replay_card_deck = (uint8_t)deck;
            g->replay_card_index = (uint16_t)idx;
        }
    }
}

static void replay_clear(GameState *g)
{
    g->replay_has_dice = 0;
    g->replay_has_card = 0;
}

uint32_t game_capture_outcome(const GameState *g)
{
    if (!g) return 0;
    int have_dice = 0, d0 = 0, d1 = 0;
    int have_card = 0, deck = 0, idx = 0;
    for (int i = 0; i < g->num_events; i++) {
        const Event *e = &g->events[i];
        if (e->type == EV_DICE) {
            d0 = (int)(e->value & 0xFF);
            d1 = (int)((e->value >> 8) & 0xFF);
            have_dice = 1;
        } else if (e->type == EV_CARD) {
            deck = (int)e->other;
            idx = e->value;
            have_card = 1;
        }
    }
    uint32_t out = 0;
    if (have_dice && d0 >= 1 && d0 <= 6 && d1 >= 1 && d1 <= 6)
        out = action_outcome_merge(out, action_outcome_dice(d0, d1));
    if (have_card && deck >= 0 && deck < DECK_COUNT && idx >= 0 && idx <= 0xFFFF)
        out = action_outcome_merge(out, action_outcome_card(deck, idx));
    return out;
}

// --- dictionary data --------------------------------------------------------

GameRules game_rules_default(void)
{
    return (GameRules){
        .start_cash = 1500,
        .go_salary = 200,
        .jail_fine = 50,
        .house_supply = 32,
        .hotel_supply = 12,
        .allow_mortgage = 1,
        .rent_in_jail = 1,
        .uneven_build = 0,
        .double_rent_full = 1,
        .auction_on_decline = 1,
        .vacation_pot = 0,
        .doubles_jail_limit = 3,
    };
}

// --- lifecycle --------------------------------------------------------------

static void free_trade(StoredTrade *t)
{
    free(t->give);
    free(t->want);
    t->give = NULL;
    t->want = NULL;
    t->num_give = t->num_want = 0;
}

static void clear_all_trades(GameState *g)
{
    for (uint16_t i = 0; i < g->num_trades; i++)
        free_trade(&g->trades[i].offer);
    g->num_trades = 0;
}

static void free_state(GameState *g)
{
    if (!g) return;
    free(g->players);
    free(g->own);
    free(g->auction_passed);
    free(g->name_ht);
    free(g->deck_order[0]);
    free(g->deck_order[1]);
    clear_all_trades(g);
    free(g->trades);
    free(g->events);
    free(g);
}

GameState *game_new(Board *board, const GameRules *rules, uint32_t seed,
                    MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (!board || !rules || rules->start_cash < 0 || rules->go_salary < 0 ||
        rules->jail_fine < 0 || rules->house_supply < 0 || rules->hotel_supply < 0 ||
        rules->doubles_jail_limit > 10) {
        if (err) *err = MONO_EINVAL;
        return NULL;
    }

    GameState *g = calloc(1, sizeof *g);
    if (!g) goto oom;

    g->board = board;
    g->rules = *rules;
    if (!g->rules.doubles_jail_limit) g->rules.doubles_jail_limit = 0;
    g->rng = seed ? seed : 1u;
    g->phase = PH_LOBBY;
    g->rent_mult = 1;
    g->houses_left = rules->house_supply ? rules->house_supply : -1;
    g->hotels_left = rules->hotel_supply ? rules->hotel_supply : -1;
    g->current = 0;
    g->auction_high = SEAT_NONE;
    g->auction_turn = SEAT_NONE;
    g->creditor = SEAT_NONE;
    g->winner = SEAT_NONE;
    g->next_trade_id = 1;

    g->own = calloc((size_t)board->num_squares, sizeof *g->own);
    if (!g->own) goto oom;

    for (int d = 0; d < DECK_COUNT; d++) {
        int n = board->num_cards[d];
        if (n <= 0) continue;
        g->deck_order[d] = malloc((size_t)n * sizeof(uint32_t));
        if (!g->deck_order[d]) goto oom;
        for (int i = 0; i < n; i++) g->deck_order[d][i] = (uint32_t)i;
        // Fisher-Yates with the game rng: part of the deterministic state
        for (int i = n - 1; i > 0; i--) {
            int j = rng_below(g, i + 1);
            uint32_t tmp = g->deck_order[d][i];
            g->deck_order[d][i] = g->deck_order[d][j];
            g->deck_order[d][j] = tmp;
        }
        g->deck_pos[d] = 0;
    }
    return g;

oom:
    free_state(g);
    if (err) *err = MONO_ENOMEM;
    return NULL;
}

void game_free(GameState *g)
{
    free_state(g);
}

static int ensure_seats(GameState *g, uint16_t need)
{
    if (need <= g->cap_players) return 1;
    int cap = g->cap_players ? g->cap_players : 8;
    while (cap < need) {
        if (cap > MAX_SEATS / 2) { cap = MAX_SEATS; break; }
        cap *= 2;
    }
    Player *p = realloc(g->players, (size_t)cap * sizeof *p);
    if (!p) return 0;
    g->players = p;
    uint8_t *passed = realloc(g->auction_passed, (size_t)cap);
    if (!passed) return 0;
    g->auction_passed = passed;
    g->cap_players = (uint16_t)cap;
    return 1;
}

// --- queries ----------------------------------------------------------------

int game_active_count(const GameState *g)
{
    return g ? (int)g->active_count : 0;
}

uint16_t game_next_active(const GameState *g, uint16_t seat)
{
    if (!g->num_players) return SEAT_NONE;
    for (uint16_t i = 1; i <= g->num_players; i++) {
        uint16_t s = (uint16_t)((seat + i) % g->num_players);
        if (seat_active(g, s)) return s;
    }
    return SEAT_NONE;
}

int game_count_owned(const GameState *g, uint16_t seat, uint8_t square_type)
{
    int n = 0;
    for (int sq = 0; sq < g->board->num_squares; sq++)
        if (g->own[sq].owner == seat + 1 && g->board->sq[sq].type == square_type) n++;
    return n;
}

int game_owns_group(const GameState *g, uint16_t seat, int group)
{
    if (group < 0 || group >= g->board->num_groups) return 0;
    int count = board_group_size(g->board, group);
    if (count == 0) return 0;
    for (int i = 0; i < count; i++) {
        int sq = board_group_member(g->board, group, i);
        if (g->own[sq].owner != seat + 1) return 0;
    }
    return 1;
}

int game_rent(const GameState *g, int sq, int dice_total)
{
    if (sq < 0 || sq >= g->board->num_squares) return 0;
    const SquareDef *q = &g->board->sq[sq];
    const Ownership *o = &g->own[sq];
    if (o->owner == OWNER_NONE || o->mortgaged) return 0;
    uint16_t owner = o->owner - 1;

    switch (q->type) {
    case SQ_PROPERTY: {
        if (o->houses > 0) return q->rent[o->houses];
        int rent = q->rent[0];
        if (g->rules.double_rent_full && board_group_size(g->board, q->group) > 1 &&
            game_owns_group(g, owner, q->group))
            rent *= 2;
        return rent;
    }
    case SQ_RAILROAD: {
        int c = game_count_owned(g, owner, SQ_RAILROAD);
        if (c < 1) c = 1;
        if (c > 4) c = 4;
        return q->rent[c - 1];
    }
    case SQ_UTILITY: {
        int c = game_count_owned(g, owner, SQ_UTILITY);
        if (c < 1) c = 1;
        if (c > 2) c = 2;
        return q->rent[c - 1] * dice_total;
    }
    default:
        return 0;
    }
}

int game_net_worth(const GameState *g, uint16_t seat)
{
    int32_t worth = g->players[seat].cash;
    for (int sq = 0; sq < g->board->num_squares; sq++) {
        if (g->own[sq].owner != seat + 1) continue;
        worth += g->own[sq].mortgaged ? g->board->sq[sq].price / 2
                                      : g->board->sq[sq].price;
        worth += g->own[sq].houses * g->board->sq[sq].house_cost;
    }
    return worth;
}

static int group_has_houses(const GameState *g, int group)
{
    int count = board_group_size(g->board, group);
    for (int i = 0; i < count; i++)
        if (g->own[board_group_member(g->board, group, i)].houses) return 1;
    return 0;
}

static int group_has_mortgage(const GameState *g, int group)
{
    int count = board_group_size(g->board, group);
    for (int i = 0; i < count; i++)
        if (g->own[board_group_member(g->board, group, i)].mortgaged) return 1;
    return 0;
}

static int group_min_houses(const GameState *g, int group)
{
    int min = INT_MAX;
    int count = board_group_size(g->board, group);
    for (int i = 0; i < count; i++) {
        int h = g->own[board_group_member(g->board, group, i)].houses;
        if (h < min) min = h;
    }
    return min == INT_MAX ? 0 : min;
}

static int group_max_houses(const GameState *g, int group)
{
    int max = 0;
    int count = board_group_size(g->board, group);
    for (int i = 0; i < count; i++) {
        int h = g->own[board_group_member(g->board, group, i)].houses;
        if (h > max) max = h;
    }
    return max;
}

int game_can_build(const GameState *g, uint16_t seat, int sq)
{
    if (sq < 0 || sq >= g->board->num_squares) return 0;
    const SquareDef *q = &g->board->sq[sq];
    const Ownership *o = &g->own[sq];
    if (q->type != SQ_PROPERTY) return 0;
    if (o->owner != seat + 1 || o->houses >= 5 || o->mortgaged) return 0;
    if (!game_owns_group(g, seat, q->group)) return 0;
    if (group_has_mortgage(g, q->group)) return 0;
    if (!g->rules.uneven_build && o->houses != group_min_houses(g, q->group))
        return 0;
    if (g->players[seat].cash < q->house_cost) return 0;
    if (o->houses < 4) {
        if (g->houses_left == 0) return 0;
    } else {
        if (g->hotels_left == 0) return 0;
    }
    return 1;
}

int game_can_sell(const GameState *g, uint16_t seat, int sq)
{
    if (sq < 0 || sq >= g->board->num_squares) return 0;
    const SquareDef *q = &g->board->sq[sq];
    const Ownership *o = &g->own[sq];
    if (o->owner != seat + 1 || o->houses == 0) return 0;
    if (!g->rules.uneven_build && o->houses != group_max_houses(g, q->group))
        return 0;
    // breaking a hotel back into four houses needs four houses in the bank
    if (o->houses == 5 && g->houses_left >= 0 && g->houses_left < 4) return 0;
    (void)q;
    return 1;
}

int game_can_mortgage(const GameState *g, uint16_t seat, int sq)
{
    if (!g->rules.allow_mortgage) return 0;
    if (sq < 0 || sq >= g->board->num_squares) return 0;
    const SquareDef *q = &g->board->sq[sq];
    const Ownership *o = &g->own[sq];
    if (o->owner != seat + 1 || o->mortgaged || o->houses) return 0;
    if (q->type == SQ_PROPERTY && group_has_houses(g, q->group)) return 0;
    return 1;
}

int game_can_trade_property(const GameState *g, int sq)
{
    if (!g || !g->board || sq < 0 || sq >= g->board->num_squares) return 0;
    if (!sq_is_ownable(g->board, sq)) return 0;
    const SquareDef *q = &g->board->sq[sq];
    if (g->own[sq].houses) return 0;
    if (q->type == SQ_PROPERTY && group_has_houses(g, q->group)) return 0;
    return 1;
}

int game_unmortgage_cost(const GameState *g, int sq)
{
    if (sq < 0 || sq >= g->board->num_squares) return 0;
    return (g->board->sq[sq].price * 11 + 19) / 20;   // mortgage + 10% interest
}

// --- moving, jail, money ----------------------------------------------------

static void credit(GameState *g, uint16_t seat, int32_t amount)
{
    if (amount == 0) return;
    g->players[seat].cash += amount;
    ev_cash(g, seat, amount);
}

static void send_to_jail(GameState *g, uint16_t seat)
{
    Player *p = &g->players[seat];
    p->pos = (uint16_t)g->board->jail_sq;
    p->in_jail = 1;
    p->jail_turns = 0;
    g->doubles = 0;
    g->extra_turn = 0;
    ev(g, EV_JAIL, seat, (uint16_t)g->board->jail_sq, 0);
}

static void move_by(GameState *g, uint16_t seat, int steps)
{
    Player *p = &g->players[seat];
    int n = g->board->num_squares;
    int from = p->pos;
    int to = (from + steps) % n;
    if (to < 0) to += n;
    if (steps > 0 && from + steps >= n) {
        credit(g, seat, g->rules.go_salary);
        ev(g, EV_PASS_GO, seat, 0, g->rules.go_salary);
    }
    p->pos = (uint16_t)to;
    ev(g, EV_MOVE, seat, (uint16_t)from, to);
}

enum { CHARGE_OK = 0, CHARGE_DEBT = 1 };

// Moves money from seat to creditor (SEAT_NONE = bank). If the player cannot
// pay in full the charge turns into a debt and the debtor must raise cash.
static int charge(GameState *g, uint16_t seat, uint16_t creditor, int32_t amount)
{
    if (amount <= 0) return CHARGE_OK;
    Player *p = &g->players[seat];
    if (p->cash >= amount) {
        p->cash -= amount;
        ev_cash(g, seat, -amount);
        if (creditor != SEAT_NONE) credit(g, creditor, amount);
        return CHARGE_OK;
    }
    g->debtor = seat;
    g->creditor = creditor;
    g->debt = amount;
    g->debt_each = 0;
    g->debt_value = 0;
    g->phase = PH_DEBT;
    return CHARGE_DEBT;
}

static void resolve_landing(GameState *g, uint16_t seat, int dice_total);

static void settle_if_able(GameState *g)
{
    if (g->phase != PH_DEBT) return;
    Player *d = &g->players[g->debtor];
    int32_t total;
    if (g->debt_each) {
        int others = game_active_count(g) - 1;
        total = g->debt_value * (others > 0 ? others : 0);
    } else {
        total = g->debt;
    }
    if (d->cash < total) return;

    d->cash -= total;
    ev_cash(g, g->debtor, -total);
    if (g->debt_each) {
        for (uint16_t s = 0; s < g->num_players; s++)
            if (s != g->debtor && seat_active(g, s))
                credit(g, s, g->debt_value);
    } else if (g->creditor != SEAT_NONE) {
        credit(g, g->creditor, total);
    }
    g->debt = 0;
    g->debt_each = 0;
    g->phase = PH_END_TURN;

    // a jail fine paid late still lets the player move this turn
    if (g->jail_move_pending) {
        g->jail_move_pending = 0;
        Player *p = &g->players[g->debtor];
        p->in_jail = 0;
        p->jail_turns = 0;
        ev(g, EV_LEAVE_JAIL, g->debtor, 0, 2);
        int steps = g->dice[0] + g->dice[1];
        move_by(g, g->debtor, steps);
        resolve_landing(g, g->debtor, steps);
    }
}

static void advance_current(GameState *g)
{
    if (g->phase == PH_GAME_OVER) return;
    uint16_t next = game_next_active(g, g->current);
    if (next == SEAT_NONE) {
        if (!seat_active(g, g->current)) {
            // current just went bankrupt with nobody else left playing
            g->phase = PH_GAME_OVER;
            return;
        }
        next = g->current;
    }
    g->current = next;
    g->doubles = 0;
    g->rolled = 0;
    g->extra_turn = 0;
    g->rent_mult = 1;
    g->phase = PH_ROLL;
    ev(g, EV_TURN, next, 0, 0);
}

static int find_trade_idx(const GameState *g, uint32_t id)
{
    if (!g || id == 0) return -1;
    for (uint16_t i = 0; i < g->num_trades; i++)
        if (g->trades[i].id == id) return (int)i;
    return -1;
}

static int find_first_trade_to_idx(const GameState *g, uint16_t seat)
{
    if (!g) return -1;
    for (uint16_t i = 0; i < g->num_trades; i++)
        if (g->trades[i].offer.to == seat) return (int)i;
    return -1;
}

static int find_target_trade_idx(const GameState *g, int32_t id_hint, uint16_t seat)
{
    if (id_hint < 0) return -1;
    if (id_hint > 0) return find_trade_idx(g, (uint32_t)id_hint);
    return find_first_trade_to_idx(g, seat);
}

const OpenTrade *game_find_trade(const GameState *g, uint32_t id)
{
    int i = find_trade_idx(g, id);
    return i >= 0 ? &g->trades[i] : NULL;
}

const OpenTrade *game_first_trade_to(const GameState *g, uint16_t seat)
{
    int i = find_first_trade_to_idx(g, seat);
    return i >= 0 ? &g->trades[i] : NULL;
}

static void remove_trade_at(GameState *g, uint16_t idx)
{
    if (idx >= g->num_trades) return;
    free_trade(&g->trades[idx].offer);
    for (uint16_t i = idx; i + 1 < g->num_trades; i++)
        g->trades[i] = g->trades[i + 1];
    g->num_trades--;
}

static void prune_trades_for_seat(GameState *g, uint16_t seat)
{
    uint16_t i = 0;
    while (i < g->num_trades) {
        if (g->trades[i].from == seat || g->trades[i].offer.to == seat)
            remove_trade_at(g, i);
        else
            i++;
    }
}

static void finish_turn(GameState *g)
{
    if (g->phase == PH_GAME_OVER) return;
    if (g->extra_turn) {
        g->extra_turn = 0;
        g->rolled = 0;
        g->phase = PH_ROLL;
        ev(g, EV_TURN, g->current, 0, 0);
        return;
    }
    advance_current(g);
}

static void check_game_over(GameState *g)
{
    if (g->phase == PH_GAME_OVER) return;
    if (game_active_count(g) != 1) return;
    for (uint16_t s = 0; s < g->num_players; s++)
        if (seat_active(g, s)) g->winner = s;
    g->phase = PH_GAME_OVER;
    ev(g, EV_GAME_OVER, g->winner, 0, game_net_worth(g, g->winner));
}

// --- bankruptcy -------------------------------------------------------------

static int auction_remaining(const GameState *g);
static void auction_next_turn(GameState *g);
static void auction_finish(GameState *g);

static void declare_bankrupt(GameState *g, uint16_t seat)
{
    GameState *gg = g;
    Player *p = &gg->players[seat];
    const Board *b = gg->board;
    int was_debtor = (gg->phase == PH_DEBT && gg->debtor == seat);
    uint16_t cred = was_debtor ? gg->creditor : SEAT_NONE;
    int was_active = seat_active(gg, seat);
    int was_auction_passed = (gg->phase == PH_AUCTION && gg->auction_passed &&
                              gg->auction_passed[seat]);
    int32_t salvage = 0;

    for (int sq = 0; sq < b->num_squares; sq++) {
        if (gg->own[sq].owner != seat + 1) continue;
        int h = gg->own[sq].houses;
        if (h) {
            salvage += (h == 5 ? 5 : h) * b->sq[sq].house_cost / 2;
            if (gg->houses_left >= 0) gg->houses_left += (h == 5 ? 4 : h);
            if (gg->hotels_left >= 0 && h == 5) gg->hotels_left += 1;
            gg->own[sq].houses = 0;
        }
    }

    int32_t cash = p->cash;
    if (cred != SEAT_NONE && cred < gg->num_players) {
        gg->players[cred].cash += cash + salvage;
        gg->players[cred].jail_cards += p->jail_cards;
        if (cash + salvage) ev_cash(gg, cred, cash + salvage);
        for (int sq = 0; sq < b->num_squares; sq++)
            if (gg->own[sq].owner == seat + 1) gg->own[sq].owner = cred + 1;
    } else {
        for (int sq = 0; sq < b->num_squares; sq++) {
            if (gg->own[sq].owner != seat + 1) continue;
            gg->own[sq].owner = OWNER_NONE;
            gg->own[sq].mortgaged = 0;
        }
    }

    p->cash = 0;
    p->jail_cards = 0;
    p->bankrupt = 1;
    p->in_jail = 0;
    if (was_active) {
        if (gg->active_count > 0) gg->active_count--;
        if (gg->phase == PH_AUCTION) {
            if (!was_auction_passed && gg->auction_rem > 0)
                gg->auction_rem--;
        } else {
            gg->auction_rem = gg->active_count;
        }
    }
    if (was_debtor) {
        gg->debt = 0;
        gg->debt_each = 0;
        gg->jail_move_pending = 0;
    }
    prune_trades_for_seat(gg, seat);
    ev(gg, EV_BANKRUPT, seat, cred, cash + salvage);

    check_game_over(gg);
    if (gg->phase != PH_AUCTION) gg->auction_rem = gg->active_count;
    if (gg->phase == PH_GAME_OVER) return;

    if (gg->phase == PH_AUCTION) {
        if (gg->auction_passed) gg->auction_passed[seat] = 1;
        if (gg->auction_high == seat) {
            gg->auction_high = SEAT_NONE;
            gg->auction_bid = 0;
        }
        int rem = auction_remaining(gg);
        if (rem == 0 || (rem == 1 && gg->auction_high != SEAT_NONE)) {
            auction_finish(gg);
        } else if (gg->auction_turn == seat) {
            auction_next_turn(gg);
            if (gg->auction_turn == SEAT_NONE) auction_finish(gg);
        }
        return;
    }

    // only the acting player going bankrupt passes the dice on; a voluntary
    // bankruptcy during someone else's turn leaves their turn untouched
    if (gg->current == seat) {
        gg->extra_turn = 0;
        advance_current(gg);
    }
}

// --- landing ----------------------------------------------------------------

static void draw_card(GameState *g, uint8_t deck);
static void start_auction(GameState *g, int sq);

static void resolve_landing(GameState *g, uint16_t seat, int dice_total)
{
    const Board *b = g->board;
    Player *p = &g->players[seat];
    int sq = p->pos;
    const SquareDef *q = &b->sq[sq];

    switch (q->type) {
    case SQ_PROPERTY:
    case SQ_RAILROAD:
    case SQ_UTILITY: {
        Ownership *o = &g->own[sq];
        if (o->owner == OWNER_NONE) {
            if (p->cash >= q->price) {
                g->phase = PH_BUY;
            } else if (g->rules.auction_on_decline) {
                start_auction(g, sq);
            } else {
                g->phase = PH_END_TURN;
            }
            return;
        }
        if (o->owner == seat + 1) {
            g->phase = PH_END_TURN;
            return;
        }
        if (o->mortgaged) {
            g->phase = PH_END_TURN;
            return;
        }
        uint16_t owner = o->owner - 1;
        if (!g->rules.rent_in_jail && g->players[owner].in_jail) {
            g->phase = PH_END_TURN;
            return;
        }
        int rent = game_rent(g, sq, dice_total);
        if (g->rent_mult == 10) rent = 10 * dice_total;
        else rent *= g->rent_mult;
        g->rent_mult = 1;
        ev(g, EV_RENT, seat, owner, rent);
        if (charge(g, seat, owner, rent) == CHARGE_OK) g->phase = PH_END_TURN;
        return;
    }

    case SQ_TAX:
        ev(g, EV_TAX, seat, (uint16_t)sq, q->price);
        if (g->rules.vacation_pot) g->parking_pot += q->price;
        if (charge(g, seat, SEAT_NONE, q->price) == CHARGE_OK) g->phase = PH_END_TURN;
        return;

    case SQ_FORTUNE:
        draw_card(g, DECK_FORTUNE);
        return;

    case SQ_TREASURY:
        draw_card(g, DECK_TREASURY);
        return;

    case SQ_GOTOJAIL:
        send_to_jail(g, seat);
        g->phase = PH_END_TURN;
        return;

    case SQ_PARKING:
        if (g->rules.vacation_pot && g->parking_pot > 0) {
            int32_t pot = g->parking_pot;
            g->parking_pot = 0;
            credit(g, seat, pot);
            ev(g, EV_PARKING_WIN, seat, 0, pot);
        }
        g->phase = PH_END_TURN;
        return;

    case SQ_JAIL:
    case SQ_GO:
    default:
        g->phase = PH_END_TURN;
        return;
    }
}

// --- auction ----------------------------------------------------------------

static int auction_remaining(const GameState *g)
{
    return g ? (int)g->auction_rem : 0;
}

static void auction_next_turn(GameState *g)
{
    for (uint16_t i = 1; i < g->num_players; i++) {
        uint16_t s = (uint16_t)((g->auction_turn + i) % g->num_players);
        if (seat_active(g, s) && !g->auction_passed[s] &&
            s != g->auction_high) {
            g->auction_turn = s;
            return;
        }
    }
    g->auction_turn = SEAT_NONE;
}

static void auction_finish(GameState *g)
{
    if (g->auction_high == SEAT_NONE) {
        ev(g, EV_AUCTION_LOST, 0, (uint16_t)g->auction_sq, 0);
    } else {
        Player *w = &g->players[g->auction_high];
        w->cash -= g->auction_bid;
        ev_cash(g, g->auction_high, -g->auction_bid);
        g->own[g->auction_sq].owner = (uint16_t)(g->auction_high + 1);
        ev(g, EV_AUCTION_WON, g->auction_high, (uint16_t)g->auction_sq, g->auction_bid);
    }
    g->auction_high = SEAT_NONE;
    g->auction_rem = g->active_count;
    if (g->current < g->num_players && seat_active(g, g->current))
        g->phase = PH_END_TURN;
    else
        advance_current(g);
}

static void start_auction(GameState *g, int sq)
{
    g->auction_sq = sq;
    g->auction_high = SEAT_NONE;
    g->auction_bid = 0;
    if (g->auction_passed) memset(g->auction_passed, 0, g->num_players);
    g->auction_rem = g->active_count;
    g->auction_turn = game_next_active(g, g->current);
    if (g->auction_turn == SEAT_NONE) g->auction_turn = g->current;
    g->phase = PH_AUCTION;
    ev(g, EV_AUCTION, g->current, (uint16_t)sq, 0);
}

// --- cards ------------------------------------------------------------------

static void draw_card(GameState *g, uint8_t deck)
{
    if (!g->board || deck >= DECK_COUNT) {
        g->phase = PH_END_TURN;
        return;
    }
    int n = g->board->num_cards[deck];
    if (n <= 0 || !g->deck_order[deck]) {
        g->phase = PH_END_TURN;
        return;
    }
    int cur = (int)g->deck_pos[deck];
    if (cur < 0 || cur >= n) cur = 0;
    uint16_t idx = 0;
    int have = 0;
    if (g->replay_has_card) {
        int rdeck = g->replay_card_deck;
        int ridx = g->replay_card_index;
        g->replay_has_card = 0;
        if (rdeck == (int)deck && ridx >= 0 && ridx < n) {
            idx = (uint16_t)ridx;
            have = 1;
        }
    }
    if (!have) {
        uint32_t raw = g->deck_order[deck][cur];
        if (raw >= (uint32_t)n) {
            g->phase = PH_END_TURN;
            return;
        }
        idx = (uint16_t)raw;
    }
    g->deck_pos[deck] = (uint16_t)((cur + 1) % n);
    g->card_deck = deck;
    g->card_index = idx;
    g->phase = PH_CARD;
    ev(g, EV_CARD, g->current, deck, idx);
}

static int find_next_type(const GameState *g, int from, uint8_t type)
{
    int n = g->board->num_squares;
    for (int i = 1; i <= n; i++) {
        int sq = (from + i) % n;
        if (g->board->sq[sq].type == type) return sq;
    }
    return -1;
}

static void advance_to(GameState *g, uint16_t seat, int target)
{
    // "advance to" collects GO salary when it wraps past the start square
    Player *p = &g->players[seat];
    int from = p->pos;
    if (target != from && target < from) {
        credit(g, seat, g->rules.go_salary);
        ev(g, EV_PASS_GO, seat, 0, g->rules.go_salary);
    }
    p->pos = (uint16_t)target;
    ev(g, EV_MOVE, seat, (uint16_t)from, target);
}

static void apply_card(GameState *g)
{
    const CardDef *c = &g->board->cards[g->card_deck][g->card_index];
    uint16_t seat = g->current;
    Player *p = &g->players[seat];
    int dice_total = g->dice[0] + g->dice[1];
    int sq;

    switch (c->kind) {
    case CK_ADVANCE:
        if (c->value < 0 || c->value >= g->board->num_squares) {
            g->phase = PH_END_TURN;
            return;
        }
        advance_to(g, seat, c->value);
        resolve_landing(g, seat, dice_total);
        return;

    case CK_MOVE: {
        int n = g->board->num_squares;
        int to = (p->pos + c->value) % n;
        if (to < 0) to += n;
        int from = p->pos;
        p->pos = (uint16_t)to;
        ev(g, EV_MOVE, seat, (uint16_t)from, to);
        resolve_landing(g, seat, dice_total);
        return;
    }

    case CK_NEAREST_RAIL:
    case CK_NEAREST_UTIL:
        sq = find_next_type(g, p->pos, c->kind == CK_NEAREST_RAIL ? SQ_RAILROAD : SQ_UTILITY);
        if (sq < 0) {
            g->phase = PH_END_TURN;
            return;
        }
        advance_to(g, seat, sq);
        g->rent_mult = (c->kind == CK_NEAREST_UTIL) ? 10 : 2;
        resolve_landing(g, seat, dice_total);
        g->rent_mult = 1;
        return;

    case CK_MONEY:
        if (c->value >= 0) {
            credit(g, seat, c->value);
            g->phase = PH_END_TURN;
        } else if (charge(g, seat, SEAT_NONE, -c->value) == CHARGE_OK) {
            g->phase = PH_END_TURN;
        }
        return;

    case CK_JAIL_FREE:
        p->jail_cards++;
        g->phase = PH_END_TURN;
        return;

    case CK_GO_JAIL:
        send_to_jail(g, seat);
        g->phase = PH_END_TURN;
        return;

    case CK_REPAIRS: {
        int32_t houses = 0, hotels = 0;
        for (int i = 0; i < g->board->num_squares; i++) {
            if (g->own[i].owner != seat + 1) continue;
            if (g->own[i].houses == 5) hotels++;
            else houses += g->own[i].houses;
        }
        int32_t total = houses * c->value + hotels * c->value2;
        if (charge(g, seat, SEAT_NONE, total) == CHARGE_OK) g->phase = PH_END_TURN;
        return;
    }

    case CK_PAY_EACH: {
        int others = game_active_count(g) - 1;
        if (others < 0) others = 0;
        if (c->value > 0) {
            int32_t total = c->value * others;
            if (p->cash >= total) {
                p->cash -= total;
                ev_cash(g, seat, -total);
                for (uint16_t s = 0; s < g->num_players; s++)
                    if (s != seat && seat_active(g, s)) credit(g, s, c->value);
                g->phase = PH_END_TURN;
            } else {
                g->debtor = seat;
                g->creditor = SEAT_NONE;
                g->debt_each = 1;
                g->debt_value = c->value;
                g->debt = 0;
                g->phase = PH_DEBT;
            }
        } else {
            int32_t take = -c->value;
            for (uint16_t s = 0; s < g->num_players; s++) {
                if (s == seat || !seat_active(g, s)) continue;
                int32_t paid = g->players[s].cash < take ? g->players[s].cash : take;
                if (paid <= 0) continue;
                g->players[s].cash -= paid;
                ev_cash(g, s, -paid);
                credit(g, seat, paid);
            }
            g->phase = PH_END_TURN;
        }
        return;
    }

    default:
        g->phase = PH_END_TURN;
        return;
    }
}

// --- rolling ----------------------------------------------------------------

static void take_dice(GameState *g, int *d0, int *d1)
{
    if (g->replay_has_dice) {
        *d0 = g->replay_dice[0];
        *d1 = g->replay_dice[1];
        g->replay_has_dice = 0;
    } else {
        *d0 = 1 + rng_below(g, 6);
        *d1 = 1 + rng_below(g, 6);
    }
}

static void jail_roll(GameState *g, uint16_t seat)
{
    Player *p = &g->players[seat];
    int d0, d1;
    take_dice(g, &d0, &d1);
    g->dice[0] = (uint8_t)d0;
    g->dice[1] = (uint8_t)d1;
    ev(g, EV_DICE, seat, 0, (int32_t)((d1 << 8) | d0));

    if (d0 == d1) {
        p->in_jail = 0;
        p->jail_turns = 0;
        ev(g, EV_LEAVE_JAIL, seat, 0, 0);
        g->rolled = 1;
        g->extra_turn = 0;         // leaving jail on doubles grants no extra roll
        move_by(g, seat, d0 + d1);
        resolve_landing(g, seat, d0 + d1);
        return;
    }

    p->jail_turns++;
    if (p->jail_turns < 3) {
        g->rolled = 1;
        g->extra_turn = 0;
        g->phase = PH_END_TURN;
        return;
    }

    // third failed attempt: pay the fine, then move whatever was rolled
    if (p->cash >= g->rules.jail_fine) {
        p->cash -= g->rules.jail_fine;
        ev_cash(g, seat, -g->rules.jail_fine);
        p->in_jail = 0;
        p->jail_turns = 0;
        g->rolled = 1;
        g->extra_turn = 0;
        ev(g, EV_LEAVE_JAIL, seat, 0, 2);
        move_by(g, seat, d0 + d1);
        resolve_landing(g, seat, d0 + d1);
    } else {
        g->rolled = 1;
        g->extra_turn = 0;
        g->jail_move_pending = 1;      // settle the fine later, then move
        if (charge(g, seat, SEAT_NONE, g->rules.jail_fine) != CHARGE_DEBT) {
            g->jail_move_pending = 0;
            g->phase = PH_END_TURN;
        }
    }
}

static void do_roll(GameState *g)
{
    uint16_t seat = g->current;
    if (g->players[seat].in_jail) {
        jail_roll(g, seat);
        return;
    }

    int d0, d1;
    take_dice(g, &d0, &d1);
    g->dice[0] = (uint8_t)d0;
    g->dice[1] = (uint8_t)d1;
    ev(g, EV_DICE, seat, 0, (int32_t)((d1 << 8) | d0));

    int dbl = (d0 == d1);
    g->rolled = 1;

    if (dbl) {
        g->doubles++;
        if (g->rules.doubles_jail_limit &&
            g->doubles >= g->rules.doubles_jail_limit) {
            send_to_jail(g, seat);
            g->phase = PH_END_TURN;
            return;
        }
    }

    g->extra_turn = dbl ? 1 : 0;
    move_by(g, seat, d0 + d1);
    resolve_landing(g, seat, d0 + d1);
}

// --- actions ----------------------------------------------------------------

static int valid_square(const GameState *g, int sq)
{
    return sq >= 0 && sq < g->board->num_squares;
}

static int trade_sides_valid(const GameState *g, uint16_t from, uint16_t to,
                             const uint16_t *give, uint16_t ngive,
                             const uint16_t *want, uint16_t nwant,
                             int32_t cash, uint8_t give_jail, uint8_t want_jail)
{
    if (!seat_active(g, from) || !seat_active(g, to) || from == to) return 0;
    if (ngive + nwant + give_jail + want_jail + (cash != 0) == 0) return 0;
    // hostile/corrupt payloads must not drive out-of-bounds reads
    if (ngive > (uint16_t)g->board->num_squares || nwant > (uint16_t)g->board->num_squares)
        return 0;
    if ((ngive && !give) || (nwant && !want)) return 0;

    for (uint16_t i = 0; i < ngive; i++) {
        int sq = give[i];
        if (!valid_square(g, sq)) return 0;
        if (g->own[sq].owner != from + 1 || !game_can_trade_property(g, sq))
            return 0;
        for (uint16_t j = 0; j < i; j++)
            if (give[j] == give[i]) return 0;
        for (uint16_t j = 0; j < nwant; j++)
            if (want[j] == give[i]) return 0;
    }
    for (uint16_t i = 0; i < nwant; i++) {
        int sq = want[i];
        if (!valid_square(g, sq)) return 0;
        if (g->own[sq].owner != to + 1 || !game_can_trade_property(g, sq))
            return 0;
        for (uint16_t j = 0; j < i; j++)
            if (want[j] == want[i]) return 0;
    }
    if (cash > 0 && g->players[from].cash < cash) return 0;
    if (cash < 0 && g->players[to].cash < -cash) return 0;
    if (give_jail > g->players[from].jail_cards) return 0;
    if (want_jail > g->players[to].jail_cards) return 0;
    return 1;
}

static int ascii_icmp(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static void resolve_join_name(const GameState *g, const char *raw, int bot,
                              char *out, size_t cap)
{
    if (raw && raw[0]) {
        mono_str_copy(out, cap, raw);
    } else if (bot) {
        snprintf(out, cap, "Bot %u", (unsigned)g->num_players + 1);
    } else {
        snprintf(out, cap, "Player %u", (unsigned)g->num_players + 1);
    }
}

static size_t name_hash_ci(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        h ^= c;
        h *= 16777619u;
    }
    return (size_t)h;
}

static int name_ht_grow(GameState *g)
{
    size_t cap = g->name_ht_cap ? g->name_ht_cap * 2 : 64;
    while (cap < g->name_ht_used * 2 + 32) cap *= 2;
    uint32_t *nt = calloc(cap, sizeof *nt);
    if (!nt) return 0;
    size_t mask = cap - 1, live = 0;
    for (size_t i = 0; i < g->name_ht_cap; i++) {
        uint32_t v = g->name_ht[i];
        if (v == 0 || v == UINT32_MAX) continue;
        uint16_t s = (uint16_t)(v - 1);
        if (s >= g->num_players || !g->players[s].used) continue;
        size_t idx = name_hash_ci(g->players[s].name) & mask;
        while (nt[idx] != 0) idx = (idx + 1) & mask;
        nt[idx] = v;
        live++;
    }
    free(g->name_ht);
    g->name_ht = nt;
    g->name_ht_cap = cap;
    g->name_ht_used = live;
    return 1;
}

static int name_ht_rebuild(GameState *g, size_t min_cap)
{
    size_t cap = g->name_ht_cap ? g->name_ht_cap : 64;
    if (cap < min_cap) cap = min_cap;
    while (cap < (size_t)g->num_players * 2 + 16) cap *= 2;
    uint32_t *nt = calloc(cap, sizeof *nt);
    if (!nt) return 0;
    size_t mask = cap - 1, used = 0;
    for (uint16_t s = 0; s < g->num_players; s++) {
        if (!g->players[s].used) continue;
        size_t idx = name_hash_ci(g->players[s].name) & mask;
        while (nt[idx] != 0) idx = (idx + 1) & mask;
        nt[idx] = (uint32_t)s + 1u;
        used++;
    }
    free(g->name_ht);
    g->name_ht = nt;
    g->name_ht_cap = cap;
    g->name_ht_used = used;
    return 1;
}

static int name_ht_insert(GameState *g, uint16_t seat)
{
    if (g->name_ht_cap == 0 ||
        (g->name_ht_used + 1) * 10 >= g->name_ht_cap * 7) {
        if (!name_ht_grow(g)) return 0;
    }
    size_t mask = g->name_ht_cap - 1;
    size_t idx = name_hash_ci(g->players[seat].name) & mask;
    size_t tomb = (size_t)-1;
    for (;;) {
        uint32_t v = g->name_ht[idx];
        if (v == 0) {
            size_t put = (tomb != (size_t)-1) ? tomb : idx;
            if (g->name_ht[put] == 0) g->name_ht_used++;
            g->name_ht[put] = (uint32_t)seat + 1u;
            return 1;
        }
        if (v == UINT32_MAX && tomb == (size_t)-1) tomb = idx;
        idx = (idx + 1) & mask;
    }
}

static void name_ht_remove(GameState *g, uint16_t seat, const char *old_name)
{
    if (!g->name_ht || !g->name_ht_cap || !old_name) return;
    size_t mask = g->name_ht_cap - 1;
    size_t idx = name_hash_ci(old_name) & mask;
    uint32_t want = (uint32_t)seat + 1u;
    for (;;) {
        uint32_t v = g->name_ht[idx];
        if (v == 0) return;
        if (v == want) {
            g->name_ht[idx] = UINT32_MAX;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

uint16_t game_find_seat_by_name(const GameState *g, const char *name)
{
    if (!g || !name || !name[0]) return SEAT_NONE;
    if (g->name_ht && g->name_ht_cap) {
        size_t mask = g->name_ht_cap - 1;
        size_t idx = name_hash_ci(name) & mask;
        for (;;) {
            uint32_t v = g->name_ht[idx];
            if (v == 0) return SEAT_NONE;
            if (v != UINT32_MAX) {
                uint16_t s = (uint16_t)(v - 1u);
                if (s < g->num_players && g->players[s].used &&
                    ascii_icmp(g->players[s].name, name) == 0)
                    return s;
            }
            idx = (idx + 1) & mask;
        }
    }
    for (uint16_t s = 0; s < g->num_players; s++)
        if (g->players[s].used && ascii_icmp(g->players[s].name, name) == 0)
            return s;
    return SEAT_NONE;
}

void game_rebuild_caches(GameState *g)
{
    if (!g) return;
    uint16_t active = 0;
    for (uint16_t s = 0; s < g->num_players; s++)
        if (seat_active(g, s)) active++;
    g->active_count = active;
    uint16_t rem = active;
    if (g->phase == PH_AUCTION && g->auction_passed) {
        rem = 0;
        for (uint16_t s = 0; s < g->num_players; s++)
            if (seat_active(g, s) && !g->auction_passed[s]) rem++;
    }
    g->auction_rem = rem;
    free(g->name_ht);
    g->name_ht = NULL;
    g->name_ht_cap = 0;
    g->name_ht_used = 0;
    name_ht_rebuild(g, 64);
}

static int name_in_use(const GameState *g, const char *name, uint16_t exclude_seat)
{
    uint16_t s = game_find_seat_by_name(g, name);
    return s != SEAT_NONE && s != exclude_seat;
}

MonoStatus game_check(const GameState *g, const Action *a)
{
    if (!g || !a) return MONO_EINVAL;
    if (a->type >= ACT_COUNT) return MONO_EINVAL;
    uint16_t seat = a->player;
    int lobby = (g->phase == PH_LOBBY);

    switch (a->type) {
    case ACT_JOIN: {
        if (!lobby) return MONO_EILLEGAL;
        if (g->num_players >= MAX_SEATS) return MONO_ELIMIT;
        char nm[MONO_NAME_LEN];
        resolve_join_name(g, a->u.name, 0, nm, sizeof nm);
        return name_in_use(g, nm, SEAT_NONE) ? MONO_EILLEGAL : MONO_OK;
    }

    case ACT_ADD_BOT: {
        if (!lobby || seat != 0) return MONO_EILLEGAL;
        if (g->num_players >= MAX_SEATS) return MONO_ELIMIT;
        char nm[MONO_NAME_LEN];
        resolve_join_name(g, a->u.name, 1, nm, sizeof nm);
        return name_in_use(g, nm, SEAT_NONE) ? MONO_EILLEGAL : MONO_OK;
    }

    case ACT_RENAME: {
        if (!lobby || !seat_used(g, seat)) return MONO_EILLEGAL;
        const char *nm = a->u.name[0] ? a->u.name : "Player";
        return name_in_use(g, nm, seat) ? MONO_EILLEGAL : MONO_OK;
    }

    case ACT_LEAVE:
        return seat_used(g, seat) ? MONO_OK : MONO_EILLEGAL;

    case ACT_START:
        if (!lobby || seat != 0) return MONO_EILLEGAL;
        return g->num_players >= 2 ? MONO_OK : MONO_EILLEGAL;

    case ACT_ROLL:
        return (g->phase == PH_ROLL && seat == g->current && !g->rolled)
             ? MONO_OK : MONO_EILLEGAL;

    case ACT_PAY_JAIL: {
        if (g->phase != PH_ROLL || seat != g->current) return MONO_EILLEGAL;
        const Player *p = &g->players[seat];
        if (!p->in_jail || p->cash < g->rules.jail_fine) return MONO_EILLEGAL;
        return MONO_OK;
    }

    case ACT_USE_JAIL_CARD:
        if (g->phase != PH_ROLL || seat != g->current) return MONO_EILLEGAL;
        return (g->players[seat].in_jail && g->players[seat].jail_cards > 0)
             ? MONO_OK : MONO_EILLEGAL;

    case ACT_BUY: {
        if (g->phase != PH_BUY || seat != g->current) return MONO_EILLEGAL;
        int sq = g->players[seat].pos;
        if (!valid_square(g, sq) || g->own[sq].owner != OWNER_NONE)
            return MONO_EILLEGAL;
        return g->players[seat].cash >= g->board->sq[sq].price
             ? MONO_OK : MONO_EILLEGAL;
    }

    case ACT_DECLINE:
        return (g->phase == PH_BUY && seat == g->current) ? MONO_OK : MONO_EILLEGAL;

    case ACT_BID:
        if (g->phase != PH_AUCTION || seat != g->auction_turn) return MONO_EILLEGAL;
        if (a->a <= g->auction_bid || a->a <= 0) return MONO_EILLEGAL;
        return a->a <= g->players[seat].cash ? MONO_OK : MONO_EILLEGAL;

    case ACT_PASS_BID:
        if (g->phase != PH_AUCTION || seat != g->auction_turn) return MONO_EILLEGAL;
        return seat != g->auction_high ? MONO_OK : MONO_EILLEGAL;

    case ACT_CARD_ACK:
        return (g->phase == PH_CARD && seat == g->current) ? MONO_OK : MONO_EILLEGAL;

    case ACT_BUILD:
        if (seat != g->current) return MONO_EILLEGAL;
        if (g->phase != PH_ROLL && g->phase != PH_END_TURN) return MONO_EILLEGAL;
        return game_can_build(g, seat, a->a) ? MONO_OK : MONO_EILLEGAL;

    case ACT_SELL_BUILDING:
        if (seat != g->current) return MONO_EILLEGAL;
        if (g->phase != PH_ROLL && g->phase != PH_END_TURN && g->phase != PH_DEBT)
            return MONO_EILLEGAL;
        if (g->phase == PH_DEBT && g->debtor != seat) return MONO_EILLEGAL;
        return game_can_sell(g, seat, a->a) ? MONO_OK : MONO_EILLEGAL;

    case ACT_MORTGAGE:
        if (seat != g->current) return MONO_EILLEGAL;
        if (g->phase != PH_ROLL && g->phase != PH_END_TURN && g->phase != PH_DEBT)
            return MONO_EILLEGAL;
        if (g->phase == PH_DEBT && g->debtor != seat) return MONO_EILLEGAL;
        return game_can_mortgage(g, seat, a->a) ? MONO_OK : MONO_EILLEGAL;

    case ACT_UNMORTGAGE: {
        if (seat != g->current) return MONO_EILLEGAL;
        if (g->phase != PH_ROLL && g->phase != PH_END_TURN && g->phase != PH_DEBT)
            return MONO_EILLEGAL;
        if (!valid_square(g, a->a)) return MONO_EILLEGAL;
        const Ownership *o = &g->own[a->a];
        if (o->owner != seat + 1 || !o->mortgaged) return MONO_EILLEGAL;
        return g->players[seat].cash >= game_unmortgage_cost(g, a->a)
             ? MONO_OK : MONO_EILLEGAL;
    }

    case ACT_END_TURN:
        return (g->phase == PH_END_TURN && seat == g->current) ? MONO_OK : MONO_EILLEGAL;

    case ACT_BANKRUPT:
        if (g->phase == PH_LOBBY || g->phase == PH_GAME_OVER)
            return MONO_EILLEGAL;
        return seat_active(g, seat) ? MONO_OK : MONO_EILLEGAL;

    case ACT_DESTROY:
        if (seat != g->current || !seat_active(g, seat)) return MONO_EILLEGAL;
        if (g->phase != PH_ROLL && g->phase != PH_END_TURN && g->phase != PH_DEBT)
            return MONO_EILLEGAL;
        if (g->phase == PH_DEBT && g->debtor != seat) return MONO_EILLEGAL;
        if (!valid_square(g, a->a)) return MONO_EILLEGAL;
        return (g->own[a->a].owner == seat + 1 && g->own[a->a].houses == 0)
             ? MONO_OK : MONO_EILLEGAL;

    case ACT_REJOIN:
        return (!lobby && seat_used(g, seat)) ? MONO_OK : MONO_EILLEGAL;

    case ACT_TRADE_OFFER:
        if (!seat_active(g, seat)) return MONO_EILLEGAL;
        if (g->phase == PH_LOBBY || g->phase == PH_GAME_OVER || g->phase == PH_AUCTION)
            return MONO_EILLEGAL;
        if (a->a < 0) return MONO_EILLEGAL;
        if (a->a > 0) {
            // Negotiate counter-offer back to proposer on an existing trade
            int idx = find_trade_idx(g, (uint32_t)a->a);
            if (idx < 0) return MONO_EILLEGAL;
            const OpenTrade *tr = &g->trades[idx];
            if (!(seat == tr->offer.to && a->u.trade.to == tr->from))
                return MONO_EILLEGAL;
            if (count_trades_from(g, seat) >= MAX_TRADES_PER_SENDER)
                return MONO_ELIMIT;
        } else if (count_trades_from(g, seat) >= MAX_TRADES_PER_SENDER ||
                   g->num_trades >= MAX_TRADES_TOTAL) {
            return MONO_ELIMIT;
        }
        return trade_sides_valid(g, seat, a->u.trade.to, a->u.trade.give,
                                 a->u.trade.num_give, a->u.trade.want,
                                 a->u.trade.num_want, a->u.trade.cash,
                                 a->u.trade.give_jail, a->u.trade.want_jail)
             ? MONO_OK : MONO_EILLEGAL;

    case ACT_TRADE_ACCEPT:
    case ACT_TRADE_REJECT: {
        if (g->phase == PH_LOBBY || g->phase == PH_GAME_OVER || g->phase == PH_AUCTION)
            return MONO_EILLEGAL;
        int idx = find_target_trade_idx(g, a->a, seat);
        if (idx < 0) return MONO_EILLEGAL;
        const OpenTrade *tr = &g->trades[idx];
        if (a->type == ACT_TRADE_ACCEPT) {
            if (seat != tr->offer.to) return MONO_EILLEGAL;
            return trade_sides_valid(g, tr->from, tr->offer.to,
                                     tr->offer.give, tr->offer.num_give,
                                     tr->offer.want, tr->offer.num_want,
                                     tr->offer.cash, tr->offer.give_jail,
                                     tr->offer.want_jail)
                 ? MONO_OK : MONO_EILLEGAL;
        }
        // Recipient can reject, proposer can withdraw
        return (seat == tr->offer.to || seat == tr->from) ? MONO_OK : MONO_EILLEGAL;
    }

    case ACT_NONE:
    default:
        return MONO_EINVAL;
    }
}

// --- applying actions -------------------------------------------------------

static void do_join(GameState *g, const char *name, int bot)
{
    uint16_t seat = g->num_players;
    Player *p = &g->players[seat];
    memset(p, 0, sizeof *p);
    resolve_join_name(g, name, bot, p->name, sizeof p->name);
    p->used = 1;
    p->is_bot = (uint8_t)bot;
    p->connected = 1;
    p->cash = g->rules.start_cash;
    p->pos = 0;
    p->token = (uint8_t)(seat % 16);
    g->num_players++;
    g->active_count++;
    if (g->phase != PH_AUCTION) g->auction_rem = g->active_count;
    if (!name_ht_insert(g, seat)) name_ht_rebuild(g, 64);
    ev(g, EV_JOIN, seat, 0, bot);
}

static void do_start(GameState *g)
{
    g->active_count = g->num_players;
    g->auction_rem = g->num_players;
    if (!g->name_ht) name_ht_rebuild(g, 64);
    for (uint16_t s = 0; s < g->num_players; s++) {
        Player *p = &g->players[s];
        p->cash = g->rules.start_cash;
        p->pos = 0;
        p->bankrupt = 0;
        p->in_jail = 0;
        p->jail_turns = 0;
        p->jail_cards = 0;
    }
    for (int sq = 0; sq < g->board->num_squares; sq++)
        memset(&g->own[sq], 0, sizeof g->own[sq]);
    g->houses_left = g->rules.house_supply ? g->rules.house_supply : -1;
    g->hotels_left = g->rules.hotel_supply ? g->rules.hotel_supply : -1;
    g->parking_pot = 0;
    g->winner = SEAT_NONE;
    g->doubles = 0;
    g->rolled = 0;
    g->extra_turn = 0;
    g->rent_mult = 1;
    g->jail_move_pending = 0;
    g->auction_high = SEAT_NONE;
    g->auction_turn = SEAT_NONE;
    g->debt = 0;
    g->debt_each = 0;
    g->creditor = SEAT_NONE;
    clear_all_trades(g);
    g->next_trade_id = 1;
    g->current = 0;
    while (!seat_active(g, g->current) && g->current + 1 < g->num_players)
        g->current++;
    g->phase = PH_ROLL;
    ev(g, EV_START, 0, 0, g->num_players);
    ev(g, EV_TURN, g->current, 0, 0);
}

static void do_leave(GameState *g, uint16_t seat)
{
    if (g->phase == PH_LOBBY) {
        // compact seats; nothing has been played yet so references are safe
        for (uint16_t s = seat; s + 1 < g->num_players; s++)
            g->players[s] = g->players[s + 1];
        g->num_players--;
        memset(&g->players[g->num_players], 0, sizeof g->players[0]);
        if (g->active_count > 0) g->active_count--;
        g->auction_rem = g->active_count;
        name_ht_rebuild(g, 64);
        ev(g, EV_LEAVE, seat, 0, 0);
        return;
    }
    g->players[seat].connected = 0;
    ev(g, EV_LEAVE, seat, 0, 0);
}

static void do_buy(GameState *g)
{
    uint16_t seat = g->current;
    int sq = g->players[seat].pos;
    int32_t price = g->board->sq[sq].price;
    g->players[seat].cash -= price;
    ev_cash(g, seat, -price);
    g->own[sq].owner = (uint16_t)(seat + 1);
    ev(g, EV_BUY, seat, (uint16_t)sq, price);
    g->phase = PH_END_TURN;
}

static void do_decline(GameState *g)
{
    int sq = g->players[g->current].pos;
    if (g->rules.auction_on_decline) start_auction(g, sq);
    else g->phase = PH_END_TURN;
}

static void do_bid(GameState *g, int32_t amount)
{
    g->auction_high = g->auction_turn;
    g->auction_bid = amount;
    ev(g, EV_BID, g->auction_turn, (uint16_t)g->auction_sq, amount);

    if (auction_remaining(g) <= 1) {
        auction_finish(g);
        return;
    }
    auction_next_turn(g);
    if (g->auction_turn == SEAT_NONE) auction_finish(g);
}

static void do_pass_bid(GameState *g)
{
    if (!g->auction_passed[g->auction_turn]) {
        g->auction_passed[g->auction_turn] = 1;
        if (g->auction_rem > 0) g->auction_rem--;
    }
    int rem = auction_remaining(g);
    if (rem == 0 || (rem == 1 && g->auction_high != SEAT_NONE)) {
        auction_finish(g);
        return;
    }
    auction_next_turn(g);
    if (g->auction_turn == SEAT_NONE) auction_finish(g);
}

static void do_build(GameState *g, int sq)
{
    Player *p = &g->players[g->current];
    Ownership *o = &g->own[sq];
    const SquareDef *q = &g->board->sq[sq];
    p->cash -= q->house_cost;
    ev_cash(g, g->current, -q->house_cost);
    if (o->houses < 4) {
        o->houses++;
        if (g->houses_left > 0) g->houses_left--;
    } else {
        o->houses = 5;
        if (g->hotels_left > 0) g->hotels_left--;
        if (g->houses_left >= 0) g->houses_left += 4;
    }
    ev(g, EV_BUILD, g->current, (uint16_t)sq, o->houses);
    settle_if_able(g);
}

static void do_sell(GameState *g, int sq)
{
    Ownership *o = &g->own[sq];
    const SquareDef *q = &g->board->sq[sq];
    int32_t refund;
    if (o->houses == 5) {
        o->houses = 4;
        refund = q->house_cost / 2;
        if (g->hotels_left >= 0) g->hotels_left++;
        if (g->houses_left >= 0) g->houses_left -= 4;
    } else {
        o->houses--;
        refund = q->house_cost / 2;
        if (g->houses_left >= 0) g->houses_left++;
    }
    credit(g, g->current, refund);
    ev(g, EV_SELL, g->current, (uint16_t)sq, o->houses);
    settle_if_able(g);
}

static void do_mortgage(GameState *g, int sq)
{
    Ownership *o = &g->own[sq];
    int32_t value = g->board->sq[sq].price / 2;
    o->mortgaged = 1;
    credit(g, g->current, value);
    ev(g, EV_MORTGAGE, g->current, (uint16_t)sq, value);
    settle_if_able(g);
}

static void do_unmortgage(GameState *g, int sq)
{
    Ownership *o = &g->own[sq];
    int32_t cost = game_unmortgage_cost(g, sq);
    g->players[g->current].cash -= cost;
    ev_cash(g, g->current, -cost);
    o->mortgaged = 0;
    ev(g, EV_UNMORTGAGE, g->current, (uint16_t)sq, cost);
    settle_if_able(g);
}

static void prune_invalid_trades(GameState *g)
{
    uint16_t i = 0;
    while (i < g->num_trades) {
        const OpenTrade *tr = &g->trades[i];
        if (!trade_sides_valid(g, tr->from, tr->offer.to,
                               tr->offer.give, tr->offer.num_give,
                               tr->offer.want, tr->offer.num_want,
                               tr->offer.cash, tr->offer.give_jail,
                               tr->offer.want_jail)) {
            remove_trade_at(g, i);
        } else {
            i++;
        }
    }
}

static void do_destroy(GameState *g, uint16_t seat, int sq)
{
    Ownership *o = &g->own[sq];
    int32_t refund = g->board->sq[sq].price / 2;
    o->owner = OWNER_NONE;
    o->mortgaged = 0;
    credit(g, seat, refund);
    ev(g, EV_DESTROY, seat, (uint16_t)sq, refund);
    prune_invalid_trades(g);
    settle_if_able(g);
}

static int count_trades_from(const GameState *g, uint16_t seat)
{
    int n = 0;
    for (uint16_t i = 0; i < g->num_trades; i++)
        if (g->trades[i].from == seat) n++;
    return n;
}

static int ensure_trade_cap(GameState *g)
{
    if (g->num_trades < g->cap_trades) return 1;
    uint32_t cap = g->cap_trades ? (uint32_t)g->cap_trades * 2u : 8u;
    if (cap > MAX_TRADES_TOTAL) cap = MAX_TRADES_TOTAL;
    if (cap <= g->num_trades) return 0;
    OpenTrade *arr = realloc(g->trades, (size_t)cap * sizeof *arr);
    if (!arr) return 0;
    g->trades = arr;
    g->cap_trades = (uint16_t)cap;
    return 1;
}

static void execute_trade(GameState *g, uint16_t idx)
{
    OpenTrade *tr = &g->trades[idx];
    uint32_t tid = tr->id;
    uint16_t from = tr->from, to = tr->offer.to;
    int32_t cash = tr->offer.cash;

    if (cash > 0) {
        g->players[from].cash -= cash;
        ev_cash(g, from, -cash);
        credit(g, to, cash);
    } else if (cash < 0) {
        g->players[to].cash -= -cash;
        ev_cash(g, to, cash);
        credit(g, from, -cash);
    }

    for (uint16_t i = 0; i < tr->offer.num_give; i++)
        g->own[tr->offer.give[i]].owner = (uint16_t)(to + 1);
    for (uint16_t i = 0; i < tr->offer.num_want; i++)
        g->own[tr->offer.want[i]].owner = (uint16_t)(from + 1);

    if (tr->offer.give_jail) {
        g->players[from].jail_cards -= tr->offer.give_jail;
        g->players[to].jail_cards += tr->offer.give_jail;
    }
    if (tr->offer.want_jail) {
        g->players[to].jail_cards -= tr->offer.want_jail;
        g->players[from].jail_cards += tr->offer.want_jail;
    }

    ev(g, EV_TRADE_DONE, from, to, (int32_t)tid);
    remove_trade_at(g, idx);
    prune_invalid_trades(g);
    settle_if_able(g);
}

static MonoStatus do_offer(GameState *g, uint16_t from, int32_t counter_id,
                           const TradeOffer *offer)
{
    uint16_t *give = malloc((size_t)(offer->num_give ? offer->num_give : 1) * sizeof(uint16_t));
    uint16_t *want = malloc((size_t)(offer->num_want ? offer->num_want : 1) * sizeof(uint16_t));
    if (!give || !want) {
        free(give);
        free(want);
        return MONO_ENOMEM;
    }
    if (offer->num_give) memcpy(give, offer->give, (size_t)offer->num_give * sizeof(uint16_t));
    if (offer->num_want) memcpy(want, offer->want, (size_t)offer->num_want * sizeof(uint16_t));

    OpenTrade *tr = NULL;
    if (counter_id > 0) {
        int idx = find_trade_idx(g, (uint32_t)counter_id);
        if (idx < 0) {
            free(give);
            free(want);
            return MONO_EILLEGAL;
        }
        tr = &g->trades[idx];
        free_trade(&tr->offer);
    } else {
        if (!ensure_trade_cap(g)) {
            free(give);
            free(want);
            return MONO_ENOMEM;
        }
        tr = &g->trades[g->num_trades++];
        memset(tr, 0, sizeof *tr);
        tr->id = g->next_trade_id ? g->next_trade_id++ : 1;
        if (g->next_trade_id == 0) g->next_trade_id = 1;
    }

    tr->from = from;
    tr->offer.to = offer->to;
    tr->offer.cash = offer->cash;
    tr->offer.num_give = offer->num_give;
    tr->offer.num_want = offer->num_want;
    tr->offer.give_jail = offer->give_jail;
    tr->offer.want_jail = offer->want_jail;
    tr->offer.give = give;
    tr->offer.want = want;
    ev(g, EV_TRADE_OFFER, from, offer->to, (int32_t)tr->id);
    return MONO_OK;
}

MonoStatus game_apply(GameState *g, const Action *act)
{
    if (!g || !act) return MONO_EINVAL;
    MonoStatus st = game_check(g, act);
    if (st != MONO_OK) return st;

    g->num_events = 0;
    uint16_t seat = act->player;
    replay_load(g, act->outcome);

    switch (act->type) {
    case ACT_JOIN:
        if (!ensure_seats(g, (uint16_t)(g->num_players + 1))) {
            replay_clear(g);
            return MONO_ENOMEM;
        }
        do_join(g, act->u.name, 0);
        break;

    case ACT_ADD_BOT:
        if (!ensure_seats(g, (uint16_t)(g->num_players + 1))) {
            replay_clear(g);
            return MONO_ENOMEM;
        }
        do_join(g, act->u.name, 1);
        break;

    case ACT_RENAME: {
        char old_name[MONO_NAME_LEN];
        mono_str_copy(old_name, sizeof old_name, g->players[seat].name);
        name_ht_remove(g, seat, old_name);
        mono_str_copy(g->players[seat].name, sizeof g->players[seat].name,
                      act->u.name[0] ? act->u.name : "Player");
        if (!name_ht_insert(g, seat)) name_ht_rebuild(g, 64);
        break;
    }

    case ACT_LEAVE:
        do_leave(g, seat);
        break;

    case ACT_START:
        do_start(g);
        break;

    case ACT_ROLL:
        do_roll(g);
        break;

    case ACT_PAY_JAIL: {
        Player *p = &g->players[seat];
        p->cash -= g->rules.jail_fine;
        ev_cash(g, seat, -g->rules.jail_fine);
        p->in_jail = 0;
        p->jail_turns = 0;
        ev(g, EV_LEAVE_JAIL, seat, 0, 2);
        g->extra_turn = 0;
        advance_current(g);
        break;
    }

    case ACT_USE_JAIL_CARD: {
        Player *p = &g->players[seat];
        p->jail_cards--;
        p->in_jail = 0;
        p->jail_turns = 0;
        ev(g, EV_LEAVE_JAIL, seat, 0, 1);
        g->phase = PH_ROLL;
        break;
    }

    case ACT_BUY:
        do_buy(g);
        break;

    case ACT_DECLINE:
        do_decline(g);
        break;

    case ACT_BID:
        do_bid(g, act->a);
        break;

    case ACT_PASS_BID:
        do_pass_bid(g);
        break;

    case ACT_CARD_ACK:
        apply_card(g);
        break;

    case ACT_BUILD:
        do_build(g, act->a);
        break;

    case ACT_SELL_BUILDING:
        do_sell(g, act->a);
        break;

    case ACT_MORTGAGE:
        do_mortgage(g, act->a);
        break;

    case ACT_UNMORTGAGE:
        do_unmortgage(g, act->a);
        break;

    case ACT_END_TURN:
        finish_turn(g);
        break;

    case ACT_BANKRUPT:
        declare_bankrupt(g, seat);
        break;

    case ACT_DESTROY:
        do_destroy(g, seat, act->a);
        break;

    case ACT_REJOIN:
        g->players[seat].connected = 1;
        break;

    case ACT_TRADE_OFFER:
        if (do_offer(g, seat, act->a, &act->u.trade) != MONO_OK) {
            replay_clear(g);
            return MONO_ENOMEM;
        }
        break;

    case ACT_TRADE_ACCEPT: {
        int idx = find_target_trade_idx(g, act->a, seat);
        execute_trade(g, (uint16_t)idx);
        break;
    }

    case ACT_TRADE_REJECT: {
        int idx = find_target_trade_idx(g, act->a, seat);
        uint32_t tid = g->trades[idx].id;
        ev(g, EV_TRADE_REJECT, g->trades[idx].from, g->trades[idx].offer.to, (int32_t)tid);
        remove_trade_at(g, (uint16_t)idx);
        break;
    }

    default:
        replay_clear(g);
        return MONO_EINVAL;
    }

    replay_clear(g);
    g->seq++;
    return MONO_OK;
}

// --- bot --------------------------------------------------------------------

typedef struct {
    int      unowned, ownable, opp_monopolies;
    int32_t  max_opp_rent, reserve;
    int      my_rr, my_util;
    uint16_t opp_rr_top1_seat;
    int      opp_rr_top1_cnt, opp_rr_top2_cnt;
    int      grp_total[MAX_GROUPS];
    int      grp_mine[MAX_GROUPS];
    int      grp_opp_owners[MAX_GROUPS];
    int      grp_opp_max[MAX_GROUPS];
    int      grp_has_houses[MAX_GROUPS];
    uint16_t grp_sole_owner[MAX_GROUPS];
    int      grp_full_owner[MAX_GROUPS];
    uint16_t grp_opp_top1_seat[MAX_GROUPS];
    int      grp_opp_top1_cnt[MAX_GROUPS];
    int      grp_opp_top2_cnt[MAX_GROUPS];
} BotCtx;

typedef struct {
    uint16_t rr_owners[MAX_SQUARES];
    uint16_t ut_owners[MAX_SQUARES];
    uint16_t grp_owners[MAX_SQUARES];
    uint16_t rr_stack[512];
    uint16_t ut_stack[512];
} BotScratch;

// Bot prepass scratch: rules code runs single-threaded (host/offline loop).
static BotScratch bot_scratch;
static BotCtx bot_ctx_seat;
static BotCtx bot_ctx_other;

static int cmp_u16(const void *a, const void *b)
{
    uint16_t x = *(const uint16_t *)a, y = *(const uint16_t *)b;
    return (x > y) - (x < y);
}

static int count_sorted_u16(const uint16_t *owners, int n, uint16_t v)
{
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (owners[mid] < v) lo = mid + 1;
        else hi = mid;
    }
    int first = lo;
    hi = n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (owners[mid] <= v) lo = mid + 1;
        else hi = mid;
    }
    return lo - first;
}

static void analyze_sorted_owners(const GameState *g, const uint16_t *owners,
                                  int n, uint16_t seat, int *out_opp_owners,
                                  int *out_opp_max, uint16_t *out_top1_seat,
                                  int *out_top1_cnt, int *out_top2_cnt)
{
    int opp_o = 0, opp_m = 0, t1c = 0, t2c = 0;
    uint16_t t1s = SEAT_NONE;
    int i = 0;
    while (i < n) {
        uint16_t cur = owners[i];
        int j = i + 1;
        while (j < n && owners[j] == cur) j++;
        int cnt = j - i;
        if (cur != seat && (!g || seat_active(g, cur))) {
            opp_o++;
            if (cnt > opp_m) opp_m = cnt;
            if (cnt > t1c) { t2c = t1c; t1c = cnt; t1s = cur; }
            else if (cnt > t2c) { t2c = cnt; }
        }
        i = j;
    }
    if (out_opp_owners) *out_opp_owners = opp_o;
    if (out_opp_max) *out_opp_max = opp_m;
    if (out_top1_seat) *out_top1_seat = t1s;
    if (out_top1_cnt) *out_top1_cnt = t1c;
    if (out_top2_cnt) *out_top2_cnt = t2c;
}

static void bot_ctx_init(const GameState *g, uint16_t seat, BotCtx *c)
{
    memset(c, 0, sizeof *c);
    c->opp_rr_top1_seat = SEAT_NONE;
    for (int i = 0; i < MAX_GROUPS; i++) {
        c->grp_sole_owner[i] = SEAT_NONE;
        c->grp_opp_top1_seat[i] = SEAT_NONE;
    }
    BotScratch *sc = &bot_scratch;
    memset(sc->rr_stack, 0, sizeof sc->rr_stack);
    memset(sc->ut_stack, 0, sizeof sc->ut_stack);
    int fast_p = (g->num_players <= 512);
    int n_rr = 0, n_ut = 0;

    for (int sq = 0; sq < g->board->num_squares; sq++) {
        uint8_t t = g->board->sq[sq].type;
        if (t != SQ_PROPERTY && t != SQ_RAILROAD && t != SQ_UTILITY) continue;
        c->ownable++;
        uint16_t own = g->own[sq].owner;
        if (own == OWNER_NONE) { c->unowned++; continue; }
        uint16_t ow = (uint16_t)(own - 1);
        if (ow >= g->num_players) continue;
        if (t == SQ_RAILROAD) {
            if (ow == seat) c->my_rr++;
            if (fast_p) sc->rr_stack[ow]++;
            if (n_rr < MAX_SQUARES) sc->rr_owners[n_rr++] = ow;
        } else if (t == SQ_UTILITY) {
            if (ow == seat) c->my_util++;
            if (fast_p) sc->ut_stack[ow]++;
            if (n_ut < MAX_SQUARES) sc->ut_owners[n_ut++] = ow;
        }
    }
    if (n_rr > 1)
        qsort(sc->rr_owners, (size_t)n_rr, sizeof(uint16_t), cmp_u16);
    analyze_sorted_owners(g, sc->rr_owners, n_rr, seat, NULL, NULL,
                          &c->opp_rr_top1_seat, &c->opp_rr_top1_cnt,
                          &c->opp_rr_top2_cnt);
    if (!fast_p && n_ut > 1)
        qsort(sc->ut_owners, (size_t)n_ut, sizeof(uint16_t), cmp_u16);

    int ng = g->board->num_groups;
    if (ng > MAX_GROUPS) ng = MAX_GROUPS;
    for (int grp = 0; grp < ng; grp++) {
        int tot = board_group_size(g->board, grp);
        c->grp_total[grp] = tot;
        if (tot <= 0) continue;
        uint16_t first_own =
            g->own[board_group_member(g->board, grp, 0)].owner;
        int all_same = (first_own != OWNER_NONE);
        int go_cnt = 0;
        for (int i = 0; i < tot; i++) {
            int sq = board_group_member(g->board, grp, i);
            const Ownership *o = &g->own[sq];
            if (o->houses) c->grp_has_houses[grp] = 1;
            if (o->owner != first_own) all_same = 0;
            if (o->owner == OWNER_NONE) continue;
            if (o->owner == seat + 1) c->grp_mine[grp]++;
            else if (go_cnt < MAX_SQUARES)
                sc->grp_owners[go_cnt++] = (uint16_t)(o->owner - 1);
        }
        if (go_cnt > 1)
            qsort(sc->grp_owners, (size_t)go_cnt, sizeof(uint16_t), cmp_u16);
        analyze_sorted_owners(NULL, sc->grp_owners, go_cnt, seat,
                              &c->grp_opp_owners[grp], &c->grp_opp_max[grp],
                              &c->grp_opp_top1_seat[grp],
                              &c->grp_opp_top1_cnt[grp],
                              &c->grp_opp_top2_cnt[grp]);
        if (all_same) {
            uint16_t sole = (uint16_t)(first_own - 1);
            c->grp_sole_owner[grp] = sole;
            c->grp_full_owner[grp] = 1;
            if (sole != seat && seat_active(g, sole))
                c->opp_monopolies++;
        }
    }

    for (int sq = 0; sq < g->board->num_squares; sq++) {
        const SquareDef *q = &g->board->sq[sq];
        const Ownership *o = &g->own[sq];
        if (o->owner == OWNER_NONE || o->owner == seat + 1 || o->mortgaged)
            continue;
        uint16_t ow = (uint16_t)(o->owner - 1);
        int32_t rent = 0;
        if (q->type == SQ_PROPERTY) {
            if (o->houses > 0) rent = q->rent[o->houses];
            else {
                rent = q->rent[0];
                if (g->rules.double_rent_full && q->group < ng &&
                    c->grp_total[q->group] > 1 &&
                    c->grp_full_owner[q->group] &&
                    c->grp_sole_owner[q->group] != seat)
                    rent *= 2;
            }
        } else if (q->type == SQ_RAILROAD && ow < g->num_players) {
            int k = fast_p ? sc->rr_stack[ow]
                           : count_sorted_u16(sc->rr_owners, n_rr, ow);
            if (k < 1) k = 1;
            if (k > 4) k = 4;
            rent = q->rent[k - 1];
        } else if (q->type == SQ_UTILITY && ow < g->num_players) {
            int k = fast_p ? sc->ut_stack[ow]
                           : count_sorted_u16(sc->ut_owners, n_ut, ow);
            if (k < 1) k = 1;
            if (k > 2) k = 2;
            rent = q->rent[k - 1] * 7;
        }
        if (rent > c->max_opp_rent) c->max_opp_rent = rent;
    }

    int32_t res = c->max_opp_rent / 2;
    if (res < 60) res = 60;
    if (res > 280) res = 280;
    if (c->ownable > 0 && c->unowned > c->ownable / 2 &&
        c->opp_monopolies == 0)
        res = 50;
    c->reserve = res;
}

static void bot_group_stats_fast(const GameState *g, const BotCtx *ctx,
                                 uint16_t seat, int group, int skip_sq,
                                 int *out_total, int *out_mine,
                                 int *out_opp_owners, int *out_opp_max)
{
    int total = 0, mine = 0, opp_owners = 0, opp_max = 0;
    if (group >= 0 && group < MAX_GROUPS) {
        total = ctx->grp_total[group];
        mine = ctx->grp_mine[group];
        opp_owners = ctx->grp_opp_owners[group];
        opp_max = ctx->grp_opp_max[group];
        if (skip_sq >= 0 && skip_sq < g->board->num_squares) {
            uint16_t own = g->own[skip_sq].owner;
            if (own == (uint16_t)(seat + 1)) {
                if (mine > 0) mine--;
            } else if (own != OWNER_NONE) {
                uint16_t own_s = (uint16_t)(own - 1);
                int gs = board_group_size(g->board, group);
                int own_count;
                if (ctx->grp_opp_top1_seat[group] == own_s) {
                    own_count = ctx->grp_opp_top1_cnt[group];
                } else {
                    own_count = 0;
                    for (int i = 0; i < gs; i++) {
                        int sq = board_group_member(g->board, group, i);
                        if (g->own[sq].owner == own) own_count++;
                    }
                }
                if (own_count > 0) {
                    if (own_count == 1 && opp_owners > 0) opp_owners--;
                    if (ctx->grp_opp_top1_seat[group] == own_s) {
                        int rem = own_count - 1;
                        int t2 = ctx->grp_opp_top2_cnt[group];
                        opp_max = rem > t2 ? rem : t2;
                    }
                }
            }
        }
    }
    *out_total = total;
    *out_mine = mine;
    *out_opp_owners = opp_owners;
    *out_opp_max = opp_max;
}

static int32_t bot_square_value_fast(const GameState *g, const BotCtx *c,
                                     uint16_t seat, int sq)
{
    if (sq < 0 || sq >= g->board->num_squares) return 0;
    const SquareDef *q = &g->board->sq[sq];
    int32_t base = q->price;
    if (base <= 0) return 0;
    uint16_t own = g->own[sq].owner;

    if (q->type == SQ_RAILROAD) {
        int mine = c->my_rr;
        if (own == (uint16_t)(seat + 1) && mine > 0) mine--;
        int32_t val = base * (10 + mine * 4) / 10;
        uint16_t own_s = (own != OWNER_NONE) ? (uint16_t)(own - 1) : SEAT_NONE;
        int max_opp_ex = c->opp_rr_top1_cnt;
        if (own_s == c->opp_rr_top1_seat && own_s != SEAT_NONE) {
            int rem = c->opp_rr_top1_cnt - 1;
            max_opp_ex = rem > c->opp_rr_top2_cnt ? rem
                                                  : c->opp_rr_top2_cnt;
        }
        if (max_opp_ex >= 2) val += base / 3;
        return val;
    }

    if (q->type == SQ_UTILITY) {
        int mine = c->my_util;
        if (own == (uint16_t)(seat + 1) && mine > 0) mine--;
        return base * (mine > 0 ? 12 : 8) / 10;
    }

    if (q->type != SQ_PROPERTY) return base;

    int32_t val = base;
    if (q->house_cost > 0 && q->rent[3] > 0) {
        int32_t cost3 = base + 3 * q->house_cost;
        int32_t yield_pct = (q->rent[3] * 100) / (cost3 > 0 ? cost3 : 1);
        if (yield_pct > 100) {
            int32_t bonus = (yield_pct - 100) * base / 400;
            if (bonus > base / 3) bonus = base / 3;
            val += bonus;
        }
    }

    int total, mine, opp_owners, opp_max;
    bot_group_stats_fast(g, c, seat, q->group, sq,
                         &total, &mine, &opp_owners, &opp_max);
    if (total > 0) {
        if (opp_owners == 0 && mine == total - 1) {
            val += base * 13 / 10 + 100;
        } else if (total > 1 && opp_owners == 1 && opp_max == total - 1) {
            val += base * 9 / 10 + 60;
        } else if (opp_owners == 0 && mine > 0) {
            val += base * mine / 3;
        } else if (opp_owners > 0 && (mine > 0 || opp_owners >= 2)) {
            val -= base / 5;
        }
    }
    return val > 10 ? val : 10;
}

static int32_t bot_trade_value_fast(const GameState *g, const BotCtx *c,
                                    uint16_t seat, int sq)
{
    int32_t v = bot_square_value_fast(g, c, seat, sq);
    if (sq >= 0 && sq < g->board->num_squares && g->own[sq].mortgaged)
        v -= game_unmortgage_cost(g, sq);
    return v;
}

static int bot_recent_trade_event(const GameState *g)
{
    for (int i = 0; i < g->num_events; i++) {
        uint8_t t = g->events[i].type;
        if (t == EV_TRADE_OFFER || t == EV_TRADE_DONE || t == EV_TRADE_REJECT)
            return 1;
    }
    return 0;
}

static int bot_has_outgoing_trade(const GameState *g, uint16_t seat)
{
    for (uint16_t i = 0; i < g->num_trades; i++)
        if (g->trades[i].from == seat) return 1;
    return 0;
}

static int bot_respond_trade(const GameState *g, uint16_t seat,
                             const BotCtx *ctx,
                             const OpenTrade *tr, Action *out)
{
    const StoredTrade *t = &tr->offer;
    const Player *p = &g->players[seat];
    bot_ctx_init(g, tr->from, &bot_ctx_other);
    const BotCtx *from_ctx = &bot_ctx_other;

    // cash check: don't accept if paying cash leaves us dangerously broke
    if (t->cash < 0 && p->cash - (-t->cash) < 40) {
        out->type = ACT_TRADE_REJECT;
        out->a = (int32_t)tr->id;
        return 1;
    }

    int32_t gain = t->cash;
    gain += (int32_t)t->give_jail * 40;
    gain -= (int32_t)t->want_jail * 40;

    int i_complete = 0;
    int opp_completes = 0;

    for (uint16_t i = 0; i < t->num_give; i++) {
        int sq = t->give[i];
        int32_t v = bot_trade_value_fast(g, ctx, seat, sq);
        gain += v;
        const SquareDef *q = &g->board->sq[sq];
        if (q->type == SQ_PROPERTY) {
            int tot, mine, oo, om;
            bot_group_stats_fast(g, ctx, seat, q->group, sq,
                                 &tot, &mine, &oo, &om);
            if (tot > 0 && oo == 0 && mine == tot - 1) i_complete = 1;
        }
    }

    for (uint16_t i = 0; i < t->num_want; i++) {
        int sq = t->want[i];
        int32_t v = bot_trade_value_fast(g, ctx, seat, sq);
        gain -= v;
        const SquareDef *q = &g->board->sq[sq];
        if (q->type == SQ_PROPERTY) {
            int tot, his, oo, om;
            bot_group_stats_fast(g, from_ctx, tr->from, q->group, sq,
                                 &tot, &his, &oo, &om);
            if (tot > 0 && oo == 0 && his == tot - 1) opp_completes = 1;
        }
    }

    int accept = (gain > 0);
    if (opp_completes && !i_complete && gain < 150) accept = 0;

    if (accept) {
        out->type = ACT_TRADE_ACCEPT;
        out->a = (int32_t)tr->id;
        if (game_check(g, out) == MONO_OK) return 1;
    }

    // Negotiate/counter-offer with human proposer when close to fair value
    if (!g->players[tr->from].is_bot && gain > -120 && gain <= 0 &&
        !(opp_completes && !i_complete) &&
        t->num_give <= 4 && t->num_want <= 4) {
        static uint16_t c_give[4], c_want[4];
        int32_t ask_more = -gain + 25;
        int32_t new_cash = -t->cash - ask_more; // <0 means target (old proposer) pays
        Action cnt = { .type = ACT_TRADE_OFFER, .player = seat, .a = (int32_t)tr->id };
        cnt.u.trade.to = tr->from;
        cnt.u.trade.cash = new_cash;
        cnt.u.trade.num_give = t->num_want;
        cnt.u.trade.num_want = t->num_give;
        cnt.u.trade.give_jail = t->want_jail;
        cnt.u.trade.want_jail = t->give_jail;
        for (uint16_t i = 0; i < t->num_want; i++) c_give[i] = t->want[i];
        for (uint16_t i = 0; i < t->num_give; i++) c_want[i] = t->give[i];
        cnt.u.trade.give = t->num_want ? c_give : NULL;
        cnt.u.trade.want = t->num_give ? c_want : NULL;
        if (game_check(g, &cnt) == MONO_OK) {
            *out = cnt;
            return 1;
        }
    }

    out->type = ACT_TRADE_REJECT;
    out->a = (int32_t)tr->id;
    return 1;
}

static int bot_propose_trade(const GameState *g, uint16_t seat, int32_t reserve,
                             const BotCtx *ctx, Action *out)
{
    static uint16_t bot_give[1];
    static uint16_t bot_want[1];

    const Player *p = &g->players[seat];
    if (p->cash < reserve + 60) return 0;

    uint16_t tctx_target = SEAT_NONE;
    // Look for a group where we are 1 square short of a monopoly.
    for (int grp = 0; grp < g->board->num_groups; grp++) {
        int total = board_group_size(g->board, grp);
        if (total < 2) continue;
        int mine = 0, missing_sq = -1;
        for (int i = 0; i < total; i++) {
            int sq = board_group_member(g->board, grp, i);
            if (g->own[sq].owner == seat + 1) mine++;
            else missing_sq = sq;
        }
        if (mine != total - 1 || missing_sq < 0) continue;
        if (g->own[missing_sq].owner == OWNER_NONE || g->own[missing_sq].houses > 0)
            continue;
        uint16_t target = g->own[missing_sq].owner - 1;
        if (target == seat || !seat_active(g, target)) continue;
        if (target != tctx_target) {
            bot_ctx_init(g, target, &bot_ctx_other);
            tctx_target = target;
        }
        const BotCtx *tctx = &bot_ctx_other;

        int32_t want_val = bot_trade_value_fast(g, tctx, target, missing_sq);
        int best_give = -1;
        int32_t best_give_score = -1;

        // Find a non-monopoly, unbuilt property we own to offer in exchange.
        for (int sq = 0; sq < g->board->num_squares; sq++) {
            if (g->own[sq].owner != seat + 1 || g->own[sq].houses > 0) continue;
            const SquareDef *q = &g->board->sq[sq];
            if (q->type == SQ_PROPERTY && q->group < MAX_GROUPS) {
                if (q->group == grp ||
                    (ctx->grp_full_owner[q->group] &&
                     ctx->grp_sole_owner[q->group] == seat))
                    continue;
                if (ctx->grp_has_houses[q->group]) continue;
            }
            int32_t his_val = bot_trade_value_fast(g, tctx, target, sq);
            int32_t my_loss = bot_trade_value_fast(g, ctx, seat, sq);
            int32_t score = his_val - my_loss / 2;
            if (score > best_give_score) {
                best_give_score = score;
                best_give = sq;
            }
        }

        int32_t offer_cash = 0;
        if (best_give >= 0) {
            int32_t give_val_to_him =
                bot_trade_value_fast(g, tctx, target, best_give);
            offer_cash = want_val - give_val_to_him + 30;
            if (offer_cash < 0) offer_cash = 0;
        } else {
            offer_cash = want_val + 40;
        }

        if (offer_cash > p->cash - reserve) continue;

        Action cand = { .type = ACT_TRADE_OFFER, .player = seat };
        cand.u.trade.to = target;
        cand.u.trade.cash = offer_cash;
        if (best_give >= 0) {
            bot_give[0] = (uint16_t)best_give;
            cand.u.trade.num_give = 1;
            cand.u.trade.give = bot_give;
        }
        bot_want[0] = (uint16_t)missing_sq;
        cand.u.trade.num_want = 1;
        cand.u.trade.want = bot_want;

        if (game_check(g, &cand) == MONO_OK) {
            *out = cand;
            return 1;
        }
    }
    return 0;
}

int bot_choose(const GameState *g, uint16_t seat, Action *out)
{
    if (!g || !out || !seat_active(g, seat)) return 0;
    memset(out, 0, sizeof *out);
    out->player = seat;
    bot_ctx_init(g, seat, &bot_ctx_seat);
    const BotCtx *ctx = &bot_ctx_seat;

    const OpenTrade *pending_tr = game_first_trade_to(g, seat);
    if (pending_tr &&
        g->phase != PH_LOBBY && g->phase != PH_GAME_OVER && g->phase != PH_AUCTION) {
        return bot_respond_trade(g, seat, ctx, pending_tr, out);
    }

    switch (g->phase) {
    case PH_ROLL: {
        if (seat != g->current) return 0;
        const Player *p = &g->players[seat];
        if (p->in_jail) {
            // Late game with developed opponent monopolies: stay in jail and roll
            int stay_safe = (ctx->ownable > 0 &&
                             ctx->unowned <= ctx->ownable / 4 &&
                             ctx->opp_monopolies > 0 && p->jail_turns < 2);
            if (!stay_safe) {
                if (p->jail_cards > 0) {
                    out->type = ACT_USE_JAIL_CARD;
                    return 1;
                }
                if (p->cash >= g->rules.jail_fine + 50) {
                    out->type = ACT_PAY_JAIL;
                    return 1;
                }
            }
        }
        out->type = ACT_ROLL;
        return 1;
    }

    case PH_BUY: {
        if (seat != g->current) return 0;
        const Player *p = &g->players[seat];
        int sq = p->pos;
        int32_t price = g->board->sq[sq].price;
        int32_t val = bot_square_value_fast(g, ctx, seat, sq);
        int32_t res = ctx->reserve;
        int urgent = (val >= price * 18 / 10);
        if (p->cash >= price && (urgent || p->cash - price >= res || val >= price * 11 / 10))
            out->type = ACT_BUY;
        else
            out->type = ACT_DECLINE;
        return 1;
    }

    case PH_AUCTION: {
        if (seat != g->auction_turn) return 0;
        const Player *p = &g->players[seat];
        int sq = g->auction_sq;
        int32_t price = g->board->sq[sq].price;
        int32_t val = bot_square_value_fast(g, ctx, seat, sq);
        int32_t res = ctx->reserve;
        int32_t max_bid = val;
        if (val < price * 15 / 10 && p->cash > res) {
            int32_t safe_cap = p->cash - res / 2;
            if (max_bid > safe_cap) max_bid = safe_cap;
        }
        int32_t step = (max_bid - g->auction_bid > 80) ? 20 : 10;
        int32_t bid = (g->auction_bid == 0) ? (price / 2) : (g->auction_bid + step);
        if (bid < g->auction_bid + 10) bid = g->auction_bid + 10;
        if (bid > max_bid && g->auction_bid + 10 <= max_bid)
            bid = g->auction_bid + 10;

        if (bid <= max_bid && bid <= p->cash && bid > g->auction_bid) {
            out->type = ACT_BID;
            out->a = bid;
        } else {
            out->type = ACT_PASS_BID;
        }
        return 1;
    }

    case PH_CARD:
        if (seat != g->current) return 0;
        out->type = ACT_CARD_ACK;
        return 1;

    case PH_DEBT: {
        if (seat != g->debtor || seat != g->current) return 0;
        const Player *p = &g->players[seat];
        int active = game_active_count(g);
        int32_t total_debt = g->debt_each
            ? g->debt_value * (active > 1 ? active - 1 : 0)
            : g->debt;
        int32_t need = total_debt - p->cash;

        // 1. Mortgage least strategically valuable property first.
        int best_sq = -1;
        int32_t best_score = INT32_MAX;
        for (int sq = 0; sq < g->board->num_squares; sq++) {
            if (!game_can_mortgage(g, seat, sq)) continue;
            int32_t val = bot_square_value_fast(g, ctx, seat, sq);
            const SquareDef *q = &g->board->sq[sq];
            if (q->type == SQ_PROPERTY && q->group < MAX_GROUPS &&
                ctx->grp_full_owner[q->group] &&
                ctx->grp_sole_owner[q->group] == seat)
                val += 500;
            int32_t mval = q->price / 2;
            // slight preference for covering the needed amount cleanly
            int32_t score = val - (mval >= need ? 25 : 0);
            if (score < best_score) {
                best_score = score;
                best_sq = sq;
            }
        }
        if (best_sq >= 0) {
            out->type = ACT_MORTGAGE;
            out->a = best_sq;
            return 1;
        }

        // 2. Sell buildings from lowest ROI per refund dollar.
        best_sq = -1;
        best_score = INT32_MAX;
        for (int sq = 0; sq < g->board->num_squares; sq++) {
            if (!game_can_sell(g, seat, sq)) continue;
            const SquareDef *q = &g->board->sq[sq];
            int h = g->own[sq].houses;
            int32_t cur_rent = q->rent[h];
            int32_t prev_rent = (h > 1) ? q->rent[h - 1] : q->rent[0] * 2;
            int32_t loss = cur_rent - prev_rent;
            int32_t roi = (q->house_cost > 0) ? (loss * 100 / q->house_cost) : loss;
            if (roi < best_score) {
                best_score = roi;
                best_sq = sq;
            }
        }
        if (best_sq >= 0) {
            out->type = ACT_SELL_BUILDING;
            out->a = best_sq;
            return 1;
        }

        out->type = ACT_BANKRUPT;
        return 1;
    }

    case PH_END_TURN: {
        if (seat != g->current) return 0;
        const Player *p = &g->players[seat];
        int32_t res = ctx->reserve;

        // 1. Unmortgage high-value properties when flush.
        int best_unmort = -1;
        int32_t best_unmort_val = -1;
        for (int sq = 0; sq < g->board->num_squares; sq++) {
            if (g->own[sq].owner != seat + 1 || !g->own[sq].mortgaged) continue;
            int32_t cost = game_unmortgage_cost(g, sq);
            if (p->cash - cost < res) continue;
            int32_t val = bot_square_value_fast(g, ctx, seat, sq);
            if (val > best_unmort_val) {
                best_unmort_val = val;
                best_unmort = sq;
            }
        }
        if (best_unmort >= 0) {
            out->type = ACT_UNMORTGAGE;
            out->a = best_unmort;
            return 1;
        }

        // 2. Build houses/hotels maximizing rent gain per house cost (3-house priority).
        int best_build = -1;
        int32_t best_roi = -1;
        for (int sq = 0; sq < g->board->num_squares; sq++) {
            if (!game_can_build(g, seat, sq)) continue;
            const SquareDef *q = &g->board->sq[sq];
            if (p->cash - q->house_cost < res) continue;
            int h = g->own[sq].houses;
            int32_t cur_rent;
            if (h > 0) {
                cur_rent = q->rent[h];
            } else {
                cur_rent = q->rent[0];
                if (g->rules.double_rent_full && q->group < MAX_GROUPS &&
                    ctx->grp_total[q->group] > 1 &&
                    ctx->grp_full_owner[q->group] &&
                    ctx->grp_sole_owner[q->group] == seat)
                    cur_rent *= 2;
            }
            int32_t next_rent = q->rent[h + 1];
            int32_t roi = (q->house_cost > 0)
                        ? ((next_rent - cur_rent) * 100 / q->house_cost)
                        : (next_rent - cur_rent);
            // 3-house sweet spot bonus
            if (h < 3) roi += 40;
            if (roi > best_roi) {
                best_roi = roi;
                best_build = sq;
            }
        }
        if (best_build >= 0) {
            out->type = ACT_BUILD;
            out->a = best_build;
            return 1;
        }

        // 3. Propose a monopoly-completing trade (at most once per non-trade action).
        if (!bot_has_outgoing_trade(g, seat) &&
            count_trades_from(g, seat) < MAX_TRADES_PER_SENDER &&
            !bot_recent_trade_event(g) &&
            bot_propose_trade(g, seat, res, ctx, out)) {
            return 1;
        }

        out->type = ACT_END_TURN;
        return 1;
    }

    default:
        return 0;
    }
}
