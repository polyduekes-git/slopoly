#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "board.h"

const char *SQUARE_TYPE_NAMES[SQ_TYPE_COUNT] = {
    [SQ_GO]       = "go",
    [SQ_PROPERTY] = "property",
    [SQ_RAILROAD] = "railroad",
    [SQ_UTILITY]  = "utility",
    [SQ_TAX]      = "tax",
    [SQ_FORTUNE]  = "fortune",
    [SQ_TREASURY] = "treasury",
    [SQ_JAIL]     = "jail",
    [SQ_PARKING]  = "parking",
    [SQ_GOTOJAIL] = "gotojail",
};

const char *CARD_KIND_NAMES[CK_KIND_COUNT] = {
    [CK_ADVANCE]      = "advance",
    [CK_NEAREST_RAIL] = "nearest-rail",
    [CK_NEAREST_UTIL] = "nearest-util",
    [CK_MONEY]        = "money",
    [CK_JAIL_FREE]    = "jail-free",
    [CK_MOVE]         = "move",
    [CK_GO_JAIL]      = "go-jail",
    [CK_REPAIRS]      = "repairs",
    [CK_PAY_EACH]     = "pay-each",
};

// Display names (UI) and format tokens (board text) differ deliberately:
// the text format stays lowercase and stable while UI labels can change.
const char *DECK_NAMES[DECK_COUNT] = { [DECK_FORTUNE] = "Fortune", [DECK_TREASURY] = "Treasury" };
static const char *DECK_KEYS[DECK_COUNT] = { [DECK_FORTUNE] = "fortune", [DECK_TREASURY] = "treasury" };

// --- allocation ------------------------------------------------------------

Board *board_alloc(int num_squares, int num_groups, const int num_cards[DECK_COUNT],
                   MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (num_squares < 4 || num_squares > MAX_SQUARES ||
        num_groups < 0 || num_groups > MAX_GROUPS ||
        num_cards[DECK_FORTUNE] < 0 || num_cards[DECK_FORTUNE] > MAX_CARDS ||
        num_cards[DECK_TREASURY] < 0 || num_cards[DECK_TREASURY] > MAX_CARDS) {
        if (err) *err = MONO_EINVAL;
        return NULL;
    }

    Board *b = calloc(1, sizeof *b);
    if (!b) goto oom;
    b->num_squares = num_squares;
    b->num_groups  = num_groups;
    b->num_cards[DECK_FORTUNE]  = num_cards[DECK_FORTUNE];
    b->num_cards[DECK_TREASURY] = num_cards[DECK_TREASURY];

    b->sq              = calloc(num_squares, sizeof *b->sq);
    b->groups          = calloc(num_groups + 1, sizeof *b->groups);
    b->cards[0]        = calloc(num_cards[0] + 1, sizeof *b->cards[0]);
    b->cards[1]        = calloc(num_cards[1] + 1, sizeof *b->cards[1]);
    b->group_members   = calloc(num_groups + 1, sizeof *b->group_members);
    b->group_member_sq = calloc(num_squares, sizeof *b->group_member_sq);
    if (!b->sq || !b->groups || !b->cards[0] || !b->cards[1] ||
        !b->group_members || !b->group_member_sq)
        goto oom;
    return b;

oom:
    board_free(b);
    if (err) *err = MONO_ENOMEM;
    return NULL;
}

void board_free(Board *b)
{
    if (!b) return;
    free(b->sq);
    free(b->groups);
    free(b->cards[0]);
    free(b->cards[1]);
    free(b->group_members);
    free(b->group_member_sq);
    free(b);
}

// --- built-in classic board --------------------------------------------------

