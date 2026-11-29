#ifndef RELAY_CONN_H_
#define RELAY_CONN_H_

/* ============================================================================
 * relay_conn - transport-neutral connection handle.
 *
 * The relay core and every NIP plugin talk to clients only through this
 * opaque handle; the transport (ngws: uSockets + in-tree RFC 6455) lives
 * behind it.
 *
 * Threading contract:
 *   - A connection is pinned to one worker ("shard"). All protocol callbacks
 *     for that connection (on_connect/on_message/on_disconnect, delivery
 *     checks for its subscriptions) run on that worker, in order.
 *   - relay_conn_send()/relay_conn_close() are safe from any thread; frames
 *     are queued to the owning I/O loop.
 *   - The handle stays valid (refcounted) until the backend has delivered
 *     on_disconnect AND every in-flight job referencing it has finished.
 *   - Slots: relay_conn_slot_alloc at startup only; get/set on the
 *     connection's shard thread.
 * Ownership: send copies json; send_event takes its own body reference
 * when it queues the frame. Sends on a closed connection are dropped
 * (normal: the client is gone). relay_body_new returns NULL on allocation
 * failure; the caller then skips that delivery.
 * ============================================================================ */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "platform/ng_atomic.h"

typedef struct relay_conn relay_conn_t;

#define RELAY_CONN_MAX_SLOTS 2   /* plugins with per-connection state: nip42, nip77 */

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

void relay_conn_send(relay_conn_t *conn, const char *json, size_t len);
void relay_conn_close(relay_conn_t *conn);
/* Send ["EVENT",<sub_json>,<body>]. sub_json is the already JSON-encoded
 * subscription id (with quotes). A backend may batch the references it
 * takes on queued bodies (one atomic per run of sends of the same body):
 * call relay_conn_commit_bodies() before dropping the caller's own
 * reference to a body passed here. */
void relay_conn_send_event(relay_conn_t *conn, const char *sub_json, size_t sub_len, relay_body_t *body);
/* Take every reference this thread's queued sends still owe (no-op for a
 * backend that does not batch). */
void relay_conn_commit_bodies(void);
void relay_conn_set_body_commit(void (*fn)(void));
const char *relay_conn_peer(const relay_conn_t *conn);

/* Per-connection plugin storage (O(1), no global lists/locks). Allocate a
 * slot once at startup (plugin constructor/init), then get/set per conn. */
int relay_conn_slot_alloc(void);
void *relay_conn_get_slot(const relay_conn_t *conn, int slot);
bool relay_conn_set_slot(relay_conn_t *conn, int slot, void *value);   /* false: out of memory */

#endif /* RELAY_CONN_H_ */
