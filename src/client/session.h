#ifndef MONO_SESSION_H
#define MONO_SESSION_H

// Game session: binds a rules GameState to the networking layer.
//
// HOST side  : owns the NetServer, validates actions from connections,
//              broadcasts accepted actions, sends board+snapshot on join.
// CLIENT side: owns a NetClient, replays host-broadcast actions, can predict
//              its own action and roll it back if the host disagrees.
//
// A hotseat/offline session has no networking at all: the same Session type
// just applies local actions directly.

#include <stdint.h>
#include <stddef.h>
#include "../common/mono.h"
#include "../game/rules.h"
#include "../game/board.h"
#include "../server/server.h"
#include "../client/client.h"

typedef enum {
    SES_OFFLINE,     // local hotseat; actions apply directly
    SES_HOSTING,     // NetServer attached; authoritative
    SES_CLIENT,      // NetClient attached; replay + predict
} SessionMode;

typedef enum {
    // session-level states (game phase lives in the GameState)
    SS_CONNECTING, SS_HANDSHAKE, SS_JOINING, SS_ACTIVE, SS_LOST, SS_ERROR
} SessionState;

typedef struct Session Session;

typedef struct {
    // A seat's status changed (join/leave/bankrupt). Optional; the UI can
    // instead diff the GameState after each on_applied.
    void (*on_applied)(void *ctx, const Action *a, const Event *events, int n);
    void (*on_conn_state)(void *ctx, SessionState st, const char *detail);
    void *ctx;
} SessionHooks;

// --- lifecycle --------------------------------------------------------------

Session *session_create_offline(Board *board, const GameRules *rules,
                                SessionHooks *hooks, MonoStatus *err);
Session *session_create_host(Board *board, const GameRules *rules,
                             const char *bind_addr, uint16_t port,
                             SessionHooks *hooks, MonoStatus *err);
// Dedicated-server variant: attaches the host session to an existing
// NetServer owned by the caller. The server's callbacks are routed to this
// session through session_host_conn_*().
Session *session_create_host_shared(Board *board, const GameRules *rules,
                                    NetServer *server, SessionHooks *hooks,
                                    MonoStatus *err);
void     session_host_conn_open(Session *s, uint32_t conn);
void     session_host_conn_close(Session *s, uint32_t conn);
void     session_host_conn_message(Session *s, uint32_t conn,
                                   const uint8_t *data, size_t len);
Session *session_create_client(const char *host_port, SessionHooks *hooks,
                               MonoStatus *err);
void     session_destroy(Session *s);

// --- all modes --------------------------------------------------------------

// Queues an action locally (offline/host: validated+applied immediately;
// client: sent to host). Returns MONO_OK if accepted or queued.
MonoStatus session_submit(Session *s, const Action *a);

// Processes networking + server-side bot turns. Call each frame. Cheap when
// idle; timeout_ms caps the internal poll.
MonoStatus session_tick(Session *s, int timeout_ms);

// --- queries ----------------------------------------------------------------

const GameState *session_game(const Session *s);
const Board     *session_board(const Session *s);
SessionMode      session_mode(const Session *s);
SessionState     session_state(const Session *s);
uint16_t         session_seat(const Session *s);     // our seat, SEAT_NONE pre-join
uint64_t         session_reconnect_token(const Session *s);
int              session_ping_ms(const Session *s);  // -1 if unavailable
int              session_is_host(const Session *s);  // local host or dedicated room host
const char      *session_room(const Session *s);     // client room code ("" if none)
uint16_t         session_host_port(const Session *s); // 0 if not hosting
int              session_host_lan_ip(char *out, size_t cap);

// Remaining turn & auction bid timers in ms (-1 if inactive).
void session_timers(const Session *s, int *turn_rem_ms, int *turn_limit_ms,
                    int *bid_rem_ms);

// --- host-only --------------------------------------------------------------

// host's own seat joins via session_submit(ACT_JOIN).
// kicks + seat reassignment happen through net_server API + submit(ACT_LEAVE).

// Resync support: sends board + snapshot to a client that asked.
MonoStatus session_resync_client(Session *s, uint32_t conn);

// Client mode: sets the player name and optional resume token sent in HELLO.
// Call before the first tick.
MonoStatus session_client_set_name(Session *s, const char *name);
MonoStatus session_client_set_resume_token(Session *s, uint64_t token);
MonoStatus session_client_set_room(Session *s, const char *room);
// 1 while a client-submitted action is awaiting host confirmation.
int        session_has_pending(const Session *s);

// Host mode: maximum seats including the host (minimum 2, default 8).
// Non-positive values restore the default.
void session_set_max_players(Session *s, int max_players);

#endif