static const SquareDef CLASSIC_SQ[40] = {
    [0]  = { .name = "GO",                    .type = SQ_GO },
    [1]  = { .name = "Brick\nLane",           .type = SQ_PROPERTY, .group = 0,
              .price = 60,  .house_cost = 50, .rent = { 2, 10, 30, 90, 160, 250 } },
    [2]  = { .name = "Treasury",              .type = SQ_TREASURY },
    [3]  = { .name = "Cobble\nStreet",        .type = SQ_PROPERTY, .group = 0,
              .price = 60,  .house_cost = 50, .rent = { 4, 20, 60, 180, 320, 450 } },
    [4]  = { .name = "Income\nTax",           .type = SQ_TAX, .price = 200 },
    [5]  = { .name = "North\nLine",           .type = SQ_RAILROAD, .group = 8,
              .price = 200, .rent = { 25, 50, 100, 200 } },
    [6]  = { .name = "Oak\nAvenue",           .type = SQ_PROPERTY, .group = 1,
              .price = 100, .house_cost = 50, .rent = { 6, 30, 90, 270, 400, 550 } },
    [7]  = { .name = "Fortune",               .type = SQ_FORTUNE },
    [8]  = { .name = "Elm\nAvenue",           .type = SQ_PROPERTY, .group = 1,
              .price = 100, .house_cost = 50, .rent = { 6, 30, 90, 270, 400, 550 } },
    [9]  = { .name = "Pine\nAvenue",          .type = SQ_PROPERTY, .group = 1,
              .price = 120, .house_cost = 50, .rent = { 8, 40, 100, 300, 450, 600 } },
    [10] = { .name = "Jail",                  .type = SQ_JAIL },
    [11] = { .name = "Neon\nBlvd",            .type = SQ_PROPERTY, .group = 2,
              .price = 140, .house_cost = 100, .rent = { 10, 50, 150, 450, 625, 750 } },
    [12] = { .name = "Power\nCo.",            .type = SQ_UTILITY, .group = 9,
              .price = 150, .rent = { 4, 10 } },
    [13] = { .name = "Arcade\nRoad",          .type = SQ_PROPERTY, .group = 2,
              .price = 140, .house_cost = 100, .rent = { 10, 50, 150, 450, 625, 750 } },
    [14] = { .name = "Pixel\nPlace",          .type = SQ_PROPERTY, .group = 2,
              .price = 160, .house_cost = 100, .rent = { 12, 60, 180, 500, 700, 900 } },
    [15] = { .name = "East\nLine",            .type = SQ_RAILROAD, .group = 8,
              .price = 200, .rent = { 25, 50, 100, 200 } },
    [16] = { .name = "Joker\nStreet",         .type = SQ_PROPERTY, .group = 3,
              .price = 180, .house_cost = 100, .rent = { 14, 70, 200, 550, 750, 950 } },
    [17] = { .name = "Treasury",              .type = SQ_TREASURY },
    [18] = { .name = "Ace\nAvenue",           .type = SQ_PROPERTY, .group = 3,
              .price = 180, .house_cost = 100, .rent = { 14, 70, 200, 550, 750, 950 } },
    [19] = { .name = "King\nRoad",            .type = SQ_PROPERTY, .group = 3,
              .price = 200, .house_cost = 100, .rent = { 16, 80, 220, 600, 800, 1000 } },
    [20] = { .name = "Free\nParking",         .type = SQ_PARKING },
    [21] = { .name = "Ruby\nRow",             .type = SQ_PROPERTY, .group = 4,
              .price = 220, .house_cost = 150, .rent = { 18, 90, 250, 700, 875, 1050 } },
    [22] = { .name = "Fortune",               .type = SQ_FORTUNE },
    [23] = { .name = "Garnet\nWay",           .type = SQ_PROPERTY, .group = 4,
              .price = 220, .house_cost = 150, .rent = { 18, 90, 250, 700, 875, 1050 } },
    [24] = { .name = "Crimson\nSquare",       .type = SQ_PROPERTY, .group = 4,
              .price = 240, .house_cost = 150, .rent = { 20, 100, 300, 750, 925, 1100 } },
    [25] = { .name = "South\nLine",           .type = SQ_RAILROAD, .group = 8,
              .price = 200, .rent = { 25, 50, 100, 200 } },
    [26] = { .name = "Amber\nAvenue",         .type = SQ_PROPERTY, .group = 5,
              .price = 260, .house_cost = 150, .rent = { 22, 110, 330, 800, 975, 1150 } },
    [27] = { .name = "Topaz\nTerrace",        .type = SQ_PROPERTY, .group = 5,
              .price = 260, .house_cost = 150, .rent = { 22, 110, 330, 800, 975, 1150 } },
    [28] = { .name = "Water\nWorks",          .type = SQ_UTILITY, .group = 9,
              .price = 150, .rent = { 4, 10 } },
    [29] = { .name = "Gold\nGardens",         .type = SQ_PROPERTY, .group = 5,
              .price = 280, .house_cost = 150, .rent = { 24, 120, 360, 850, 1025, 1200 } },
    [30] = { .name = "Go To\nJail",           .type = SQ_GOTOJAIL },
    [31] = { .name = "Jade\nRoad",            .type = SQ_PROPERTY, .group = 6,
              .price = 300, .house_cost = 200, .rent = { 26, 130, 390, 900, 1100, 1275 } },
    [32] = { .name = "Emerald\nStreet",       .type = SQ_PROPERTY, .group = 6,
              .price = 300, .house_cost = 200, .rent = { 26, 130, 390, 900, 1100, 1275 } },
    [33] = { .name = "Treasury",              .type = SQ_TREASURY },
    [34] = { .name = "Verdant\nPark",         .type = SQ_PROPERTY, .group = 6,
              .price = 320, .house_cost = 200, .rent = { 28, 150, 450, 1000, 1200, 1400 } },
    [35] = { .name = "West\nLine",            .type = SQ_RAILROAD, .group = 8,
              .price = 200, .rent = { 25, 50, 100, 200 } },
    [36] = { .name = "Fortune",               .type = SQ_FORTUNE },
    [37] = { .name = "Sapphire\nHeights",     .type = SQ_PROPERTY, .group = 7,
              .price = 350, .house_cost = 200, .rent = { 35, 175, 500, 1100, 1300, 1500 } },
    [38] = { .name = "Luxury\nTax",           .type = SQ_TAX, .price = 100 },
    [39] = { .name = "Royal\nFlush",          .type = SQ_PROPERTY, .group = 7,
              .price = 400, .house_cost = 200, .rent = { 50, 200, 600, 1400, 1700, 2000 } },
};

