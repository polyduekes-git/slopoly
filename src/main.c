// Monopoly client/host entry point: Main Screen -> Lobby -> Game.
// Supports offline vs bots, hosting dual TCP+WebSocket games, and joining via
// room code, IP:port, or link with automatic reconnect token persistence.

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>

#if defined(PLATFORM_WEB)
#include <emscripten/emscripten.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "raylib.h"

#include "common/mono.h"
#include "client/session.h"
#include "render/renderer.h"
#include "game/rules.h"

typedef enum {
    SCR_MAIN = 0,
    SCR_LOBBY,
    SCR_GAME,
} AppScreen;

typedef struct {
    AppScreen          screen;
    Board             *board;
    Session           *s;
    Renderer          *r;
    RendererMenuState  menu;
    RendererTradeDraft draft;
    int                inspect_sq;
    int                show_controls;
    int                show_log;
    int                confirm_bankrupt;
    int                conn_lost;
    char               lan_ip[64];
    char               room_code[24];
    int                bot_seq;
    char               last_target[256];
    uint64_t           last_token;

    // custom board files discovered at startup; index 0 is the built-in
    char               board_files[MENU_MAX_BOARDS][256];
    int                board_file_count;

    // bot pacing (host/offline only): random 1-3s before roll, 1-2s before end turn
    uint32_t           rng;
    int                bot_pending;
    Action             bot_pending_act;
    uint16_t           bot_wait_seat;
    uint32_t           bot_wait_seq;
    double             bot_wait_until;
} AppState;

static uint32_t app_rand(AppState *app)
{
    uint32_t x = app->rng ? app->rng : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    app->rng = x;
    return x;
}

// --- reconnect token persistence (keyed by resolved join target) ------------

static uint64_t token_key_hash(const char *target)
{
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)target; *p; p++) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void token_key_hex(const char *target, char out[17])
{
    snprintf(out, 17, "%016llx", (unsigned long long)token_key_hash(target));
}

#if defined(PLATFORM_WEB)
static uint64_t token_store_load(const char *target)
{
    if (!target || !target[0]) return 0;
    char key[32], hex[17], script[192];
    token_key_hex(target, hex);
    snprintf(key, sizeof key, "slopoly_tok_%s", hex);
    snprintf(script, sizeof script,
             "(()=>{try{return localStorage.getItem('%s')||''}catch(e){return ''}})()",
             key);
    const char *res = emscripten_run_script_string(script);
    if (!res || !res[0]) return 0;
    char buf[32];
    mono_str_copy(buf, sizeof buf, res);
    char *end = NULL;
    unsigned long long v = strtoull(buf, &end, 10);
    if (!end || end == buf || *end != '\0') return 0;
    uint64_t tok = (uint64_t)v;
    if (tok == 0 || tok == UINT64_MAX) return 0;
    return tok;
}

static void token_store_save(const char *target, uint64_t token)
{
    if (!target || !target[0]) return;
    char key[32], hex[17], script[192];
    token_key_hex(target, hex);
    snprintf(key, sizeof key, "slopoly_tok_%s", hex);
    if (token)
        snprintf(script, sizeof script,
                 "try{localStorage.setItem('%s','%llu')}catch(e){}",
                 key, (unsigned long long)token);
    else
        snprintf(script, sizeof script,
                 "try{localStorage.removeItem('%s')}catch(e){}", key);
    emscripten_run_script(script);
}
#else
static void token_dir(char *out, size_t cap)
{
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = getenv("TMPDIR");
    if (home && home[0])
        snprintf(out, cap, "%s/.slopoly_tokens", home);
    else
        mono_str_copy(out, cap, ".slopoly_tokens");
}

static void token_path(const char *target, char *dir, size_t dcap,
                       char *path, size_t pcap)
{
    char hex[17];
    token_key_hex(target, hex);
    token_dir(dir, dcap);
    snprintf(path, pcap, "%s/%s", dir, hex);
}

