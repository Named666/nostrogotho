/* negentropy - C99 port of the Negentropy set-reconciliation protocol,
 * version 1 (0x61), as used by NIP-77.
 *
 * Port of hoytech/negentropy (C++ reference, commit fe0bb8a), (C) 2023 Doug
 * Hoyte, MIT license - see thirdparty/VENDOR.md. Byte-for-byte identical
 * output to the reference with the Vector storage (tests/test_negentropy.py
 * runs both reference harnesses against tools/neg_harness.c).
 *
 * Items are (timestamp, 32-byte id) ordered by timestamp, then id. A
 * storage is filled, sealed (sorted, duplicates dropped) and then only
 * read, so one sealed storage may serve one session at a time without
 * locks. Fingerprints are computed over ranges (O(range), as the
 * reference Vector storage), so a session needs 40 bytes per item.
 *
 * Errors: functions return false and set *err to a static message
 * (malformed input, allocation failure, protocol misuse); the session must
 * then be discarded. */
#ifndef NEGENTROPY_H_
#define NEGENTROPY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NEG_PROTOCOL_VERSION 0x61
#define NEG_ID_SIZE 32
#define NEG_FP_SIZE 16

typedef struct { uint64_t ts; uint8_t id[NEG_ID_SIZE]; } neg_item_t;

typedef struct {
    neg_item_t *items;
    size_t n, cap;
    bool sealed;
} neg_storage_t;

typedef struct { uint8_t *p; size_t len, cap; bool oom; } neg_buf_t;

/* ids collected by the initiator (have = only here, need = only there) */
typedef struct { uint8_t (*v)[NEG_ID_SIZE]; size_t n, cap; } neg_ids_t;

typedef struct {
    const neg_storage_t *st;
    uint64_t frame_limit;          /* 0 = unlimited, else >= 4096 */
    bool initiator;
    uint64_t last_in, last_out;
} neg_t;

void neg_storage_init(neg_storage_t *s);
void neg_storage_free(neg_storage_t *s);
bool neg_storage_reserve(neg_storage_t *s, size_t n);
bool neg_storage_add(neg_storage_t *s, uint64_t ts, const uint8_t id[NEG_ID_SIZE]);
void neg_storage_seal(neg_storage_t *s);

void neg_buf_free(neg_buf_t *b);
void neg_ids_free(neg_ids_t *ids);

bool neg_init(neg_t *ne, const neg_storage_t *st, uint64_t frame_limit, const char **err);
/* Initiator: the first message. */
bool neg_initiate(neg_t *ne, neg_buf_t *out, const char **err);
/* Responder: the reply to query. */
bool neg_reconcile(neg_t *ne, const uint8_t *q, size_t qlen, neg_buf_t *out, const char **err);
/* Initiator: process a reply; out->len == 1 (version byte only) = done. */
bool neg_reconcile_ids(neg_t *ne, const uint8_t *q, size_t qlen, neg_buf_t *out,
                       neg_ids_t *have, neg_ids_t *need, const char **err);

#endif