static const GroupDef CLASSIC_GROUPS[10] = {
    [0] = { .name = "Brick",     .color = 0x955436FF },
    [1] = { .name = "Slate",     .color = 0xA5B0B5FF },
    [2] = { .name = "Violet",    .color = 0x962C7FFF },
    [3] = { .name = "Orange",    .color = 0xE8912DFF },
    [4] = { .name = "Ruby",      .color = 0xD4342AFF },
    [5] = { .name = "Gold",      .color = 0xEEDC52FF },
    [6] = { .name = "Jade",      .color = 0x1B9E77FF },
    [7] = { .name = "Sapphire",  .color = 0x3F51B5FF },
    [8] = { .name = "Railroads", .color = 0x22333BFF },
    [9] = { .name = "Utilities", .color = 0x8D99A6FF },
};

#define FORTUNE_CARDS 16
#define TREASURY_CARDS 16

static const CardDef CLASSIC_FORTUNE[FORTUNE_CARDS] = {
    { .kind = CK_ADVANCE,      .value = 0,   .text = "Advance to GO.\nCollect $200." },
    { .kind = CK_ADVANCE,      .value = 24,  .text = "Advance to\nCrimson Square." },
    { .kind = CK_ADVANCE,      .value = 11,  .text = "Advance to\nNeon Blvd." },
    { .kind = CK_NEAREST_UTIL, .value = 0,   .text = "Advance to the nearest\nutility. Pay 10x dice." },
    { .kind = CK_NEAREST_RAIL, .value = 0,   .text = "Advance to the nearest\nline. Pay double rent." },
    { .kind = CK_NEAREST_RAIL, .value = 0,   .text = "Advance to the nearest\nline. Pay double rent." },
    { .kind = CK_MONEY,        .value = 50,  .text = "The bank pays you\na dividend of $50." },
    { .kind = CK_JAIL_FREE,    .value = 0,   .text = "Get out of jail free." },
    { .kind = CK_MOVE,         .value = -3,  .text = "Go back 3 spaces." },
    { .kind = CK_GO_JAIL,      .value = 0,   .text = "Go directly to jail." },
    { .kind = CK_REPAIRS,      .value = 25,  .value2 = 100, .text = "General repairs:\n$25 per house,\n$100 per hotel." },
    { .kind = CK_MONEY,        .value = -15, .text = "Speeding fine: $15." },
    { .kind = CK_ADVANCE,      .value = 5,   .text = "Take a trip to\nNorth Line." },
    { .kind = CK_ADVANCE,      .value = 39,  .text = "Advance to\nRoyal Flush." },
    { .kind = CK_PAY_EACH,     .value = 50,  .text = "Elected chairman.\nPay each player $50." },
    { .kind = CK_MONEY,        .value = 150, .text = "Your loan matures.\nCollect $150." },
};

