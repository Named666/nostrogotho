/* keyset - see keyset.h. */
#include "keyset.h"

#include <stdlib.h>
#include <string.h>

void keyset_key(uint8_t key[32], const void *data, size_t n) {
    memset(key, 0, 32);
    memcpy(key, data, n < 32 ? n : 32);
}

/* Mix all 32 bytes: ids and pubkeys are uniform, kinds and IPs are not. */
static size_t slot_of(const keyset_t *s, const uint8_t key[32]) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 32; i++) h = (h ^ key[i]) * 1099511628211ull;
    h ^= h >> 29;
    return (size_t) h & (s->cap - 1);
}

static keyset_slot_t *find(const keyset_t *s, const uint8_t key[32]) {
    if (!s->cap) return NULL;
    for (size_t i = slot_of(s, key);; i = (i + 1) & (s->cap - 1)) {
        if (!s->slots[i].used) return NULL;
        if (memcmp(s->slots[i].key, key, 32) == 0) return &s->slots[i];
    }
}

static bool grow(keyset_t *s) {
    size_t nc = s->cap ? s->cap * 2 : 16;
    keyset_slot_t *ns = (keyset_slot_t *) calloc(nc, sizeof(*ns));
    if (!ns) return false;
    keyset_t t = { ns, nc, 0 };
    for (size_t i = 0; i < s->cap; i++) {
        if (!s->slots[i].used) continue;
        size_t j = slot_of(&t, s->slots[i].key);
        while (ns[j].used) j = (j + 1) & (nc - 1);
        ns[j] = s->slots[i];
    }
    free(s->slots);
    s->slots = ns; s->cap = nc;
    return true;
}

bool keyset_put(keyset_t *s, const uint8_t key[32], const char *val) {
    size_t vl = val ? strlen(val) : 0;
    char *v = (char *) malloc(vl + 1);
    if (!v) return false;
    memcpy(v, val ? val : "", vl + 1);
    keyset_slot_t *e = find(s, key);
    if (e) { free(e->val); e->val = v; return true; }
    if ((s->n + 1) * 2 > s->cap && !grow(s)) { free(v); return false; }
    size_t i = slot_of(s, key);
    while (s->slots[i].used) i = (i + 1) & (s->cap - 1);
    memcpy(s->slots[i].key, key, 32);
    s->slots[i].used = true;
    s->slots[i].val = v;
    s->n++;
    return true;
}

bool keyset_del(keyset_t *s, const uint8_t key[32]) {
    keyset_slot_t *e = find(s, key);
    if (!e) return false;
    size_t mask = s->cap - 1, i = (size_t) (e - s->slots);
    free(e->val);
    /* Backward shift: move later entries of the probe run into the hole
     * when their home slot is not cyclically in (hole, j]. */
    for (size_t j = (i + 1) & mask; s->slots[j].used; j = (j + 1) & mask) {
        size_t h = slot_of(s, s->slots[j].key);
        bool stays = i <= j ? (i < h && h <= j) : (i < h || h <= j);
        if (stays) continue;
        s->slots[i] = s->slots[j];
        i = j;
    }
    memset(&s->slots[i], 0, sizeof(s->slots[i]));
    s->n--;
    return true;
}

const char *keyset_get(const keyset_t *s, const uint8_t key[32]) {
    const keyset_slot_t *e = find(s, key);
    return e ? e->val : NULL;
}

void keyset_clear(keyset_t *s) {
    for (size_t i = 0; i < s->cap; i++) if (s->slots[i].used) free(s->slots[i].val);
    free(s->slots);
    s->slots = NULL; s->cap = s->n = 0;
}