static uint64_t token_store_load(const char *target)
{
    if (!target || !target[0]) return 0;
    char dir[512], path[560];
    token_path(target, dir, sizeof dir, path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long v = 0;
    int ok = fscanf(f, "%llu", &v);
    fclose(f);
    if (ok != 1) return 0;
    uint64_t tok = (uint64_t)v;
    if (tok == 0 || tok == UINT64_MAX) return 0;
    return tok;
}

static void token_store_save(const char *target, uint64_t token)
{
    if (!target || !target[0]) return;
    char dir[512], path[560];
    token_path(target, dir, sizeof dir, path, sizeof path);
    if (token == 0) {
        unlink(path);
        return;
    }
    mkdir(dir, 0700);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%llu\n", (unsigned long long)token);
    fclose(f);
}
#endif

static void app_on_applied(void *ctx, const Action *a, const Event *events, int n)
{
    AppState *app = ctx;
    (void)a;
    if (!app || !app->r || !app->s) return;
    renderer_on_events(app->r, session_game(app->s), events, n);
}

static void app_on_conn(void *ctx, SessionState st, const char *detail)
{
    AppState *app = ctx;
    if (!app) return;
    if (st == SS_ERROR || st == SS_LOST) {
        mono_str_copy(app->menu.status_msg, sizeof app->menu.status_msg,
                      detail ? detail : "connection failed");
        app->menu.connecting = 0;
        if (st == SS_LOST) {
            if (app->s) {
                uint64_t tok = session_reconnect_token(app->s);
                if (tok) {
                    app->last_token = tok;
                    if (app->last_target[0])
                        token_store_save(app->last_target, tok);
                }
            }
            if (app->screen != SCR_MAIN) {
                // Never destroy the session inside a session callback: the
                // caller may still be in session_tick. Screens close it after
                // session_tick returns.
                app->conn_lost = 1;
                mono_str_copy(app->menu.status_msg, sizeof app->menu.status_msg,
                              "Disconnected. Click Connect to rejoin.");
                app->menu.mode = 2;
            }
        }
    } else if (st == SS_ACTIVE) {
        app->menu.connecting = 0;
        app->menu.status_msg[0] = '\0';
        uint64_t tok = session_reconnect_token(app->s);
        if (tok) {
            app->last_token = tok;
            if (app->last_target[0])
                token_store_save(app->last_target, tok);
        }
    }
}

static void close_session(AppState *app)
{
    if (app->s) {
        uint64_t tok = session_reconnect_token(app->s);
        if (tok) {
            app->last_token = tok;
            if (app->last_target[0])
                token_store_save(app->last_target, tok);
        }
        session_destroy(app->s);
        app->s = NULL;
    }
    app->inspect_sq = -1;
    app->draft = (RendererTradeDraft){ 0 };   // TRADE_VIEW_CLOSED
    app->menu.connecting = 0;
    app->bot_seq = 0;
    app->bot_pending = 0;
    app->confirm_bankrupt = 0;
    app->show_log = 0;
    app->conn_lost = 0;
}

static GameRules rules_from_menu(const RendererMenuState *m)
{
    GameRules r = game_rules_default();
    r.start_cash = m->start_cash > 0 ? m->start_cash : 1500;
    r.allow_mortgage = (uint8_t)(m->allow_mortgage ? 1 : 0);
    r.rent_in_jail = (uint8_t)(m->rent_in_jail ? 1 : 0);
    r.auction_on_decline = (uint8_t)(m->auction_on ? 1 : 0);
    r.vacation_pot = (uint8_t)(m->vacation_pot ? 1 : 0);
    return r;
}

// Loads the board selected in the menu. Returns NULL (with a status message
// set) when a custom board file is unreadable or invalid.
static Board *load_selected_board(AppState *app)
{
    int sel = app->menu.board_sel;
    if (sel <= 0 || sel - 1 >= app->board_file_count)
        return board_classic();

    char *text = LoadFileText(app->board_files[sel - 1]);
    if (!text) {
        mono_str_copy(app->menu.status_msg, sizeof app->menu.status_msg,
                      "cannot read board file");
        return NULL;
    }
    char err[160];
    Board *b = board_parse(text, err, sizeof err);
    UnloadFileText(text);
    if (!b) {
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "board: %s", err);
        return NULL;
    }
    return b;
}

// Replaces the app board and re-themes the background shader from its look.
static void use_board(AppState *app, Board *b)
{
    if (app->board) board_free(app->board);
    app->board = b;
    renderer_apply_board_look(app->r, b);
}

static void start_offline(AppState *app)
{
    close_session(app);
    GameRules rules = rules_from_menu(&app->menu);

    Board *b = load_selected_board(app);
    if (!b) return;
    use_board(app, b);

    SessionHooks hooks = {
        .on_applied = app_on_applied,
        .on_conn_state = app_on_conn,
        .ctx = app,
    };
    MonoStatus serr;
    app->s = session_create_offline(app->board, &rules, &hooks, &serr);
    if (!app->s) {
        mono_str_copy(app->menu.status_msg, sizeof app->menu.status_msg,
                      mono_status_str(serr));
        return;
    }

    Action join = { .type = ACT_JOIN };
    mono_str_copy(join.u.name, sizeof join.u.name,
                  app->menu.name[0] ? app->menu.name : "You");
    session_submit(app->s, &join);

    int bots = app->menu.bot_count;
    if (bots < 1) bots = 1;
    if (bots > 3) bots = 3;
    for (int i = 0; i < bots; i++) {
        Action bot = { .type = ACT_ADD_BOT };
        snprintf(bot.u.name, sizeof bot.u.name, "Bot %d", i + 1);
        session_submit(app->s, &bot);
    }
    Action start = { .type = ACT_START, .player = 0 };
    session_submit(app->s, &start);
    app->screen = SCR_GAME;
}

