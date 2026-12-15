# Custom Board Format

Monopoly boards are plain-text files with a `.mono` extension, loaded at
runtime. The host ships the whole board to every client when they join, so a
player never needs the board file locally — only the host does.

Put board files in `assets/boards/` and pick them in the main menu's
**Board:** selector (offline and host modes). The built-in `Classic` board is
always available as index 0.

---

## Syntax

One directive per line. Everything after `#` is a comment. Blank lines are
ignored. Fields are separated by `|` and surrounding whitespace is trimmed.
Inside any text field, `\n` is a line break (used for wrapped board labels
and card text) and `\\` is a literal backslash.

```
name     | <board name>
look     | <pattern> | <col1> | <col2> | <col3> | <contrast> | <spin>
group    | <name> | <0xRRGGBB>
go | jail | parking | gotojail | fortune | treasury  | <label>
tax      | <label> | <amount>
property | <label> | <group id> | <price> | <house cost> | <r0,r1,r2,r3,r4,hotel>
railroad | <label> | <price> | <r1,r2,r3,r4> [| <group id>]
utility  | <label> | <price> | <x1,x2>       [| <group id>]
card     | fortune|treasury | <kind> | <value> | <value2> | <text...>
```

Directives may appear in any order. Squares are numbered in the order they
appear in the file, starting at 0; group ids are positional in `group`
declaration order (0-based). Keeping the `group` lines together above the
squares makes those ids easy to follow.

### `name`

The display name shown in the selector and lobby.

### `look`

Background shader style for this board. All six patterns share one GLSL
program; the look only changes the field and palette.

| pattern  | look |
|----------|------|
| `swirl`  | domain-warped "wet paint" field (default) |
| `radial` | concentric rotating rings |
| `grid`   | hard-edged pulsing cells |
| `vortex` | swirl at maximum spin |
| `plasma` | flowing sine plasma |
| `caustics` | interfering wave ridges |

`col1`, `col2`, `col3` are `0xRRGGBB` colors. `contrast` is a float
practical range 2.0–4.0 (lower values wash out; the shader clamps below 3.0
internally). `spin` is 0.0–1.0.

If the line is omitted, the classic navy palette with `swirl` is used.

### Squares

The first square (index 0) **must** be `go`. A board must contain **exactly
one** `jail` square. Movement wraps around the square list; `gotojail` sends
the player to the jail square.

- `property`: group id (0-based), purchase price, house cost, and six rents:
  bare lot, 1, 2, 3, 4 houses, hotel.
- `railroad`: four rents by number of railroads owned (1–4). Rent doubles
  for the nearest-railroad card. Optional trailing group id.
- `utility`: two dice multipliers, by number of utilities owned. The
  nearest-utility card pays 10× dice. Optional trailing group id.
- `tax`: the amount charged.
- `go`, `jail`, `parking`, `gotojail`, `fortune`, `treasury`: only a label.

Group colors are rendered as the square's tint band and drive ownership
highlighting. Any number of groups up to 255 is supported.

### Cards

`card | <deck> | <kind> | <value> | <value2> | <text...>`

- deck: `fortune` or `treasury`
- kind, with meaning of `value` / `value2`:

| kind | value | value2 |
|------|-------|--------|
| `advance` | target square index | — |
| `nearest-rail` | — | — |
| `nearest-util` | — | — |
| `money` | positive collects, negative pays | — |
| `jail-free` | — | — |
| `move` | relative steps (may be negative) | — |
| `go-jail` | — | — |
| `repairs` | cost per house | cost per hotel |
| `pay-each` | positive pays each player, negative collects from each | — |

The text field is the remainder of the line and may contain `|`. Use `\n`
for line breaks. Decks may have different sizes; empty decks are fine.

---

## Validation rules

`board_parse` rejects a board (with a readable error, surfaced in the menu
status line) when:

- square 0 is not `go`;
- there is not exactly one `jail`;
- a square references a group id that was not declared;
- a `property` has no group or a non-positive house cost;
- a `railroad`/`utility` has a non-positive price;
- a property does not list exactly six rents;
- a card names an unknown deck or kind, or a directive is unknown;
- a line exceeds 511 characters.

Limits (sanity caps against corrupt payloads, not design limits):
4096 squares, 255 groups, 255 cards per deck.

---

## Complete example

```text
name | Tiny
look | plasma | 0x120C2A | 0x0E6B6B | 0xE06C2A | 3.2 | 0.35

group | Teal  | 0x2BC4C4
group | Amber | 0xE0A22B

go       | START
property | First St   | 0 | 60  | 50 | 2,10,30,90,160,250
tax      | Toll       | 100
property | Second St  | 0 | 80  | 50 | 4,20,60,180,320,450
railroad | Line       | 200 | 25,50,100,200
property | Third St   | 1 | 100 | 50 | 6,30,90,270,400,550
jail     | Cell
property | Fourth St  | 1 | 120 | 50 | 8,40,100,300,450,600
parking  | Rest

card | fortune  | money   | 50  | 0 | Found $50.
card | treasury | go-jail | 0   | 0 | Straight to Cell.
```

This declares 9 squares, 2 groups, and two cards.

---

## Notes

- **Determinism**: the host ships the board text in the join handshake and
  every client parses the same bytes, so all peers agree on the board
  bit-for-bit. Board files are never read by clients.
- **Board look switching**: after joining, the background shader crossfades
  automatically to the board's `look`.
- **Long labels**: labels wrap on the board only at `\n`; single-line UI
  (auction titles, trade rows) flattens them to spaces, so a label like
  `North\nLine` shows as `North Line` in a title.
- **Street names are original**; do not import trademarked sets from the
  commercial game.
