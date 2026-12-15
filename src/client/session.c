#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(PLATFORM_WEB)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "../common/mono.h"
#include "../game/snapshot.h"
#include "../server/proto.h"
#include "session.h"

static uint64_t now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

// --- connection bookkeeping (host side) --------------------------------------

typedef struct {
    uint32_t conn;
    uint16_t seat;       // SEAT_NONE until HELLO + join
    uint64_t token;      // reconnect token
} HostConn;

struct Session {
    SessionMode   mode;
    SessionState  state;
    GameState    *game;      // NULL on a client before the board arrives
    Board        *board;     // owned by the session on clients; referenced
                             // on host/offline (caller-supplied)
    int           owns_board;
    SessionHooks  hooks;
    uint16_t      seat;
    uint64_t      reconnect_token;   // client: token from WELCOME
    char          client_name[MONO_NAME_LEN];

    // host
    NetServer    *server;
    HostConn     *hconns;
    int           n_hconns, cap_hconns;
    char         *board_text;        // serialized board for joins
    int           board_text_len;
    uint64_t      next_token;
    uint64_t     *seat_tokens;       // per-seat reconnect tokens (0 = none)
    uint8_t      *turn_timeouts;     // per-seat missed-turn penalty count
    int           cap_seat_meta;

    // turn & auction timers (host/offline authoritative, client cached)
    int           timer_active;
    uint16_t      timer_turn_seat;
    uint64_t      turn_deadline_ms;
    int32_t       turn_limit_ms;
    int32_t       turn_paused_rem_ms;
    int           in_auction_timer;
    uint16_t      timer_bid_seat;
    int32_t       timer_bid_val;
    uint32_t      timer_seq;
    uint64_t      bid_deadline_ms;
    uint64_t      next_timer_bcast_ms;
    int32_t       net_turn_rem_ms;
    int32_t       net_turn_limit_ms;
    int32_t       net_bid_rem_ms;
    uint64_t      net_timer_rx_ms;

    // client
    NetClient    *client;
    Action        pending_action;    // outgoing action awaiting confirmation
    int           has_pending;
    uint32_t      ping_nonce;
    uint64_t      ping_sent_ms;
    uint64_t      next_ping_ms;
    int           ping_ms;
};

#define TURN_BASE_MS     90000
#define TURN_PENALTY_MS  30000
#define TURN_MIN_MS      15000
#define BID_TIMEOUT_MS   3000

// reconnect-token & timeout bookkeeping (host side)

#if !defined(PLATFORM_WEB)
static int ensure_seat_meta(Session *s, uint16_t seat)
{
    if (!s->game || seat >= s->game->num_players) return 0;
    if (seat < s->cap_seat_meta) return 1;
    int cap = s->game->cap_players ? s->game->cap_players : 8;
    while (cap <= (int)seat) cap *= 2;
    uint64_t *pt = realloc(s->seat_tokens, (size_t)cap * sizeof *pt);
    if (!pt) return 0;
    s->seat_tokens = pt;
    uint8_t *pm = realloc(s->turn_timeouts, (size_t)cap * sizeof *pm);
    if (!pm) return 0;
    s->turn_timeouts = pm;
    if (cap > s->cap_seat_meta) {
        memset(s->seat_tokens + s->cap_seat_meta, 0,
               (size_t)(cap - s->cap_seat_meta) * sizeof *pt);
        memset(s->turn_timeouts + s->cap_seat_meta, 0,
               (size_t)(cap - s->cap_seat_meta) * sizeof *pm);
    }
    s->cap_seat_meta = cap;
    return 1;
}

static uint64_t token_of_seat(const Session *s, uint16_t seat)
{
    if (!s->seat_tokens || !s->game || seat >= s->cap_seat_meta) return 0;
    return s->seat_tokens[seat];
}

static int set_seat_token(Session *s, uint16_t seat, uint64_t token)
{
    if (!ensure_seat_meta(s, seat)) return 0;
    s->seat_tokens[seat] = token;
    return 1;
}

static int seat_name_eq(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *a == *b;
}
#endif

// --- helpers ----------------------------------------------------------------

static void notify_conn(Session *s, SessionState st, const char *detail)
{
    s->state = st;
    if (s->hooks.on_conn_state)
        s->hooks.on_conn_state(s->hooks.ctx, st, detail);
}

