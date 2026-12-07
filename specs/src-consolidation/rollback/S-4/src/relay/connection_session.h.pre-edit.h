#ifndef CONNECTION_SESSION_H_
#define CONNECTION_SESSION_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <mongoose.h>
#include "nostrogotho.h"
#include "relay/connection_id.h"
#include "runtime/validation_pool.h"

/* ============================================================================
 * CONNECTION_SESSION.H - Connection/Session Abstraction
 * 
 * Unified connection state owned by relay/protocol layer.
 * Replaces NIP-42's hidden global client list.
 * ============================================================================ */

typedef struct connection_session connection_session_t;

/* Opaque connection ID type (see relay/connection_id.h) */

/* Connection snapshot for hot-reload state preservation */
typedef struct connection_snapshot {
    uintptr_t id;
    void *connection;
} connection_snapshot_t;

/* Authentication state */
typedef enum {
    AUTH_STATE_NONE = 0,
    AUTH_STATE_CHALLENGED,
    AUTH_STATE_AUTHENTICATED
} auth_state_t;

/* Create a new session for a connection, returns the connection ID */
connection_id_t connection_session_create(uintptr_t connection_id,
                                          struct mg_connection *connection);

/* Destroy a session */
void connection_session_destroy(connection_session_t *session);

/* Get session by connection ID */
connection_session_t *connection_session_get(uintptr_t connection_id);

/* Get session by Mongoose connection pointer */
connection_session_t *connection_session_get_by_mg_connection(struct mg_connection *connection);

/* Get first authenticated pubkey (for backward compatibility) */
const char *connection_session_get_auth_pubkey(connection_session_t *session);

/* Set/replace first authenticated pubkey (for backward compatibility) */
bool connection_session_set_auth(connection_session_t *session, const char *pubkey);

/* Add an authenticated pubkey (supports multiple per NIP-42) */
bool connection_session_add_auth_pubkey(connection_session_t *session, const char *pubkey);

/* Check if a pubkey is authenticated for this session */
bool connection_session_has_auth_pubkey(connection_session_t *session, const char *pubkey);

/* Get number of authenticated pubkeys */
size_t connection_session_get_auth_pubkey_count(connection_session_t *session);

/* Get authenticated pubkey by index */
const char *connection_session_get_auth_pubkey_at(connection_session_t *session, size_t index);

/* Set/get challenge for NIP-42 */
bool connection_session_set_challenge(connection_session_t *session, const char *challenge);
const char *connection_session_get_challenge(connection_session_t *session);

/* Get/set authentication state */
void connection_session_set_auth_state(connection_session_t *session, auth_state_t state);
auth_state_t connection_session_get_auth_state(connection_session_t *session);

/* Store per-connection protocol state */
void connection_session_set_protocol_state(connection_session_t *session, void *state);
void *connection_session_get_protocol_state(connection_session_t *session);

/* Get connection ID */
uintptr_t connection_session_get_id(connection_session_t *session);

/* Async-validation reorder inbox (loop-thread only). NULL when no session. */
vpool_inbox_t *connection_session_validation_inbox(connection_session_t *session);

/* Get Mongoose connection */
struct mg_connection *connection_session_get_mg_connection(connection_session_t *session);

/* Iterate all active sessions */
typedef void (*connection_session_iter_fn)(connection_session_t *session, void *userdata);
void connection_session_iterate(connection_session_iter_fn fn, void *userdata);

/* Clean up all sessions */
void connection_session_cleanup_all(void);

/* Snapshot all connections for hot-reload state preservation */
size_t connection_session_snapshot(connection_snapshot_t *connections, size_t capacity);

/* Restore connections from snapshot after hot-reload */
bool connection_session_restore(const connection_snapshot_t *connections, size_t count);

/* OK coalescing: enqueue OK for batch send */
void connection_session_enqueue_ok(connection_session_t *session,
                                   const char *event_id,
                                   bool accepted,
                                   const char *message);

/* Flush a specific session's OK batch */
void connection_session_flush_ok_batch(connection_session_t *session);

/* Flush all expired OK batches (call from event loop) */
void connection_session_flush_expired_ok_batches(void *arg);

/* Durable-at-ack OKs: accepted-but-unflushed events wait here until the
 * flush containing their sequence commits. Single-threaded: entries are
 * appended in monotonic sequence order per connection and released in
 * order. Bounded by the event-cache capacity (one entry per unflushed
 * event at most); dropped with the session on disconnect. */
typedef void (*connection_session_ok_fn)(connection_id_t connection_id,
                                         const char *event_id,
                                         bool accepted,
                                         const char *message);

/* Enqueue an OK that waits for durability (seq assigned by event cache) */
void connection_session_enqueue_durable_ok(connection_session_t *session,
                                           const char *event_id,
                                           uint64_t seq);

/* Send every pending durable OK with seq <= persisted_seq (in order) */
void connection_session_flush_durable_oks(uint64_t persisted_seq,
                                          connection_session_ok_fn send_ok);

/* Pending durable OK count (introspection for tests/backpressure) */
size_t connection_session_durable_pending_count(connection_session_t *session);

/* wait_for_seq test barrier: at most one armed waiter per connection
 * (later arms overwrite). Released from the flush path when the persisted
 * sequence reaches the target; dropped with the session on disconnect. */
typedef void (*connection_session_seq_fn)(connection_id_t connection_id,
                                          uint64_t seq);

/* Arm the barrier (overwrite any pending one) */
void connection_session_arm_seq_waiter(connection_session_t *session,
                                      uint64_t target_seq);

/* Reply to every armed waiter with target <= persisted_seq, then disarm */
void connection_session_release_seq_waiters(uint64_t persisted_seq,
                                           connection_session_seq_fn send_synced);

#endif /* CONNECTION_SESSION_H_ */