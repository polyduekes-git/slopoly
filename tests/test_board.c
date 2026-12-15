#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/game/board.h"

static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); failures++; } \
} while (0)

static const char *CUSTOM_BOARD =
    "name | Hex Boards\n"
    "# a comment line\n"
    "group | Teal | 0x1B9E77\n"
    "group | Coral | 0xE76F51\n"
    "go | START\n"
    "property | Alpha | 0 | 50 | 40 | 2,10,30,90,160,250\n"
    "fortune | Luck\n"
    "property | Beta | 0 | 60 | 40 | 4,20,60,180,320,450\n"
    "tax | Toll | 100\n"
    "property | Gamma | 1 | 70 | 40 | 6,30,90,270,400,550\n"
    "railroad | Transit | 200 | 25,50,100,200\n"
    "treasury | Vault\n"
    "property | Delta | 1 | 80 | 40 | 8,40,100,300,450,600\n"
    "jail | Lockup\n"
    "property | Epsilon | 0 | 90 | 40 | 10,50,150,450,625,750\n"
    "utility | Grid | 150 | 4,10\n"
    "property | Zeta | 1 | 100 | 40 | 12,60,180,500,700,900\n"
    "gotojail | Busted\n"
    "property | Eta | 0 | 110 | 40 | 14,70,200,550,750,950\n"
    "parking | Rest\n"
    "property | Theta | 1 | 120 | 40 | 16,80,220,600,800,1000\n"
    "card | fortune | money | 50 | 0 | You win $50\n"
    "card | fortune | advance | 0 | 0 | Go to START\n"
    "card | treasury | go-jail | 0 | 0 | Locked up\n"
    "card | treasury | pay-each | 25 | 0 | Party costs $25 per player\n"
    "look | vortex | 0x101820 | 0x402050 | 0xC06010 | 3.5 | 1.0\n";

static void test_classic_roundtrip(void)
{
    Board *b = board_classic();
    CHECK(b != NULL, "classic board allocates");
    if (!b) return;

    CHECK(b->num_squares == 40, "classic has 40 squares");
    CHECK(b->num_groups == 10, "classic has 10 groups");
    CHECK(b->num_cards[DECK_FORTUNE] == 16, "fortune deck has 16 cards");
    CHECK(b->num_cards[DECK_TREASURY] == 16, "treasury deck has 16 cards");
    CHECK(b->jail_sq == 10, "classic jail is square 10");
    CHECK(board_group_size(b, 0) == 2, "brown group has 2 members");
    CHECK(board_group_size(b, 2) == 3, "violet group has 3 members");
    CHECK(board_group_size(b, 8) == 4, "railroad group has 4 members");
    CHECK(board_group_size(b, 9) == 2, "utility group has 2 members");
    CHECK(board_group_member(b, 8, 0) == 5, "first railroad is square 5");
    CHECK(board_group_member(b, 8, 3) == 35, "last railroad is square 35");
    CHECK(board_group_member(b, 0, 5) == -1, "member out of range is -1");

    size_t cap = 65536;
    char *text = malloc(cap);
    CHECK(text != NULL, "text buffer allocates");
    if (!text) { board_free(b); return; }

    int n = board_write(b, text, cap);
    CHECK(n > 0, "board_write succeeds");

    char err[160];
    Board *b2 = board_parse(text, err, sizeof err);
    CHECK(b2 != NULL, "written board reparses");
    if (b2) {
        CHECK(b2->num_squares == b->num_squares, "reparse square count");
        CHECK(b2->num_groups == b->num_groups, "reparse group count");
        CHECK(memcmp(b->sq, b2->sq, b->num_squares * sizeof(SquareDef)) == 0,
              "reparse square data identical");
        CHECK(memcmp(b->groups, b2->groups, b->num_groups * sizeof(GroupDef)) == 0,
              "reparse group data identical");
        CHECK(memcmp(b->cards[0], b2->cards[0],
                     b->num_cards[0] * sizeof(CardDef)) == 0, "fortune cards identical");
        CHECK(memcmp(b->cards[1], b2->cards[1],
                     b->num_cards[1] * sizeof(CardDef)) == 0, "treasury cards identical");
        CHECK(b2->jail_sq == b->jail_sq, "reparse jail square");
        CHECK(b2->look.pattern == b->look.pattern &&
              b2->look.col1 == b->look.col1 &&
              b2->look.col2 == b->look.col2 &&
              b2->look.col3 == b->look.col3,
              "reparse look palette");
        CHECK(b2->look.contrast == b->look.contrast &&
              b2->look.spin == b->look.spin, "reparse look params");
        board_free(b2);
    }

    // undersized output buffer must fail without partial writes
    char tiny[16];
    memset(tiny, 0x5A, sizeof tiny);
    CHECK(board_write(b, tiny, sizeof tiny) == -1, "undersized buffer rejected");
    CHECK((unsigned char)tiny[0] == 0x5A, "no partial write on failure");

    free(text);
    board_free(b);
}

