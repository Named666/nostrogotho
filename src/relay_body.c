/* relay_body - see relay_body.h. */
#include "relay_body.h"
#include <stdlib.h>
#include <string.h>
#include "platform/ng_alloc.h"

relay_body_t *relay_body_new(const char *json, size_t len) {
    size_t sz;   /* header + json + NUL */
    if (!ng_size_add3(sizeof(relay_body_t), len, 1, &sz)) return NULL;
    relay_body_t *b = (relay_body_t *) malloc(sz);
    if (!b) return NULL;
    ng_atomic_init(&b->refs, 1);
    b->len = len;
    memcpy(b->json, json, len); b->json[len] = '\0';
    return b;
}
void relay_body_retain(relay_body_t *b, int n) { ng_atomic_fetch_add_explicit(&b->refs, n, NG_MO_RELAXED); }
void relay_body_release_n(relay_body_t *b, int n) {
    if (b && ng_atomic_fetch_sub_explicit(&b->refs, n, NG_MO_ACQ_REL) == n) free(b);
}
void relay_body_release(relay_body_t *b) {
    if (b && ng_atomic_fetch_sub(&b->refs, 1) == 1) free(b);
}