static const CardDef CLASSIC_TREASURY[TREASURY_CARDS] = {
    { .kind = CK_ADVANCE,   .value = 0,   .text = "Advance to GO.\nCollect $200." },
    { .kind = CK_MONEY,     .value = 200, .text = "Bank error in your\nfavour. Collect $200." },
    { .kind = CK_MONEY,     .value = -50, .text = "Doctor's fee. Pay $50." },
    { .kind = CK_MONEY,     .value = 50,  .text = "Stock sale.\nCollect $50." },
    { .kind = CK_JAIL_FREE, .value = 0,   .text = "Get out of jail free." },
    { .kind = CK_GO_JAIL,   .value = 0,   .text = "Go directly to jail." },
    { .kind = CK_MONEY,     .value = 100, .text = "Holiday fund matures.\nCollect $100." },
    { .kind = CK_MONEY,     .value = 20,  .text = "Tax refund.\nCollect $20." },
    { .kind = CK_PAY_EACH,  .value = -10, .text = "It's your birthday.\nCollect $10 from\neach player." },
    { .kind = CK_MONEY,     .value = 100, .text = "Insurance matures.\nCollect $100." },
    { .kind = CK_MONEY,     .value = -100,.text = "Hospital fees.\nPay $100." },
    { .kind = CK_MONEY,     .value = -50, .text = "School fees.\nPay $50." },
    { .kind = CK_MONEY,     .value = 25,  .text = "Consultancy fee.\nCollect $25." },
    { .kind = CK_REPAIRS,   .value = 40,  .value2 = 115, .text = "Street repairs:\n$40 per house,\n$115 per hotel." },
    { .kind = CK_MONEY,     .value = 10,  .text = "Beauty contest.\nCollect $10." },
    { .kind = CK_MONEY,     .value = 100, .text = "You inherit $100." },
};

Board *board_classic(void)
{
    const int cards[DECK_COUNT] = { FORTUNE_CARDS, TREASURY_CARDS };
    Board *b = board_alloc(40, 10, cards, NULL);
    if (!b) return NULL;

    mono_str_copy(b->name, sizeof b->name, "Classic");
    b->look = (BoardLook){
        .col1 = 0x0C1220, .col2 = 0x17485A, .col3 = 0x7A5C1A,
        .contrast = 2.0f, .spin = 0.25f, .pattern = 0,
    };
    memcpy(b->sq, CLASSIC_SQ, sizeof CLASSIC_SQ);
    memcpy(b->groups, CLASSIC_GROUPS, sizeof CLASSIC_GROUPS);
    memcpy(b->cards[DECK_FORTUNE],  CLASSIC_FORTUNE,  sizeof CLASSIC_FORTUNE);
    memcpy(b->cards[DECK_TREASURY], CLASSIC_TREASURY, sizeof CLASSIC_TREASURY);

    board_finalize(b);     // static data; cannot fail
    return b;
}

// --- validation --------------------------------------------------------------

static MonoStatus validate_squares(Board *b)
{
    if (b->sq[0].type != SQ_GO) return MONO_EBOARD;

    int jail_count = 0;
    for (int i = 0; i < b->num_squares; i++) {
        const SquareDef *q = &b->sq[i];
        if (q->type >= SQ_TYPE_COUNT) return MONO_EBOARD;
        if (q->type == SQ_JAIL) { b->jail_sq = i; jail_count++; }
        // group ids are only meaningful on ownable squares; the rest are
        // zero-initialized and must not be validated against num_groups
        if (sq_is_ownable(b, i) && q->group != GROUP_NONE &&
            q->group >= b->num_groups)
            return MONO_EBOARD;
        if (q->type == SQ_PROPERTY && (q->group == GROUP_NONE || q->house_cost <= 0))
            return MONO_EBOARD;
        if ((q->type == SQ_RAILROAD || q->type == SQ_UTILITY) && q->price <= 0)
            return MONO_EBOARD;
    }
    return (jail_count == 1) ? MONO_OK : MONO_EBOARD;
}

