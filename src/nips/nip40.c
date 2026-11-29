#include "nip40.h"
#include "event_tags.h"
#include "nip_plugin.h"
#include "../storage.h"
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>

/* ============================================================================
 * NIP-40: Expiration Timestamp
 *
 * Events may carry an ["expiration", "<unix timestamp>"] tag. Relays:
 *   - SHOULD drop any events published to them if they are expired,
 *   - SHOULD NOT send expired events to clients, even if they are stored.
 *
 * Expiration does not affect the storage of ephemeral events (kinds
 * 20000-29999), which are never stored in the first place.
 * ============================================================================ */

/* nip40_event_is_expired - the event's earliest valid expiration
 * (event_expiration) has passed. NULL-safe. */
bool nip40_event_is_expired(const event_t *event) {
    time_t at;
    return event_expiration(event, &at) && at <= time(NULL);
}

/* nip40_garbage_collect - Background sweep of NIP-40 expired events.
 *
 * Callback for a periodic relay timer. Runs on the storage writer path (so it never races the storage backend) and asks the storage
 * layer to delete every event whose expiration timestamp has passed.
 *
 * The storage layer is best-effort; we only log the outcome and never fail
 * the server on a purge error.
 *
 * Args:
 *   arg - storage_context_t* (the backend to sweep). May be NULL / may lack
 *         purge_expired(); either case is a no-op.
 */
void nip40_garbage_collect(void *arg) {
    storage_context_t *storage = (storage_context_t *) arg;
    if (!storage || !storage->purge_expired) return;

    size_t deleted = 0;
    bool ok = storage->purge_expired(time(NULL), &deleted);
    if (deleted > 0) fprintf(stdout, "[NIP-40 GC] deleted %zu expired event(s)\n", deleted);
    if (!ok) fprintf(stderr, "NIP-40 GC: purge failed\n");
}

/* ============================================================================
 * Plugin registration
 *
 * NIP-40 participates in the relay entirely through the plugin hooks below.
 * Removing nip40.c from the build removes: publication-time expiry checks,
 * per-delivery expiry filtering, the background GC sweep — nothing else in
 * the relay references this module.
 * ============================================================================ */

/* Publish policy: "Relays SHOULD drop any events that are published to them
 * if they are expired." */
static bool nip40_accept_publish(relay_conn_t *connection,
                                 const event_t *event,
                                 char *reason, size_t reason_size,
                                 void *ctx) {
    (void) connection;
    (void) ctx;
    if (nip40_event_is_expired(event)) {
        snprintf(reason, reason_size, "invalid: event is expired");
        return false;
    }
    return true;
}

/* Delivery policy: "Relays SHOULD NOT send expired events to clients, even
 * if they are stored." */
static bool nip40_can_deliver(const event_t *event, relay_conn_t *connection,
                              void *ctx) {
    (void) connection;
    (void) ctx;
    return !nip40_event_is_expired(event);
}

/* Maintenance: periodic sweep of stored expired events. */
static void nip40_plugin_timer(storage_context_t *storage, void *ctx) {
    (void) ctx;
    nip40_garbage_collect(storage);
}

static bool nip40_cache_unsafe(const event_t *event, void *ctx) {
    (void) ctx;
    return event_has_tag(event, "expiration", NULL);   /* delivery depends on the time */
}

static nip_plugin_t nip40_plugin = {
    .name = "nip40",
    .cache_unsafe = nip40_cache_unsafe,
    .accept_publish = nip40_accept_publish,
    .can_deliver = nip40_can_deliver,
    .timer = nip40_plugin_timer,
    .timer_interval_ms = 60 * 1000,
};

__attribute__((constructor)) static void nip40_register_at_startup(void) {
    nip_plugin_register(&nip40_plugin);
}