static void start_host(AppState *app)
{
    close_session(app);
    GameRules rules = rules_from_menu(&app->menu);

    Board *b = load_selected_board(app);
    if (!b) return;
    use_board(app, b);

    long p = strtol(app->menu.port_str[0] ? app->menu.port_str : "7777", NULL, 10);
    if (p <= 0 || p > 65535) p = 7777;

    SessionHooks hooks = {
        .on_applied = app_on_applied,
        .on_conn_state = app_on_conn,
        .ctx = app,
    };
    MonoStatus serr;
    app->s = session_create_host(app->board, &rules, "0.0.0.0", (uint16_t)p,
                                 &hooks, &serr);
    if (!app->s) {
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "host failed: %s", mono_status_str(serr));
        return;
    }
    session_set_max_players(app->s, app->menu.max_players);

    Action join = { .type = ACT_JOIN };
    mono_str_copy(join.u.name, sizeof join.u.name,
                  app->menu.name[0] ? app->menu.name : "Host");
    session_submit(app->s, &join);

    session_host_lan_ip(app->lan_ip, sizeof app->lan_ip);
    uint16_t bound_port = session_host_port(app->s);
    if (!mono_encode_room_code(app->lan_ip, bound_port,
                               app->room_code, sizeof app->room_code)) {
        app->room_code[0] = '\0';
    }
    app->screen = SCR_LOBBY;
    renderer_set_bg_pattern(app->r, 4); // crossfade to Plasma in lobby
}

static void start_join(AppState *app)
{
    close_session(app);
    uint64_t prev_tok = app->last_token;
    char prev_target[256];
    mono_str_copy(prev_target, sizeof prev_target, app->last_target);
    char target[256];
    const char *raw = app->menu.join_str[0] ? app->menu.join_str : "127.0.0.1:7777";
    if (strncmp(raw, "ws://", 5) == 0 || strncmp(raw, "wss://", 6) == 0) {
        mono_str_copy(target, sizeof target, raw);
    } else if (strncmp(raw, "https://", 8) == 0) {
        char tmp[220];
        mono_str_copy(tmp, sizeof tmp, raw + 8);
        char *sl = strchr(tmp, '/');
        if (sl) *sl = '\0';
        snprintf(target, sizeof target, "wss://%s/ws", tmp);
    } else if (!mono_resolve_join_target(raw, target, sizeof target)) {
        mono_str_copy(app->menu.status_msg, sizeof app->menu.status_msg,
                      "invalid room code or address");
        return;
    }

    SessionHooks hooks = {
        .on_applied = app_on_applied,
        .on_conn_state = app_on_conn,
        .ctx = app,
    };
    MonoStatus serr;
    app->s = session_create_client(target, &hooks, &serr);
    if (!app->s) {
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "connect failed: %s", mono_status_str(serr));
        return;
    }
    session_client_set_name(app->s, app->menu.name[0] ? app->menu.name : "Guest");
    uint64_t tok = (prev_tok != 0 && strcmp(prev_target, target) == 0)
                 ? prev_tok : token_store_load(target);
    if (tok != 0)
        session_client_set_resume_token(app->s, tok);
    app->last_token = tok;
    mono_str_copy(app->last_target, sizeof app->last_target, target);
    app->menu.connecting = 1;
    snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
             "Connecting to %s...", target);
}

static uint16_t resolve_actor(const GameState *g)
{
    if (!g || g->phase == PH_GAME_OVER) return SEAT_NONE;
    if (g->phase == PH_AUCTION) return g->auction_turn;
    if (g->phase == PH_DEBT) return g->debtor;
    return g->current;
}

// Serializes the multi-select builder into one ACT_TRADE_OFFER.
static void submit_trade_draft(AppState *app, uint16_t seat)
{
    RendererTradeDraft *d = &app->draft;
    const GameState *g = session_game(app->s);
    if (!g || d->to == SEAT_NONE || d->to >= g->num_players)
        return;

    uint16_t give[TRADE_MAX_PICKS], want[TRADE_MAX_PICKS];
    for (int i = 0; i < d->give_count; i++) give[i] = (uint16_t)d->give_sq[i];
    for (int i = 0; i < d->want_count; i++) want[i] = (uint16_t)d->want_sq[i];

    Action act = { .player = seat };
    act.type = ACT_TRADE_OFFER;
    act.a = (int32_t)d->negotiate_id;
    act.u.trade.to = d->to;
    act.u.trade.cash = d->cash_give - d->cash_want;
    act.u.trade.num_give = (uint16_t)d->give_count;
    act.u.trade.num_want = (uint16_t)d->want_count;
    act.u.trade.give = d->give_count ? give : NULL;
    act.u.trade.want = d->want_count ? want : NULL;

    if (session_submit(app->s, &act) == MONO_OK) {
        // stay in the list so the player can place another trade
        app->draft = (RendererTradeDraft){ .view = TRADE_VIEW_LIST };
    }
}

