#ifndef MONO_NET_PROTO_H
#define MONO_NET_PROTO_H

// Wire protocol. Every message is a type byte plus a body; on raw TCP each
// message is prefixed with a uint32 length, while a WebSocket binary message
// carries exactly one protocol message.
//
// The host is authoritative: clients send ACTIONS, the host validates them,
// applies them and broadcasts the accepted action as APPLIED. Clients replay
// APPLIED actions through the same rules engine, so no state is trusted from
// clients and no floating point or timing data ever crosses the wire.

#include <stdint.h>
#include <stddef.h>
#include "../common/mono.h"
#include "../game/rules.h"

#define PROTO_VERSION 3

#define MSG_HELLO     1
#define MSG_ACTION    2
#define MSG_PING      3
#define MSG_RESYNC    4

#define MSG_WELCOME   10
#define MSG_BOARD     11
#define MSG_SNAPSHOT  12
#define MSG_APPLIED   13
#define MSG_ERROR     14
#define MSG_PONG      15
#define MSG_TIMER     16

// Dedicated server room browser / room creation.
#define MSG_ROOM_LIST    20
#define MSG_ROOM_CREATE  21
#define MSG_ROOM_CREATED 22

#define PROTO_ROOM_NAME_LEN 32
#define PROTO_ROOM_LIST_MAX 64
#define PROTO_MAX_ROOM_BOARD (64u * 1024u)

typedef struct {
    char     code[MONO_ROOM_LEN];
    char     name[PROTO_ROOM_NAME_LEN];
    char     board[BOARD_NAME_LEN];
    uint16_t players;
    uint16_t max_players;
    uint8_t  phase;
    uint8_t  allow_mortgage;
    uint8_t  rent_in_jail;
    uint8_t  auction_on_decline;
    uint8_t  vacation_pot;
    int32_t  start_cash;
} RoomListEntry;

typedef struct {
    char     name[PROTO_ROOM_NAME_LEN];
    uint16_t max_players;
    uint8_t  is_private;
    uint8_t  allow_mortgage;
    uint8_t  rent_in_jail;
    uint8_t  auction_on_decline;
    uint8_t  vacation_pot;
    int32_t  start_cash;
} RoomSettings;

// Error codes carried by MSG_ERROR.
typedef enum {
    PERR_ILLEGAL = 1,
    PERR_BAD_VERSION,
    PERR_BAD_MESSAGE,
    PERR_FULL,
    PERR_NOT_STARTED,
    PERR_INTERNAL,
} ProtoError;

// --- action codec -----------------------------------------------------------

size_t     proto_action_size(const Action *a);
MonoStatus proto_action_encode(const Action *a, uint8_t *buf, size_t cap,
                               size_t *written);
// Allocates trade square lists; call proto_action_free() when done.
MonoStatus proto_action_decode(const uint8_t *buf, size_t len, Action *out,
                               size_t *consumed);
void       proto_action_free(Action *a);

// --- message builders -------------------------------------------------------
// All return bytes written, or 0 if the buffer is too small.

size_t proto_build_hello(uint8_t *buf, size_t cap, const char *name,
                         uint64_t resume_token, const char *room);
size_t proto_build_ping(uint8_t *buf, size_t cap, uint32_t nonce);
size_t proto_build_resync(uint8_t *buf, size_t cap);
size_t proto_build_welcome(uint8_t *buf, size_t cap, uint16_t seat,
                           uint64_t token, int is_host);
size_t proto_build_board(uint8_t *buf, size_t cap, const char *text, size_t len);
size_t proto_build_snapshot(uint8_t *buf, size_t cap, const void *data, size_t len);
size_t proto_build_applied(uint8_t *buf, size_t cap, uint32_t seq,
                           const Action *a);
size_t proto_build_error(uint8_t *buf, size_t cap, uint8_t code, const char *text);
size_t proto_build_pong(uint8_t *buf, size_t cap, uint32_t nonce);
size_t proto_build_timer(uint8_t *buf, size_t cap, int32_t turn_rem_ms,
                         int32_t turn_limit_ms, int32_t bid_rem_ms);

// --- message parsing --------------------------------------------------------

typedef struct {
    uint8_t        type;
    const uint8_t *body;
    size_t         body_len;
} ProtoMsg;

// A message with only a type byte and no body.
int proto_parse(const uint8_t *buf, size_t len, ProtoMsg *out);

// Decodes a HELLO body. name and room must hold MONO_NAME_LEN / MONO_ROOM_LEN
// bytes respectively (either output pointer may be NULL).
MonoStatus proto_read_hello(const ProtoMsg *m, uint16_t *version, char *name,
                            uint64_t *resume_token, char *room, size_t room_cap);
MonoStatus proto_read_applied(const ProtoMsg *m, uint32_t *seq, Action *a);
MonoStatus proto_read_error(const ProtoMsg *m, uint8_t *code, char *text,
                            size_t text_cap);
MonoStatus proto_read_u32(const ProtoMsg *m, uint32_t *v);
MonoStatus proto_read_timer(const ProtoMsg *m, int32_t *turn_rem_ms,
                            int32_t *turn_limit_ms, int32_t *bid_rem_ms);

// --- room browser / creation ------------------------------------------------

size_t proto_build_room_list_req(uint8_t *buf, size_t cap);
size_t proto_build_room_list(uint8_t *buf, size_t cap,
                             const RoomListEntry *rooms, int count);
int    proto_read_room_list(const ProtoMsg *m, RoomListEntry *out, int max);
size_t proto_build_room_create(uint8_t *buf, size_t cap,
                               const RoomSettings *rs, const char *board_text,
                               size_t board_len);
MonoStatus proto_read_room_create(const ProtoMsg *m, RoomSettings *out,
                                  char **board_text, size_t *board_len);
size_t proto_build_room_created(uint8_t *buf, size_t cap, const char *code);
MonoStatus proto_read_room_created(const ProtoMsg *m, char *code, size_t cap);

#endif
