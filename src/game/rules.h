#ifndef MONO_RULES_H
#define MONO_RULES_H

// Host-authoritative, deterministic rules engine.
//
// The host client owns a GameState, applies actions to it, and broadcasts the
// accepted action stream; every other client runs the same code over the same
// stream and must reach bit-identical state. Everything therefore goes
// through game_apply(): no I/O, no time, no floats, no rand() — dice come from
// the state's own xorshift32.
//
// There is no compile-time limit on players or board size. Seats are uint16
// (the wire format's field width), so the protocol ceiling is 65534 players;
// a board may declare up to MAX_SQUARES (4096) squares. Both are per-game
// allocations.

#include <stdint.h>
#include <stddef.h>
#include "board.h"

#define MONO_NAME_LEN   24
#define SEAT_NONE       0xFFFFu
#define OWNER_NONE      0u          // Ownership.owner: 0 = unowned, else seat+1
#define MAX_TRADES_PER_SENDER 64
#define MAX_TRADES_TOTAL 65535u

typedef enum {
    PH_LOBBY,
    PH_ROLL,        // current player must roll (or act in jail)
    PH_BUY,         // landed on an unowned square: buy or decline
    PH_AUCTION,     // auction in progress
    PH_CARD,        // card drawn; waiting for ack so clients can animate
    PH_DEBT,        // debtor must raise cash or declare bankruptcy
    PH_END_TURN,    // free actions (build/sell/mortgage/trade), then end
    PH_GAME_OVER
} Phase;

typedef enum {
    ACT_NONE,
    ACT_JOIN,           // u.name
    ACT_ADD_BOT,        // u.name
    ACT_RENAME,         // u.name (lobby only)
    ACT_LEAVE,
    ACT_START,          // host only
    ACT_ROLL,
    ACT_BUY,
    ACT_DECLINE,
    ACT_BID,            // a = amount
    ACT_PASS_BID,
    ACT_CARD_ACK,
    ACT_PAY_JAIL,
    ACT_USE_JAIL_CARD,
    ACT_BUILD,          // a = square
    ACT_SELL_BUILDING,  // a = square
    ACT_MORTGAGE,       // a = square
    ACT_UNMORTGAGE,     // a = square
    ACT_END_TURN,
    ACT_BANKRUPT,
    ACT_TRADE_OFFER,    // u.trade (a=0 new trade, a>0 negotiate trade id)
    ACT_TRADE_ACCEPT,   // a=trade id (0 = first open trade to player)
    ACT_TRADE_REJECT,   // a=trade id (0 = first open trade to player)
    ACT_REJOIN,         // host stamps seat when offline player reconnects
    ACT_DESTROY,        // a = square; sell an unbuilt property back for half price
    ACT_COUNT
} ActionType;

// A trade as submitted in an Action. Square lists point into the caller's
// memory; game_apply deep-copies them into the stored offer.
typedef struct {
    uint16_t to;
    int32_t  cash;          // >0: proposer pays; <0: proposer receives
    uint16_t num_give;
    uint16_t num_want;
    uint8_t  give_jail;     // jail cards proposer gives
    uint8_t  want_jail;     // jail cards proposer wants
    const uint16_t *give;   // squares proposer gives
    const uint16_t *want;   // squares proposer wants
} TradeOffer;

typedef struct {
    uint8_t  type;          // ActionType
    uint16_t player;        // seat; the host stamps this from the connection
    int32_t  a;
    uint32_t outcome;       // host replay result (dice/card), 0 = roll/draw normally
    union {
        char       name[MONO_NAME_LEN];
        TradeOffer trade;
    } u;
} Action;

// Packed host-provided replay outcomes carried in Action.outcome.
// bits 0..2: die0, bits 3..5: die1, bit 6: has dice,
// bit 7: has card, bit 8: card deck, bits 9..24: card index.
#define ACTION_OUTCOME_HAS_DICE (1u << 6)
#define ACTION_OUTCOME_HAS_CARD (1u << 7)

static inline uint32_t action_outcome_dice(int d0, int d1)
{
    return ACTION_OUTCOME_HAS_DICE |
           ((uint32_t)d0 & 7u) | (((uint32_t)d1 & 7u) << 3);
}

static inline uint32_t action_outcome_card(int deck, int idx)
{
    return ACTION_OUTCOME_HAS_CARD | (((uint32_t)deck & 1u) << 8) |
           (((uint32_t)idx & 0xFFFFu) << 9);
}