MonoStatus board_finalize(Board *b)
{
    if (!b || b->num_squares < 4) return MONO_EBOARD;

    MonoStatus st = validate_squares(b);
    if (st != MONO_OK) return st;

    // Rebuild flat group membership: group g owns
    // [group_members[g], group_members[g+1]). Only ownable squares are group
    // members; group ids on GO/Jail/card squares are meaningless (and are
    // zero-initialized by calloc, so they must be ignored here).
    uint32_t off = 0;
    for (int g = 0; g < b->num_groups; g++) {
        b->group_members[g] = off;
        for (int i = 0; i < b->num_squares; i++)
            if (sq_is_ownable(b, i) && b->sq[i].group == g)
                b->group_member_sq[off++] = (uint32_t)i;
    }
    b->group_members[b->num_groups] = off;
    return MONO_OK;
}

int board_group_size(const Board *b, int group)
{
    if (!b || group < 0 || group >= b->num_groups) return 0;
    return (int)(b->group_members[group + 1] - b->group_members[group]);
}

int board_group_member(const Board *b, int group, int idx)
{
    if (board_group_size(b, group) <= idx || idx < 0) return -1;
    return (int)b->group_member_sq[b->group_members[group] + idx];
}

// --- text board format ---------------------------------------------------------

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r') s++;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
    *end = '\0';
    return s;
}

// Copies the next '|'-separated field into buf, unescaping "\n" and "\\"
// and trimming surrounding whitespace. Returns 1 if a field was consumed,
// 0 at end of line.
static int next_field(const char *line, int *pos, char *buf, size_t cap)
{
    if (line[*pos] == '\0') return 0;
    const char *start = line + *pos;
    const char *bar = strchr(start, '|');
    size_t len = bar ? (size_t)(bar - start) : strlen(start);
    *pos += (int)len + (bar ? 1 : 0);

    // trim
    while (len && (*start == ' ' || *start == '\t' || *start == '\r')) { start++; len--; }
    while (len && (start[len-1] == ' ' || start[len-1] == '\t' || start[len-1] == '\r')) len--;
    if (len >= cap) len = cap - 1;

    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (start[i] == '\\' && i + 1 < len && start[i+1] == 'n')  { buf[o++] = '\n'; i++; }
        else if (start[i] == '\\' && i + 1 < len && start[i+1] == '\\') { buf[o++] = '\\'; i++; }
        else buf[o++] = start[i];
    }
    buf[o] = '\0';
    return 1;
}

// Comma-separated int16 list. Returns number parsed, or -1 on garbage.
static int parse_int_list(const char *s, int16_t *out, int max)
{
    int n = 0;
    while (*s && n < max) {
        char *end;
        long v = strtol(s, &end, 10);
        if (end == s) return -1;
        out[n++] = (int16_t)v;
        s = end;
        if (*s == ',') s++;
    }
    return n;
}

static int square_type_from_key(const char *key)
{
    for (int t = 0; t < SQ_TYPE_COUNT; t++)
        if (!strcmp(key, SQUARE_TYPE_NAMES[t])) return t;
    return -1;
}

static int card_kind_from_key(const char *key)
{
    for (int k = 0; k < CK_KIND_COUNT; k++)
        if (!strcmp(key, CARD_KIND_NAMES[k])) return k;
    return -1;
}

// Fails the current directive with a formatted message.
#define PARSE_ERR(...) do { \
    snprintf(ctx->err, ctx->errlen, __VA_ARGS__); \
    return 1; \
} while (0)

typedef struct {
    char key[32], f1[80], f2[80], f3[80], f4[80], f5[80], f6[80];
    char text[200];
    int  has_text;
} Fields;

// Splits one line into fixed fields; text captures the remainder of the line
// after the 5th '|' with escapes resolved. Returns 0 for blank/comment lines.
static int split_line(char *line, Fields *f)
{
    memset(f, 0, sizeof *f);
    char *s = trim(line);
    if (!*s) return 0;

    int pos = 0;
    next_field(s, &pos, f->key, sizeof f->key);
    next_field(s, &pos, f->f1,  sizeof f->f1);
    next_field(s, &pos, f->f2,  sizeof f->f2);
    next_field(s, &pos, f->f3,  sizeof f->f3);
    next_field(s, &pos, f->f4,  sizeof f->f4);
    next_field(s, &pos, f->f5,  sizeof f->f5);
    next_field(s, &pos, f->f6,  sizeof f->f6);

    if (s[pos] && !f->f6[0]) {
        f->has_text = 1;
        size_t o = 0;
        for (int i = pos; s[i] && o + 1 < sizeof f->text; i++) {
            if (s[i] == '\\' && s[i+1] == 'n')  { f->text[o++] = '\n'; i++; }
            else if (s[i] == '\\' && s[i+1] == '\\') { f->text[o++] = '\\'; i++; }
            else f->text[o++] = s[i];
        }
        f->text[o] = '\0';
    }
    return 1;
}

