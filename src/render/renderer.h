#ifndef MONO_RENDERER_H
#define MONO_RENDERER_H

// Game renderer: raylib-based, shader-driven. Layout:
//
//   bg RT     <- 6 selectable background shaders with smooth crossfade
//   board RT  <- cached static board squares, labels, houses/hotels
//   post RT   <- bg + board + tokens + UI + 3D dice + 3D deed card
//   screen    <- post RT through the CRT/scanline/glitch shader
//
// All shaders are GLSL 330 for desktop and GLSL 100 for WebGL/Emscripten.

#include <stdint.h>
#include <stddef.h>
#include "../common/mono.h"
#include "../game/rules.h"
#include "../game/board.h"
#include "../server/proto.h"

typedef struct Renderer Renderer;

#define TRADE_MAX_PICKS 24     // property checkboxes per side of the builder
#define MENU_MAX_BOARDS 16

typedef enum {
    TRADE_VIEW_CLOSED = 0,
    TRADE_VIEW_LIST,        // every open trade + Place Trade + End Turn
    TRADE_VIEW_PICK_PLAYER, // choose the counterparty
    TRADE_VIEW_BUILDER,     // divider: your properties | theirs + cash
    TRADE_VIEW_DETAILS,     // one selected trade, read-only
} TradeView;

// Interactive trade menu state. The renderer owns all clicks and editing;
// main.c only acts on the returned codes and on the draft's final contents.
typedef struct {
    int       view;           // TradeView; TRADE_VIEW_CLOSED = menu hidden
    uint32_t  detail_id;      // trade shown in TRADE_VIEW_DETAILS
    uint32_t  negotiate_id;   // >0 when the builder counters an existing trade
    uint16_t  to;             // counterparty chosen in PICK_PLAYER

    int       give_sq[TRADE_MAX_PICKS];   // your properties offered
    int       give_count;
    int       want_sq[TRADE_MAX_PICKS];   // their properties requested
    int       want_count;
    int       give_page, want_page;       // property list pagination
    int       list_page;                  // open-trades list pagination

    int32_t   cash_give;      // left slider: cash you pay
    int32_t   cash_want;      // right slider: cash you request
    char      give_text[12];  // numeric entry mirrors of the sliders
    char      want_text[12];
    int       cash_focus;     // 0 none, 1 give field, 2 want field
} RendererTradeDraft;

// Main menu UI state (owned by main.c, rendered & clicked by renderer).
typedef struct {
    int     mode;             // 0 = offline, 1 = host online, 2 = join online
    int     focus;            // 0 = player name, 1 = port / join target
    char    name[MONO_NAME_LEN];
    char    port_str[8];
    char    join_str[128];
    int     bot_count;        // 1..3 for offline
    int32_t start_cash;       // 500..5000, slider + numeric entry
    char    start_cash_text[8];
    int     start_cash_focus;
    int     allow_mortgage;   // 0/1
    int     rent_in_jail;     // 0/1
    int     auction_on;       // 0/1
    int     vacation_pot;     // 0/1
    int     board_sel;        // index into board_names
    int     board_count;      // 1 (Classic) + files found by main.c
    char    board_names[MENU_MAX_BOARDS][40];
    int     max_players;      // host lobby player cap (min 2, default 8)
    char    max_players_text[8];
    int     max_players_focus;
    // Dedicated-server room browser / create-room settings.
    int     browser_view;     // 0 = public room list, 1 = create room modal
    char    browser_addr[128];
    char    room_name[PROTO_ROOM_NAME_LEN];
    int     room_private;
    int     browser_connected;
    int     browser_count;
    int     browser_sel;
    int     browser_scroll;
    RoomListEntry browser_rooms[PROTO_ROOM_LIST_MAX];
    int     connecting;       // 1 while waiting for client handshake
    char    status_msg[128];
} RendererMenuState;

#define MENU_ACT_LAUNCH          1
#define MENU_ACT_BROWSER_JOIN   10
#define MENU_ACT_BROWSER_REFRESH 11
#define MENU_ACT_BROWSER_CREATE 12
#define MENU_ACT_BROWSER_CONNECT 13
#define MENU_ACT_BROWSER_DISCONNECT 14
#define MENU_ACT_BROWSER_SUBMIT_CREATE 15

Renderer *renderer_create(int width, int height, const char *title,
                          MonoStatus *err);
void      renderer_destroy(Renderer *r);

int        renderer_should_close(const Renderer *r);
MonoStatus renderer_begin(Renderer *r);
MonoStatus renderer_end(Renderer *r);

// Main screen & online lobby screens.
// renderer_draw_main_screen returns 1 when Launch/Host/Join is clicked, else 0.
int renderer_draw_main_screen(Renderer *r, RendererMenuState *m);
// renderer_draw_lobby returns 1=Add Bot, 2=Start Game, 3=Back/Disconnect, 0=none.
int renderer_draw_lobby(Renderer *r, const GameState *g, int is_host,
                        const char *lan_ip, uint16_t port,
                        const char *room_code, int ping_ms);