static void emit_applied(Session *s, const Action *a)
{
    if (s->hooks.on_applied)
        s->hooks.on_applied(s->hooks.ctx, a, s->game->events, s->game->num_events);
}

#if !defined(PLATFORM_WEB)
static HostConn *hconn_find(Session *s, uint32_t conn)
{
    for (int i = 0; i < s->n_hconns; i++)
        if (s->hconns[i].conn == conn) return &s->hconns[i];
    return NULL;
}

static HostConn *hconn_add(Session *s, uint32_t conn)
{
    if (s->n_hconns == s->cap_hconns) {
        int cap = s->cap_hconns ? s->cap_hconns * 2 : 16;
        HostConn *p = realloc(s->hconns, (size_t)cap * sizeof *p);
        if (!p) return NULL;
        s->hconns = p;
        s->cap_hconns = cap;
    }
    HostConn *h = &s->hconns[s->n_hconns++];
    h->conn = conn;
    h->seat = SEAT_NONE;
    h->token = 0;
    return h;
}

static void hconn_remove(Session *s, uint32_t conn)
{
    for (int i = 0; i < s->n_hconns; i++)
        if (s->hconns[i].conn == conn) {
            s->hconns[i] = s->hconns[s->n_hconns - 1];
            s->n_hconns--;
            return;
        }
}

static void broadcast_action(Session *s, const Action *a)
{
    uint8_t buf[1024];
    size_t n = proto_build_applied(buf, sizeof buf, s->game->seq, a);
    if (!n) return;
    for (int i = 0; i < s->n_hconns; i++)
        net_server_send(s->server, s->hconns[i].conn, buf, n);
}
#endif

// --- host message handling ---------------------------------------------------

#if !defined(PLATFORM_WEB)
static void send_error(NetServer *srv, uint32_t conn, uint8_t code, const char *text)
{
    uint8_t buf[256];
    size_t n = proto_build_error(buf, sizeof buf, code, text);
    if (n) net_server_send(srv, conn, buf, n);
}

// host: give the client the welcome, the board, and (if playing) a snapshot
static void send_game_state(Session *s, uint32_t conn, uint16_t seat, uint64_t token)
{
    NetServer *srv = s->server;
    uint8_t wbuf[32];
    size_t wn = proto_build_welcome(wbuf, sizeof wbuf, seat, token, seat == 0);
    if (wn) net_server_send(srv, conn, wbuf, wn);

    if (s->board_text_len > 0) {
        uint8_t *bbuf = malloc((size_t)s->board_text_len + 8);
        if (bbuf) {
            size_t bn = proto_build_board(bbuf, (size_t)s->board_text_len + 8,
                                          s->board_text, (size_t)s->board_text_len);
            if (bn) net_server_send(srv, conn, bbuf, bn);
            free(bbuf);
        }
    }

    // always send the snapshot: a lobby client replays lobby actions (joins,
    // START) through the same engine and must hold a GameState from the start
    if (s->game) {
        size_t sz = snapshot_size(s->game);
        if (sz) {
            uint8_t *snap = malloc(sz);
            uint8_t *sbuf = malloc(sz + 8);
            if (snap && sbuf) {
                size_t written = 0;
                if (snapshot_write(s->game, snap, sz, &written) == MONO_OK &&
                    written == sz) {
                    size_t sn = proto_build_snapshot(sbuf, sz + 8, snap, written);
                    if (sn) net_server_send(srv, conn, sbuf, sn);
                }
            }
            free(snap);
            free(sbuf);
        }
    }
}

static void host_reclaim_seat(Session *s, uint32_t conn, uint16_t seat, uint64_t tok)
{
    // If an old socket is still attached to this seat (e.g. fast browser
    // reload before TCP FIN arrives), detach it before kicking so its close
    // callback cannot broadcast ACT_LEAVE afterwards.
    for (int i = 0; i < s->n_hconns; i++) {
        if (s->hconns[i].conn != conn && s->hconns[i].seat == seat) {
            uint32_t stale = s->hconns[i].conn;
            s->hconns[i].seat = SEAT_NONE;
            net_server_kick(s->server, stale);
            break;
        }
    }
    HostConn *h = hconn_find(s, conn);
    if (!h) return;
    h->seat = seat;
    h->token = tok;

    if (s->game && s->game->phase != PH_LOBBY) {
        Action ra = { .type = ACT_REJOIN, .player = seat };
        if (game_apply(s->game, &ra) == MONO_OK) {
            send_game_state(s, conn, seat, tok);
            uint8_t buf[256];
            size_t n = proto_build_applied(buf, sizeof buf, s->game->seq, &ra);
            if (n)
                for (int i = 0; i < s->n_hconns; i++)
                    if (s->hconns[i].conn != conn)
                        net_server_send(s->server, s->hconns[i].conn, buf, n);
            emit_applied(s, &ra);
            return;
        }
    }
    s->game->players[seat].connected = 1;
    send_game_state(s, conn, seat, tok);
}