// Scans the known asset directories for *.mono board files at startup.
static void scan_boards(AppState *app)
{
    app->menu.board_count = 1;
    app->board_file_count = 0;
    mono_str_copy(app->menu.board_names[0], sizeof app->menu.board_names[0],
                  "Classic");

    const char *dirs[] = { "assets/boards", "monopoly/assets/boards" };
    for (int d = 0; d < 2; d++) {
        if (!DirectoryExists(dirs[d])) continue;
        FilePathList fl = LoadDirectoryFilesEx(dirs[d], ".mono", false);
        for (unsigned i = 0; i < fl.count && app->menu.board_count < MENU_MAX_BOARDS; i++) {
            char name[40];
            mono_str_copy(name, sizeof name, GetFileName(fl.paths[i]));
            char *dot = strrchr(name, '.');
            if (dot) *dot = '\0';

            int slot = app->menu.board_count;
            mono_str_copy(app->menu.board_names[slot],
                          sizeof app->menu.board_names[slot], name);
            mono_str_copy(app->board_files[app->board_file_count],
                          sizeof app->board_files[0], fl.paths[i]);
            app->menu.board_count++;
            app->board_file_count++;
        }
        UnloadDirectoryFiles(fl);
        break;   // first existing directory wins; avoid duplicates
    }
}

static void step_main_screen(AppState *app)
{
    if (IsKeyPressed(KEY_G)) renderer_cycle_bg_pattern(app->r);

    if (app->s && app->menu.connecting) {
        session_tick(app->s, 0);
        SessionState st = session_state(app->s);
        if (st == SS_ACTIVE && session_game(app->s)) {
            app->menu.connecting = 0;
            if (session_board(app->s))
                renderer_apply_board_look(app->r, session_board(app->s));
            const GameState *g = session_game(app->s);
            app->screen = (g->phase == PH_LOBBY) ? SCR_LOBBY : SCR_GAME;
            if (app->screen == SCR_LOBBY) renderer_set_bg_pattern(app->r, 4);
            return;
        }
        if (st == SS_ERROR || st == SS_LOST) {
            close_session(app);
        }
    }

    renderer_begin(app->r);
    if (renderer_draw_main_screen(app->r, &app->menu)) {
        if (app->menu.mode == 0) start_offline(app);
        else if (app->menu.mode == 1) start_host(app);
        else start_join(app);
    }
    renderer_end(app->r);
}

static void step_lobby_screen(AppState *app)
{
    Session *s = app->s;
    if (!s) { app->screen = SCR_MAIN; return; }
    session_tick(s, 0);
    if (app->conn_lost || app->s != s) {
        close_session(app);
        app->screen = SCR_MAIN;
        renderer_set_bg_pattern(app->r, 0);
        return;
    }
    if (IsKeyPressed(KEY_G)) renderer_cycle_bg_pattern(app->r);

    const GameState *g = session_game(s);
    if (g && g->phase != PH_LOBBY) {
        app->screen = SCR_GAME;
        if (session_board(s)) renderer_apply_board_look(app->r, session_board(s));
        return;
    }

    int is_host = (session_mode(s) == SES_HOSTING);
    renderer_begin(app->r);
    int act = renderer_draw_lobby(app->r, g, is_host, app->lan_ip,
                                  session_host_port(s), app->room_code,
                                  session_ping_ms(s));
    renderer_end(app->r);

    if (act == 1 && is_host) {
        Action bot = { .type = ACT_ADD_BOT, .player = 0 };
        snprintf(bot.u.name, sizeof bot.u.name, "Bot %d", ++app->bot_seq);
        session_submit(s, &bot);
    } else if (act == 2 && is_host) {
        Action start = { .type = ACT_START, .player = 0 };
        session_submit(s, &start);
    } else if (act == 3) {
        close_session(app);
        app->screen = SCR_MAIN;
        renderer_set_bg_pattern(app->r, 0);
    }
}

