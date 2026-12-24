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
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "raylib.h"

#include "common/mono.h"
#include "client/session.h"
#include "render/renderer.h"
#include "game/rules.h"
#include "server/proto.h"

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

    // dedicated-server room browser connection (main menu only)
    NetClient         *browser;
    int                browser_sent_list;
    int                browser_create_pending;
    int                browser_lost;
    char               browser_created_code[MONO_ROOM_LEN];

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
    if (app->r) renderer_cancel_predicted_roll(app->r);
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

static void start_join_raw(AppState *app, const char *raw_in);

// --- dedicated-server room browser client -----------------------------------

static void close_browser(AppState *app)
{
    if (!app) return;
    NetClient *c = app->browser;
    app->browser = NULL;
    app->browser_sent_list = 0;
    app->browser_create_pending = 0;
    app->browser_lost = 0;
    app->browser_created_code[0] = '\0';
    if (app->menu.browser_connected) app->menu.browser_connected = 0;
    if (c) net_client_destroy(c);
}

static void browser_on_message(void *ctx, const uint8_t *data, size_t len)
{
    AppState *app = ctx;
    if (!app) return;
    ProtoMsg m;
    if (!proto_parse(data, len, &m)) return;
    switch (m.type) {
    case MSG_ROOM_LIST: {
        RoomListEntry entries[PROTO_ROOM_LIST_MAX];
        int n = proto_read_room_list(&m, entries, PROTO_ROOM_LIST_MAX);
        if (n < 0) {
            snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                     "invalid room list from server");
            return;
        }
        app->menu.browser_count = n;
        memcpy(app->menu.browser_rooms, entries, (size_t)n * sizeof entries[0]);
        app->menu.browser_scroll = 0;
        if (n == 0) app->menu.browser_sel = -1;
        else if (app->menu.browser_sel < 0 || app->menu.browser_sel >= n)
            app->menu.browser_sel = 0;
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "%d public room%s", n, n == 1 ? "" : "s");
        return;
    }
    case MSG_ROOM_CREATED: {
        char code[MONO_ROOM_LEN];
        if (proto_read_room_created(&m, code, sizeof code) == MONO_OK) {
            mono_str_copy(app->browser_created_code,
                          sizeof app->browser_created_code, code);
            app->browser_create_pending = 0;
        }
        return;
    }
    case MSG_ERROR: {
        uint8_t code = 0;
        char text[200] = "server error";
        proto_read_error(&m, &code, text, sizeof text);
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg, "%s", text);
        app->browser_create_pending = 0;
        return;
    }
    default:
        return;
    }
}

static void browser_on_disconnect(void *ctx)
{
    AppState *app = ctx;
    if (app) app->browser_lost = 1;
}

static void browser_connect(AppState *app)
{
    close_browser(app);
    const char *addr = app->menu.browser_addr[0] ? app->menu.browser_addr
                                                 : "127.0.0.1:7777";
    ClientCallbacks cbs = {
        .on_message = browser_on_message,
        .on_disconnect = browser_on_disconnect,
        .ctx = app,
    };
    MonoStatus err;
    app->browser = net_client_connect(addr, &cbs, &err);
    if (!app->browser) {
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "connect failed: %s", mono_status_str(err));
        app->menu.browser_connected = 0;
        return;
    }
    app->menu.browser_connected = 0;
    app->browser_sent_list = 0;
    app->browser_create_pending = 0;
    snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
             "Connecting to %s...", addr);
}

static void browser_refresh(AppState *app)
{
    if (!app->browser || net_client_state(app->browser) != NC_CONNECTED) {
        browser_connect(app);
        return;
    }
    uint8_t req[4];
    size_t n = proto_build_room_list_req(req, sizeof req);
    if (n && net_client_send(app->browser, req, n) == MONO_OK) {
        app->menu.browser_connected = 1;
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "Refreshing public rooms...");
    }
}

static void build_room_join_target(const char *addr_in, const char *code,
                                   char *out, size_t cap)
{
    char addr[160];
    mono_str_copy(addr, sizeof addr,
                  addr_in && addr_in[0] ? addr_in : "127.0.0.1:7777");
    const char *p = addr;
    char scheme_buf[180];
    if (strncmp(p, "http://", 7) == 0) {
        snprintf(scheme_buf, sizeof scheme_buf, "ws://%s", p + 7);
        p = scheme_buf;
    } else if (strncmp(p, "https://", 8) == 0) {
        snprintf(scheme_buf, sizeof scheme_buf, "wss://%s", p + 8);
        p = scheme_buf;
    }
    if (strncmp(p, "ws://", 5) == 0 || strncmp(p, "wss://", 6) == 0) {
        if (strchr(p, '?'))
            snprintf(out, cap, "%s&room=%s", p, code);
        else
            snprintf(out, cap, "%s?room=%s", p, code);
    } else {
        size_t l = strlen(p);
        while (l > 0 && p[l - 1] == '/') l--;
        snprintf(out, cap, "%.*s/%s", (int)l, p, code);
    }
}

static void browser_join_room(AppState *app, const char *code)
{
    char target[300];
    build_room_join_target(app->menu.browser_addr, code, target, sizeof target);
    start_join_raw(app, target);
}