static void host_on_message(void *ctx, uint32_t conn, const uint8_t *data, size_t len)
{
    Session *s = ctx;
    ProtoMsg m;
    if (!proto_parse(data, len, &m)) return;

    switch (m.type) {
    case MSG_HELLO: {
        uint16_t version;
        char name[MONO_NAME_LEN];
        uint64_t resume;
        if (proto_read_hello(&m, &version, name, &resume) != MONO_OK ||
            version != PROTO_VERSION) {
            send_error(s->server, conn, PERR_BAD_VERSION, "protocol version mismatch");
            return;
        }

        HostConn *h = hconn_find(s, conn);
        if (!h) return;
        if (getenv("MONO_TRACE")) {
            fprintf(stderr, "[host] HELLO name='%s' resume=%llu phase=%u p1_conn=%u p1_name='%s'\n",
                    name, (unsigned long long)resume, s->game ? s->game->phase : 99,
                    (s->game && s->game->num_players > 1) ? s->game->players[1].connected : 99,
                    (s->game && s->game->num_players > 1) ? s->game->players[1].name : "");
        }

        if (resume != 0 && s->game) {
            // reconnect: find a matching token (allows taking over stale socket too)
            for (uint16_t seat = 0; seat < s->game->num_players; seat++) {
                if (s->game->players[seat].used &&
                    token_of_seat(s, seat) == resume) {
                    host_reclaim_seat(s, conn, seat, resume);
                    return;
                }
            }
        }
        // reconnect fallback: if game already started, allow reclaiming an
        // offline seat with matching player name
        if (s->game && s->game->phase != PH_LOBBY && name[0]) {
            for (uint16_t seat = 1; seat < s->game->num_players; seat++) {
                if (s->game->players[seat].used && !s->game->players[seat].connected &&
                    seat_name_eq(s->game->players[seat].name, name)) {
                    uint64_t tok = token_of_seat(s, seat);
                    if (!tok) {
                        tok = ++s->next_token;
                        set_seat_token(s, seat, tok);
                    }
                    host_reclaim_seat(s, conn, seat, tok);
                    return;
                }
            }
        }

        // fresh join
        Action a = { .type = ACT_JOIN };
        mono_str_copy(a.u.name, sizeof a.u.name, name);
        uint16_t seat = s->game->num_players;
        MonoStatus st = game_apply(s->game, &a);
        if (st != MONO_OK) {
            if (s->game->phase == PH_LOBBY && st == MONO_EILLEGAL)
                send_error(s->server, conn, PERR_ILLEGAL, "name already taken");
            else
                send_error(s->server, conn, PERR_FULL, "game is full or started");
            return;
        }
        h->seat = seat;
        h->token = ++s->next_token;
        s->game->players[seat].connected = 1;
        set_seat_token(s, seat, h->token);
        // the snapshot already contains this join: broadcast it to everyone
        // EXCEPT the new connection
        send_game_state(s, conn, seat, h->token);
        {
            uint8_t buf[1024];
            size_t n = proto_build_applied(buf, sizeof buf, s->game->seq, &a);
            if (n)
                for (int i = 0; i < s->n_hconns; i++)
                    if (s->hconns[i].conn != conn)
                        net_server_send(s->server, s->hconns[i].conn, buf, n);
        }
        emit_applied(s, &a);
        return;
    }

    case MSG_ACTION: {
        HostConn *h = hconn_find(s, conn);
        if (!h || h->seat == SEAT_NONE) {
            send_error(s->server, conn, PERR_NOT_STARTED, "not joined");
            return;
        }
        Action a;
        if (proto_action_decode(m.body, m.body_len, &a, NULL) != MONO_OK) {
            send_error(s->server, conn, PERR_BAD_MESSAGE, "malformed action");
            return;
        }
        a.player = h->seat;       // never trust a client-stamped seat

        // guests cannot speak for others; the host's UI is seat 0
        MonoStatus st = game_check(s->game, &a);
        if (st != MONO_OK) {
            send_error(s->server, conn, PERR_ILLEGAL, mono_status_str(st));
            proto_action_free(&a);
            return;
        }
        st = game_apply(s->game, &a);
        if (st == MONO_OK) {
            broadcast_action(s, &a);
            emit_applied(s, &a);
        } else {
            send_error(s->server, conn, PERR_INTERNAL, mono_status_str(st));
        }
        proto_action_free(&a);
        return;
    }

    case MSG_RESYNC: {
        HostConn *h = hconn_find(s, conn);
        if (!h || h->seat == SEAT_NONE) return;
        send_game_state(s, conn, h->seat, h->token);
        return;
    }

    case MSG_PING: {
        uint32_t nonce;
        if (proto_read_u32(&m, &nonce) == MONO_OK) {
            uint8_t pong[8];
            size_t n = proto_build_pong(pong, sizeof pong, nonce);
            if (n) net_server_send(s->server, conn, pong, n);
        }
        return;
    }

    default:
        return;
    }
}