static void step_game_screen(AppState *app)
{
    Session *s = app->s;
    Renderer *r = app->r;
    if (!s) { app->screen = SCR_MAIN; return; }

    session_tick(s, 0);
    if (app->conn_lost || app->s != s) {
        close_session(app);
        app->screen = SCR_MAIN;
        renderer_set_bg_pattern(r, 0);
        return;
    }
    const Board *board = session_board(s);
    if (!board) board = app->board;

    const GameState *g = session_game(s);
    uint16_t my_seat = session_seat(s);
    renderer_set_local_seat(r, my_seat);
    int alive = (g && my_seat < g->num_players && !g->players[my_seat].bankrupt);
    int menu_open = (app->draft.view != TRADE_VIEW_CLOSED);
    int game_over = (g && g->phase == PH_GAME_OVER);
    if (app->confirm_bankrupt && (game_over || !alive))
        app->confirm_bankrupt = 0;

    Action pending_act = { .player = my_seat };
    int have_act = 0;
    int deed_outside = 0;
    int ui_clicked = 0;
    int click_suppressed = 0;
    int leave_game = 0;

    // Click-outside dismissal, evaluated before this frame's buttons so the
    // click that opens a card is never also treated as an outside click.
    if (!game_over && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
        Vector2 mp = GetMousePosition();
        if (app->confirm_bankrupt) {
            if (!renderer_confirm_hit(r, mp.x, mp.y)) {
                app->confirm_bankrupt = 0;
                click_suppressed = 1;
            }
        } else if (menu_open) {
            if (!renderer_trade_hit(r, mp.x, mp.y)) {
                app->draft.view = TRADE_VIEW_CLOSED;
                menu_open = 0;
                click_suppressed = 1;
            }
        } else if (app->show_controls) {
            if (!renderer_controls_hit(r, mp.x, mp.y)) {
                app->show_controls = 0;
                click_suppressed = 1;
            }
        } else if (app->show_log) {
            if (!renderer_log_modal_hit(r, mp.x, mp.y) &&
                !renderer_log_box_hit(r, mp.x, mp.y)) {
                app->show_log = 0;
                click_suppressed = 1;
            }
        }
    }

    if (game_over) {
        if (IsKeyPressed(KEY_ESCAPE)) {
            close_session(app);
            app->screen = SCR_MAIN;
            renderer_set_bg_pattern(r, 0);
            return;
        }
    } else if (app->confirm_bankrupt) {
        if (IsKeyPressed(KEY_ESCAPE)) app->confirm_bankrupt = 0;
    } else if (menu_open) {
        if (IsKeyPressed(KEY_ESCAPE)) app->draft.view = TRADE_VIEW_CLOSED;
    } else if (app->show_log) {
        if (IsKeyPressed(KEY_ESCAPE)) app->show_log = 0;
    } else {
        if (IsKeyPressed(KEY_H)) app->show_controls = !app->show_controls;
        if (IsKeyPressed(KEY_C)) renderer_toggle_crt(r);
        if (IsKeyPressed(KEY_G)) renderer_cycle_bg_pattern(r);
        if (IsKeyPressed(KEY_ESCAPE)) {
            if (app->show_controls) app->show_controls = 0;
            else app->inspect_sq = -1;
        }
        // Trade menu opens any time during play; End Turn stays available
        // inside it so a trade never blocks finishing the turn.
        if (IsKeyPressed(KEY_T) && alive && g->phase != PH_LOBBY &&
            !app->show_controls) {
            app->draft = (RendererTradeDraft){ .view = TRADE_VIEW_LIST };
            menu_open = 1;
        }
    }

    if (!menu_open && !game_over && !app->show_controls && !app->confirm_bankrupt &&
        !app->show_log && !click_suppressed && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
        Vector2 mp = GetMousePosition();
        if (!renderer_deed_hit(r, mp.x, mp.y) && !renderer_log_box_hit(r, mp.x, mp.y)) {
            int sq = renderer_square_at(board, mp.x, mp.y);
            if (sq >= 0)
                app->inspect_sq = (sq == app->inspect_sq) ? -1 : sq;
            else if (app->inspect_sq >= 0)
                deed_outside = 1;
        }
    }

    uint16_t actor = resolve_actor(g);
    int can_roll = (g && actor == my_seat && g->phase == PH_ROLL);

    // Bankruptcy is allowed at any time, even outside your own turn.
    if (!menu_open && !game_over && !app->show_controls && !app->confirm_bankrupt &&
        !app->show_log && g && alive && !have_act && IsKeyPressed(KEY_K)) {
        app->confirm_bankrupt = 1;
    }

    if (!menu_open && !game_over && !app->show_controls && !app->confirm_bankrupt &&
        !app->show_log && g && alive && actor == my_seat) {
        if (IsKeyPressed(KEY_SPACE)) {
            switch (g->phase) {
            case PH_ROLL:     pending_act.type = ACT_ROLL;     have_act = 1; break;
            case PH_CARD:     pending_act.type = ACT_CARD_ACK; have_act = 1; break;
            case PH_BUY:      pending_act.type = ACT_BUY;      have_act = 1; break;
            case PH_END_TURN: pending_act.type = ACT_END_TURN; have_act = 1; break;
            case PH_AUCTION:  pending_act.type = ACT_PASS_BID; have_act = 1; break;
            default: break;
            }
        }
        if (IsKeyPressed(KEY_Y) && g->phase == PH_BUY) {
            pending_act.type = ACT_BUY; have_act = 1;
        }
        if (IsKeyPressed(KEY_N) && g->phase == PH_BUY) {
            if (!g->rules.auction_on_decline)
                renderer_trigger_dissolve(r, g->players[my_seat].pos);
            pending_act.type = ACT_DECLINE; have_act = 1;
        }
        if (g->phase == PH_AUCTION) {
            if (IsKeyPressed(KEY_B)) {
                pending_act.type = ACT_BID;
                pending_act.a = g->auction_bid + 10;
                have_act = 1;
            } else if (IsKeyPressed(KEY_V)) {
                pending_act.type = ACT_BID;
                pending_act.a = g->auction_bid + 50;
                have_act = 1;
            }
        } else if (app->inspect_sq >= 0) {
            if (IsKeyPressed(KEY_B)) { pending_act.type = ACT_BUILD; pending_act.a = app->inspect_sq; have_act = 1; }
            if (IsKeyPressed(KEY_S)) { pending_act.type = ACT_SELL_BUILDING; pending_act.a = app->inspect_sq; have_act = 1; }
            if (IsKeyPressed(KEY_M)) { pending_act.type = ACT_MORTGAGE; pending_act.a = app->inspect_sq; have_act = 1; }
            if (IsKeyPressed(KEY_U)) { pending_act.type = ACT_UNMORTGAGE; pending_act.a = app->inspect_sq; have_act = 1; }
        }
        if (IsKeyPressed(KEY_ENTER) && g->phase == PH_END_TURN) {
            pending_act.type = ACT_END_TURN; have_act = 1;
        }
        if (IsKeyPressed(KEY_J) && g->phase == PH_ROLL &&
            g->players[my_seat].in_jail) {
            pending_act.type = (g->players[my_seat].jail_cards > 0)
                             ? ACT_USE_JAIL_CARD : ACT_PAY_JAIL;
            have_act = 1;
        }
    }

    int tr_ms = -1, tl_ms = -1, br_ms = -1;
    session_timers(s, &tr_ms, &tl_ms, &br_ms);

    renderer_begin(r);
    if (g) {
        renderer_draw_board(r, g, board, app->inspect_sq);
        renderer_draw_players(r, g, my_seat);
        int log_blocked = menu_open || app->confirm_bankrupt || app->show_controls ||
                          app->show_log || game_over || click_suppressed ||
                          g->phase == PH_AUCTION;
        if (renderer_draw_event_log(r, g, my_seat, app->inspect_sq, !log_blocked)) {
            ui_clicked = 1;
            if (!menu_open && !app->confirm_bankrupt && !app->show_controls &&
                !click_suppressed && !game_over && g->phase != PH_AUCTION)
                app->show_log = 1;
        }
        renderer_draw_timers(r, tr_ms, tl_ms, br_ms);

        if (renderer_draw_dice(r, g, can_roll) && !have_act && !menu_open &&
            !app->confirm_bankrupt && !app->show_log && !click_suppressed) {
            pending_act.type = ACT_ROLL;
            have_act = 1;
        }

        renderer_draw_deed_overlay(r, g, board, my_seat, app->inspect_sq);

        int bar_btn = renderer_draw_action_bar(r, g, my_seat, app->inspect_sq);
        if (bar_btn) ui_clicked = 1;
        if (bar_btn && !have_act && !menu_open && !app->confirm_bankrupt &&
            !app->show_log && !click_suppressed) {
            switch (bar_btn) {
            case 10:
                if (alive) app->draft = (RendererTradeDraft){ .view = TRADE_VIEW_LIST };
                break;
            case 11:
                if (alive) app->confirm_bankrupt = 1;
                break;
            case 12: renderer_cycle_bg_pattern(r); break;
            case 13: pending_act.type = ACT_BUILD; pending_act.a = app->inspect_sq; have_act = 1; break;
            case 14: pending_act.type = ACT_SELL_BUILDING; pending_act.a = app->inspect_sq; have_act = 1; break;
            case 15: pending_act.type = ACT_MORTGAGE; pending_act.a = app->inspect_sq; have_act = 1; break;
            case 16: pending_act.type = ACT_UNMORTGAGE; pending_act.a = app->inspect_sq; have_act = 1; break;
            case 17: pending_act.type = ACT_DESTROY; pending_act.a = app->inspect_sq; have_act = 1; break;
            case 20: pending_act.type = ACT_BUY; have_act = 1; break;
            case 21:
                if (!g->rules.auction_on_decline)
                    renderer_trigger_dissolve(r, g->players[my_seat].pos);
                pending_act.type = ACT_DECLINE; have_act = 1;
                break;
            case 22: pending_act.type = ACT_END_TURN; have_act = 1; break;
            case 23: pending_act.type = ACT_PAY_JAIL; have_act = 1; break;
            case 24: pending_act.type = ACT_USE_JAIL_CARD; have_act = 1; break;
            case 25: pending_act.type = ACT_CARD_ACK; have_act = 1; break;
            case 26: pending_act.type = ACT_ROLL; have_act = 1; break;
            default: break;
            }
        }

        renderer_draw_prompt(r, g, my_seat);
        if (g->current == my_seat) renderer_draw_card_anim(r, g);
        renderer_draw_ping(r, session_ping_ms(s));

        // Drawn before the trade menu so it stays underneath it.
        int ctrl_btn = renderer_draw_controls_help(r, app->show_controls);
        if (ctrl_btn) ui_clicked = 1;
        if (ctrl_btn && app->draft.view == TRADE_VIEW_CLOSED &&
            !app->confirm_bankrupt && !app->show_log && !click_suppressed)
            app->show_controls = !app->show_controls;

        // Drawn after the HUD so the auction dim covers the whole background.
        int auct_btn = renderer_draw_auction(r, g, my_seat);
        if (auct_btn) ui_clicked = 1;
        if (auct_btn && !have_act && !menu_open && !app->confirm_bankrupt &&
            !app->show_log && !click_suppressed && actor == my_seat &&
            g->phase == PH_AUCTION) {
            if (auct_btn == 1) {
                pending_act.type = ACT_BID; pending_act.a = g->auction_bid + 10; have_act = 1;
            } else if (auct_btn == 2) {
                pending_act.type = ACT_BID; pending_act.a = g->auction_bid + 50; have_act = 1;
            } else if (auct_btn == 3) {
                pending_act.type = ACT_PASS_BID; have_act = 1;
            }
        }

        if (app->draft.view != TRADE_VIEW_CLOSED) {
            int tc = click_suppressed ? 0 :
                     renderer_draw_trade(r, g, my_seat, &app->draft);
            if (tc) ui_clicked = 1;
            switch (tc) {
            case 1:
                pending_act.type = ACT_TRADE_ACCEPT;
                pending_act.a = (int32_t)app->draft.detail_id;
                have_act = 1;
                break;
            case 3:
                pending_act.type = ACT_TRADE_REJECT;
                pending_act.a = (int32_t)app->draft.detail_id;
                have_act = 1;
                break;
            case 5: submit_trade_draft(app, my_seat); break;
            case 6: app->draft.view = TRADE_VIEW_CLOSED; break;
            case 7:
                pending_act.type = ACT_END_TURN;
                have_act = 1;
                app->draft.view = TRADE_VIEW_CLOSED;
                break;
            default: break;
            }
        }

        if (app->show_log) {
            int lc = click_suppressed ? 0 : renderer_draw_log_modal(r);
            if (lc) {
                ui_clicked = 1;
                app->show_log = 0;
            }
        }

        if (app->confirm_bankrupt) {
            int cc = renderer_draw_bankrupt_confirm(r);
            if (cc) ui_clicked = 1;
            if (click_suppressed) cc = 0;
            if (cc == 1) {
                pending_act.type = ACT_BANKRUPT;
                have_act = 1;
                app->confirm_bankrupt = 0;
            } else if (cc == 2) {
                app->confirm_bankrupt = 0;
            }
        }

        if (deed_outside && !ui_clicked && !have_act)
            app->inspect_sq = -1;

        if (renderer_draw_game_over(r, g)) leave_game = 1;
    }
    renderer_end(r);

    if (leave_game) {
        close_session(app);
        app->screen = SCR_MAIN;
        renderer_set_bg_pattern(r, 0);
        return;
    }

    if (have_act) session_submit(s, &pending_act);

    // Bots act on their turn (offline or host). Rolling and ending the turn
    // are paced with a random host-side delay so play feels human; the delay
    // never enters GameState, so replay stays deterministic.
    g = session_game(s);
    if (g && session_mode(s) != SES_CLIENT) {
        uint16_t bot_seat = resolve_actor(g);
        if (bot_seat != my_seat && bot_seat != SEAT_NONE && g->players[bot_seat].is_bot) {
            if (app->bot_pending &&
                (bot_seat != app->bot_wait_seat || g->seq != app->bot_wait_seq))
                app->bot_pending = 0;
            if (!app->bot_pending) {
                Action bot;
                if (bot_choose(g, bot_seat, &bot)) {
                    uint32_t delay_ms = 0;
                    if (bot.type == ACT_ROLL)
                        delay_ms = 500u + (app_rand(app) % 4u) * 500u;
                    else if (bot.type == ACT_END_TURN)
                        delay_ms = 1000u + app_rand(app) % 1001u;
                    if (delay_ms == 0) {
                        session_submit(s, &bot);
                    } else {
                        app->bot_pending = 1;
                        app->bot_pending_act = bot;
                        app->bot_wait_seat = bot_seat;
                        app->bot_wait_seq = g->seq;
                        app->bot_wait_until = GetTime() + (double)delay_ms / 1000.0;
                    }
                }
            } else if (GetTime() >= app->bot_wait_until) {
                app->bot_pending = 0;
                session_submit(s, &app->bot_pending_act);
            }
        } else {
            app->bot_pending = 0;
        }
    }
}