// Feeds game events to the event log, dice roll animation, and card burn FX.
void renderer_on_events(Renderer *r, const GameState *g,
                        const Event *events, int n);

// Starts a deed-card dissolve/burn animation for square `sq`.
void renderer_trigger_dissolve(Renderer *r, int sq);

// Returns the square index under screen point (x, y), or -1 if none.
int renderer_square_at(const Board *b, float x, float y);

// 1 if the currently displayed deed card contains (x, y).
int renderer_deed_hit(const Renderer *r, float x, float y);

// 1 if the last-drawn trade / bankruptcy-confirm / controls panel contains (x, y).
int renderer_trade_hit(const Renderer *r, float x, float y);
int renderer_confirm_hit(const Renderer *r, float x, float y);
int renderer_controls_hit(const Renderer *r, float x, float y);
int renderer_log_box_hit(const Renderer *r, float x, float y);
int renderer_log_modal_hit(const Renderer *r, float x, float y);

// Draw the game board: squares with labels, house/hotel sprites, owner tint
// bands, and tokens for each seated player.
void renderer_draw_board(Renderer *r, const GameState *g, const Board *b,
                         int inspect_sq);

// Player list sidebar with cash, position, and turn highlight.
void renderer_draw_players(Renderer *r, const GameState *g, uint16_t my_seat);

// Clean center status prompt (without noisy control hints).
void renderer_draw_prompt(Renderer *r, const GameState *g, uint16_t my_seat);

// Dedicated auction panel; returns 1=Bid+10, 2=Bid+50, 3=Pass on click, else 0.
int renderer_draw_auction(Renderer *r, const GameState *g, uint16_t my_seat);

// Trade menu: list of every open trade (viewable by all players), player
// picker, and the divider builder with multi-select properties and cash
// slider/entry on each side.
// Returns: 1=Accept trade draft->detail_id, 3=Reject/withdraw that trade,
//          5=Send offer, 6=Close, 7=End turn, 0=none. Negotiate is handled
//          inside the menu (it opens the builder pre-filled). The builder's
//          contents are read from *draft after a 5.
int renderer_draw_trade(Renderer *r, const GameState *g, uint16_t my_seat,
                        RendererTradeDraft *draft);

// Permanent Trade/Bankrupt/BG buttons + turn-only Buy/Decline/EndTurn/Jail/Card
// + selected-square Build/Sell/Mortgage/Unmortgage buttons.
// Returns action code (10..25) or 0.
int renderer_draw_action_bar(Renderer *r, const GameState *g, uint16_t my_seat,
                             int inspect_sq);

// Full-screen dim + centered victory plaque once PH_GAME_OVER is reached.
// Returns 1 when the mobile layout is tapped to return to the main menu.
int renderer_draw_game_over(Renderer *r, const GameState *g);

// Centered bankruptcy confirmation card.
// Returns 1=Confirm, 2=Cancel, 0=none.
int renderer_draw_bankrupt_confirm(Renderer *r);

// 3D-animated dice with drop shadows and hover/click roll support.
// Returns 1 if the user clicked the dice/roll area while `can_roll` is true.
int renderer_draw_dice(Renderer *r, const GameState *g, int can_roll);

// Local-client roll prediction: start the dice animation immediately, consume
// the authoritative EV_DICE when it arrives, or cancel on rejection/disconnect.
void renderer_predict_roll(Renderer *r);
void renderer_cancel_predicted_roll(Renderer *r);
int  renderer_roll_predicted(const Renderer *r);

// 3D-depth deed-card overlay (PH_BUY only shown to active player `my_seat`).
void renderer_draw_deed_overlay(Renderer *r, const GameState *g, const Board *b,
                                uint16_t my_seat, int inspect_sq);

// Big center card animation when a fortune/treasury card is drawn.
void renderer_draw_card_anim(Renderer *r, const GameState *g);

// Translucent HUD log box (6 rows, scrollable/paginated). Returns 1 if clicked to expand.
int renderer_draw_event_log(Renderer *r, const GameState *g, uint16_t my_seat,
                            int inspect_sq, int interactive);

// Centered full event-log modal card; returns 1 on Close/[X] click.
int renderer_draw_log_modal(Renderer *r);

// Client network latency & turn/bid countdown timers.
void renderer_draw_ping(Renderer *r, int ping_ms);
void renderer_draw_timers(Renderer *r, int turn_rem_ms, int turn_limit_ms,
                          int bid_rem_ms);

// Subtle [H] Controls badge (returns 1 if clicked) + full modal overlay when visible.
int renderer_draw_controls_help(Renderer *r, int visible);

// Background shader switching with smooth crossfade transition.
void renderer_set_bg_pattern(Renderer *r, int pattern);
void renderer_cycle_bg_pattern(Renderer *r);
const char *renderer_bg_pattern_name(const Renderer *r);

// Toggles CRT post-process pass on/off (useful on software renderers).
void renderer_toggle_crt(Renderer *r);

void renderer_set_local_seat(Renderer *r, uint16_t seat);
void renderer_apply_board_look(Renderer *r, const Board *b);

#endif