static inline uint32_t action_outcome_merge(uint32_t a, uint32_t b)
{
    return a | b;
}

static inline int action_outcome_has_dice(uint32_t outcome)
{
    return (outcome & ACTION_OUTCOME_HAS_DICE) != 0;
}

static inline void action_outcome_get_dice(uint32_t outcome, int *d0, int *d1)
{
    if (d0) *d0 = (int)(outcome & 7u);
    if (d1) *d1 = (int)((outcome >> 3) & 7u);
}

static inline int action_outcome_has_card(uint32_t outcome)
{
    return (outcome & ACTION_OUTCOME_HAS_CARD) != 0;
}

static inline void action_outcome_get_card(uint32_t outcome, int *deck, int *idx)
{
    if (deck) *deck = (int)((outcome >> 8) & 1u);
    if (idx) *idx = (int)((outcome >> 9) & 0xFFFFu);
}

// Host-configurable house rules. Travels to clients in the game setup.
typedef struct {
    int32_t start_cash;         // 1500
    int32_t go_salary;          // 200
    int32_t jail_fine;          // 50
    int32_t house_supply;       // 32,  0 = unlimited
    int32_t hotel_supply;       // 12,  0 = unlimited
    uint8_t allow_mortgage;     // mortgage / unmortgage allowed
    uint8_t rent_in_jail;       // a jailed owner still collects rent
    uint8_t uneven_build;       // allow uneven house distribution in a group
    uint8_t double_rent_full;   // unimproved lots in a full set earn double rent
    uint8_t auction_on_decline; // declining to buy starts an auction
    uint8_t vacation_pot;       // taxes/fees fill the Free Parking pot
    uint8_t doubles_jail_limit; // consecutive doubles that jail you, 0 = never
} GameRules;

GameRules game_rules_default(void);

typedef struct {
    char     name[MONO_NAME_LEN];
    int32_t  cash;
    uint16_t pos;
    uint8_t  token;
    uint8_t  used;          // seat occupied
    uint8_t  is_bot;
    uint8_t  connected;
    uint8_t  bankrupt;
    uint8_t  in_jail;
    uint8_t  jail_turns;
    uint8_t  jail_cards;
} Player;

typedef struct {
    uint16_t owner;         // OWNER_NONE or seat+1
    uint8_t  houses;        // 0..4, 5 = hotel
    uint8_t  mortgaged;
} Ownership;

typedef enum {
    EV_NONE,
    EV_JOIN, EV_LEAVE, EV_START,
    EV_DICE,            // value = dice[0] | dice[1] << 8
    EV_MOVE,            // other = from, value = to
    EV_PASS_GO,         // value = salary
    EV_BUY,             // other = square, value = price
    EV_RENT,            // player = payer, other = owner, value = amount
    EV_TAX,             // other = square, value = amount
    EV_CARD,            // other = deck, value = card index
    EV_JAIL,            // other = jail square
    EV_LEAVE_JAIL,      // value = 0 doubles, 1 card, 2 paid
    EV_BUILD,           // other = square, value = new house count
    EV_SELL,            // other = square, value = new house count
    EV_MORTGAGE,        // other = square, value = cash received
    EV_UNMORTGAGE,      // other = square, value = cash paid
    EV_AUCTION,         // player = starter, other = square
    EV_BID,             // player = bidder, value = amount
    EV_AUCTION_WON,     // player = winner, other = square, value = price
    EV_AUCTION_LOST,    // other = square
    EV_BANKRUPT,        // player = debtor, other = creditor (SEAT_NONE = bank)
    EV_TRADE_OFFER,     // player = proposer, other = target
    EV_TRADE_DONE,      // player = proposer, other = target
    EV_TRADE_REJECT,    // player = proposer, other = target
    EV_TURN,            // player = new current player
    EV_CASH,            // value = signed delta
    EV_PARKING_WIN,     // value = pot collected
    EV_DESTROY,         // player = owner, other = square, value = cash refund
    EV_GAME_OVER,       // player = winner
} EventType;

typedef struct {
    uint8_t  type;
    uint16_t player;
    uint16_t other;
    int32_t  value;
} Event;

typedef struct {
    uint16_t to;
    int32_t  cash;
    uint16_t num_give, num_want;
    uint8_t  give_jail, want_jail;
    uint16_t *give;
    uint16_t *want;
} StoredTrade;