static void host_on_open(void *ctx, uint32_t conn)
{
    Session *s = ctx;
    hconn_add(s, conn);
}

static void host_on_close(void *ctx, uint32_t conn)
{
    Session *s = ctx;
    HostConn *h = hconn_find(s, conn);
    if (!h) return;
    if (h->seat != SEAT_NONE && s->game && s->game->phase != PH_LOBBY) {
        Action a = { .type = ACT_LEAVE, .player = h->seat };
        if (game_apply(s->game, &a) == MONO_OK) {
            broadcast_action(s, &a);
            emit_applied(s, &a);
        }
    }
    hconn_remove(s, conn);
}
#endif  // !PLATFORM_WEB

// --- client message handling --------------------------------------------------

static void client_on_message(void *ctx, const uint8_t *data, size_t len)
{
    Session *s = ctx;
    if (getenv("MONO_TRACE")) {
        fprintf(stderr, "[client] msg type=%u len=%zu\n", data ? data[0] : 0, len);
    }
    ProtoMsg m;
    if (!proto_parse(data, len, &m)) return;

    switch (m.type) {
    case MSG_WELCOME: {
        if (m.body_len < 11) return;
        s->seat = (uint16_t)(m.body[0] | (m.body[1] << 8));
        uint64_t tok = 0;
        for (int i = 0; i < 8; i++) tok |= (uint64_t)m.body[2 + i] << (8 * i);
        s->reconnect_token = tok;
        notify_conn(s, SS_JOINING, "welcomed");
        return;
    }

    case MSG_BOARD: {
        if (m.body_len < 4) return;
        size_t blen = (size_t)m.body[0] | ((size_t)m.body[1] << 8) |
                      ((size_t)m.body[2] << 16) | ((size_t)m.body[3] << 24);
        if (blen > m.body_len - 4) return;
        // copy: the wire body is binary, board_parse needs NUL-terminated text
        char *text = malloc(blen + 1);
        if (!text) return;
        memcpy(text, m.body + 4, blen);
        text[blen] = '\0';
        char err[160];
        Board *b = board_parse(text, err, sizeof err);
        free(text);
        if (!b) {
            notify_conn(s, SS_ERROR, err);
            return;
        }
        if (s->board && s->owns_board) board_free(s->board);
        s->board = b;
        s->owns_board = 1;
        return;
    }

    case MSG_SNAPSHOT: {
        if (!s->board) return;      // board must arrive first
        if (m.body_len < 4) return;
        size_t slen = (size_t)m.body[0] | ((size_t)m.body[1] << 8) |
                      ((size_t)m.body[2] << 16) | ((size_t)m.body[3] << 24);
        if (slen > m.body_len - 4) return;
        if (s->game) game_free(s->game);
        MonoStatus st;
        s->game = snapshot_read(s->board, m.body + 4, slen, &st);
        if (!s->game) {
            notify_conn(s, SS_ERROR, mono_status_str(st));
            return;
        }
        s->state = SS_ACTIVE;
        return;
    }

    case MSG_APPLIED: {
        uint32_t seq;
        Action a;
        if (proto_read_applied(&m, &seq, &a) != MONO_OK) return;
        if (s->has_pending && a.type == s->pending_action.type &&
            a.player == s->pending_action.player) {
            s->has_pending = 0;
        }
        MonoStatus st = game_apply(s->game, &a);
        if (st == MONO_OK) emit_applied(s, &a);
        proto_action_free(&a);
        if (st != MONO_OK) {
            // desync: request a resync
            uint8_t buf[2];
            size_t n = proto_build_resync(buf, sizeof buf);
            if (n) net_client_send(s->client, buf, n);
            return;
        }
        return;
    }

    case MSG_PONG: {
        uint32_t nonce;
        if (proto_read_u32(&m, &nonce) == MONO_OK &&
            nonce == s->ping_nonce && s->ping_sent_ms > 0) {
            uint64_t elapsed = now_ms() - s->ping_sent_ms;
            s->ping_ms = (int)elapsed;
        }
        return;
    }

    case MSG_TIMER: {
        int32_t tr, tl, br;
        if (proto_read_timer(&m, &tr, &tl, &br) == MONO_OK) {
            s->net_turn_rem_ms = tr;
            s->net_turn_limit_ms = tl;
            s->net_bid_rem_ms = br;
            s->net_timer_rx_ms = now_ms();
        }
        return;
    }

    case MSG_ERROR: {
        uint8_t code;
        char text[200];
        s->has_pending = 0;
        if (proto_read_error(&m, &code, text, sizeof text) == MONO_OK)
            notify_conn(s, SS_ERROR, text);
        return;
    }

    default:
        return;
    }
}

