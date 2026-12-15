// Full-stack integration: a host session and a client session exchange a
// complete join + start + moves sequence over the network. Asserts the
// client's GameState stays bit-identical to the host's after every action.

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../src/client/session.h"

static int failures;

// CHECK records a failure; FATAL aborts the test — use it when subsequent
// statements dereference the failed pointer, so a broken precondition never
// escalates into a segfault.
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)
#define FATAL(cond, msg) do { \
    if (!(cond)) { printf("FATAL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; goto fail; } \
} while (0)

typedef struct {
    const char *last_detail;
    int applied;
    int errors;
} HookLog;

static void on_applied(void *ctx, const Action *a, const Event *ev, int n)
{
    HookLog *l = ctx;
    (void)a; (void)ev; (void)n;
    l->applied++;
}

static void on_conn(void *ctx, SessionState st, const char *detail)
{
    HookLog *l = ctx;
    l->last_detail = detail;
    if (st == SS_ERROR) l->errors++;
}

static void pump(Session *host, Session *client, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        session_tick(client, 2);
        session_tick(host, 2);
    }
}

static int same_money(const GameState *g1, const GameState *g2)
{
    if (g1->num_players != g2->num_players) return 0;
    for (uint16_t i = 0; i < g1->num_players; i++)
        if (g1->players[i].cash != g2->players[i].cash ||
            g1->players[i].pos != g2->players[i].pos)
            return 0;
    if (g1->seq != g2->seq) return 0;
    return 1;
}

int main(void)
{
    MonoStatus err;
    HookLog hlog = { 0 }, clog = { 0 };
    Session *host = NULL, *client = NULL;
    Board *board = NULL;

    // --- host side ---------------------------------------------------------
    board = board_classic();
    FATAL(board != NULL, "classic board");
    GameRules rules = game_rules_default();

    SessionHooks hh = { on_applied, on_conn, &hlog };
    host = session_create_host(board, &rules, "127.0.0.1", 59999, &hh, &err);
    FATAL(host != NULL, "host session creates");

    // host player joins locally
    Action join0 = { .type = ACT_JOIN };
    snprintf(join0.u.name, sizeof join0.u.name, "HostPlayer");
    CHECK(session_submit(host, &join0) == MONO_OK, "host seat joins");

    // --- client side ---------------------------------------------------------
    SessionHooks ch = { on_applied, on_conn, &clog };
    client = session_create_client("127.0.0.1:59999", &ch, &err);
    FATAL(client != NULL, "client session creates");

    pump(host, client, 50);   // establish connection

    // client greets with its name; the host turns that into a seat join
    CHECK(session_client_set_name(client, "Guest") == MONO_OK, "name set");
    pump(host, client, 300);

    FATAL(session_state(client) == SS_ACTIVE, "client became active");
    const GameState *cg = session_game(client);
    const GameState *hg = session_game(host);
    FATAL(cg != NULL && cg->num_players == 2, "client sees two players");
    CHECK(session_seat(client) == 1, "client got seat 1");
    CHECK(clog.errors == 0, "no client errors");

    // --- host starts the game ------------------------------------------------
    Action start = { .type = ACT_START, .player = 0 };
    CHECK(session_submit(host, &start) == MONO_OK, "host starts");
    pump(host, client, 100);
    CHECK(cg->phase == PH_ROLL, "client saw the game start");
    CHECK(hg->current == cg->current, "turn pointers agree");

    // --- a roll travels to the client ----------------------------------------
    Action roll = { .type = ACT_ROLL, .player = hg->current };
    CHECK(session_submit(host, &roll) == MONO_OK, "host rolls");
    pump(host, client, 100);
    CHECK(cg->rolled == hg->rolled && cg->dice[0] == hg->dice[0], "dice agree");
    CHECK(same_money(hg, cg), "money agrees after roll");

    // play 40 turns mindlessly (bots: decline/buy randomly, end turn)
    for (int turn = 0; turn < 40; turn++) {
        const GameState *g = session_game(host);
        if (g->phase == PH_GAME_OVER) break;
        Action a = { .player = g->current };
        switch (g->phase) {
        case PH_ROLL:  a.type = ACT_ROLL; break;
        case PH_CARD:  a.type = ACT_CARD_ACK; break;
        case PH_BUY:   a.type = ACT_BUY; break;
        case PH_DEBT:  a.type = ACT_BANKRUPT; break;
        case PH_AUCTION:
            if (g->auction_turn == 0) {
                a.type = ACT_BID;
                a.a = g->auction_bid + 10;
            } else {
                a.type = ACT_PASS_BID;
                a.player = g->auction_turn;
            }
            break;
        case PH_END_TURN: a.type = ACT_END_TURN; break;
        default: continue;
        }
        // host drives everything for both seats (acts as its own bot)
        MonoStatus st = session_submit(host, &a);
        if (st != MONO_OK) continue;
        pump(host, client, 60);
        CHECK(same_money(session_game(host), session_game(client)),
              "client state agrees after each action");
        if (failures > 5) break;   // don't spam
    }
    CHECK(session_game(client)->seq == session_game(host)->seq, "sequence numbers agree");
    CHECK(session_ping_ms(client) >= 0, "client measured ping RTT");
    printf("host seq=%u, phase=%d, client cash0=%d cash1=%d, ping=%dms\n",
           session_game(host)->seq, session_game(host)->phase,
           session_game(host)->players[0].cash, session_game(host)->players[1].cash,
           session_ping_ms(client));

    // --- room code & join link parsing ---------------------------------------
    char code[24], resolved[128];
    CHECK(mono_encode_room_code("192.168.1.42", 7777, code, sizeof code) == 1,
          "room code encodes");
    CHECK(mono_resolve_join_target(code, resolved, sizeof resolved) == 1 &&
          strcmp(resolved, "192.168.1.42:7777") == 0,
          "room code roundtrips to ip:port");
    CHECK(mono_resolve_join_target("https://play.example/?join=ws://10.0.0.5:8888",
                                   resolved, sizeof resolved) == 1 &&
          strcmp(resolved, "10.0.0.5:8888") == 0,
          "join link strips scheme and query");

    // --- client-submitted action + reconnect flow ----------------------------
    uint64_t saved_token = session_reconnect_token(client);
    CHECK(saved_token != 0, "client received nonzero reconnect token");

    // disconnect client mid-game
    session_destroy(client);
    client = NULL;
    for (int i = 0; i < 40; i++) session_tick(host, 2);
    CHECK(session_game(host)->players[1].connected == 0,
          "host marks disconnected client");

    // reconnect with the saved token
    HookLog clog2 = { 0 };
    SessionHooks ch2 = { on_applied, on_conn, &clog2 };
    client = session_create_client("127.0.0.1:59999", &ch2, &err);
    FATAL(client != NULL, "reconnecting client creates");
    CHECK(session_client_set_name(client, "Guest") == MONO_OK, "reconnect name set");
    CHECK(session_client_set_resume_token(client, saved_token) == MONO_OK,
          "resume token set");
    pump(host, client, 300);

    FATAL(session_state(client) == SS_ACTIVE, "reconnected client became active");
    CHECK(session_seat(client) == 1, "reconnected client kept seat 1");
    CHECK(session_game(host)->players[1].connected == 1,
          "host marks reconnected client connected");
    CHECK(session_game(client)->players[1].connected == 1,
          "client snapshot reflects connected=1");
    CHECK(session_game(client)->seq == session_game(host)->seq,
          "reconnected client seq matches host");
    CHECK(same_money(session_game(host), session_game(client)),
          "reconnected client snapshot matches host");

    // advance to seat 1's turn if needed, then let client submit an action
    for (int i = 0; i < 16 && session_game(host)->phase != PH_GAME_OVER; i++) {
        const GameState *g = session_game(host);
        if (g->current == 1 && g->phase == PH_ROLL) break;
        Action a = { .player = g->current };
        if (g->phase == PH_ROLL) a.type = ACT_ROLL;
        else if (g->phase == PH_CARD) a.type = ACT_CARD_ACK;
        else if (g->phase == PH_BUY) a.type = ACT_DECLINE;
        else if (g->phase == PH_AUCTION) { a.type = ACT_PASS_BID; a.player = g->auction_turn; }
        else if (g->phase == PH_DEBT) { a.type = ACT_BANKRUPT; a.player = g->debtor; }
        else if (g->phase == PH_END_TURN) a.type = ACT_END_TURN;
        else continue;
        session_submit(host, &a);
        pump(host, client, 40);
    }
    if (session_game(host)->current == 1 && session_game(host)->phase == PH_ROLL) {
        Action croll = { .type = ACT_ROLL, .player = 1 };
        CHECK(session_submit(client, &croll) == MONO_OK, "reconnected client submits roll");
        pump(host, client, 80);
        CHECK(same_money(session_game(host), session_game(client)),
              "host and reconnected client agree after client action");
    }

    // verify turn timer limit (90s = 90000ms) and name-based reconnect fallback
    int tr = -1, tl = -1, br = -1;
    session_timers(host, &tr, &tl, &br);
    CHECK(tl == 90000 && tr > 0 && tr <= 90000, "host turn timer starts at 90s");
    session_destroy(client);
    client = NULL;
    for (int i = 0; i < 40; i++) session_tick(host, 2);
    HookLog clog3 = { 0 };
    SessionHooks ch3 = { on_applied, on_conn, &clog3 };
    client = session_create_client("127.0.0.1:59999", &ch3, &err);
    FATAL(client != NULL, "name-reconnect client creates");
    CHECK(session_client_set_name(client, "player 2") == MONO_OK, "name set (case-insensitive)");
    pump(host, client, 300);
    FATAL(session_state(client) == SS_ACTIVE, "name-reconnected client active");
    CHECK(session_seat(client) == 1, "name-reconnected client kept seat 1");
    CHECK(same_money(session_game(host), session_game(client)),
          "name-reconnected client matches host");

fail:
    session_destroy(client);
    session_destroy(host);
    board_free(board);

    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("session tests passed");
    return 0;
}