// Distinguish card lines: the text is the remainder after the 5th '|'.
// For look lines (7 fields) f6 consumes the remainder, so has_text stays 0.

typedef struct {
    Board  *b;           // NULL in count pass
    int    nsq, ngrp, ncards[DECK_COUNT];
    char  *err;
    size_t errlen;
} ParseCtx;

// Fills one directive into the board (fill pass) or just counts (count pass).
// Returns 0 on success, non-zero on error (message already in ctx->err).
static int parse_directive(ParseCtx *ctx, const Fields *f)
{
    Board *b = ctx->b;
    int type = square_type_from_key(f->key);

    if (type >= 0) {
        if (!b) { ctx->nsq++; return 0; }
        if (ctx->nsq >= b->num_squares) return 1;
        SquareDef *q = &b->sq[ctx->nsq++];
        q->type = (uint8_t)type;
        mono_str_copy(q->name, sizeof q->name, f->f1);

        switch (type) {
        case SQ_PROPERTY: {
            if (!f->f2[0]) PARSE_ERR("property %s needs a group id", q->name);
            char *end;
            long g = strtol(f->f2, &end, 10);
            if (*end || g < 0 || g > MAX_GROUPS - 1)
                PARSE_ERR("bad group id '%.16s' in property %s", f->f2, q->name);
            q->group = (uint8_t)g;
            q->price = (int16_t)strtol(f->f3, NULL, 10);
            q->house_cost = (int16_t)strtol(f->f4, NULL, 10);
            if (parse_int_list(f->f5, q->rent, 6) != 6)
                PARSE_ERR("property %s needs 6 comma-separated rents", q->name);
            break;
        }
        case SQ_RAILROAD:
        case SQ_UTILITY: {
            // optional trailing group id, so built-in boards can group
            // railroads/utilities for display and trade valuation
            q->group = GROUP_NONE;
            if (f->f4[0]) {
                char *end;
                long g = strtol(f->f4, &end, 10);
                // 255 is GROUP_NONE (written for ungrouped squares)
                if (*end || g < 0 || g > 255)
                    PARSE_ERR("bad group id '%.16s' in %s", f->f4, q->name);
                q->group = (uint8_t)g;
            }
            q->price = (int16_t)strtol(f->f2, NULL, 10);
            if (parse_int_list(f->f3, q->rent, 6) < 1)
                PARSE_ERR("%s %s needs rents", SQUARE_TYPE_NAMES[type], q->name);
            break;
        }
        case SQ_TAX:
            q->price = (int16_t)strtol(f->f2, NULL, 10);
            break;
        default:
            break;
        }
        return 0;
    }

    if (!strcmp(f->key, "group")) {
        if (!b) { ctx->ngrp++; return 0; }
        if (ctx->ngrp >= b->num_groups) return 1;
        GroupDef *g = &b->groups[ctx->ngrp++];
        mono_str_copy(g->name, sizeof g->name, f->f1);
        uint32_t c = (uint32_t)strtoul(f->f2, NULL, 0);
        g->color = (c & 0xFF000000u) ? c : (c | 0xFFu);
        return 0;
    }

    if (!strcmp(f->key, "card")) {
        int deck = -1;
        if (!strcmp(f->f1, "fortune"))         deck = DECK_FORTUNE;
        else if (!strcmp(f->f1, "treasury"))   deck = DECK_TREASURY;
        else PARSE_ERR("card deck must be fortune or treasury, got '%.16s'", f->f1);

        if (!b) { ctx->ncards[deck]++; return 0; }
        if (ctx->ncards[deck] >= b->num_cards[deck]) return 1;

        int kind = card_kind_from_key(f->f2);
        if (kind < 0) PARSE_ERR("unknown card kind '%.16s'", f->f2);

        CardDef *c = &b->cards[deck][ctx->ncards[deck]++];
        c->kind = (uint8_t)kind;
        c->value  = (int16_t)strtol(f->f3, NULL, 10);
        c->value2 = (int16_t)strtol(f->f4, NULL, 10);
        mono_str_copy(c->text, sizeof c->text, f->has_text ? f->text : f->f5);
        return 0;
    }

    if (!strcmp(f->key, "name")) {
        if (b) mono_str_copy(b->name, sizeof b->name, f->f1);
        return 0;
    }

    // look | <pattern> | <col1> | <col2> | <col3> | <contrast> | <spin>
    // pattern: swirl (default) | radial | none | vortex
    if (!strcmp(f->key, "look")) {
        if (!b) return 0;
        BoardLook *L = &b->look;
        static const char *names[] = BG_PATTERNS;
        L->pattern = 0;
        for (int i = 0; i < BG_PATTERN_COUNT; i++)
            if (!strcmp(f->f1, names[i])) { L->pattern = (uint8_t)i; break; }
        if (!strcmp(f->f1, "grid")) L->pattern = 2;   // legacy alias for none
        L->col1 = (uint32_t)strtoul(f->f2, NULL, 0) & 0xFFFFFFu;
        L->col2 = (uint32_t)strtoul(f->f3, NULL, 0) & 0xFFFFFFu;
        L->col3 = (uint32_t)strtoul(f->f4, NULL, 0) & 0xFFFFFFu;
        L->contrast = strtof(f->f5, NULL);
        L->spin = strtof(f->f6, NULL);
        if (L->contrast < 1.0f) L->contrast = 2.0f;
        if (L->spin < 0.0f) L->spin = 0.0f;
        if (L->spin > 1.0f) L->spin = 1.0f;
        return 0;
    }

    PARSE_ERR("unknown board directive '%.16s'", f->key);
}