static void client_on_disconnect(void *ctx)
{
    Session *s = ctx;
    notify_conn(s, SS_LOST, "connection lost");
}

// --- lifecycle ----------------------------------------------------------------

static Session *session_new(SessionMode mode, SessionHooks *hooks, MonoStatus *err)
{
    Session *s = calloc(1, sizeof *s);
    if (!s) { if (err) *err = MONO_ENOMEM; return NULL; }
    s->mode = mode;
    s->state = SS_CONNECTING;
    s->ping_ms = -1;
    s->timer_turn_seat = SEAT_NONE;
    s->timer_bid_seat = SEAT_NONE;
    s->net_turn_rem_ms = -1;
    s->net_turn_limit_ms = -1;
    s->net_bid_rem_ms = -1;
    if (hooks) s->hooks = *hooks;
    return s;
}

Session *session_create_offline(Board *board, const GameRules *rules,
                                SessionHooks *hooks, MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (!board || !rules) {
        if (err) *err = MONO_EINVAL;
        return NULL;
    }
    Session *s = session_new(SES_OFFLINE, hooks, err);
    if (!s) return NULL;
    s->board = board;          // referenced, not owned
    s->owns_board = 0;
    MonoStatus st;
    s->game = game_new(board, rules, (uint32_t)time(NULL), &st);
    if (!s->game) {
        free(s);
        if (err) *err = st;
        return NULL;
    }
    s->seat = 0;
    s->state = SS_ACTIVE;
    return s;
}

Session *session_create_host(Board *board, const GameRules *rules,
                             const char *bind_addr, uint16_t port,
                             SessionHooks *hooks, MonoStatus *err)
{
#if defined(PLATFORM_WEB)
    (void)board; (void)rules; (void)bind_addr; (void)port; (void)hooks;
    if (err) *err = MONO_ENOTSUP;
    return NULL;
#else
    if (err) *err = MONO_OK;
    if (!board || !rules) {
        if (err) *err = MONO_EINVAL;
        return NULL;
    }
    Session *s = session_new(SES_HOSTING, hooks, err);
    if (!s) return NULL;
    s->board = board;
    s->owns_board = 0;
    MonoStatus st;
    s->game = game_new(board, rules, (uint32_t)(uintptr_t)board, &st);
    if (!s->game) { free(s); if (err) *err = st; return NULL; }
    s->seat = 0;
    s->state = SS_ACTIVE;

    ServerCallbacks cbs = {
        .on_open = host_on_open,
        .on_close = host_on_close,
        .on_message = host_on_message,
        .ctx = s,
    };
    s->server = net_server_create(bind_addr, port, &cbs, err);
    if (!s->server) { game_free(s->game); free(s); return NULL; }

    // serialize the board once for future joins
    s->board_text = malloc(1 << 16);
    if (s->board_text)
        s->board_text_len = board_write(board, s->board_text, 1 << 16);
    return s;
#endif
}

