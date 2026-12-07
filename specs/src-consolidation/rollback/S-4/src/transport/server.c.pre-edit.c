#include <mongoose.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "relay/relay.h"
#include "transport/server.h"

/* ============================================================================
 * TRANSPORT/SERVER.C - Pure Mongoose transport adapter.
 *
 * Owns the event loop, listener socket, and raw frame sending. All protocol
 * decisions (parse/dispatch/policy/query) live in relay_t; module reload
 * watching lives in relay.c. 
 * ============================================================================ */

void transport_send_json(struct mg_connection *connection, const char *json) {
    if (connection && json) {
        mg_ws_send(connection, json, strlen(json), WEBSOCKET_OP_TEXT);
    }
}

/* Single transport loop for both the plain and the hot-reload variants.
 * `hot` only adds the module-path bookkeeping and the reload watcher; the
 * listen/poll/teardown sequence is identical. */
bool server_run_impl(int port, relay_t *relay, bool hot,
                     const char *published_module_path) {
    char listen_url[64];
    if (!relay) return false;
    if (hot && (!published_module_path || strlen(published_module_path) >=
                sizeof(relay->watched_module_path))) return false;
    if (port < 1 || port > 65535) return false;

    if (hot) {
        /* Module reload watching is owned by relay_init_hot_reload; this
         * function only records the published path and runs the loop. */
        snprintf(relay->watched_module_path, sizeof(relay->watched_module_path), "%s",
                 published_module_path);
    }

    snprintf(listen_url, sizeof(listen_url), "ws://0.0.0.0:%d", port);

    /* relay->stop_requested is zeroed by relay_create and must not be reset
     * here: a SIGINT arriving between relay_create and this call has to
     * survive into the loop below. */
    mg_mgr_init(&relay->manager);

    struct mg_connection *listener =
        mg_http_listen(&relay->manager, listen_url, relay_event_handler, relay);
    if (!listener) {
        mg_mgr_free(&relay->manager);
        return false;
    }

    /* Worker pools need the manager (mg_wakeup) + listener id (wake
     * target). No-op when thread counts are 0. */
    relay_runtime_start(relay, listener);

    /* Relay-owned NIP maintenance shares this loop. */
    relay_schedule_maintenance(relay);
    if (hot) {
        /* Arm the reload watcher now that the manager exists (arming earlier
         * would be wiped by mg_mgr_init above). No-op without hot reload. */
        relay_arm_hot_watch(relay);
    }
    /* Same wipe rule for the cache flush timer (see relay_arm_hot_watch). */
    relay_arm_event_cache_flush(relay);

    while (!relay->stop_requested) {
        mg_mgr_poll(&relay->manager, 10);
        connection_session_flush_expired_ok_batches(relay);
    }

    /* Join workers before freeing the manager they signal. */
    relay_runtime_stop(relay);
    mg_mgr_free(&relay->manager);
    return true;
}