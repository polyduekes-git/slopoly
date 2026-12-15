#include <stdio.h>
#include <string.h>
#include "mono.h"

const char *mono_status_str(MonoStatus status)
{
    switch (status) {
    case MONO_OK:     return "ok";
    case MONO_ENOMEM: return "out of memory";
    case MONO_EINVAL: return "invalid argument";
    case MONO_EPARSE: return "parse error";
    case MONO_EBOARD: return "invalid board";
    case MONO_ENOTSUP:return "not supported";
    case MONO_EIO:    return "io error";
    case MONO_ELIMIT: return "limit exceeded";
    case MONO_EILLEGAL: return "illegal action";
    }
    return "unknown error";
}

void mono_str_copy(char *dst, size_t cap, const char *src)
{
    if (!cap) return;
    size_t i = 0;
    for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    dst[i] = '\0';
}

static const char ROOM_ALPHA[33] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";

static int room_alpha_val(char ch)
{
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    for (int i = 0; i < 32; i++)
        if (ROOM_ALPHA[i] == ch) return i;
    return -1;
}

static int parse_ipv4(const char *s, uint8_t oct[4])
{
    if (!s) return 0;
    const char *p = s;
    for (int i = 0; i < 4; i++) {
        if (*p < '0' || *p > '9') return 0;
        int v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            if (v > 255) return 0;
            p++;
        }
        oct[i] = (uint8_t)v;
        if (i < 3) {
            if (*p != '.') return 0;
            p++;
        }
    }
    return *p == '\0';
}

int mono_encode_room_code(const char *ipv4, uint16_t port, char *out, size_t cap)
{
    uint8_t oct[4];
    if (!out || cap < 12 || !parse_ipv4(ipv4, oct)) return 0;
    uint64_t val = ((uint64_t)oct[0] << 40) | ((uint64_t)oct[1] << 32) |
                   ((uint64_t)oct[2] << 24) | ((uint64_t)oct[3] << 16) |
                   (uint64_t)port;
    char raw[10];
    for (int i = 9; i >= 0; i--) {
        raw[i] = ROOM_ALPHA[val & 31u];
        val >>= 5;
    }
    snprintf(out, cap, "%.5s-%.5s", raw, raw + 5);
    return 1;
}

static int decode_room_code(const char *s, char *out, size_t cap)
{
    if (!s || !out || cap < 24) return 0;
    uint64_t val = 0;
    int digits = 0;
    for (; *s; s++) {
        if (*s == '-' || *s == ' ') continue;
        int d = room_alpha_val(*s);
        if (d < 0 || digits >= 10) return 0;
        val = (val << 5) | (uint64_t)d;
        digits++;
    }
    if (digits != 10) return 0;
    if ((val >> 48) != 0) return 0;
    uint8_t a = (uint8_t)((val >> 40) & 0xFFu);
    uint8_t b = (uint8_t)((val >> 32) & 0xFFu);
    uint8_t c = (uint8_t)((val >> 24) & 0xFFu);
    uint8_t d = (uint8_t)((val >> 16) & 0xFFu);
    uint16_t port = (uint16_t)(val & 0xFFFFu);
    if (port == 0) return 0;
    snprintf(out, cap, "%u.%u.%u.%u:%u", a, b, c, d, (unsigned)port);
    return 1;
}

int mono_resolve_join_target(const char *input, char *out, size_t cap)
{
    if (!input || !out || cap < 2) return 0;
    while (*input == ' ' || *input == '\t') input++;
    if (!*input) return 0;

    // "?join=..." link query parameter
    const char *jq = strstr(input, "join=");
    if (jq) input = jq + 5;

    // Strip ws://, wss://, http://, https://
    if (strncmp(input, "ws://", 5) == 0) input += 5;
    else if (strncmp(input, "wss://", 6) == 0) input += 6;
    else if (strncmp(input, "http://", 7) == 0) input += 7;
    else if (strncmp(input, "https://", 8) == 0) input += 8;

    // Trim trailing path/query/whitespace
    char clean[256];
    size_t len = 0;
    while (input[len] && input[len] != '/' && input[len] != '?' &&
           input[len] != '&' && input[len] != ' ' && input[len] != '\t' &&
           len + 1 < sizeof clean) {
        clean[len] = input[len];
        len++;
    }
    clean[len] = '\0';
    if (len == 0) return 0;

    if (decode_room_code(clean, out, cap)) return 1;
    mono_str_copy(out, cap, clean);
    return 1;
}