Session *session_create_client(const char *host_port, SessionHooks *hooks,
                               MonoStatus *err)
{
    Session *s = session_new(SES_CLIENT, hooks, err);
    if (!s) return NULL;

    ClientCallbacks cbs = {
        .on_message = client_on_message,
        .on_disconnect = client_on_disconnect,
        .ctx = s,
    };
    s->client = net_client_connect(host_port, &cbs, err);
    if (!s->client) { free(s); return NULL; }
    return s;
}

void session_destroy(Session *s)
{
    if (!s) return;
    if (s->client) net_client_destroy(s->client);
#if !defined(PLATFORM_WEB)
    if (s->server) net_server_destroy(s->server);
#endif
    if (s->game) game_free(s->game);
    if (s->board && s->owns_board) board_free(s->board);
    free(s->hconns);
    free(s->board_text);
    free(s->seat_tokens);
    free(s->turn_timeouts);
    free(s);
}

// --- submit / tick -------------------------------------------------------------

MonoStatus session_submit(Session *s, const Action *a)
{
    if (!s || !a) return MONO_EINVAL;

    if (s->mode == SES_CLIENT) {
        if (!s->client || net_client_state(s->client) != NC_CONNECTED)
            return MONO_EIO;
        uint8_t buf[1024];
        size_t used = 0;
        MonoStatus st = proto_action_encode(a, buf, sizeof buf, &used);
        if (st != MONO_OK) return st;
        // [MSG_ACTION][action bytes]
        uint8_t msg[1100];
        msg[0] = MSG_ACTION;
        memcpy(msg + 1, buf, used);
        st = net_client_send(s->client, msg, 1 + used);
        if (st != MONO_OK) return st;
        if (!s->has_pending) {
            s->pending_action = *a;    // shallow copy; lists are const refs
            s->has_pending = 1;
        }
        return MONO_OK;
    }

    // offline / host: validate and apply locally
    MonoStatus st = game_apply(s->game, a);
    if (st != MONO_OK) return st;
#if !defined(PLATFORM_WEB)
    if (s->mode == SES_HOSTING) broadcast_action(s, a);
#endif
    emit_applied(s, a);
    return MONO_OK;
}

#if !defined(PLATFORM_WEB)
static int32_t seat_turn_limit_ms(Session *s, uint16_t seat)
{
    uint8_t missed = 0;
    if (ensure_seat_meta(s, seat)) missed = s->turn_timeouts[seat];
    int32_t lim = TURN_BASE_MS - (int32_t)missed * TURN_PENALTY_MS;
    return lim < TURN_MIN_MS ? TURN_MIN_MS : lim;
}

static void broadcast_timers(Session *s, int turn_rem, int turn_lim, int bid_rem)
{
    if (s->mode != SES_HOSTING || !s->server) return;
    uint8_t buf[20];
    size_t n = proto_build_timer(buf, sizeof buf, turn_rem, turn_lim, bid_rem);
    if (!n) return;
    for (int i = 0; i < s->n_hconns; i++)
        if (s->hconns[i].seat != SEAT_NONE)
            net_server_send(s->server, s->hconns[i].conn, buf, n);
}

static void force_timeout_turn(Session *s, uint16_t seat)
{
    if (ensure_seat_meta(s, seat) && s->turn_timeouts[seat] < 250)
        s->turn_timeouts[seat]++;

    for (int step = 0; step < 8; step++) {
        const GameState *g = s->game;
        if (!g || g->phase == PH_GAME_OVER || g->phase == PH_AUCTION ||
            g->current != seat)
            break;
        Action act = { .player = seat };
        switch (g->phase) {
        case PH_ROLL:     act.type = ACT_ROLL;     break;
        case PH_BUY:      act.type = ACT_DECLINE;  break;
        case PH_CARD:     act.type = ACT_CARD_ACK; break;
        case PH_DEBT:
            if (!bot_choose(g, g->debtor, &act)) act.type = ACT_BANKRUPT;
            break;
        case PH_END_TURN: act.type = ACT_END_TURN; break;
        default: return;
        }
        if (session_submit(s, &act) != MONO_OK) break;
    }
}