static void test_custom_board(void)
{
    char err[160];
    Board *b = board_parse(CUSTOM_BOARD, err, sizeof err);
    CHECK(b != NULL, "custom board parses");
    if (!b) { printf("  error: %s\n", err); return; }

    CHECK(b->num_squares == 17, "custom square count");
    CHECK(b->num_groups == 2, "custom group count");
    CHECK(b->num_cards[DECK_FORTUNE] == 2, "custom fortune cards");
    CHECK(b->num_cards[DECK_TREASURY] == 2, "custom treasury cards");
    CHECK(b->jail_sq == 9, "custom jail square");
    CHECK(board_group_size(b, 0) == 4, "teal group has 4 members");
    CHECK(strcmp(b->name, "Hex Boards") == 0, "custom board name");
    CHECK(b->sq[1].price == 50, "custom property price");
    CHECK(b->sq[1].rent[5] == 250, "custom property hotel rent");
    CHECK(b->cards[DECK_FORTUNE][1].kind == CK_ADVANCE, "custom card kind");
    CHECK(strcmp(b->cards[DECK_TREASURY][1].text, "Party costs $25 per player") == 0,
          "custom card text");
    CHECK(b->look.pattern == 3, "look pattern parsed");
    CHECK(b->look.col1 == 0x101820, "look col1 parsed");
    CHECK(b->look.col2 == 0x402050, "look col2 parsed");
    CHECK(b->look.contrast > 3.49f && b->look.contrast < 3.51f, "look contrast parsed");
    CHECK(b->look.spin == 1.0f, "look spin parsed");

    board_free(b);
}

static void test_look_patterns(void)
{
    static const char *names[BG_PATTERN_COUNT] = BG_PATTERNS;
    for (int i = 0; i < BG_PATTERN_COUNT; i++) {
        char text[256];
        snprintf(text, sizeof text,
                 "name | T\n"
                 "look | %s | 0x101010 | 0x202020 | 0x303030 | 3.0 | 0.5\n"
                 "go | G\njail | J\nparking | P\ntax | X | 10\n", names[i]);
        char err[160];
        Board *b = board_parse(text, err, sizeof err);
        if (!b) {
            printf("FAIL: look pattern %s rejected: %s\n", names[i], err);
            failures++;
            continue;
        }
        CHECK(b->look.pattern == i, "look pattern index");
        board_free(b);
    }
}

// A file reader without raylib, so the test binary stays dependency-free.
static char *read_text_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0) { fclose(f); return NULL; }
    char *buf = malloc((size_t)len + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)len, f);
    buf[got] = '\0';
    fclose(f);
    return buf;
}

static void test_shipped_boards(void)
{
    static const char *paths[] = {
        "assets/boards/classic.mono",
        "assets/boards/neon-circuit.mono",
    };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        char *text = read_text_file(paths[i]);
        if (!text) {
            printf("skip: %s not found (run from the project root)\n", paths[i]);
            continue;
        }
        char err[160];
        Board *b = board_parse(text, err, sizeof err);
        if (!b) {
            printf("FAIL: shipped board %s rejected: %s\n", paths[i], err);
            failures++;
        } else {
            CHECK(b->num_squares >= 4, "shipped board has squares");
            board_free(b);
        }
        free(text);
    }
}

static void test_rejects(void)
{
    struct { const char *text; const char *why; } cases[] = {
        { "go | A\nproperty | B | 0 | 1 | 1 | 1,1,1,1,1\njail | J\n", "5 rents" },
        { "property | B | 0 | 1 | 1 | 1,1,1,1,1,1\njail | J\n", "no GO" },
        { "go | A\nproperty | B | 0 | 1 | 1 | 1,1,1,1,1,1\n", "no jail" },
        { "go | A\njail | J\njail | K\n", "two jails" },
        { "go | A\njail | J\nwibble | X\n", "unknown directive" },
        { "go | A\njail | J\nproperty | B | 5 | 1 | 1 | 1,1,1,1,1,1\n", "missing group" },
        { "go | A\njail | J\ncard | nonsense | money | 1 | 0 | x\n", "bad deck" },
        { "go | A\njail | J\ncard | fortune | nonsense | 1 | 0 | x\n", "bad card kind" },
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char err[160] = "";
        Board *b = board_parse(cases[i].text, err, sizeof err);
        if (b) { printf("FAIL: accepted invalid board (%s)\n", cases[i].why);
                 board_free(b); failures++; }
        else if (!err[0]) { printf("FAIL: no error message (%s)\n", cases[i].why); failures++; }
    }
}

static void test_zeroed_parse(void)
{
    // an empty/absent name must not leave garbage; text with only comments fails
    char err[160];
    Board *b = board_parse("# nothing here\n\n", err, sizeof err);
    CHECK(b == NULL, "comment-only board rejected");
    board_free(b);
}

int main(void)
{
    test_classic_roundtrip();
    test_custom_board();
    test_look_patterns();
    test_shipped_boards();
    test_rejects();
    test_zeroed_parse();

    if (failures) { printf("%d FAILURE(S)\n", failures); return 1; }
    puts("board tests passed");
    return 0;
}