Board *board_parse(const char *text, char *err, size_t errlen)
{
    if (err && errlen) err[0] = '\0';
#define SET_ERR(...) do { if (err && errlen) snprintf(err, errlen, __VA_ARGS__); } while (0)

    char line[512];
    ParseCtx ctx = { .b = NULL, .err = err, .errlen = errlen };
    const char *p = text;

    // pass 1: count directives
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof line) {
            SET_ERR("line too long (max 511 chars)");
            return NULL;
        }
        memcpy(line, p, len); line[len] = '\0';
        p = nl ? nl + 1 : p + len;

        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        Fields f;
        if (!split_line(line, &f)) continue;
        if (parse_directive(&ctx, &f)) return NULL;
    }

    if (ctx.nsq < 4)  { SET_ERR("board needs at least 4 squares"); return NULL; }
    if (ctx.nsq > MAX_SQUARES) { SET_ERR("board exceeds %d squares", MAX_SQUARES); return NULL; }
    if (ctx.ngrp > MAX_GROUPS) { SET_ERR("board exceeds %d groups", MAX_GROUPS); return NULL; }

    // allocate and fill
    ctx.b = board_alloc(ctx.nsq, ctx.ngrp, ctx.ncards, NULL);
    if (!ctx.b) { SET_ERR("%s", mono_status_str(MONO_ENOMEM)); return NULL; }
    ctx.nsq = ctx.ngrp = ctx.ncards[0] = ctx.ncards[1] = 0;


    p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        memcpy(line, p, len); line[len] = '\0';
        p = nl ? nl + 1 : p + len;

        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        Fields f;
        if (!split_line(line, &f)) continue;
        if (parse_directive(&ctx, &f)) { board_free(ctx.b); return NULL; }
    }

    MonoStatus st = board_finalize(ctx.b);
    if (st != MONO_OK) {
        board_free(ctx.b);
        SET_ERR("%s", mono_status_str(st));
        return NULL;
    }
    return ctx.b;
#undef SET_ERR
}

// Cursor-based writer; every text field is escaped so any '\n' or '\\' in
// labels round-trips through the line format.
typedef struct {
    char  *out;
    size_t cap;
    size_t n;
    int    overflow;
} Writer;

static void w_append(Writer *w, const char *s, size_t len)
{
    if (w->overflow || w->n + len >= w->cap) { w->overflow = 1; return; }
    memcpy(w->out + w->n, s, len);
    w->n += len;
}

