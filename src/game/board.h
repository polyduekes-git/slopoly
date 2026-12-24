#ifndef MONO_BOARD_H
#define MONO_BOARD_H

// Boards are runtime data so hosts can pick built-in boards or load custom
// ones. The host ships the whole Board to clients on join, so a client never
// needs the board file locally. All collections are heap-allocated with
// explicit counts; a Board owns its memory and is freed with board_free().

#include <stdint.h>
#include <stddef.h>
#include "../common/mono.h"

#define GROUP_NONE    0xFF

// Field sizes are compile-time so the board and the wire format stay
// memcpy-stable between host and clients (bit-identical state replay).
#define SQ_NAME_LEN   24
#define CARD_TEXT_LEN 96
#define GROUP_NAME_LEN 24
#define BOARD_NAME_LEN 32

typedef enum {
    SQ_GO, SQ_PROPERTY, SQ_RAILROAD, SQ_UTILITY, SQ_TAX,
    SQ_FORTUNE, SQ_TREASURY, SQ_JAIL, SQ_PARKING, SQ_GOTOJAIL,
    SQ_TYPE_COUNT
} SquareType;

typedef struct {
    char     name[SQ_NAME_LEN];     // '\n' marks where the board label wraps
    uint8_t  type;                  // SquareType
    uint8_t  group;                 // index into Board.groups, GROUP_NONE if ungrouped
    int16_t  price;                 // purchase price, or amount for SQ_TAX
    int16_t  house_cost;
    int16_t  rent[6];               // property: bare, 1..4 houses, hotel
                                    // railroad: rent by count owned (indices 0..3)
                                    // utility:  dice multiplier by count owned (0..1)
} SquareDef;

typedef enum {
    CK_ADVANCE, CK_NEAREST_RAIL, CK_NEAREST_UTIL, CK_MONEY, CK_JAIL_FREE,
    CK_MOVE, CK_GO_JAIL, CK_REPAIRS, CK_PAY_EACH,
    CK_KIND_COUNT
} CardKind;

typedef struct {
    char     text[CARD_TEXT_LEN];
    uint8_t  kind;                  // CardKind
    int16_t  value;                 // target square, money, or relative move
    int16_t  value2;                // per-hotel cost for CK_REPAIRS
} CardDef;

typedef struct {
    char     name[GROUP_NAME_LEN];
    uint32_t color;                 // 0xRRGGBBAA
} GroupDef;

// Background look: palette + pattern for the renderer's bg shader. Selected
// by the board's `look` directive; defaults are the classic navy board.
#define BG_PATTERNS  { "swirl", "radial", "none", "vortex", "plasma", "caustics" }
#define BG_PATTERN_COUNT 6

typedef struct {
    uint32_t col1, col2, col3;      // 0xRRGGBB
    float    contrast;              // >= 1
    float    spin;                   // 0..1
    uint8_t  pattern;               // 0..BG_PATTERN_COUNT-1
} BoardLook;

#define DECK_FORTUNE  0
#define DECK_TREASURY 1
#define DECK_COUNT    2

typedef struct {
    char      name[BOARD_NAME_LEN];
    BoardLook look;
    int       num_squares;
    int       num_groups;
    int       num_cards[DECK_COUNT];
    int       jail_sq;              // derived by board_finalize()

    SquareDef *sq;                  // num_squares
    GroupDef  *groups;              // num_groups
    CardDef   *cards[DECK_COUNT];   // num_cards[d] each

    // Flat square-index lists, one run per group. Group g owns
    // [group_members[g], group_members[g+1]) of group_member_sq.
    // group_members has num_groups+1 entries.
    uint32_t  *group_members;
    uint32_t  *group_member_sq;
} Board;

// Sanity caps only: they exist to catch corrupted or hostile network
// payloads, not to limit what users can build.
#define MAX_SQUARES  4096
#define MAX_GROUPS   255
#define MAX_CARDS    255

// Allocates a zeroed board with the given dimensions. Returns NULL and sets
// *err (if non-NULL) on failure; *board is NULL iff allocation failed.
Board *board_alloc(int num_squares, int num_groups, const int num_cards[DECK_COUNT],
                   MonoStatus *err);
void   board_free(Board *b);

// Fills and returns the built-in classic 40-square board, or NULL on OOM.
Board *board_classic(void);

// Validates structure and derives jail_sq and group membership. Idempotent;
// safe to call on a freshly-decoded network board.
MonoStatus board_finalize(Board *b);

// Group membership accessors (bounds-safe; 0 / -1 when out of range).
int  board_group_size(const Board *b, int group);
int  board_group_member(const Board *b, int group, int idx);

extern const char *SQUARE_TYPE_NAMES[SQ_TYPE_COUNT];
extern const char *CARD_KIND_NAMES[CK_KIND_COUNT];
extern const char *DECK_NAMES[DECK_COUNT];

// --- text board format -----------------------------------------------------
//
// One directive per line. '#' starts a comment. Fields are '|'-separated and
// trimmed; "\n" in a field is a newline, "\\" is a literal backslash. The
// card text field is the remainder of the line and may contain '|'.
//
//   name     | <board name>
//   look     | <pattern> | <col1 0xRRGGBB> | <col2> | <col3> | <contrast> | <spin>
//             patterns: swirl (default) radial none vortex plasma caustics
//   group    | <name> | <0xRRGGBB>
//   go | jail | parking | gotojail | fortune | treasury
//            | <label>
//   tax      | <label> | <amount>
//   property | <label> | <group id> | <price> | <house cost> | <r0,...,hotel>
//   railroad | <label> | <price> | <r1,r2,r3,r4> [| <group id>]
//   utility  | <label> | <price> | <m1,m2>      [| <group id>]
//   card     | fortune|treasury | <kind> | <value> | <value2> | <text...>
//
// Card kinds: advance nearest-rail nearest-util money jail-free move go-jail
//             repairs pay-each
//
// board_parse returns NULL and fills err[0..errlen) on failure.
// board_write returns bytes written (excl. NUL), or -1 if outlen was too
// small (nothing is written in that case).

Board *board_parse(const char *text, char *err, size_t errlen);
int    board_write(const Board *b, char *out, size_t outlen);

static inline int sq_is_ownable(const Board *b, int sq)
{
    const uint8_t t = b->sq[sq].type;
    return (t == SQ_PROPERTY) || (t == SQ_RAILROAD) || (t == SQ_UTILITY);
}

#endif
