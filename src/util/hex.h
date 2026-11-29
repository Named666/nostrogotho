#ifndef NG_HEX_H
#define NG_HEX_H
/* Lowercase hex, the encoding of ids, pubkeys and signatures (NIP-01).
 * Strict: 'A'-'F' is not a hex digit here. hex_digit_ci also takes
 * uppercase; it backs hex_to_bytes (crypto.h), whose callers either got
 * already-validated lowercase input or accept operator-written hex
 * (ratelimit ban lists). JSON \uXXXX escapes are decoded in json_lite.c. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 0..15 for '0'-'9' / 'a'-'f', else -1. */
static inline int hex_digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* 0..15 for '0'-'9' / 'a'-'f' / 'A'-'F', else -1 (one table load). */
static inline int hex_digit_ci(char c) {
    static const signed char t[256] = {
        ['0'] = 1, ['1'] = 2, ['2'] = 3, ['3'] = 4, ['4'] = 5, ['5'] = 6, ['6'] = 7, ['7'] = 8, ['8'] = 9, ['9'] = 10,
        ['a'] = 11, ['b'] = 12, ['c'] = 13, ['d'] = 14, ['e'] = 15, ['f'] = 16,
        ['A'] = 11, ['B'] = 12, ['C'] = 13, ['D'] = 14, ['E'] = 15, ['F'] = 16,
    };
    return t[(unsigned char) c] - 1;               /* stored +1 so the zero fill means "not hex" */
}

/* s[0..n) is all lowercase hex digits. */
static inline bool hex_is(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (hex_digit(s[i]) < 0) return false;
    return true;
}

/* 2*n hex digits -> n bytes; false (out partly written) on a non-digit,
 * which includes the NUL of a short string. */
static inline bool hex_decode(const char *s, size_t n, uint8_t *out) {
    for (size_t i = 0; i < n; i++) {
        int hi = hex_digit(s[2 * i]), lo = hi < 0 ? -1 : hex_digit(s[2 * i + 1]);  /* never past a NUL */
        if (lo < 0) return false;
        out[i] = (uint8_t) (hi << 4 | lo);
    }
    return true;
}

/* n bytes -> 2*n hex digits and a NUL (out holds 2*n + 1). */
static inline void hex_encode(const uint8_t *b, size_t n, char *out) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = d[b[i] >> 4]; out[2 * i + 1] = d[b[i] & 15]; }
    out[2 * n] = '\0';
}

#endif
