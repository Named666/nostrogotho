/* keyset (NIP-86 lists): put / get / replace / delete with backward shift
 * against a brute-force model under heavy collisions; plus the NIP-86
 * parsing primitives: base64_decode (RFC 4648 vectors, padding, bad input)
 * and jl_valid (strict RFC 8259). */
#include "../src/util/keyset.c"
#include "crypto.h"
#include "json_lite.h"
#include <stdio.h>

static int fails;
#define CHECK(c, ...) do { if (c) printf("PASS " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); fails++; } printf("\n"); } while (0)

static uint64_t rng = 88172645463325252ull;
static uint64_t xr(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

int main(void) {
    keyset_t s = {0};
    uint8_t k[32];
    keyset_key(k, "abc", 3);
    CHECK(keyset_get(&s, k) == NULL, "empty set: absent");
    CHECK(keyset_put(&s, k, "r1") && !strcmp(keyset_get(&s, k), "r1"), "put / get");
    CHECK(keyset_put(&s, k, NULL) && !strcmp(keyset_get(&s, k), "") && s.n == 1, "replace (NULL stored as \"\")");
    CHECK(keyset_del(&s, k) && !keyset_get(&s, k) && s.n == 0 && !keyset_del(&s, k), "delete");
    /* model: 600 small keys (kinds: few distinct bytes -> long probe runs), random put/del */
    enum { N = 600 };
    bool in[N] = {0};
    int bad = 0;
    for (int round = 0; round < 20000; round++) {
        uint32_t v = (uint32_t) (xr() % N);
        keyset_key(k, &v, sizeof v);
        if (xr() & 1) { char val[16]; snprintf(val, sizeof val, "%u", v); if (!keyset_put(&s, k, val)) bad++; in[v] = true; }
        else { if (keyset_del(&s, k) != in[v]) bad++; in[v] = false; }
        if (round % 97 == 0) for (uint32_t i = 0; i < N; i++) {
            keyset_key(k, &i, sizeof i);
            const char *g = keyset_get(&s, k);
            char want[16]; snprintf(want, sizeof want, "%u", i);
            if (in[i] != (g != NULL) || (g && strcmp(g, want))) bad++;
        }
    }
    size_t n = 0;
    for (int i = 0; i < N; i++) n += in[i];
    CHECK(bad == 0 && s.n == n, "20000 random put/del match the model (n=%zu, bad=%d)", n, bad);
    CHECK(s.n * 2 <= s.cap, "load factor <= 1/2 (n=%zu cap=%zu)", s.n, s.cap);
    keyset_clear(&s);
    CHECK(s.cap == 0 && s.n == 0, "clear");

    uint8_t out[64];
    CHECK(base64_decode("", 0, out, sizeof out) == 0, "base64: empty");
    CHECK(base64_decode("Zm9vYmFy", 8, out, sizeof out) == 6 && !memcmp(out, "foobar", 6), "base64: foobar");
    CHECK(base64_decode("Zm9vYg==", 8, out, sizeof out) == 4 && !memcmp(out, "foob", 4), "base64: padded ==");
    CHECK(base64_decode("Zm9vYmE=", 8, out, sizeof out) == 5 && !memcmp(out, "fooba", 5), "base64: padded =");
    CHECK(base64_decode("Zm9vYg", 6, out, sizeof out) == 4, "base64: unpadded");
    CHECK(base64_decode("Zm9vYh==", 8, out, sizeof out) < 0, "base64: non-zero trailing bits refused");
    CHECK(base64_decode("Zm9v!mFy", 8, out, sizeof out) < 0, "base64: bad character refused");
    CHECK(base64_decode("Z", 1, out, sizeof out) < 0 && base64_decode("Z===", 4, out, sizeof out) < 0, "base64: bad length refused");
    CHECK(base64_decode("Zm9vYmFy", 8, out, 5) < 0, "base64: too long for the buffer refused");

    const char *good[] = { "{}", " [1, -2.5e+3, true, false, null, \"a\\u00e9\\n\"] ", "{\"method\":\"x\",\"params\":[[],{}]}", "0", "\"s\"" };
    const char *bad_json[] = { "", "{", "{\"a\":}", "[1,]", "{\"a\" 1}", "[01]", "[1.]", "\"\x01\"", "\"\\x\"", "[1] [2]", "tru", "[\"\\u12\"]", "{1:2}" };
    int g = 0, b = 0;
    for (size_t i = 0; i < sizeof good / sizeof *good; i++) g += jl_valid(good[i], strlen(good[i]));
    for (size_t i = 0; i < sizeof bad_json / sizeof *bad_json; i++) b += !jl_valid(bad_json[i], strlen(bad_json[i]));
    CHECK(g == (int) (sizeof good / sizeof *good), "jl_valid accepts valid JSON (%d)", g);
    CHECK(b == (int) (sizeof bad_json / sizeof *bad_json), "jl_valid refuses malformed JSON (%d)", b);
    char deep[200]; memset(deep, '[', 100); memset(deep + 100, ']', 100);
    CHECK(!jl_valid(deep, 200), "jl_valid: nesting over 64 refused");
    printf("%s\n", fails ? "FAILED" : "ALL PASS");
    return fails != 0;
}