static void browser_create_room(AppState *app)
{
    if (app->browser_create_pending) return;
    if (!app->browser || net_client_state(app->browser) != NC_CONNECTED) {
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "connect to a server first");
        return;
    }
    RoomSettings rs;
    memset(&rs, 0, sizeof rs);
    mono_str_copy(rs.name, sizeof rs.name,
                  app->menu.room_name[0] ? app->menu.room_name : "Room");
    int cap = app->menu.max_players;
    if (cap < 2) cap = 2;
    if (cap > 4096) cap = 4096;
    rs.max_players = (uint16_t)cap;
    rs.is_private = app->menu.room_private ? 1 : 0;
    rs.start_cash = app->menu.start_cash;
    rs.allow_mortgage = app->menu.allow_mortgage ? 1 : 0;
    rs.rent_in_jail = app->menu.rent_in_jail ? 1 : 0;
    rs.auction_on_decline = app->menu.auction_on ? 1 : 0;
    rs.vacation_pot = app->menu.vacation_pot ? 1 : 0;

    char *board_text = NULL;
    size_t board_len = 0;
    if (app->menu.board_sel > 0 &&
        app->menu.board_sel - 1 < app->board_file_count) {
        board_text = LoadFileText(app->board_files[app->menu.board_sel - 1]);
        if (!board_text) {
            snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                     "cannot read selected board file");
            return;
        }
        board_len = strlen(board_text);
        if (board_len > PROTO_MAX_ROOM_BOARD) {
            UnloadFileText(board_text);
            snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                     "board file is too large for room creation");
            return;
        }
    }
    size_t cap_msg = board_len + 256;
    uint8_t *msg = malloc(cap_msg);
    if (!msg) {
        if (board_text) UnloadFileText(board_text);
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "out of memory");
        return;
    }
    size_t n = proto_build_room_create(msg, cap_msg, &rs, board_text, board_len);
    if (board_text) UnloadFileText(board_text);
    if (!n) {
        free(msg);
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "failed to encode room settings");
        return;
    }
    MonoStatus st = net_client_send(app->browser, msg, n);
    free(msg);
    if (st != MONO_OK) {
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "failed to send room request");
        return;
    }
    app->browser_create_pending = 1;
    snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
             "Creating room...");
}

