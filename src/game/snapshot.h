#ifndef MONO_SNAPSHOT_H
#define MONO_SNAPSHOT_H

// Binary snapshot of a GameState, used for late joins and reconnects.
// The encoding is explicit little-endian and fully bounds-checked on read, so
// a corrupt or hostile payload can never drive the reader out of bounds.
// The board itself is NOT included: the host sends the board text first and
// the snapshot only records its dimensions, which must match.

#include <stdint.h>
#include <stddef.h>
#include "rules.h"

#define SNAPSHOT_VERSION 2

size_t snapshot_size(const GameState *g);
MonoStatus snapshot_write(const GameState *g, uint8_t *buf, size_t cap,
                          size_t *written);

// Encodes the game into a newly allocated buffer in one pass.
// On success stores malloc'd bytes in *out_buf (caller frees) and length in *out_len.
MonoStatus snapshot_encode_alloc(const GameState *g, uint8_t **out_buf,
                                 size_t *out_len);

// Client-facing snapshot: same wire layout, but rng is zeroed and each deck
// order is an identity permutation (host results are replayed via Action.outcome).
MonoStatus snapshot_encode_alloc_client(const GameState *g, uint8_t **out_buf,
                                        size_t *out_len);

// Rebuilds a game from a snapshot. The board must already be finalised and
// have the same dimensions as when the snapshot was taken.
GameState *snapshot_read(Board *board, const uint8_t *buf, size_t len,
                         MonoStatus *err);

#endif