typedef struct {
    uint32_t    id;
    uint16_t    from;
    StoredTrade offer;
} OpenTrade;

typedef struct {
    Board     *board;          // referenced, not owned; must outlive the game
    GameRules  rules;
    uint32_t   rng;
    uint32_t   seq;            // number of accepted actions
    uint8_t    phase;
    uint16_t   current;
    uint16_t   num_players;
    uint16_t   cap_players;
    uint16_t   active_count;   // derived: seated, not bankrupt
    uint16_t   auction_rem;    // derived: active seats not passed in auction
    Player    *players;
    Ownership *own;            // board->num_squares entries

    // Derived name lookup (ASCII case-insensitive; not serialized).
    // name_ht stores seat+1; 0 = empty, UINT32_MAX = tombstone.
    uint32_t  *name_ht;
    size_t     name_ht_cap;
    size_t     name_ht_used;

    uint8_t    doubles;
    uint8_t    dice[2];
    uint8_t    rolled;
    uint8_t    extra_turn;
    uint8_t    rent_mult;      // transient landing modifier: 1, 2 (line), 10 (utility card)

    int32_t    auction_sq;
    uint16_t   auction_high;   // SEAT_NONE while no bid
    uint16_t   auction_turn;
    uint8_t   *auction_passed; // num_players entries
    int32_t    auction_bid;

    uint8_t    card_deck;
    uint16_t   card_index;
    uint16_t   debtor, creditor;   // creditor SEAT_NONE = bank
    int32_t    debt;
    uint8_t    debt_each;          // debt is "value per other player"
    uint8_t    jail_move_pending;  // after paying a jail fine debt, still move
    int32_t    debt_value;         // per-player amount for debt_each

    uint32_t  *deck_order[DECK_COUNT];
    uint16_t   deck_pos[DECK_COUNT];

    int32_t    houses_left, hotels_left;   // -1 = unlimited
    int32_t    parking_pot;
    uint16_t   winner;

    OpenTrade *trades;
    uint16_t   num_trades;
    uint16_t   cap_trades;
    uint32_t   next_trade_id;

    Event     *events;         // transient output of the last apply
    int        num_events;
    int        cap_events;

    // transient replay inputs from Action.outcome (never serialized)
    uint8_t    replay_has_dice;
    uint8_t    replay_dice[2];
    uint8_t    replay_has_card;
    uint8_t    replay_card_deck;
    uint16_t   replay_card_index;
} GameState;

// Creates a lobby for `num_seats_hint` players (grows as needed). The board
// is referenced, not copied, and must outlive the game. Host is seat 0.
GameState *game_new(Board *board, const GameRules *rules, uint32_t seed,
                    MonoStatus *err);
void       game_free(GameState *g);

// Applies one action. On MONO_OK, g->events holds what happened, in order.
// On failure the state is unchanged.
MonoStatus game_apply(GameState *g, const Action *act);

// Legality probe used by the UI and by the host before accepting an action.
MonoStatus game_check(const GameState *g, const Action *act);

// Packs the dice/card results emitted by the last game_apply into an
// Action.outcome for host-to-client replay. Returns 0 if none were random.
uint32_t game_capture_outcome(const GameState *g);

// --- queries the UI needs (all const) --------------------------------------

int  game_rent(const GameState *g, int sq, int dice_total);
int  game_owns_group(const GameState *g, uint16_t seat, int group);
int  game_net_worth(const GameState *g, uint16_t seat);
int  game_can_build(const GameState *g, uint16_t seat, int sq);
int  game_can_sell(const GameState *g, uint16_t seat, int sq);
int  game_can_mortgage(const GameState *g, uint16_t seat, int sq);
int  game_can_trade_property(const GameState *g, int sq);
int  game_unmortgage_cost(const GameState *g, int sq);
int  game_active_count(const GameState *g);          // seated, not bankrupt
int  game_count_owned(const GameState *g, uint16_t seat, uint8_t square_type);
uint16_t game_next_active(const GameState *g, uint16_t seat);
uint16_t game_find_seat_by_name(const GameState *g, const char *name);
void game_rebuild_caches(GameState *g);
const OpenTrade *game_find_trade(const GameState *g, uint32_t id);
const OpenTrade *game_first_trade_to(const GameState *g, uint16_t seat);

// Simple bot: fills one legal action for `seat`, or returns 0 if idle.
int  bot_choose(const GameState *g, uint16_t seat, Action *out);

#endif