static void w_str(Writer *w, const char *s)
{
    char esc[256];
    size_t o = 0;
    for (; *s && o + 2 < sizeof esc; s++) {
        if (*s == '\n') { esc[o++] = '\\'; esc[o++] = 'n'; }
        else if (*s == '\\') { esc[o++] = '\\'; esc[o++] = '\\'; }
        else esc[o++] = *s;
    }
    w_append(w, esc, o);
}

static void w_fmt(Writer *w, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) { w->overflow = 1; return; }
    if ((size_t)n >= sizeof buf) n = (int)sizeof buf - 1;
    w_append(w, buf, (size_t)n);
}

int board_write(const Board *b, char *out, size_t outlen)
{
    // Format into a caller-provided buffer; returns bytes written excluding
    // the NUL, or -1 if the buffer is too small (nothing is written).
    size_t need = strlen(b->name) * 2 + 16;
    for (int i = 0; i < b->num_groups; i++)
        need += strlen(b->groups[i].name) * 2 + 40;
    for (int i = 0; i < b->num_squares; i++) {
        const SquareDef *q = &b->sq[i];
        if (q->type == SQ_PROPERTY)
            need += strlen(q->name) * 2 + 100;
        else
            need += strlen(q->name) * 2 + 40;
    }
    for (int d = 0; d < DECK_COUNT; d++)
        for (int i = 0; i < b->num_cards[d]; i++)
            need += strlen(b->cards[d][i].text) * 2 + 80;
    if (need + 1 > outlen) return -1;

    Writer w = { .out = out, .cap = outlen };

    w_fmt(&w, "name | ");
    w_str(&w, b->name);
    w_fmt(&w, "\n");

    static const char *pattern_names[] = BG_PATTERNS;
    w_fmt(&w, "look | %s | 0x%06X | 0x%06X | 0x%06X | %.2f | %.2f\n",
          pattern_names[b->look.pattern < BG_PATTERN_COUNT ? b->look.pattern : 0],
          b->look.col1, b->look.col2, b->look.col3,
          b->look.contrast, b->look.spin);

    for (int i = 0; i < b->num_groups; i++) {
        w_fmt(&w, "group | ");
        w_str(&w, b->groups[i].name);
        w_fmt(&w, " | 0x%08X\n", b->groups[i].color);
    }

    for (int i = 0; i < b->num_squares; i++) {
        const SquareDef *q = &b->sq[i];
        switch (q->type) {
        case SQ_PROPERTY:
            w_fmt(&w, "property | ");
            w_str(&w, q->name);
            w_fmt(&w, " | %d | %d | %d | %d,%d,%d,%d,%d,%d\n",
                  q->group, q->price, q->house_cost,
                  q->rent[0], q->rent[1], q->rent[2], q->rent[3], q->rent[4], q->rent[5]);
            break;
        case SQ_RAILROAD:
            w_fmt(&w, "railroad | ");
            w_str(&w, q->name);
            w_fmt(&w, " | %d | %d,%d,%d,%d | %d\n", q->price,
                  q->rent[0], q->rent[1], q->rent[2], q->rent[3], q->group);
            break;
        case SQ_UTILITY:
            w_fmt(&w, "utility | ");
            w_str(&w, q->name);
            w_fmt(&w, " | %d | %d,%d | %d\n", q->price, q->rent[0], q->rent[1], q->group);
            break;
        case SQ_TAX:
            w_fmt(&w, "tax | ");
            w_str(&w, q->name);
            w_fmt(&w, " | %d\n", q->price);
            break;
        default:
            w_fmt(&w, "%s | ", SQUARE_TYPE_NAMES[q->type]);
            w_str(&w, q->name);
            w_fmt(&w, "\n");
            break;
        }
    }

    for (int d = 0; d < DECK_COUNT; d++)
        for (int i = 0; i < b->num_cards[d]; i++) {
            const CardDef *c = &b->cards[d][i];
            w_fmt(&w, "card | %s | %s | %d | %d | ",
                  DECK_KEYS[d], CARD_KIND_NAMES[c->kind], c->value, c->value2);
            w_str(&w, c->text);
            w_fmt(&w, "\n");
        }

    if (w.overflow) return -1;
    out[w.n] = '\0';
    return (int)w.n;
}
