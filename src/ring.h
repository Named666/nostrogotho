/* ring - NIP-666 keyspace, Chord ownership candidates and local virtual
 * shards (docs/ARCHITECTURE-1.md 7.2 / 7.7, Phase E).
 *
 * Every coordinate is an unsigned big-endian 256-bit integer (32 bytes).
 * Keys per logical namespace (independent partitions, 7.7):
 *   author  the raw 32-byte author public key (not rehashed)
 *   event   the raw 32-byte event id
 *   tag     SHA256("nip666:tag:v1" || name || 0x00 || value)
 * Node ring token: SHA256("nip666:node:v1" || database_id[32] || node_pubkey[32]).
 *
 * Chord candidate: the clockwise successor of k among the ring tokens (the
 * first token >= k, wrapping to the smallest); node N covers (pred(N), N].
 *
 * Virtual shards: the 2^bits equal, contiguous ranges of the keyspace named
 * by the key's top `bits` bits (0 <= bits <= 24). A shard is the unit that
 * is exported, transferred and owned; its candidate owner is the successor
 * of the shard's LAST key, so a whole shard always has one candidate and a
 * split (bits + 1) keeps both halves' owners consistent with the parent
 * whenever no token falls inside it.
 *
 * Pure functions, no state, no allocation except ring_build: nothing here
 * runs unless a caller asks (zero cost when distribution is off). */
#ifndef RING_H_
#define RING_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RING_MAX_BITS 24

int ring_cmp(const uint8_t a[32], const uint8_t b[32]);
/* k in (lo, hi] on the ring (wraparound); lo == hi is the whole ring. */
bool ring_in_interval(const uint8_t k[32], const uint8_t lo[32], const uint8_t hi[32]);

void ring_node_token(const uint8_t database_id[32], const uint8_t node_pubkey[32], uint8_t out[32]);
void ring_tag_key(const char *name, const char *value, uint8_t out[32]);

typedef struct {
    uint8_t (*tok)[32];   /* sorted ascending, unique */
    int *owner;           /* caller's node index per token */
    size_t n;
} ring_t;

/* Copy and sort n tokens (owner[i] belongs to tokens[i]); false on a
 * duplicate token (two nodes may not share a coordinate) or OOM. */
bool ring_build(ring_t *r, const uint8_t (*tokens)[32], const int *owners, size_t n);
void ring_free(ring_t *r);
/* Index of k's successor token (n must be > 0). */
size_t ring_successor(const ring_t *r, const uint8_t k[32]);
/* Index of the token before token i (its interval is (pred, tok[i]]). */
size_t ring_predecessor(const ring_t *r, size_t i);

/* Virtual shards. */
uint32_t vshard_of(const uint8_t k[32], int bits);
void vshard_range(uint32_t shard, int bits, uint8_t first[32], uint8_t last[32]);
/* Candidate owner index (r->owner[...]) of a virtual shard. */
int vshard_owner(const ring_t *r, uint32_t shard, int bits);

/* 64 lowercase hex <-> 32 bytes (false on bad hex). */
bool ring_from_hex(const char *hex, uint8_t out[32]);
void ring_to_hex(const uint8_t k[32], char out[65]);

#endif