static void browser_poll(AppState *app)
{
    if (app->menu.mode != 3) {
        if (app->browser) close_browser(app);
        return;
    }
    if (!app->browser) return;
    net_client_poll(app->browser);
    if (app->browser_lost) {
        close_browser(app);
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "Disconnected from server");
        return;
    }
    if (!app->browser) return;
    NetClientState st = net_client_state(app->browser);
    if (st == NC_CONNECTED && !app->browser_sent_list) {
        app->browser_sent_list = 1;
        app->menu.browser_connected = 1;
        uint8_t req[4];
        size_t n = proto_build_room_list_req(req, sizeof req);
        if (n && net_client_send(app->browser, req, n) == MONO_OK)
            snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                     "Loading public rooms...");
    } else if (st == NC_CLOSED || st == NC_FAILED) {
        close_browser(app);
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "Disconnected from server");
        return;
    }
    if (app->browser_created_code[0]) {
        char code[MONO_ROOM_LEN];
        mono_str_copy(code, sizeof code, app->browser_created_code);
        app->browser_created_code[0] = '\0';
        browser_join_room(app, code);
    }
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
    close_browser(app);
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
    close_browser(app);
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
    app->s = session_create_host(app->board, &rules, NULL, (uint16_t)p,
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

static void start_join_raw(AppState *app, const char *raw_in)
{
    close_session(app);
    uint64_t prev_tok = app->last_token;
    char prev_target[256];
    mono_str_copy(prev_target, sizeof prev_target, app->last_target);
    char target[256];
    if (!raw_in || !raw_in[0]) raw_in = "127.0.0.1:7777";
    char raw[256], room[MONO_ROOM_LEN];
    mono_split_room_target(raw_in, raw, sizeof raw, room, sizeof room);
    const char *rawp = raw;
    if (strncmp(rawp, "ws://", 5) == 0 || strncmp(rawp, "wss://", 6) == 0) {
        mono_str_copy(target, sizeof target, rawp);
    } else if (strncmp(rawp, "https://", 8) == 0) {
        char tmp[220];
        mono_str_copy(tmp, sizeof tmp, rawp + 8);
        char *sl = strchr(tmp, '/');
        if (sl) *sl = '\0';
        sl = strchr(tmp, '?');
        if (sl) *sl = '\0';
        snprintf(target, sizeof target, "wss://%s/ws", tmp);
    } else if (!mono_resolve_join_target(rawp, target, sizeof target)) {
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
    if (room[0]) session_client_set_room(app->s, room);
    char tok_key[320];
    if (room[0]) snprintf(tok_key, sizeof tok_key, "%s#%s", target, room);
    else mono_str_copy(tok_key, sizeof tok_key, target);
    uint64_t tok = (prev_tok != 0 && strcmp(prev_target, tok_key) == 0)
                 ? prev_tok : token_store_load(tok_key);
    if (tok != 0)
        session_client_set_resume_token(app->s, tok);
    app->last_token = tok;
    mono_str_copy(app->last_target, sizeof app->last_target, tok_key);
    app->menu.connecting = 1;
    snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
             "Connecting to %s...", target);
}

static void start_join(AppState *app)
{
    start_join_raw(app, app->menu.join_str[0] ? app->menu.join_str
                                              : "127.0.0.1:7777");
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
    if (app->menu.mode != 3 && app->browser) close_browser(app);

    if (app->s) {
        session_tick(app->s, 0);
        SessionState st = session_state(app->s);
        if (st == SS_ACTIVE && session_game(app->s)) {
            app->menu.connecting = 0;
            close_browser(app);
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

    browser_poll(app);
    renderer_begin(app->r);
    int act = renderer_draw_main_screen(app->r, &app->menu);
    if (act == MENU_ACT_LAUNCH) {
        if (app->menu.mode == 0) start_offline(app);
        else if (app->menu.mode == 1) start_host(app);
        else start_join(app);
    } else if (act == MENU_ACT_BROWSER_CONNECT) {
        browser_connect(app);
    } else if (act == MENU_ACT_BROWSER_DISCONNECT) {
        close_browser(app);
        snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                 "Disconnected from server");
    } else if (act == MENU_ACT_BROWSER_REFRESH) {
        browser_refresh(app);
    } else if (act == MENU_ACT_BROWSER_JOIN) {
        if (app->menu.browser_sel >= 0 &&
            app->menu.browser_sel < app->menu.browser_count) {
            const RoomListEntry *e =
                &app->menu.browser_rooms[app->menu.browser_sel];
            if (e->phase == PH_LOBBY)
                browser_join_room(app, e->code);
            else
                snprintf(app->menu.status_msg, sizeof app->menu.status_msg,
                         "room has already started");
        }
    } else if (act == MENU_ACT_BROWSER_SUBMIT_CREATE) {
        browser_create_room(app);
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

    int is_host = session_is_host(s);
    const char *room = session_room(s);
    const char *lobby_room = app->room_code[0] ? app->room_code : room;
    renderer_begin(app->r);
    int act = renderer_draw_lobby(app->r, g, is_host, app->lan_ip,
                                  session_host_port(s), lobby_room,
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
    if (session_mode(s) == SES_CLIENT && renderer_roll_predicted(r) &&
        !session_has_pending(s))
        renderer_cancel_predicted_roll(r);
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

        renderer_draw_prompt(r, g, my_seat);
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

    if (have_act) {
        MonoStatus ast = session_submit(s, &pending_act);
        if (ast == MONO_OK && pending_act.type == ACT_ROLL &&
            session_mode(s) == SES_CLIENT)
            renderer_predict_roll(r);
    }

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

#if !defined(PLATFORM_WEB)
// --- headless multi-room dedicated server -----------------------------------

typedef struct DedicatedRoom DedicatedRoom;

typedef struct {
    uint32_t        conn;
    DedicatedRoom  *room;   // NULL until the first HELLO picks a room
} DedRoute;

typedef struct {
    NetServer     *server;
    Board         *board;   // shared read-only board for every room
    GameRules      rules;
    DedicatedRoom *rooms;
    DedRoute      *routes;
    int            n_routes, cap_routes;
    uint32_t       rng;
    uint64_t       idle_ms;
} DedicatedServer;

struct DedicatedRoom {
    char           code[MONO_ROOM_LEN];
    RoomSettings   settings;
    int            is_public;
    Board         *board;
    int            owns_board;
    Session       *sess;
    int            conns;
    uint64_t       last_active_ms;
    int            bot_pending;
    uint16_t       bot_wait_seat;
    uint32_t       bot_wait_seq;
    uint64_t       bot_wait_until_ms;
    Action         bot_pending_act;
    DedicatedRoom *next;
};

#define DED_ROOM_IDLE_MS 300000u
#define DED_MAX_ROOMS    1024
#define DED_CODE_LEN     12

static uint64_t ded_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint32_t ded_rand(DedicatedServer *d)
{
    uint32_t x = d->rng ? d->rng : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    d->rng = x;
    return x;
}

static int ded_route_find(const DedicatedServer *d, uint32_t conn)
{
    for (int i = 0; i < d->n_routes; i++)
        if (d->routes[i].conn == conn) return i;
    return -1;
}

static int ded_route_add(DedicatedServer *d, uint32_t conn)
{
    if (d->n_routes == d->cap_routes) {
        int cap = d->cap_routes ? d->cap_routes * 2 : 32;
        DedRoute *p = realloc(d->routes, (size_t)cap * sizeof *p);
        if (!p) return 0;
        d->routes = p;
        d->cap_routes = cap;
    }
    d->routes[d->n_routes].conn = conn;
    d->routes[d->n_routes].room = NULL;
    d->n_routes++;
    return 1;
}

static void ded_route_remove(DedicatedServer *d, int idx)
{
    if (idx < 0 || idx >= d->n_routes) return;
    d->routes[idx] = d->routes[d->n_routes - 1];
    d->n_routes--;
}

static DedicatedRoom *ded_room_find(DedicatedServer *d, const char *code)
{
    for (DedicatedRoom *r = d->rooms; r; r = r->next)
        if (strcmp(r->code, code) == 0) return r;
    return NULL;
}

static void ded_sanitize_name(const char *in, char *out, size_t cap)
{
    if (!out || !cap) return;
    size_t o = 0;
    if (in) {
        while (*in == ' ' || *in == '\t') in++;
        for (; *in && o + 1 < cap; in++) {
            unsigned char c = (unsigned char)*in;
            if (c < 32 || c > 126) continue;
            out[o++] = (char)c;
        }
        while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\t')) o--;
    }
    out[o] = '\0';
    if (o == 0) mono_str_copy(out, cap, "Room");
}

static void ded_default_settings(const DedicatedServer *d, RoomSettings *rs)
{
    memset(rs, 0, sizeof *rs);
    mono_str_copy(rs->name, sizeof rs->name, "Private Room");
    rs->max_players = 8;
    rs->is_private = 1;
    rs->start_cash = d->rules.start_cash;
    rs->allow_mortgage = d->rules.allow_mortgage;
    rs->rent_in_jail = d->rules.rent_in_jail;
    rs->auction_on_decline = d->rules.auction_on_decline;
    rs->vacation_pot = d->rules.vacation_pot;
}

static void ded_gen_code(DedicatedServer *d, char out[MONO_ROOM_LEN])
{
    static const char alpha[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    out[0] = '\0';
    for (int tries = 0; tries < 128; tries++) {
        unsigned char rnd[DED_CODE_LEN];
        int ok = 0;
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            size_t got = 0;
            while (got < sizeof rnd) {
                ssize_t n = read(fd, rnd + got, sizeof rnd - got);
                if (n <= 0) break;
                got += (size_t)n;
            }
            close(fd);
            ok = (got == sizeof rnd);
        }
        if (!ok) {
            for (size_t i = 0; i < sizeof rnd; i++)
                rnd[i] = (unsigned char)ded_rand(d);
        }
        char code[MONO_ROOM_LEN];
        for (int i = 0; i < DED_CODE_LEN; i++)
            code[i] = alpha[rnd[i] & 31u];
        code[DED_CODE_LEN] = '\0';
        if (!ded_room_find(d, code)) {
            mono_str_copy(out, MONO_ROOM_LEN, code);
            return;
        }
    }
}

static void ded_send_error(DedicatedServer *d, uint32_t conn, uint8_t code,
                           const char *text)
{
    uint8_t buf[256];
    size_t n = proto_build_error(buf, sizeof buf, code, text);
    if (n) net_server_send(d->server, conn, buf, n);
}

static DedicatedRoom *ded_room_create(DedicatedServer *d, const char *code,
                                      const RoomSettings *rs,
                                      const char *board_text, size_t board_len,
                                      MonoStatus *out_err)
{
    if (out_err) *out_err = MONO_OK;
    int room_count = 0;
    for (DedicatedRoom *r = d->rooms; r; r = r->next) room_count++;
    if (room_count >= DED_MAX_ROOMS) {
        if (out_err) *out_err = MONO_ELIMIT;
        return NULL;
    }

    Board *board = d->board;
    int owns_board = 0;
    if (board_text && board_len > 0) {
        char *txt = malloc(board_len + 1);
        if (!txt) {
            if (out_err) *out_err = MONO_ENOMEM;
            return NULL;
        }
        memcpy(txt, board_text, board_len);
        txt[board_len] = '\0';
        char berr[160];
        Board *b = board_parse(txt, berr, sizeof berr);
        free(txt);
        if (!b) {
            if (out_err) *out_err = MONO_EPARSE;
            return NULL;
        }
        board = b;
        owns_board = 1;
    }

    RoomSettings clean = *rs;
    ded_sanitize_name(rs->name, clean.name, sizeof clean.name);
    if (clean.max_players < 2) clean.max_players = 2;
    if (clean.max_players > 4096) clean.max_players = 4096;
    if (clean.start_cash < 100) clean.start_cash = 100;
    if (clean.start_cash > 100000) clean.start_cash = 100000;
    clean.is_private = clean.is_private ? 1 : 0;
    clean.allow_mortgage = clean.allow_mortgage ? 1 : 0;
    clean.rent_in_jail = clean.rent_in_jail ? 1 : 0;
    clean.auction_on_decline = clean.auction_on_decline ? 1 : 0;
    clean.vacation_pot = clean.vacation_pot ? 1 : 0;

    GameRules rules = d->rules;
    rules.start_cash = clean.start_cash;
    rules.allow_mortgage = clean.allow_mortgage;
    rules.rent_in_jail = clean.rent_in_jail;
    rules.auction_on_decline = clean.auction_on_decline;
    rules.vacation_pot = clean.vacation_pot;

    SessionHooks hooks = { 0 };
    MonoStatus err;
    Session *sess = session_create_host_shared(board, &rules, d->server,
                                               &hooks, &err);
    if (!sess) {
        if (owns_board) board_free(board);
        if (out_err) *out_err = err;
        return NULL;
    }
    session_set_max_players(sess, clean.max_players);
    DedicatedRoom *room = calloc(1, sizeof *room);
    if (!room) {
        session_destroy(sess);
        if (owns_board) board_free(board);
        if (out_err) *out_err = MONO_ENOMEM;
        return NULL;
    }
    mono_str_copy(room->code, sizeof room->code, code);
    room->settings = clean;
    room->is_public = clean.is_private ? 0 : 1;
    room->board = board;
    room->owns_board = owns_board;
    room->sess = sess;
    room->last_active_ms = ded_now_ms();
    room->next = d->rooms;
    d->rooms = room;
    return room;
}

static void ded_send_room_list(DedicatedServer *d, uint32_t conn)
{
    RoomListEntry entries[PROTO_ROOM_LIST_MAX];
    int n = 0;
    for (DedicatedRoom *r = d->rooms;
         r && n < PROTO_ROOM_LIST_MAX; r = r->next) {
        if (!r->is_public) continue;
        if (r->conns <= 0) continue;
        const GameState *g = session_game(r->sess);
        if (!g) continue;
        RoomListEntry *e = &entries[n];
        memset(e, 0, sizeof *e);
        mono_str_copy(e->code, sizeof e->code, r->code);
        mono_str_copy(e->name, sizeof e->name, r->settings.name);
        char bname[BOARD_NAME_LEN];
        if (r->board && r->board->name[0])
            ded_sanitize_name(r->board->name, bname, sizeof bname);
        else
            mono_str_copy(bname, sizeof bname, "Classic");
        mono_str_copy(e->board, sizeof e->board, bname);
        e->players = g->num_players;
        e->max_players = r->settings.max_players;
        e->phase = g->phase;
        e->allow_mortgage = r->settings.allow_mortgage;
        e->rent_in_jail = r->settings.rent_in_jail;
        e->auction_on_decline = r->settings.auction_on_decline;
        e->vacation_pot = r->settings.vacation_pot;
        e->start_cash = r->settings.start_cash;
        n++;
    }
    uint8_t buf[16384];
    size_t len = proto_build_room_list(buf, sizeof buf, entries, n);
    if (len) net_server_send(d->server, conn, buf, len);
    else ded_send_error(d, conn, PERR_INTERNAL, "room list too large");
}

static void ded_handle_room_create(DedicatedServer *d, uint32_t conn,
                                   const ProtoMsg *m)
{
    RoomSettings rs;
    char *board_text = NULL;
    size_t board_len = 0;
    MonoStatus st = proto_read_room_create(m, &rs, &board_text, &board_len);
    if (st != MONO_OK) {
        free(board_text);
        ded_send_error(d, conn, PERR_BAD_MESSAGE, "malformed room settings");
        return;
    }
    char code[MONO_ROOM_LEN];
    ded_gen_code(d, code);
    if (!code[0]) {
        free(board_text);
        ded_send_error(d, conn, PERR_FULL, "server room limit reached");
        return;
    }
    MonoStatus err = MONO_OK;
    DedicatedRoom *room = ded_room_create(d, code, &rs, board_text, board_len,
                                          &err);
    free(board_text);
    if (!room) {
        if (err == MONO_ELIMIT)
            ded_send_error(d, conn, PERR_FULL, "server room limit reached");
        else if (err == MONO_EPARSE || err == MONO_EBOARD)
            ded_send_error(d, conn, PERR_ILLEGAL, "invalid board");
        else
            ded_send_error(d, conn, PERR_INTERNAL, "cannot create room");
        return;
    }
    uint8_t out[64];
    size_t n = proto_build_room_created(out, sizeof out, room->code);
    if (n) net_server_send(d->server, conn, out, n);
}

static void ded_on_open(void *ctx, uint32_t conn)
{
    DedicatedServer *d = ctx;
    if (!ded_route_add(d, conn)) net_server_kick(d->server, conn);
}

static void ded_on_close(void *ctx, uint32_t conn)
{
    DedicatedServer *d = ctx;
    int idx = ded_route_find(d, conn);
    if (idx < 0) return;
    DedicatedRoom *room = d->routes[idx].room;
    if (room) {
        if (room->conns > 0) room->conns--;
        room->last_active_ms = ded_now_ms();
        session_host_conn_close(room->sess, conn);
    }
    ded_route_remove(d, idx);
}

static void ded_on_message(void *ctx, uint32_t conn, const uint8_t *data,
                           size_t len)
{
    DedicatedServer *d = ctx;
    int idx = ded_route_find(d, conn);
    if (idx < 0) return;
    DedicatedRoom *room = d->routes[idx].room;
    if (!room) {
        ProtoMsg m;
        if (!proto_parse(data, len, &m)) {
            net_server_kick(d->server, conn);
            return;
        }
        if (m.type == MSG_ROOM_LIST) {
            ded_send_room_list(d, conn);
            return;
        }
        if (m.type == MSG_ROOM_CREATE) {
            ded_handle_room_create(d, conn, &m);
            return;
        }
        if (m.type != MSG_HELLO) {
            net_server_kick(d->server, conn);
            return;
        }
        char rbuf[MONO_ROOM_LEN] = "";
        {
            uint16_t ver;
            char name[MONO_NAME_LEN];
            uint64_t tok;
            if (proto_read_hello(&m, &ver, name, &tok,
                                 rbuf, sizeof rbuf) != MONO_OK)
                rbuf[0] = '\0';
        }
        char code[MONO_ROOM_LEN];
        mono_normalize_room(rbuf, code, sizeof code);
        if (!code[0]) mono_str_copy(code, sizeof code, "MAIN");
        room = ded_room_find(d, code);
        if (!room) {
            RoomSettings rs;
            ded_default_settings(d, &rs);
            MonoStatus err = MONO_OK;
            room = ded_room_create(d, code, &rs, NULL, 0, &err);
        }
        if (!room) { net_server_kick(d->server, conn); return; }
        d->routes[idx].room = room;
        room->conns++;
        room->last_active_ms = ded_now_ms();
        session_host_conn_open(room->sess, conn);
    } else {
        room->last_active_ms = ded_now_ms();
    }
    session_host_conn_message(room->sess, conn, data, len);
}

static void ded_drive_bots(DedicatedServer *d, DedicatedRoom *room, uint64_t now)
{
    Session *s = room->sess;
    const GameState *g = session_game(s);
    if (!g) return;
    uint16_t actor = resolve_actor(g);
    if (actor == SEAT_NONE || actor >= g->num_players ||
        !g->players[actor].is_bot) {
        room->bot_pending = 0;
        return;
    }
    if (room->bot_pending &&
        (actor != room->bot_wait_seat || g->seq != room->bot_wait_seq))
        room->bot_pending = 0;
    if (!room->bot_pending) {
        Action bot;
        if (bot_choose(g, actor, &bot)) {
            uint64_t delay = 0;
            if (bot.type == ACT_ROLL)
                delay = 500u + (ded_rand(d) % 4u) * 500u;
            else if (bot.type == ACT_END_TURN)
                delay = 1000u + ded_rand(d) % 1001u;
            if (delay == 0) {
                session_submit(s, &bot);
            } else {
                room->bot_pending = 1;
                room->bot_pending_act = bot;
                room->bot_wait_seat = actor;
                room->bot_wait_seq = g->seq;
                room->bot_wait_until_ms = now + delay;
            }
        }
    } else if (now >= room->bot_wait_until_ms) {
        room->bot_pending = 0;
        session_submit(s, &room->bot_pending_act);
    }
}

static void ded_cleanup_rooms(DedicatedServer *d, uint64_t now)
{
    DedicatedRoom **pp = &d->rooms;
    while (*pp) {
        DedicatedRoom *r = *pp;
        if (r->conns == 0 && now > r->last_active_ms &&
            now - r->last_active_ms > d->idle_ms) {
            *pp = r->next;
            session_destroy(r->sess);
            if (r->owns_board && r->board) board_free(r->board);
            free(r);
        } else {
            pp = &r->next;
        }
    }
}

static int run_dedicated_server(const char *bind_addr, uint16_t port)
{
    DedicatedServer d;
    memset(&d, 0, sizeof d);
    d.rules = game_rules_default();
    d.board = board_classic();
    if (!d.board) {
        fprintf(stderr, "dedicated: failed to create classic board\n");
        return 1;
    }
    d.rng = (uint32_t)time(NULL) ^ 0x5A17C0DEu;
    if (!d.rng) d.rng = 1;
    d.idle_ms = DED_ROOM_IDLE_MS;
    const char *idle_env = getenv("SLOPOLY_ROOM_IDLE_MS");
    if (idle_env && idle_env[0]) {
        char *end = NULL;
        long v = strtol(idle_env, &end, 10);
        if (end && *end == '\0' && v >= 0) d.idle_ms = (uint64_t)v;
    }

    ServerCallbacks cbs = {
        .on_open = ded_on_open,
        .on_close = ded_on_close,
        .on_message = ded_on_message,
        .ctx = &d,
    };
    MonoStatus err;
    d.server = net_server_create(bind_addr, port, &cbs, &err);
    if (!d.server) {
        fprintf(stderr, "dedicated: listen failed: %s\n", mono_status_str(err));
        board_free(d.board);
        return 1;
    }
    printf("slopoly dedicated server listening on %s:%u (backend %s)\n",
           bind_addr ? bind_addr : "::", (unsigned)net_server_port(d.server),
           net_server_backend(d.server));
    fflush(stdout);

    for (;;) {
        int n = net_server_poll(d.server, 50);
        if (n < 0) break;
        uint64_t now = ded_now_ms();
        for (DedicatedRoom *r = d.rooms; r; r = r->next) {
            session_tick(r->sess, 0);
            ded_drive_bots(&d, r, now);
        }
        ded_cleanup_rooms(&d, now);
    }

    net_server_destroy(d.server);
    while (d.rooms) {
        DedicatedRoom *r = d.rooms;
        d.rooms = r->next;
        session_destroy(r->sess);
        if (r->owns_board && r->board) board_free(r->board);
        free(r);
    }
    free(d.routes);
    board_free(d.board);
    return 0;
}
#endif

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
        .browser_view = 0,
        .browser_addr = "127.0.0.1:7777",
        .room_name = "Room",
        .room_private = 0,
        .browser_sel = -1,
    },
};

static int cli_is_help(const char *arg)
{
    return strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0;
}

static int cli_is_topic(const char *arg)
{
    return strcmp(arg, "--offline") == 0 || strcmp(arg, "--host") == 0 ||
           strcmp(arg, "--join") == 0 || strcmp(arg, "--vacation") == 0 ||
           strcmp(arg, "--server") == 0 || strcmp(arg, "--port") == 0 ||
           strcmp(arg, "--bind") == 0;
}

static void cli_print_general_help(void)
{
    puts(
        "Monopoly (slopoly) - C99/raylib multiplayer Monopoly\n"
        "\n"
        "Usage:\n"
        "  mono [OPTIONS]                          Launch the graphical main menu\n"
        "  mono --offline [--vacation]             Start an offline game with bots\n"
        "  mono --host [PORT] [--vacation]         Start a graphical host lobby\n"
        "  mono --join <TARGET>                    Join a host or dedicated room\n"
        "  mono --server [PORT] [--port N] [--bind ADDR]\n"
        "                                          Run the headless multi-room server\n"
        "  mono --help | -h                        Show this help\n"
        "  mono <FLAG> --help                      Show detailed help for a flag\n"
        "\n"
        "Flags and options:\n"
        "  -h, --help          Show general help, or detailed help for another flag\n"
        "  --offline           Start a local offline game with bots\n"
        "  --host [PORT]       Start a graphical host lobby (default port 7777)\n"
        "  --join <TARGET>     Join via room code, host:port, ws:// URL, or link\n"
        "  --vacation          Enable the Free Parking vacation pot (offline/host)\n"
        "  --server [PORT]     Run headless multi-room dedicated server (default 7777)\n"
        "  --port <PORT>       Port for --server (0 = ephemeral, default 7777)\n"
        "  --bind <ADDR>       Bind address for --server (IPv4/IPv6, default dual-stack)\n"
        "\n"
        "Detailed help:\n"
        "  mono --server --help    Dedicated server and supported options\n"
        "  mono --host --help      Host lobby and supported options\n"
        "  mono --join --help      Join target formats\n"
        "  mono --offline --help   Offline mode details\n"
        "  mono --vacation --help  Vacation pot house rule\n"
        "  mono --port --help      --port details\n"
        "  mono --bind --help      --bind details\n");
}

static void cli_print_topic_help(const char *topic)
{
    if (strcmp(topic, "--server") == 0) {
        puts(
            "--server [PORT]\n"
            "  Run the headless multi-room dedicated server without opening a window.\n"
            "  Hosts many simultaneous public/private rooms, supports per-room rules,\n"
            "  max players, and custom boards, and serves the web client on the same\n"
            "  port over TCP, WebSocket, and HTTP.\n"
            "\n"
            "Arguments:\n"
            "  [PORT]             Optional listen port (default 7777; 0 = ephemeral).\n"
            "\n"
            "Supported options:\n"
            "  --port <PORT>      Set the listen port (overrides positional PORT).\n"
            "  --bind <ADDR>      Bind address: IPv4 literal, IPv6 literal, or\n"
            "                     bracketed IPv6, e.g. 127.0.0.1, ::1, [::1].\n"
            "                     Default is dual-stack :: when available.\n"
            "  --help, -h         Show this help and exit.\n"
            "\n"
            "Examples:\n"
            "  mono --server\n"
            "  mono --server 7777 --bind ::1\n"
            "  mono --server --port 8080 --bind 0.0.0.0\n");
    } else if (strcmp(topic, "--host") == 0) {
        puts(
            "--host [PORT]\n"
            "  Start the graphical host lobby and listen for TCP + WebSocket clients.\n"
            "  The browser client is served on the same port (dual-stack IPv4/IPv6).\n"
            "\n"
            "Arguments:\n"
            "  [PORT]             Optional listen port (default 7777; 0 = ephemeral).\n"
            "\n"
            "Supported options:\n"
            "  --vacation         Enable the Free Parking vacation pot house rule.\n"
            "  --help, -h         Show this help and exit.\n"
            "\n"
            "Examples:\n"
            "  mono --host\n"
            "  mono --host 7777 --vacation\n");
    } else if (strcmp(topic, "--join") == 0) {
        puts(
            "--join <TARGET>\n"
            "  Connect to a host or dedicated-server room.\n"
            "\n"
            "Supported <TARGET> formats:\n"
            "  XXXXX-XXXXX        Room code (IPv4:port encoding)\n"
            "  host:port          Hostname/IPv4 and port\n"
            "  [ipv6]:port        IPv6 literal and port\n"
            "  host:port/ROOM     Direct dedicated-server room code\n"
            "  ws://host:port/ws?room=CODE\n"
            "                     WebSocket URL with optional room query\n"
            "  https://.../?join=...\n"
            "                     Join link\n"
            "\n"
            "Supported options:\n"
            "  --help, -h         Show this help and exit.\n"
            "\n"
            "Examples:\n"
            "  mono --join 127.0.0.1:7777\n"
            "  mono --join [::1]:7777\n"
            "  mono --join 127.0.0.1:7777/ROOMCODE\n");
    } else if (strcmp(topic, "--offline") == 0) {
        puts(
            "--offline\n"
            "  Start a local offline game immediately with bots and no networking.\n"
            "\n"
            "Supported options:\n"
            "  --vacation         Enable the Free Parking vacation pot house rule.\n"
            "  --help, -h         Show this help and exit.\n"
            "\n"
            "Examples:\n"
            "  mono --offline\n"
            "  mono --offline --vacation\n");
    } else if (strcmp(topic, "--vacation") == 0) {
        puts(
            "--vacation\n"
            "  Enable the Free Parking vacation pot house rule: taxes and fees\n"
            "  accumulate and are collected by the next player to land on Free Parking.\n"
            "\n"
            "Supported with:\n"
            "  --offline          Offline game\n"
            "  --host             Hosted game\n"
            "  (For --join the host's house rules apply.)\n"
            "\n"
            "Examples:\n"
            "  mono --offline --vacation\n"
            "  mono --host 7777 --vacation\n");
    } else if (strcmp(topic, "--port") == 0) {
        puts(
            "--port <PORT>\n"
            "  Set the listen port for --server. Range: 0..65535; 0 chooses an\n"
            "  ephemeral port. Default: 7777.\n"
            "\n"
            "Used with:\n"
            "  --server           Dedicated server mode (has no effect otherwise)\n"
            "\n"
            "Supported companion options:\n"
            "  --bind <ADDR>      Bind address for --server\n"
            "  --help, -h         Show this help and exit.\n"
            "\n"
            "Examples:\n"
            "  mono --server --port 8080\n"
            "  mono --server --port 8080 --bind 127.0.0.1\n");
    } else if (strcmp(topic, "--bind") == 0) {
        puts(
            "--bind <ADDR>\n"
            "  Bind address for --server. Accepts IPv4 literals, IPv6 literals,\n"
            "  and bracketed IPv6 literals (e.g. 127.0.0.1, 0.0.0.0, ::1, [::1]).\n"
            "  Default: dual-stack :: when available, otherwise IPv4 any.\n"
            "\n"
            "Used with:\n"
            "  --server           Dedicated server mode (has no effect otherwise)\n"
            "\n"
            "Supported companion options:\n"
            "  --port <PORT>      Listen port for --server\n"
            "  --help, -h         Show this help and exit.\n"
            "\n"
            "Examples:\n"
            "  mono --server 7777 --bind ::1\n"
            "  mono --server --port 8080 --bind [::1]\n");
    } else {
        puts(
            "-h, --help\n"
            "  Print general CLI help and exit.\n"
            "  Combine with another flag/option for detailed help:\n"
            "    mono --server --help\n"
            "    mono --host --help\n"
            "    mono --join --help\n"
            "    mono --offline --help\n"
            "    mono --vacation --help\n"
            "    mono --port --help\n"
            "    mono --bind --help\n");
    }
}

static int cli_handle_help(int argc, char **argv)
{
    int want = 0;
    for (int i = 1; i < argc; i++)
        if (cli_is_help(argv[i])) { want = 1; break; }
    if (!want) return 0;
    const char *topic = NULL;
    for (int i = 1; i < argc; i++) {
        if (cli_is_help(argv[i])) continue;
        if (cli_is_topic(argv[i])) { topic = argv[i]; break; }
    }
    if (topic) cli_print_topic_help(topic);
    else cli_print_general_help();
    return 1;
}

int main(int argc, char **argv)
{
    MonoStatus err;

    if (cli_handle_help(argc, argv)) return 0;

    app.rng = (uint32_t)time(NULL) ^ 0x5A17C0DEu;
    if (!app.rng) app.rng = 1;

#if !defined(PLATFORM_WEB)
    int server_mode = 0;
    const char *server_bind = NULL;
    uint16_t server_port = 7777;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--server") == 0) {
            server_mode = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                char *end = NULL;
                long p = strtol(argv[i + 1], &end, 10);
                if (end && *end == '\0' && p >= 0 && p <= 65535) {
                    server_port = (uint16_t)p;
                    i++;
                }
            }
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            char *end = NULL;
            long p = strtol(argv[++i], &end, 10);
            if (end && *end == '\0' && p >= 0 && p <= 65535)
                server_port = (uint16_t)p;
        } else if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            server_bind = argv[++i];
        }
    }
    if (server_mode) return run_dedicated_server(server_bind, server_port);
#endif

#if defined(PLATFORM_WEB)
    // The page is served by the game host itself: join it by default.
    app.menu.mode = 2;
    const char *ws_base = emscripten_run_script_string(
        "(location.protocol==='https:'?'wss://':'ws://')+location.host+'/ws'");
    const char *ws_url = emscripten_run_script_string(
        "(location.protocol==='https:'?'wss://':'ws://')+location.host+'/ws'+"
        "(location.search&&location.search.indexOf('room=')>=0?location.search:'')");
    snprintf(app.menu.join_str, sizeof app.menu.join_str, "%s",
             ws_url ? ws_url : "ws://localhost:7777/ws");
    if (ws_base && ws_base[0])
        mono_str_copy(app.menu.browser_addr, sizeof app.menu.browser_addr, ws_base);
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

    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--vacation") == 0) app.menu.vacation_pot = 1;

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

    close_browser(&app);
    close_session(&app);
    renderer_destroy(app.r);
    board_free(app.board);
    return 0;
}
