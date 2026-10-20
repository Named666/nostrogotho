#ifndef RELAY_H_
#define RELAY_H_

#include <stdbool.h>
#include <signal.h>
#include <time.h>
#include <mongoose.h>
#include "storage.h"
#include "nips/nip_capability.h"
#include "relay/config.h"
#include "nhr.h"
#include "runtime/threadsync.h"
#include "subscriptions/subscription_manager.h"

/* Forward declaration for event cache */
typedef struct event_cache event_cache_t;

/* Forward declarations for worker pools (owned by relay, see below). */
typedef struct validation_pool validation_pool_t;
typedef struct fanout_worker fanout_worker_t;
typedef struct writer writer_t;

/* ============================================================================
 * RELAY.H - Relay Runtime Context
 * 
 * The relay_t aggregates all runtime state and provides lifecycle management.
 * This replaces the global state scattered across the transport layer.
 * ============================================================================ */

struct relay {
    relay_config_t config;
    storage_context_t *storage;
    struct mg_mgr manager;
    volatile sig_atomic_t stop_requested;
    subscription_manager_t *subscriptions;
    nip_registry_t *nip_registry;
    Nhr_Runtime *host_runtime;
    uintptr_t next_connection_id;
    char watched_module_path[1024];
    time_t watched_module_mtime;
    long watched_module_size;
    uint64_t watched_module_hash;
    bool watched_module_pending;
    time_t pending_module_mtime;
    long pending_module_size;
    uint64_t pending_module_hash;
    event_cache_t *event_cache;
    /* Worker pools (NULL = single-threaded loop path). Created by
     * relay_runtime_start() once the Mongoose manager exists (mg_wakeup
     * needs it), joined by relay_runtime_stop() before mg_mgr_free.
     * Destroyed before subscriptions/event_cache: workers borrow the
     * subscription manager and never touch the cache. */
    validation_pool_t *validation_pool;
    fanout_worker_t *fanout_worker;
    unsigned long wake_conn_id; /* listener conn id for mg_wakeup target */
    /* Storage writer: SOLE database writer (group commit off the loop).
     * The ring is its queue (borrowed-pointer batches). NULL on the
     * writer-less path (embedders/tests), where flushes stay synchronous.
     * Loop mirrors persisted_seq from completions; never touches SQLite
     * writes except rare kind-handler sections under storage_write_lock. */
    writer_t *writer;
    bool flush_in_flight;      /* one outstanding writer batch at most */
    uint64_t flush_started_us; /* stale-inflight watchdog */
    rmutex_t flush_lock;       /* guards in_flight + waiter condvar */
    rcond_t flush_cond;        /* signaled on every writer completion */
};

typedef struct relay relay_t;

/* Create and initialize a new relay instance */
relay_t *relay_create(const relay_config_t *config, storage_context_t *storage);

/* NOTE: the event loop lives in relay.c (relay_run).
 * relay_t owns dispatch + state, never the loop. */

/* Run the Mongoose event loop until relay_stop() is called.
 *
 * `relay` must be a relay created by relay_create(). When
 * relay->config.hot_reload_enabled is set, the published module path is
 * taken from relay->config.hot_reload_module_path and the reload watcher
 * is armed once the manager exists.
 *
 * Returns false when the loop could not be started (invalid port, listen
 * failure) and true after a normal shutdown. */
bool relay_run(relay_t *relay);

/* Send a complete JSON frame over a WebSocket connection. This is the
 * sole owner of WebSocket frame sending; upper layers call this and never
 * touch Mongoose transport directly. No-op on NULLs. */
void relay_send_frame(struct mg_connection *connection, const char *json);

/* Stop the relay event loop */
void relay_stop(relay_t *relay);

/* Start worker pools (validation + fanout) once the Mongoose manager and
 * listener exist. Transport calls this after mg_http_listen; safe to call
 * when counts are 0 (stays single-threaded) or when mg_wakeup_init fails
 * (logs, stays single-threaded). Idempotent. */
void relay_runtime_start(relay_t *relay, struct mg_connection *listener);

/* Join worker threads and drop pools. Call before mg_mgr_free (transport)
 * and before subscriptions/event_cache teardown (relay_destroy).
 * Idempotent. */
void relay_runtime_stop(relay_t *relay);

/* Destroy and free relay instance */
void relay_destroy(relay_t *relay);

/* Schedule the maintenance timer from registered NIP maintenance
 * capabilities. Idempotent per event loop; the smallest requested interval
 * drives the timer and every tick runs ALL maintenance handlers. */
void relay_schedule_maintenance(relay_t *relay);

/* Handle new WebSocket connection */
void relay_on_connect(relay_t *relay, struct mg_connection *connection);

/* Handle WebSocket disconnection */
void relay_on_disconnect(relay_t *relay, struct mg_connection *connection);

/* Handle HTTP request (for NIP-11) */
bool relay_handle_http(relay_t *relay, struct mg_connection *connection, 
                       struct mg_http_message *request);

/* Initialize NHR (hot reload) runtime with the given module path */
bool relay_init_hot_reload(relay_t *relay, const char *module_path);

/* Arm the hot-reload watch timer. Must be called after the Mongoose manager
 * is initialized (arming earlier is wiped by mg_mgr_init). relay_run calls
 * this in hot mode; no-op when hot reload is disabled. */
void relay_arm_hot_watch(relay_t *relay);

/* Arm the event-cache group-commit flush timer. Must be called after the
 * final mg_mgr_init (relay_run); arming in relay_create alone is wiped
 * by the transport re-init. Idempotent-ish: safe to call when the
 * manager was freshly init'ed. */
void relay_arm_event_cache_flush(relay_t *relay);

/* Send a JSON message to a connection by opaque ID. Relay-owned transport
 * bridge for NIP capabilities: NIP code never sees Mongoose. No-op when the
 * connection is unknown. Safe to call during capability dispatch. */
void relay_send_json(connection_id_t connection_id, const char *json);

/* Atomically re-point the host capability table at the active module
 * generation (clear + register). No-op without an active hot-reload module.
 * Called at startup (relay_init_hot_reload) and after every activation or
 * rollback so changed/added/removed NIPs take effect without restart.
 * Runs synchronously on the event-loop thread; no dispatch runs mid-swap. */
void relay_hot_swap_capabilities(relay_t *relay);

/* Mongoose event handler for transport layer */
void relay_event_handler(struct mg_connection *connection, int event, void *event_data);

#endif /* RELAY_H_ */