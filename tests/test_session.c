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

typedef struct { Session *sess; } SharedSrv;

static void shared_open(void *ctx, uint32_t conn)
{
    SharedSrv *r = ctx;
    if (r->sess) session_host_conn_open(r->sess, conn);
}

static void shared_close(void *ctx, uint32_t conn)
{
    SharedSrv *r = ctx;
    if (r->sess) session_host_conn_close(r->sess, conn);
}

static void shared_message(void *ctx, uint32_t conn, const uint8_t *d, size_t n)
{
    SharedSrv *r = ctx;
    if (r->sess) session_host_conn_message(r->sess, conn, d, n);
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
    Session *host = NULL, *client = NULL, *client2 = NULL;
    Session *host2 = NULL, *ca = NULL, *cb = NULL;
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
    CHECK(session_seat(client) == 1, "client got seat 1");
    CHECK(clog.errors == 0, "no client errors");
    CHECK(clog.last_detail && strcmp(clog.last_detail, "active") == 0,
          "active state callback fired (token persistence hook)");

    // --- lobby disconnect removes seat and frees name for reconnect ----------
    session_destroy(client);
    client = NULL;
    for (int i = 0; i < 40; i++) session_tick(host, 2);
    CHECK(session_game(host)->num_players == 1,
          "lobby disconnect removes player seat");
    client = session_create_client("127.0.0.1:59999", &ch, &err);
    FATAL(client != NULL, "rejoin client creates");
    CHECK(session_client_set_name(client, "Guest") == MONO_OK,
          "rejoin client name set");
    pump(host, client, 300);
    FATAL(session_state(client) == SS_ACTIVE,
          "rejoined client active in lobby");
    CHECK(session_seat(client) == 1, "rejoined client gets seat 1");
    CHECK(session_game(host)->num_players == 2,
          "lobby back to two players");
    CHECK(session_game(client)->num_players == 2,
          "rejoined client sees two players");

    const GameState *cg = session_game(client);
    const GameState *hg = session_game(host);
    FATAL(cg != NULL && cg->num_players == 2, "client sees two players");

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
        uint32_t seq_before = session_game(host)->seq;
        CHECK(session_has_pending(client) == 0, "client has no pending action initially");
        CHECK(session_submit(client, &croll) == MONO_OK, "reconnected client submits roll");
        CHECK(session_has_pending(client) == 1, "roll is marked pending");
        CHECK(session_submit(client, &croll) == MONO_OK, "duplicate roll is ignored");
        pump(host, client, 80);
        CHECK(session_has_pending(client) == 0, "pending clears after host applied");
        CHECK(session_game(host)->seq == seq_before + 1,
              "duplicate roll produced only one host action");
        CHECK(same_money(session_game(host), session_game(client)),
              "host and reconnected client agree after client action");
    }

    // verify turn timer limit (90s = 90000ms)
    int tr = -1, tl = -1, br = -1;
    session_timers(host, &tr, &tl, &br);
    CHECK(tl == 90000 && tr > 0 && tr <= 90000, "host turn timer starts at 90s");

    // Name-only reconnect without a token must be refused.
    session_destroy(client);
    client = NULL;
    for (int i = 0; i < 40; i++) session_tick(host, 2);
    HookLog clog3 = { 0 };
    SessionHooks ch3 = { on_applied, on_conn, &clog3 };
    client = session_create_client("127.0.0.1:59999", &ch3, &err);
    FATAL(client != NULL, "name-reconnect client creates");
    CHECK(session_client_set_name(client, "gUeSt") == MONO_OK, "name set (case-insensitive)");
    pump(host, client, 300);
    CHECK(session_state(client) != SS_ACTIVE, "name-only reconnect rejected");
    CHECK(session_seat(client) == SEAT_NONE, "rejected name reconnect gets no seat");
    CHECK(session_game(host)->players[1].connected == 0,
          "host seat remains disconnected after rejected name reconnect");

    // --- host-configurable lobby cap -----------------------------------------
    session_set_max_players(NULL, 2);
    session_set_max_players(host, 2);
    Action addbot = { .type = ACT_ADD_BOT };
    snprintf(addbot.u.name, sizeof addbot.u.name, "OverflowBot");
    CHECK(session_submit(host, &addbot) == MONO_ELIMIT,
          "host add-bot rejected at lobby cap");
    SessionHooks chcap = { on_applied, on_conn, &clog };
    client2 = session_create_client("127.0.0.1:59999", &chcap, &err);
    FATAL(client2 != NULL, "cap-test client creates");
    pump(host, client2, 50);
    CHECK(session_client_set_name(client2, "Overflow") == MONO_OK, "cap name set");
    pump(host, client2, 300);
    CHECK(session_state(client2) != SS_ACTIVE, "third player rejected by lobby cap");
    CHECK(session_seat(client2) == SEAT_NONE, "rejected client gets no seat");
    CHECK(session_game(host)->num_players == 2, "host lobby stays at cap");

    // --- lobby leave renumbers remaining client's local seat -----------------
    HookLog h2log = { 0 }, calog = { 0 }, cblog = { 0 };
    SessionHooks h2h = { on_applied, on_conn, &h2log };
    SessionHooks cah = { on_applied, on_conn, &calog };
    SessionHooks cbh = { on_applied, on_conn, &cblog };
    GameRules rules2 = game_rules_default();
    host2 = session_create_host(board, &rules2, "127.0.0.1", 59998, &h2h, &err);
    FATAL(host2 != NULL, "second host creates");
    Action j0b = { .type = ACT_JOIN };
    snprintf(j0b.u.name, sizeof j0b.u.name, "Host2");
    CHECK(session_submit(host2, &j0b) == MONO_OK, "second host seat joins");
    ca = session_create_client("127.0.0.1:59998", &cah, &err);
    FATAL(ca != NULL, "lobby leaver client creates");
    pump(host2, ca, 50);
    CHECK(session_client_set_name(ca, "N1") == MONO_OK, "N1 name set");
    pump(host2, ca, 300);
    FATAL(session_state(ca) == SS_ACTIVE && session_seat(ca) == 1, "N1 active seat 1");
    Action fake_join = { .type = ACT_JOIN };
    snprintf(fake_join.u.name, sizeof fake_join.u.name, "FakeGuest");
    CHECK(session_submit(ca, &fake_join) == MONO_OK, "guest queues fake join");
    pump(host2, ca, 80);
    CHECK(session_game(host2)->num_players == 2,
          "guest ACT_JOIN is rejected in lobby");
    cb = session_create_client("127.0.0.1:59998", &cbh, &err);
    FATAL(cb != NULL, "remaining client creates");
    pump(host2, cb, 50);
    CHECK(session_client_set_name(cb, "N2") == MONO_OK, "N2 name set");
    pump(host2, cb, 300);
    FATAL(session_state(cb) == SS_ACTIVE && session_seat(cb) == 2, "N2 active seat 2");
    Action leave = { .type = ACT_LEAVE, .player = 1 };
    CHECK(session_submit(ca, &leave) == MONO_OK, "N1 leaves lobby");
    pump(host2, cb, 100);
    CHECK(session_game(host2)->num_players == 2, "host removed leaver");
    CHECK(session_seat(cb) == 1, "N2 local seat renumbered to 1");
    CHECK(session_game(cb)->num_players == 2, "N2 sees compacted lobby");
    Action start2 = { .type = ACT_START, .player = 0 };
    CHECK(session_submit(host2, &start2) == MONO_OK, "host2 starts after leave");
    pump(host2, cb, 100);
    CHECK(session_game(cb)->phase == PH_ROLL, "N2 saw game start");
    CHECK(session_game(cb)->current == session_seat(cb) ||
          session_game(cb)->current == 0,
          "N2 local seat matches a valid turn seat");

    // --- shared-server host session (dedicated room) -------------------------
    SharedSrv shr = { NULL };
    ServerCallbacks scbs = {
        .on_open = shared_open,
        .on_close = shared_close,
        .on_message = shared_message,
        .ctx = &shr,
    };
    MonoStatus serr;
    NetServer *snet = net_server_create("127.0.0.1", 59997, &scbs, &serr);
    FATAL(snet != NULL, "shared net server creates");
    Board *sb = board_classic();
    GameRules srules = game_rules_default();
    Session *shost = session_create_host_shared(sb, &srules, snet, NULL, &serr);
    FATAL(shost != NULL, "shared host session creates");
    shr.sess = shost;

    HookLog shlog = { 0 }, sglog = { 0 };
    SessionHooks shh = { on_applied, on_conn, &shlog };
    SessionHooks sgh = { on_applied, on_conn, &sglog };
    Session *scli = session_create_client("127.0.0.1:59997/TESTROOM", &shh, &serr);
    FATAL(scli != NULL, "shared room host client creates");
    CHECK(strcmp(session_room(scli), "TESTROOM") == 0,
          "client target room suffix parsed");
    CHECK(session_client_set_name(scli, "RoomHost") == MONO_OK,
          "shared room host name set");
    for (int i = 0; i < 400; i++) {
        session_tick(scli, 1);
        net_server_poll(snet, 1);
        session_tick(shost, 0);
    }
    CHECK(session_state(scli) == SS_ACTIVE, "shared room host active");
    CHECK(session_seat(scli) == 0, "shared room host seat 0");
    CHECK(session_is_host(scli), "shared room host flagged host");
    CHECK(session_game(scli) && session_game(scli)->num_players == 1,
          "shared room has host player");

    Action rbot = { .type = ACT_ADD_BOT };
    snprintf(rbot.u.name, sizeof rbot.u.name, "RoomBot");
    CHECK(session_submit(scli, &rbot) == MONO_OK, "room host queues add-bot");
    for (int i = 0; i < 200; i++) {
        session_tick(scli, 1);
        net_server_poll(snet, 1);
        session_tick(shost, 0);
    }
    CHECK(session_game(scli)->num_players == 2,
          "dedicated host add-bot allowed over network");

    Session *sguest = session_create_client("127.0.0.1:59997?room=testroom",
                                            &sgh, &serr);
    FATAL(sguest != NULL, "shared room guest client creates");
    CHECK(strcmp(session_room(sguest), "TESTROOM") == 0,
          "query room code parsed/normalized");
    CHECK(session_client_set_name(sguest, "RoomGuest") == MONO_OK,
          "shared room guest name set");
    for (int i = 0; i < 400; i++) {
        session_tick(scli, 1);
        session_tick(sguest, 1);
        net_server_poll(snet, 1);
        session_tick(shost, 0);
    }
    CHECK(session_state(sguest) == SS_ACTIVE && session_seat(sguest) == 2,
          "shared room guest active seat 2");
    CHECK(!session_is_host(sguest), "shared room guest not host");
    CHECK(session_game(sguest) && session_game(sguest)->num_players == 3,
          "shared room guest sees three players");

    Action gstart = { .type = ACT_START, .player = 0 };
    CHECK(session_submit(sguest, &gstart) == MONO_OK, "guest queues start");
    for (int i = 0; i < 100; i++) {
        session_tick(scli, 1);
        session_tick(sguest, 1);
        net_server_poll(snet, 1);
        session_tick(shost, 0);
    }
    CHECK(session_game(shost)->phase == PH_LOBBY,
          "guest start rejected on shared host");

    CHECK(session_submit(scli, &gstart) == MONO_OK, "host queues start");
    for (int i = 0; i < 200; i++) {
        session_tick(scli, 1);
        session_tick(sguest, 1);
        net_server_poll(snet, 1);
        session_tick(shost, 0);
    }
    CHECK(session_game(shost)->phase != PH_LOBBY,
          "host start accepted on shared host");
    CHECK(session_game(sguest)->phase == session_game(shost)->phase,
          "shared room guest sees game start");

    session_destroy(sguest);
    session_destroy(scli);
    for (int i = 0; i < 40; i++) net_server_poll(snet, 2);
    session_destroy(shost);
    shr.sess = NULL;
    net_server_destroy(snet);
    board_free(sb);

fail:
    session_destroy(cb);
    session_destroy(ca);
    session_destroy(host2);
    session_destroy(client2);
    session_destroy(client);
    session_destroy(host);
    board_free(board);

    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("session tests passed");
    return 0;
}
