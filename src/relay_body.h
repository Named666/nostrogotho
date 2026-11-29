#ifndef NG_RELAY_BODY_H
#define NG_RELAY_BODY_H
/* relay_body - a refcounted immutable byte string (util): one serialized
 * event shared by every delivery of a broadcast and by the query cache. */
#include <stddef.h>
#include "platform/ng_atomic.h"

/* Immutable, refcounted serialized event object ("{...}") shared by every
 * delivery of one broadcast: serialized once, framed per subscription with a
 * small prefix, and written with zero copies. */
typedef struct relay_body {
    ng_atomic_int refs;
    size_t len;
    char json[];
} relay_body_t;
relay_body_t *relay_body_new(const char *json, size_t len);
void relay_body_retain(relay_body_t *b, int n);
void relay_body_release(relay_body_t *b);
void relay_body_release_n(relay_body_t *b, int n);   /* drop n references at once */

#endif
