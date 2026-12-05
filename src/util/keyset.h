/* keyset - a hash set of fixed 32-byte keys, each with an optional string.
 *
 * Open addressing with linear probing, at most half full, backward-shift
 * deletion (no tombstones). Keys shorter than 32 bytes (a kind, an IP
 * address) are zero-padded by the caller (keyset_key). Not thread-safe: the
 * owner guards it (NIP-86 keeps its sets behind one rwlock).
 *
 * keyset_put copies the value (NULL is stored as ""); keyset_get returns the
 * stored value or NULL when the key is absent. Iterate with
 *     for (size_t i = 0; i < s->cap; i++) if (s->slots[i].used) ...
 */
#ifndef KEYSET_H_
#define KEYSET_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t key[32];
    bool used;
    char *val;
} keyset_slot_t;

typedef struct {
    keyset_slot_t *slots;
    size_t cap, n;                      /* cap: 0 or a power of two */
} keyset_t;

/* key = the first n bytes of data, zero-padded to 32 (n <= 32). */
void keyset_key(uint8_t key[32], const void *data, size_t n);

bool keyset_put(keyset_t *s, const uint8_t key[32], const char *val);   /* false: out of memory */
bool keyset_del(keyset_t *s, const uint8_t key[32]);                    /* true: it was there */
const char *keyset_get(const keyset_t *s, const uint8_t key[32]);
void keyset_clear(keyset_t *s);                                         /* frees everything */

#endif /* KEYSET_H_ */