static void main_frame(void *arg)
{
    AppState *app = arg;
    switch (app->screen) {
    case SCR_MAIN:  step_main_screen(app); break;
    case SCR_LOBBY: step_lobby_screen(app); break;
    case SCR_GAME:  step_game_screen(app); break;
    }
}

// File scope: the Emscripten main loop outlives main() (simulate_infinite_loop
// unwinds its stack frame), so the whole app state must not be a local.
static AppState app = {
    .screen = SCR_MAIN,
    .inspect_sq = -1,
    .menu = {
        .mode = 0,
        .focus = 0,
        .name = "You",
        .port_str = "7777",
        .join_str = "127.0.0.1:7777",
        .bot_count = 2,
        .start_cash = 1500,
        .start_cash_text = "1500",
        .allow_mortgage = 1,
        .rent_in_jail = 1,
        .auction_on = 1,
        .vacation_pot = 0,
        .board_sel = 0,
        .board_count = 1,
        .max_players = 8,
        .max_players_text = "8",
    },
};

int main(int argc, char **argv)
{
    MonoStatus err;

    app.rng = (uint32_t)time(NULL) ^ 0x5A17C0DEu;
    if (!app.rng) app.rng = 1;

#if defined(PLATFORM_WEB)
    // The page is served by the game host itself: join it by default.
    app.menu.mode = 2;
    const char *ws_url = emscripten_run_script_string(
        "(location.protocol==='https:'?'wss://':'ws://')+location.host+'/ws'");
    snprintf(app.menu.join_str, sizeof app.menu.join_str, "%s",
             ws_url ? ws_url : "ws://localhost:7777/ws");
#endif

    int init_w = 1280, init_h = 720;
#if defined(PLATFORM_WEB)
    init_w = emscripten_run_script_int(
        "(()=>{const vw=Math.max(1,window.innerWidth),vh=Math.max(1,window.innerHeight),"
        "s=Math.min(vw,vh)<720?720/Math.min(vw,vh):1;return Math.round(vw*s);})()");
    init_h = emscripten_run_script_int(
        "(()=>{const vw=Math.max(1,window.innerWidth),vh=Math.max(1,window.innerHeight),"
        "s=Math.min(vw,vh)<720?720/Math.min(vw,vh):1;return Math.round(vh*s);})()");
#endif
    app.r = renderer_create(init_w, init_h, "Monopoly", &err);
    if (!app.r) { fprintf(stderr, "renderer: %s\n", mono_status_str(err)); return 1; }

    scan_boards(&app);
    app.board = board_classic();
    if (!app.board) { renderer_destroy(app.r); return 1; }
    renderer_apply_board_look(app.r, app.board);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--offline") == 0) {
            start_offline(&app);
        } else if (strcmp(argv[i], "--host") == 0) {
            if (i + 1 < argc && argv[i + 1][0] != '-')
                mono_str_copy(app.menu.port_str, sizeof app.menu.port_str, argv[++i]);
            app.menu.mode = 1;
            start_host(&app);
        } else if (strcmp(argv[i], "--join") == 0 && i + 1 < argc) {
            mono_str_copy(app.menu.join_str, sizeof app.menu.join_str, argv[++i]);
            app.menu.mode = 2;
            start_join(&app);
        } else if (strcmp(argv[i], "--vacation") == 0) {
            app.menu.vacation_pot = 1;
        }
    }

#if defined(PLATFORM_WEB)
    emscripten_set_main_loop_arg(main_frame, &app, 0, 1);
#else
    while (!renderer_should_close(app.r))
        main_frame(&app);
#endif

    close_session(&app);
    renderer_destroy(app.r);
    board_free(app.board);
    return 0;
}
