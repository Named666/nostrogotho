/* ring.c (Phase E keyspace): interval math with wraparound, Chord successor
 * ownership on the ARCHITECTURE-1.md 7.2 toy vector (in 256 bits), token and
 * tag-key derivations against fixed SHA-256 vectors, virtual shard ranges,
 * split consistency and a brute-force cross-check. */
#include "../src/util/ring.c"
#include <stdio.h>

static int fails;
#define CHECK(c, ...) do { if (c) printf("PASS " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); fails++; } printf("\n"); } while (0)

static void key(uint8_t k[32], uint8_t top, uint8_t fill) { memset(k, fill, 32); k[0] = top; }

static uint64_t rng = 88172645463325252ull;
static uint64_t xr(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static void rnd(uint8_t k[32]) { for (int i = 0; i < 32; i += 8) { uint64_t v = xr(); memcpy(k + i, &v, 8); } }

int main(void) {
    uint8_t a[32], b[32], c[32], k[32];
    /* toy vector: A=0x20, B=0x90, C=0xE0, then X=0x60 joins (top byte; rest 0) */
    uint8_t toks[4][32]; int own[4] = { 'A', 'B', 'C', 'X' };
    key(toks[0], 0x20, 0); key(toks[1], 0x90, 0); key(toks[2], 0xE0, 0); key(toks[3], 0x60, 0);
    ring_t r3, r4;
    CHECK(ring_build(&r3, (const uint8_t (*)[32]) toks, own, 3), "build 3-node ring");
    CHECK(ring_build(&r4, (const uint8_t (*)[32]) toks, own, 4), "build 4-node ring");
    key(k, 0x50, 0);
    CHECK(r3.owner[ring_successor(&r3, k)] == 'B', "before join: B owns (0x20, 0x90]");
    struct { uint8_t top; int want; } tv[] = { { 0x20, 'A' }, { 0x21, 'X' }, { 0x60, 'X' }, { 0x61, 'B' }, { 0x90, 'B' } };
    for (size_t i = 0; i < sizeof tv / sizeof tv[0]; i++) {
        key(k, tv[i].top, 0);
        CHECK(r4.owner[ring_successor(&r4, k)] == tv[i].want, "toy vector key 0x%02x -> %c", tv[i].top, tv[i].want);
    }
    key(k, 0xF0, 0);
    CHECK(r4.owner[ring_successor(&r4, k)] == 'A', "wraparound: 0xF0 -> A (past 0xE0)");
    key(k, 0x00, 0);
    CHECK(r4.owner[ring_successor(&r4, k)] == 'A', "key 0 -> smallest token A");
    size_t ix = ring_successor(&r4, toks[3]);
    CHECK(r4.owner[ring_predecessor(&r4, ix)] == 'A' && r4.owner[ring_successor(&r4, toks[3])] == 'X', "pred(X) = A, X covers (A, X]");
    /* interval math */
    key(a, 0x20, 0); key(b, 0x60, 0);
    key(k, 0x20, 0); CHECK(!ring_in_interval(k, a, b), "(lo, hi]: lo excluded");
    key(k, 0x60, 0); CHECK(ring_in_interval(k, a, b), "(lo, hi]: hi included");
    key(c, 0xE0, 0);
    key(k, 0xF0, 0); CHECK(ring_in_interval(k, c, a), "wrapping interval (0xE0, 0x20] holds 0xF0");
    key(k, 0x10, 0); CHECK(ring_in_interval(k, c, a), "wrapping interval holds 0x10");
    key(k, 0x50, 0); CHECK(!ring_in_interval(k, c, a), "wrapping interval excludes 0x50");
    CHECK(ring_in_interval(k, a, a), "lo == hi: the whole ring (single node)");
    /* duplicates refused */
    uint8_t dup[2][32]; int down[2] = { 1, 2 }; key(dup[0], 7, 7); key(dup[1], 7, 7);
    ring_t rd; CHECK(!ring_build(&rd, (const uint8_t (*)[32]) dup, down, 2), "duplicate token refused");
    /* derivations */
    uint8_t db[32], pk[32], t[32]; char hex[65];
    memset(db, 0x11, 32); memset(pk, 0x22, 32);
    ring_node_token(db, pk, t); hex_encode(t, 32, hex);
    CHECK(strcmp(hex, "ab6759c16fc9168d4c9b8e703ddd5a1aa81522c3336241d4b0bf976f162ecb7d") == 0, "node token vector %s", hex);
    ring_tag_key("t", "nostr", t); hex_encode(t, 32, hex);
    CHECK(strcmp(hex, "a689fdf408287d9e1d61f356b3717ec9f95efd5b65188bff810e39465b649240") == 0, "tag key vector %s", hex);
    uint8_t back[32];
    CHECK(ring_from_hex(hex, back) && memcmp(back, t, 32) == 0, "hex round trip");
    CHECK(!ring_from_hex("ABCD", back), "uppercase / short hex refused");
    /* virtual shards */
    uint8_t f[32], l[32];
    vshard_range(0x5, 4, f, l);
    CHECK(f[0] == 0x50 && f[31] == 0 && l[0] == 0x5f && l[1] == 0xff && l[31] == 0xff, "bits 4: shard 5 = [0x50.., 0x5fff..]");
    key(k, 0x5a, 0x33); CHECK(vshard_of(k, 4) == 5 && vshard_of(k, 8) == 0x5a && vshard_of(k, 0) == 0, "vshard_of by top bits");
    vshard_range(0, 0, f, l);
    CHECK(f[0] == 0 && l[0] == 0xff && l[31] == 0xff, "bits 0: one shard, whole keyspace");
    vshard_range(0xABCDEF, 24, f, l);
    CHECK(f[0] == 0xAB && f[2] == 0xEF && f[3] == 0 && l[2] == 0xEF && l[3] == 0xff, "bits 24");
    /* toy vector by shard: tokens at a shard's last key reproduce 7.2 exactly */
    uint8_t vt[4][32];
    for (int i = 0; i < 4; i++) { vshard_range(toks[i][0], 8, f, l); memcpy(vt[i], l, 32); }
    ring_t rv; ring_build(&rv, (const uint8_t (*)[32]) vt, own, 4);
    int ok = vshard_owner(&rv, 0x20, 8) == 'A' && vshard_owner(&rv, 0x21, 8) == 'X' && vshard_owner(&rv, 0x60, 8) == 'X'
          && vshard_owner(&rv, 0x61, 8) == 'B' && vshard_owner(&rv, 0x90, 8) == 'B' && vshard_owner(&rv, 0xF0, 8) == 'A';
    CHECK(ok, "shard owners (bits 8, tokens on shard ends) = toy vector");
    /* random cross-check: successor == brute force; every key of a shard
     * without an inner token has the shard's owner; a split keeps owners */
    enum { NN = 37 };
    uint8_t rt[NN][32]; int ro[NN];
    for (int i = 0; i < NN; i++) { rnd(rt[i]); ro[i] = i; }
    ring_t rr; ring_build(&rr, (const uint8_t (*)[32]) rt, ro, NN);
    int bad = 0, bad2 = 0;
    for (int it = 0; it < 20000; it++) {
        rnd(k);
        int best = -1;
        for (int i = 0; i < NN; i++)
            if (ring_cmp(rt[i], k) >= 0 && (best < 0 || ring_cmp(rt[i], rt[best]) < 0)) best = i;
        if (best < 0) { best = 0; for (int i = 1; i < NN; i++) if (ring_cmp(rt[i], rt[best]) < 0) best = i; }
        if (rr.owner[ring_successor(&rr, k)] != best) bad++;
        int bits = 12;
        uint32_t s = vshard_of(k, bits);
        vshard_range(s, bits, f, l);
        size_t si = ring_successor(&rr, f);
        bool inner = ring_cmp(rr.tok[si], f) >= 0 && ring_cmp(rr.tok[si], l) < 0;
        if (!inner && rr.owner[ring_successor(&rr, k)] != vshard_owner(&rr, s, bits)) bad2++;
        if (!inner && (vshard_owner(&rr, s * 2, bits + 1) != vshard_owner(&rr, s, bits) ||
                       vshard_owner(&rr, s * 2 + 1, bits + 1) != vshard_owner(&rr, s, bits))) bad2++;
    }
    CHECK(bad == 0, "20000 random keys: binary-search successor == brute force (%d bad)", bad);
    CHECK(bad2 == 0, "shards without an inner token: one owner for all keys, kept by a split (%d bad)", bad2);
    ring_free(&r3); ring_free(&r4); ring_free(&rv); ring_free(&rr);
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