static void update_host_timers(Session *s)
{
    const GameState *g = s->game;
    if (!g || g->phase == PH_LOBBY || g->phase == PH_GAME_OVER) {
        s->timer_active = 0;
        return;
    }
    uint64_t now = now_ms();

    if (!s->timer_active || g->current != s->timer_turn_seat) {
        s->timer_active = 1;
        s->timer_turn_seat = g->current;
        s->turn_limit_ms = seat_turn_limit_ms(s, g->current);
        s->turn_deadline_ms = now + (uint64_t)s->turn_limit_ms;
        s->in_auction_timer = 0;
    }

    if (g->phase == PH_AUCTION) {
        if (!s->in_auction_timer) {
            s->in_auction_timer = 1;
            s->turn_paused_rem_ms = (s->turn_deadline_ms > now)
                                  ? (int32_t)(s->turn_deadline_ms - now) : 5000;
            if (s->turn_paused_rem_ms < 5000) s->turn_paused_rem_ms = 5000;
            s->timer_bid_seat = g->auction_turn;
            s->timer_bid_val = g->auction_bid;
            s->timer_seq = g->seq;
            s->bid_deadline_ms = now + BID_TIMEOUT_MS;
        } else if (g->auction_turn != s->timer_bid_seat ||
                   g->auction_bid != s->timer_bid_val ||
                   g->seq != s->timer_seq) {
            s->timer_bid_seat = g->auction_turn;
            s->timer_bid_val = g->auction_bid;
            s->timer_seq = g->seq;
            s->bid_deadline_ms = now + BID_TIMEOUT_MS;
        }

        if (now >= s->bid_deadline_ms && g->auction_turn != SEAT_NONE &&
            g->auction_turn != g->auction_high) {
            Action pass = { .type = ACT_PASS_BID, .player = g->auction_turn };
            session_submit(s, &pass);
            g = s->game;
        }
    } else {
        if (s->in_auction_timer) {
            s->in_auction_timer = 0;
            s->turn_deadline_ms = now + (uint64_t)s->turn_paused_rem_ms;
        }
        if (g && g->phase != PH_GAME_OVER && now >= s->turn_deadline_ms) {
            force_timeout_turn(s, g->current);
            g = s->game;
            if (g && g->phase != PH_GAME_OVER) {
                s->timer_turn_seat = g->current;
                s->turn_limit_ms = seat_turn_limit_ms(s, g->current);
                s->turn_deadline_ms = now + (uint64_t)s->turn_limit_ms;
            }
        }
    }

#if !defined(PLATFORM_WEB)
    if (s->mode == SES_HOSTING && now >= s->next_timer_bcast_ms) {
        int tr = -1, tl = -1, br = -1;
        session_timers(s, &tr, &tl, &br);
        broadcast_timers(s, tr, tl, br);
        s->next_timer_bcast_ms = now + 400;
    }
#endif
}
#endif  // !PLATFORM_WEB

MonoStatus session_tick(Session *s, int timeout_ms)
{
    if (!s) return MONO_EINVAL;

#if !defined(PLATFORM_WEB)
    if (s->mode == SES_HOSTING) {
        net_server_poll(s->server, timeout_ms);
        update_host_timers(s);
        return MONO_OK;
    }
#else
    (void)timeout_ms;
#endif
    if (s->mode == SES_OFFLINE) {
        return MONO_OK;
    }
    if (s->mode == SES_CLIENT) {
        MonoStatus st = net_client_poll(s->client);
        if (s->state == SS_CONNECTING && net_client_state(s->client) == NC_CONNECTED) {
            // greet the host; the join action rides on the HELLO name
            uint8_t buf[64];
            size_t n = proto_build_hello(buf, sizeof buf, s->client_name,
                                         s->reconnect_token);
            if (n && net_client_send(s->client, buf, n) == MONO_OK)
                s->state = SS_HANDSHAKE;
        } else if (s->state == SS_ACTIVE && net_client_state(s->client) == NC_CONNECTED) {
            uint64_t now = now_ms();
            if (now >= s->next_ping_ms) {
                uint8_t buf[8];
                s->ping_nonce++;
                if (s->ping_nonce == 0) s->ping_nonce = 1;
                size_t n = proto_build_ping(buf, sizeof buf, s->ping_nonce);
                if (n && net_client_send(s->client, buf, n) == MONO_OK) {
                    s->ping_sent_ms = now;
                    s->next_ping_ms = now + 2000;
                }
            }
        }
        return st;
    }
    return MONO_OK;
}

