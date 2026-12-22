#ifndef MONO_COMMON_H
#define MONO_COMMON_H

#include <stddef.h>
#include <stdint.h>

#define MONO_ROOM_LEN 24

// Shared status codes. Every fallible API returns either an object (NULL on
// failure) or a MonoStatus; human-readable text comes from mono_status_str()
// so the wire never carries locale-dependent strings.

typedef enum {
    MONO_OK     = 0,
    MONO_ENOMEM,        // allocation failed
    MONO_EINVAL,        // invalid argument or dimensions
    MONO_EPARSE,        // board text could not be parsed
    MONO_EBOARD,        // board failed validation
    MONO_ENOTSUP,       // requested feature unavailable on this platform
    MONO_EIO,           // network / file error
    MONO_ELIMIT,        // hit a sanity cap (corrupt or hostile payload)
    MONO_EILLEGAL,      // action is not legal in the current game state
} MonoStatus;

const char *mono_status_str(MonoStatus status);

// Truncating bounded copy; always NUL-terminates. cap==0 is a no-op.
void mono_str_copy(char *dst, size_t cap, const char *src);

// Normalizes a room code to uppercase [A-Z0-9_-], bounded by cap.
void mono_normalize_room(const char *in, char *out, size_t cap);

// Splits an optional room code from a join target:
//   host:port/ROOM, host:port?room=ROOM, ws://host:port/ws?room=ROOM
void mono_split_room_target(const char *target, char *clean, size_t ccap,
                            char *room, size_t rcap);

// Encodes an IPv4 string ("a.b.c.d") + port into an 11-char room code
// ("XXXXX-XXXXX"). Returns 1 on success, 0 on invalid IPv4/small buffer.
int mono_encode_room_code(const char *ipv4, uint16_t port, char *out, size_t cap);

// Normalizes a user-entered join target (room code, "host:port", "ws://...",
// or "...?join=...") into "host:port" (or "host"). Returns 1 on success.
int mono_resolve_join_target(const char *input, char *out, size_t cap);

#endif