// client-side join: remember the name; the HELLO goes out in session_tick
// as soon as the socket is connected. Reconnection passes the old token.
MonoStatus session_client_set_name(Session *s, const char *name)
{
    if (!s || s->mode != SES_CLIENT) return MONO_EINVAL;
    mono_str_copy(s->client_name, sizeof s->client_name, name);
    return MONO_OK;
}

MonoStatus session_client_set_resume_token(Session *s, uint64_t token)
{
    if (!s || s->mode != SES_CLIENT) return MONO_EINVAL;
    s->reconnect_token = token;
    return MONO_OK;
}

// --- queries --------------------------------------------------------------------

const GameState *session_game(const Session *s) { return s ? s->game : NULL; }
const Board     *session_board(const Session *s) { return s ? s->board : NULL; }
SessionMode      session_mode(const Session *s) { return s ? s->mode : SES_OFFLINE; }
SessionState     session_state(const Session *s) { return s ? s->state : SS_ERROR; }
uint16_t         session_seat(const Session *s) { return s ? s->seat : SEAT_NONE; }
uint64_t         session_reconnect_token(const Session *s) { return s ? s->reconnect_token : 0; }
int              session_ping_ms(const Session *s) { return s ? s->ping_ms : -1; }
uint16_t         session_host_port(const Session *s)
{
#if !defined(PLATFORM_WEB)
    return (s && s->mode == SES_HOSTING && s->server) ? net_server_port(s->server) : 0;
#else
    (void)s;
    return 0;
#endif
}

int session_host_lan_ip(char *out, size_t cap)
{
    if (!out || cap < 16) return 0;
    mono_str_copy(out, cap, "127.0.0.1");
#if !defined(PLATFORM_WEB)
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct sockaddr_in dst = { 0 };
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        inet_pton(AF_INET, "1.1.1.1", &dst.sin_addr);
        if (connect(fd, (struct sockaddr *)&dst, sizeof dst) == 0) {
            struct sockaddr_in local = { 0 };
            socklen_t len = sizeof local;
            if (getsockname(fd, (struct sockaddr *)&local, &len) == 0) {
                char buf[INET_ADDRSTRLEN];
                if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof buf))
                    mono_str_copy(out, cap, buf);
            }
        }
        close(fd);
    }
#endif
    return 1;
}

void session_timers(const Session *s, int *turn_rem_ms, int *turn_limit_ms,
                    int *bid_rem_ms)
{
    int tr = -1, tl = -1, br = -1;
    if (s && s->game && s->game->phase != PH_LOBBY && s->game->phase != PH_GAME_OVER) {
        uint64_t now = now_ms();
        if (s->mode == SES_CLIENT) {
            uint64_t dt = s->net_timer_rx_ms ? (now - s->net_timer_rx_ms) : 0;
            tl = s->net_turn_limit_ms;
            if (s->net_turn_rem_ms >= 0) {
                int v = s->net_turn_rem_ms - (int)dt;
                tr = v > 0 ? v : 0;
            }
            if (s->game->phase == PH_AUCTION && s->net_bid_rem_ms >= 0) {
                int v = s->net_bid_rem_ms - (int)dt;
                br = v > 0 ? v : 0;
            }
        } else if (s->timer_active) {
            tl = s->turn_limit_ms;
            if (s->game->phase == PH_AUCTION && s->in_auction_timer) {
                tr = s->turn_paused_rem_ms;
                br = (s->bid_deadline_ms > now) ? (int)(s->bid_deadline_ms - now) : 0;
            } else {
                tr = (s->turn_deadline_ms > now) ? (int)(s->turn_deadline_ms - now) : 0;
            }
        }
    }
    if (turn_rem_ms) *turn_rem_ms = tr;
    if (turn_limit_ms) *turn_limit_ms = tl;
    if (bid_rem_ms) *bid_rem_ms = br;
}

MonoStatus session_resync_client(Session *s, uint32_t conn)
{
#if !defined(PLATFORM_WEB)
    if (!s || s->mode != SES_HOSTING) return MONO_EINVAL;
    HostConn *h = hconn_find(s, conn);
    if (!h || h->seat == SEAT_NONE) return MONO_EINVAL;
    send_game_state(s, conn, h->seat, h->token);
    return MONO_OK;
#else
    (void)s; (void)conn;
    return MONO_ENOTSUP;
#endif
}
