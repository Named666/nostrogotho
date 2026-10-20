#include "relay/relay.h"
#include "event_cache.h"
#include "nips/nip_capability.h"
#include "protocol/tag_iter.h"
#include "crypto.h"
#include "runtime/validation_pool.h"
#include "runtime/fanout_worker.h"
#include "runtime/writer.h"
#include "json_util.h"
#include "nostrogotho.h"
#include "subscriptions/subscription_manager.h"
#include "relay/connection_session.h"
#include "protocol/protocol.h"
#include "protocol/event_tags.h"
#include "nhr.h"
#include "log.h"
#include <mongoose.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#endif

/* ============================================================================
 * RELAY.C - Relay Runtime Implementation
 * This module implements the core relay runtime, managing the lifecycle of connections,
 * subscriptions, NIP capabilities, and hot reload functionality. It serves as the central
 * coordinator for all relay operations, ensuring that events are properly routed and
 * that the system remains consistent and responsive.
 * 
 * ============================================================================ */

/* struct relay is defined in relay.h (single owner; relay_run needs
 * relay->manager). Do not duplicate it here. */

/* Forward declarations. Publication policy has a single path:
 * nip_composition_check_publication (the plugins_accept_publish wrapper was
 * deleted as legacy duplication). Stored queries have a single path:
 * subscription_manager_query -> query_with_new_api. */
static void remove_subscriptions(relay_t *relay, struct mg_connection *connection, const char *id);
static void broadcast_event(relay_t *relay, const event_t *event);
static void release_durable_oks(relay_t *relay);
static void release_seq_waiters(relay_t *relay);
static void send_event_json(connection_id_t connection_id, const char *sub, const char *event_json);
static bool query_events(relay_t *relay, connection_id_t connection_id, const char *sub,
                          filter_t *filters, size_t count, bool do_count, char *reject_reason, size_t reason_size);
static void handle_req(relay_t *relay, struct mg_connection *connection,
                       protocol_message_t *proto_msg, bool do_count);
static void send_refused_event_ok(struct mg_connection *connection,
                                  const char *event_id, const char *reason);

static void handle_event(relay_t *relay, struct mg_connection *connection, const event_t *event);
static void event_cache_flush_timer(void *arg);
static void handle_message(relay_t *relay, struct mg_connection *connection, struct mg_ws_message *message);

/* Send a NOTICE frame on a connection. The serialize/send/free triple was
 * repeated at every error site; this keeps the ownership rule (the frame
 * is heap-allocated and freed here) in one place. */
static void send_notice(struct mg_connection *connection, const char *message) {
    char *notice = protocol_serialize_notice(message);
    if (!notice) return;
    relay_send_frame(connection, notice);
    protocol_free_string(notice);
}

/* Send a CLOSED frame for a subscription. Same ownership rule as
 * send_notice(); `reason` may be NULL (serialized as an empty string). */
static void send_closed(struct mg_connection *connection, const char *sub,
                        const char *reason) {
    char *closed = protocol_serialize_closed(sub, false, reason);
    if (!closed) return;
    relay_send_frame(connection, closed);
    protocol_free_string(closed);
}

/* Send an OK frame for an event on a connection. Same ownership rule as
 * send_notice(). */
static void send_ok(struct mg_connection *connection, const char *event_id,
                    bool accepted, const char *message) {
    char *ok = protocol_serialize_ok(event_id, accepted, message);
    if (!ok) return;
    relay_send_frame(connection, ok);
    protocol_free_string(ok);
}

/* ---- EVENT timing breakdown (optimization instrumentation) ----
 * Per-stage microsecond accumulators for the handle_event pipeline.
 * ~6 timer calls per EVENT (~10ns each); summary appended to
 * $TIMINGS_PATH (default build/event_timings.log) every 200 events so
 * results survive harness stdio draining. Loop-local, no atomics. */
typedef struct {
    uint64_t n;
    uint64_t parse_us, validate_us, policy_us, dispatch_us, dedup_cache_us, store_us, ok_us, broadcast_us;
} event_timing_t;
static event_timing_t g_timings = {0};

static uint64_t now_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (uint64_t)((c.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
#endif
}

static void timing_maybe_report(relay_t *relay) {
    const char *path;
    FILE *f;
    uint64_t n;
    if (g_timings.n % 200 != 0) return;
    path = getenv("TIMINGS_PATH");
    if (!path || !path[0]) path = "build/event_timings.log";
    f = fopen(path, "a");
    if (!f) return;
    n = g_timings.n ? g_timings.n : 1;
    fprintf(f, "port=%d n=%llu avg_us parse=%.1f validate=%.1f policy=%.1f dispatch=%.1f dedup_cache=%.1f store=%.1f oksend=%.1f broadcast=%.1f\n",
        relay ? relay->config.port : 0, (unsigned long long)g_timings.n,
        g_timings.parse_us / (double)n, g_timings.validate_us / (double)n, g_timings.policy_us / (double)n,
        g_timings.dispatch_us / (double)n, g_timings.dedup_cache_us / (double)n,
        g_timings.store_us / (double)n, g_timings.ok_us / (double)n,
        g_timings.broadcast_us / (double)n);
    fclose(f);
}



static bool module_file_fingerprint(const char *path, struct stat *metadata, uint64_t *hash);
static void nhr_check_candidate_timer(void *arg);
static void plugin_timer_fn(void *arg);

/* mg_str_contains() is shared from json_util.h. */

/* All resource limits come from relay_config_t (the single authoritative
 * configuration); no independent constants live here. */

relay_t *relay_create(const relay_config_t *config, storage_context_t *storage) {
    if (!config || !storage) return NULL;
    
    relay_t *relay = calloc(1, sizeof(*relay));
    if (!relay) return NULL;
    
    relay->config = *config;
    relay->storage = storage;
    /* Clamp: main() validates, but relay_create is also called by tests and
     * embedders — never index the log level table out of range. */
    int verbosity = config->verbosity;
    if (verbosity < LOG_VERBOSITY_QUIET)
        verbosity = LOG_VERBOSITY_QUIET;
    if (verbosity > LOG_VERBOSITY_DEBUG)
        verbosity = LOG_VERBOSITY_DEBUG;
    log_set_verbosity((log_verbosity_t)verbosity);
    relay->stop_requested = 0;
    rmutex_init(&relay->flush_lock);
    rcond_init(&relay->flush_cond);
    relay->subscriptions = subscription_manager_create(
        (size_t)config->max_subscriptions_per_connection,
        (size_t)config->max_filters_per_subscription,
        (size_t)config->max_subscription_id_length);
    relay->nip_registry = nip_registry_create();
    /* Connection IDs start at 1: ID 0 is reserved as "no session" so every
     * `session ? id : 0` lookup stays unambiguous. */
    relay->next_connection_id = 1;
    relay->host_runtime = NULL;
    relay->watched_module_path[0] = '\0';

    /* Register every capability provider linked into this image (monolithic
     * build). Hot reload clears this set and re-registers the module's
     * generation in relay_init_hot_reload(). */
    nip_registry_register_providers(relay->nip_registry);

    /* Set registry as context for NIP-11 lifecycle capability so it can
     * generate dynamic supported_nips list. */
    nip_registry_set_nip11_lifecycle_context(relay->nip_registry, relay->nip_registry);

    /* Run NIP lifecycle init hooks so publication policy config (NIP-13 PoW
     * difficulty, NIP-11 limits, ...) is applied before any traffic. */
    nip_composition_run_init(relay->nip_registry, &relay->config);

    /* Create event cache (bounds from config; zero keeps compiled defaults) */
    event_cache_config_t cache_config = {0};
    cache_config.capacity = config->cache_capacity;
    cache_config.flush_ms = config->cache_flush_ms;
    cache_config.flush_batch = config->cache_flush_batch;
    cache_config.ok_batch_size = config->ok_batch_size;
    cache_config.ok_batch_timeout_us = config->ok_batch_timeout_us;
    cache_config.durable_writes = config->durable_writes;
    relay->event_cache = event_cache_create(&cache_config);
    if (!relay->event_cache) {
        log_storage_error("RELAY", "failed to create event cache");
        relay_destroy(relay);
        return NULL;
    }

    /* Load persisted max_seq */
    uint64_t max_seq = event_cache_load_max_seq(relay->storage);
    if (max_seq > 0) {
        relay->event_cache->next_seq = max_seq + 1;
        relay->event_cache->persisted_seq = max_seq;
        log_storage_info("EVENT_CACHE", "loaded max_seq=%llu",
                         (unsigned long long)max_seq);
    }

    /* Arm flush timer for the manager owned here. The event loop re-inits
     * the manager and must call relay_arm_event_cache_flush() again after
     * its mg_mgr_init. */
    relay_arm_event_cache_flush(relay);

    return relay;
}

void relay_schedule_maintenance(relay_t *relay) {
    if (!relay || !relay->nip_registry) return;

    /* The smallest requested interval drives the timer; every tick runs ALL
     * registered maintenance handlers (see composition rules). */
    unsigned interval = 0;
    for (nip_capability_t *cap = relay->nip_registry->capabilities; cap; cap = cap->next) {
        if (cap->type == NIP_CAP_MAINTENANCE && cap->caps.maintenance.timer &&
            (interval == 0 || cap->caps.maintenance.interval_ms < interval)) {
            interval = cap->caps.maintenance.interval_ms;
        }
    }
    if (interval > 0) {
        mg_timer_add(&relay->manager, interval, MG_TIMER_REPEAT | MG_TIMER_RUN_NOW,
                     plugin_timer_fn, relay);
    }
}

void relay_stop(relay_t *relay) {
    if (relay) relay->stop_requested = 1;
}

/* ============================================================================
 * Event loop (Mongoose transport).
 *
 * Owns the listener socket and the poll loop. Protocol decisions
 * (parse/dispatch/policy/query) live in relay_t; module reload watching
 * lives further down in this file.
 * ============================================================================ */

/* Single event loop for both the plain and the hot-reload variants.
 * `hot` only adds the module-path bookkeeping and the reload watcher; the
 * listen/poll/teardown sequence is identical. */
bool relay_run(relay_t *relay) {
    char listen_url[64];
    if (!relay) return false;

    bool hot = relay->config.hot_reload_enabled;
    const char *published_module_path = relay->config.hot_reload_module_path;
    if (hot && (!published_module_path ||
                strlen(published_module_path) >= sizeof(relay->watched_module_path)))
        return false;
    if (relay->config.port < 1 || relay->config.port > 65535) return false;

    if (hot) {
        /* Module reload watching is owned by relay_init_hot_reload; this
         * function only records the published path and runs the loop. */
        snprintf(relay->watched_module_path, sizeof(relay->watched_module_path), "%s",
                 published_module_path);
    }

    snprintf(listen_url, sizeof(listen_url), "ws://0.0.0.0:%d", relay->config.port);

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

/* ============================================================================
 * Worker-pool runtime (validation pool + fanout worker).
 *
 * Split of labor (see VALIDATION_POOL.H / FANOUT_WORKER.H):
 * - Workers: crypto validation on owned event copies; sub match+serialize
 *   under the manager lock. No sessions, cache, storage, registry, sockets.
 * - Loop: policy, kind dispatch, dedup, append, OKs, veto, sends, drains.
 * Per-connection OK order is preserved via the session validation inbox.
 * ============================================================================ */

/* Backpressure: at most this many uncompleted validations per connection.
 * Past it the loop validates inline (ordered through the same inbox) so a
 * stalled worker degrades to sync speed instead of growing memory. */
#define VPOOL_MAX_INFLIGHT_PER_CONN 256

/* Pipeline tail: everything after validation. `take_ownership` (async jobs
 * only): adopt the event into the cache instead of deep-copying it.
 * Returns true when the cache adopted the event (caller must NOT free).
 * `valid=false` replicates the legacy validation-reject OK. */
static bool handle_event_tail(relay_t *relay,
                              struct mg_connection *connection,
                              connection_session_t *session,
                              connection_id_t conn_id,
                              event_t *event,
                              bool valid, const char *reason,
                              uint64_t validate_us,
                              bool take_ownership);

/* Final synchronous flush (shutdown): drain all pending through the
 * writer, waiting for every completion. */
static void relay_flush_sync_all(relay_t *relay);

/* Writer completion drain (wakeup path). */
static void relay_drain_writer(relay_t *relay);

/* Async flush request + synchronous waiter (defined with the writer
 * machinery below; used by apply/drain paths). */
static void relay_request_flush(relay_t *relay);
static void relay_wait_flush(relay_t *relay);
static void relay_apply_writer_done(relay_t *relay, writer_done_t *done);

static void relay_validation_wake(void *ctx) {
    relay_t *relay = (relay_t *)ctx;
    if (!relay || !relay->wake_conn_id) return;
    mg_wakeup(&relay->manager, relay->wake_conn_id, "v", 1);
}

static void relay_fanout_wake(void *ctx) {
    relay_t *relay = (relay_t *)ctx;
    if (!relay || !relay->wake_conn_id) return;
    mg_wakeup(&relay->manager, relay->wake_conn_id, "f", 1);
}

static void relay_writer_wake(void *ctx) {
    relay_t *relay = (relay_t *)ctx;
    if (!relay || !relay->wake_conn_id) return;
    mg_wakeup(&relay->manager, relay->wake_conn_id, "w", 1);
}

/* Writer completion signal for the synchronous waiter (special kinds,
 * shutdown): the loop is blocked and cannot process wakeups meanwhile. */
static void relay_writer_notify(void *ctx) {
    relay_t *relay = (relay_t *)ctx;
    if (!relay) return;
    rmutex_lock(&relay->flush_lock);
    rcond_signal(&relay->flush_cond);
    rmutex_unlock(&relay->flush_lock);
}

void relay_runtime_start(relay_t *relay, struct mg_connection *listener) {
    int vworkers, fworkers;
    if (!relay || !listener) return;
    relay_runtime_stop(relay);
    if (!mg_wakeup_init(&relay->manager)) {
        log_error("RELAY", "RUNTIME", "mg_wakeup_init failed, staying single-threaded");
        return;
    }
    relay->wake_conn_id = listener->id;
    vworkers = relay->config.threads_validation_workers;
    fworkers = relay->config.threads_fanout_workers;
    if (vworkers > 0) {
        relay->validation_pool =
            validation_pool_create(vworkers, relay_validation_wake, relay);
        if (!relay->validation_pool) {
            log_error("RELAY", "RUNTIME", "validation pool (%d workers) failed, staying single-threaded", vworkers);
        }
    }
    if (fworkers > 0) {
        relay->fanout_worker =
            fanout_worker_create(relay->subscriptions, relay_fanout_wake, relay);
        if (!relay->fanout_worker) {
            log_error("RELAY", "RUNTIME", "fanout worker failed, staying single-threaded");
        }
    }
    /* Storage writer: sole database writer (group commit off the loop).
     * Always on in server paths; the writer-less path (tests, which never
     * call runtime_start) keeps synchronous flushes. */
    if (!relay->writer && relay->storage) {
        relay->writer = writer_create(relay->storage,
                                      relay_writer_wake, relay,
                                      relay_writer_notify, relay);
        if (!relay->writer) {
            log_error("RELAY", "RUNTIME", "storage writer failed to start");
        }
    }
    log_info("RELAY", "RUNTIME", "workers: validation=%s fanout=%s writer=%s",
             relay->validation_pool ? "on" : "off",
             relay->fanout_worker ? "on" : "off",
             relay->writer ? "on" : "off");
}

void relay_runtime_stop(relay_t *relay) {
    if (!relay) return;
    /* Final synchronous flush so shutdown loses nothing committed: submit
     * whatever is pending, wait it out, then join. Loop-owned (called
     * after the poll loop exits), so condvar waiting is safe. */
    if (relay->writer && relay->event_cache) {
        relay_flush_sync_all(relay);
        writer_destroy(relay->writer);
        relay->writer = NULL;
    }
    relay->flush_in_flight = false;
    /* Join fanout first (borrows subscriptions), then validation. Loop
     * must have stopped consuming; undrained completions are freed here. */
    if (relay->fanout_worker) {
        fanout_worker_destroy(relay->fanout_worker);
        relay->fanout_worker = NULL;
    }
    if (relay->validation_pool) {
        validation_pool_destroy(relay->validation_pool);
        relay->validation_pool = NULL;
    }
    relay->wake_conn_id = 0;
}

/* Run ready inbox jobs for one connection, in ws_seq order. */
static void relay_advance_inbox(relay_t *relay, connection_session_t *session,
                                connection_id_t conn_id) {
    vpool_inbox_t *inbox;
    struct mg_connection *connection;
    validation_job_t *ready;
    if (!relay || !session) return;
    inbox = connection_session_validation_inbox(session);
    connection = connection_session_get_mg_connection(session);
    while ((ready = vpool_inbox_pop_ready(inbox)) != NULL) {
        /* Worker-measured parse time folds into the parse bucket (loop
         * parses only non-pool messages now; this keeps the bucket whole). */
        g_timings.parse_us += ready->parse_us;
        if (ready->parse_error) {
            /* Ordered NOTICE: same wire behavior as the synchronous
             * invalid-proto path, but gated on inbox order. */
            if (ready->reason[0]) {
                send_notice(connection, ready->reason);
            }
            if (ready->has_rejected_event_id) {
                send_refused_event_ok(connection, ready->rejected_event_id, ready->reason);
            }
            free(ready->msg);
            event_free(ready->event);
            free(ready);
            continue;
        }
        /* Async jobs own their event copy; the tail may adopt it into the
         * cache (no second copy). Adopted events are nulled so the free
         * below (NULL-safe) skips them. */
        if (handle_event_tail(relay, connection, session, conn_id,
                              ready->event, ready->valid, ready->reason,
                              ready->validate_us, true)) {
            ready->event = NULL;
        }
        event_free(ready->event);
        free(ready);
    }
}

/* Complete a validation inline (pool-backpressure fallback or confirmed
 * duplicate): ordered through the inbox like a worker completion, so
 * per-connection OK order never breaks. Returns false on OOM (caller falls
 * back to the sync path). */
static bool relay_submit_inline_result(relay_t *relay,
                                       connection_session_t *session,
                                       connection_id_t conn_id,
                                       const event_t *event,
                                       bool valid, const char *reason,
                                       uint64_t validate_us) {
    vpool_inbox_t *inbox = connection_session_validation_inbox(session);
    validation_job_t *job;
    event_t *copy;
    if (!relay || !session || !event || !inbox) return false;
    job = (validation_job_t *)calloc(1, sizeof(*job));
    if (!job) return false;
    copy = event_dup(event);
    if (!copy) {
        free(job);
        return false;
    }
    job->event = copy;
    job->conn_id = conn_id;
    job->ws_seq = inbox->next_seq++;
    job->valid = valid;
    if (reason) snprintf(job->reason, sizeof(job->reason), "%s", reason);
    job->validate_us = validate_us;
    if (!vpool_inbox_push(inbox, job)) {
        event_free(copy);
        free(job);
        return false;
    }
    vpool_inbox_mark_done(inbox, job);
    relay_advance_inbox(relay, session, conn_id);
    return true;
}

/* Hand an EVENT to the validation pool. Returns true when queued (caller
 * returns; the tail runs on wakeup) or when the inline fallback already ran
 * the tail. Returns false only when the sync path must run instead. */
static bool relay_submit_validation(relay_t *relay,
                                    connection_session_t *session,
                                    connection_id_t conn_id,
                                    const event_t *event) {
    vpool_inbox_t *inbox;
    validation_job_t *job;
    event_t *copy;
    if (!relay || !relay->validation_pool || !session || !event) return false;
    inbox = connection_session_validation_inbox(session);

    /* Backpressure: too many in flight -> validate inline but stay ordered
     * through the inbox (done job, then advance). Never reorders OKs. */
    if (vpool_inbox_depth(inbox) >= VPOOL_MAX_INFLIGHT_PER_CONN) {
        char reason[256] = {0};
        uint64_t validate_us = 0;
        bool valid = validate_event_crypto(event,
                                           relay->config.max_event_content_length,
                                           relay->config.max_event_tags,
                                           relay->config.created_at_lower_limit,
                                           relay->config.created_at_upper_limit,
                                           reason, sizeof(reason),
                                           &validate_us);
        return relay_submit_inline_result(relay, session, conn_id, event,
                                          valid, reason, validate_us);
    }

    copy = event_dup(event);
    if (!copy) return false;
    job = (validation_job_t *)calloc(1, sizeof(*job));
    if (!job) {
        event_free(copy);
        return false;
    }
    job->event = copy;
    job->conn_id = conn_id;
    job->ws_seq = inbox->next_seq++;
    job->max_content_length = (size_t)relay->config.max_event_content_length;
    job->max_event_tags = relay->config.max_event_tags;
    job->created_at_lower_limit = relay->config.created_at_lower_limit;
    job->created_at_upper_limit = relay->config.created_at_upper_limit;
    if (!validation_pool_submit(relay->validation_pool, job)) {
        event_free(copy);
        free(job);
        return false;
    }
    /* Pool owns the job from here. */
    if (!vpool_inbox_push(inbox, job)) {
        /* Push OOM: the job is already pool-owned; its completion will
         * match no inbox node and the drain frees it (no leak). */
    }
    return true;
}

/* Bloom probe adapter: matches the pool's callback shape (opaque ctx). */
static bool relay_bloom_probe(void *bloom_ctx, const char *id) {
    return event_cache_bloom_probe((event_cache_t *)bloom_ctx, id);
}

/* Hand raw EVENT bytes to the pool (parse + validate on the worker).
 * Returns true when queued (tail runs on wakeup). False: OOM/shutdown or
 * backpressure-saturated inbox (caller falls back to the sync path). */
static bool relay_submit_bytes(relay_t *relay,
                               connection_session_t *session,
                               connection_id_t conn_id,
                               const char *data, size_t len) {
    vpool_inbox_t *inbox;
    validation_job_t *job;
    char *copy;
    if (!relay || !relay->validation_pool || !session || !data || len == 0) return false;
    inbox = connection_session_validation_inbox(session);
    if (vpool_inbox_depth(inbox) >= VPOOL_MAX_INFLIGHT_PER_CONN) return false;
    copy = (char *)malloc(len);
    if (!copy) return false;
    memcpy(copy, data, len);
    job = (validation_job_t *)calloc(1, sizeof(*job));
    if (!job) {
        free(copy);
        return false;
    }
    job->msg = copy;
    job->msg_len = len;
    job->config = &relay->config;
    job->bloom_probe = relay_bloom_probe;
    job->bloom_ctx = relay->event_cache; /* may be NULL: probe is NULL-safe */
    job->conn_id = conn_id;
    job->ws_seq = inbox->next_seq++;
    job->max_content_length = (size_t)relay->config.max_event_content_length;
    job->max_event_tags = relay->config.max_event_tags;
    job->created_at_lower_limit = relay->config.created_at_lower_limit;
    job->created_at_upper_limit = relay->config.created_at_upper_limit;
    if (!validation_pool_submit(relay->validation_pool, job)) {
        free(copy);
        free(job);
        return false;
    }
    /* Pool owns the job from here (see event-mode note above). */
    vpool_inbox_push(inbox, job);
    return true;
}

/* Drain validation completions (MG_EV_WAKEUP): mark done, advance each
 * affected connection's inbox in order. Three completion kinds:
 * - validated event / parse error: terminal, advance runs them.
 * - maybe_dup (bloom hit, unvalidated): loop exact-checks; confirmed dup
 *   completes inline (validation skipped), bloom false positive resubmits
 *   for real validation (second trip, ~1e-4 rate).
 * Completions for dead sessions (disconnect while in flight) are freed. */
static void relay_drain_validation(relay_t *relay) {
    validation_job_t *job;
    if (!relay || !relay->validation_pool) return;
    while ((job = validation_pool_try_pop(relay->validation_pool)) != NULL) {
        connection_session_t *session = connection_session_get(job->conn_id);
        vpool_inbox_t *inbox;
        if (!session) {
            free(job->msg);
            event_free(job->event);
            free(job);
            continue;
        }
        inbox = connection_session_validation_inbox(session);
        if (job->maybe_dup && !job->parse_error) {
            /* Authoritative exact check on the loop. */
            if (relay->event_cache &&
                event_cache_is_duplicate(relay->event_cache, job->event->id)) {
                job->valid = true;
                job->reason[0] = '\0';
                job->maybe_dup = false;
                if (!vpool_inbox_mark_done(inbox, job)) {
                    free(job->msg);
                    event_free(job->event);
                    free(job);
                    continue;
                }
                relay_advance_inbox(relay, session, job->conn_id);
                continue;
            }
            /* Bloom false positive: requeue for real validation. The inbox
             * node stays queued (not done); the second completion carries
             * the verdict. msg is already freed; event carries over. */
            job->maybe_dup = false;
            job->parsed_ok = false;
            if (!validation_pool_submit(relay->validation_pool, job)) {
                /* Pool gone (shutdown race): validate inline, ordered. */
                uint64_t t_inline = now_us();
                job->valid = validate_event_crypto(job->event,
                                                   relay->config.max_event_content_length,
                                                   relay->config.max_event_tags,
                                                   relay->config.created_at_lower_limit,
                                                   relay->config.created_at_upper_limit,
                                                   job->reason, sizeof(job->reason),
                                                   NULL);
                job->validate_us += now_us() - t_inline;
                if (!vpool_inbox_mark_done(inbox, job)) {
                    free(job->msg);
                    event_free(job->event);
                    free(job);
                    continue;
                }
                relay_advance_inbox(relay, session, job->conn_id);
            }
            continue;
        }
        if (!vpool_inbox_mark_done(inbox, job)) {
            /* Cleared by disconnect (or push OOM): not ours to run. */
            free(job->msg);
            event_free(job->event);
            free(job);
            continue;
        }
        relay_advance_inbox(relay, session, job->conn_id);
    }
}

/* Drain fanout completions (MG_EV_WAKEUP): per-delivery can_deliver veto +
 * session-liveness check on the loop, then send. Identical outcomes to the
 * synchronous match_and_deliver walk (same order, same veto). */
static void relay_drain_fanout(relay_t *relay) {
    fanout_done_t *done;
    if (!relay || !relay->fanout_worker) return;
    while ((done = fanout_worker_try_pop(relay->fanout_worker)) != NULL) {
        /* Per-connection veto memo: many subs often share a conn; the NIP
         * check depends only on (event, conn), so evaluate once per conn
         * per broadcast instead of once per delivery. */
        connection_id_t memo_conns[64];
        bool memo_allowed[64];
        size_t memo_n = 0;
        uint64_t t0 = now_us();
        for (size_t d = 0; d < done->delivery_count; d++) {
            connection_id_t cid = done->deliveries[d].connection_id;
            connection_session_t *session;
            bool allowed = false;
            bool memo_hit = false;
            for (size_t m = 0; m < memo_n; m++) {
                if (memo_conns[m] == cid) {
                    allowed = memo_allowed[m];
                    memo_hit = true;
                    break;
                }
            }
            if (!memo_hit) {
                /* Delivery veto on the loop (reads registry + sessions). */
                allowed = nip_composition_check_delivery(relay->nip_registry, done->event, cid);
                if (memo_n < sizeof(memo_conns) / sizeof(memo_conns[0])) {
                    memo_conns[memo_n] = cid;
                    memo_allowed[memo_n] = allowed;
                    memo_n++;
                }
            }
            if (!allowed) continue;
            session = connection_session_get(cid);
            if (!session) continue;
            relay_send_json(cid, done->deliveries[d].frame_json);
        }
        g_timings.broadcast_us += done->match_us + (now_us() - t0);
        fanout_done_free(done);
    }
}

static void relay_drain_runtime(relay_t *relay, void *event_data) {
    (void)event_data; /* drain all queues regardless of wake tag */
    if (!relay) return;
    relay_drain_validation(relay);
    relay_drain_fanout(relay);
    relay_drain_writer(relay);
}

/* ============================================================================
 * Storage-writer flush machinery.
 *
 * The writer owns the database transaction stream; the loop owns the cache
 * and a persisted_seq mirror advanced only by committed completions.
 * At most one batch is outstanding: new triggers coalesce until the
 * completion arrives (plus chain-re-request when sustained load refills).
 * ============================================================================ */

/* Apply one writer completion on the loop: advance the mirror, release
 * everything gated on durability. Exactly-once per completion (queue pop).
 * Re-requests come from the timer / count trigger as before (no auto-chain
 * here: the special-kind waiter must observe exactly one round). */
static void relay_apply_writer_done(relay_t *relay, writer_done_t *done) {
    const char *path;
    FILE *f;
    if (!relay || !done) return;
    relay->flush_in_flight = false;
    if (done->committed && done->flushed > 0 && relay->event_cache) {
        event_cache_apply_flushed(relay->event_cache, done->flushed,
                                  done->frontier);
        /* Same fsync-counter log line the sync flush timer wrote. */
        path = getenv("TIMINGS_PATH");
        if (!path || !path[0]) path = "build/event_timings.log";
        f = fopen(path, "a");
        if (f) {
            fprintf(f, "port=%d flush batch=%zu flush_us=%llu\n",
                    relay->config.port, done->flushed,
                    (unsigned long long)done->flush_us);
            fclose(f);
        }
        release_durable_oks(relay);
        release_seq_waiters(relay);
    }
}

/* Pop and apply all queued writer completions. Shared by the wakeup drain
 * and the synchronous waiter (which cannot rely on wakeups: the loop is
 * blocked). */
static void relay_drain_writer_queue(relay_t *relay) {
    writer_done_t *done;
    if (!relay || !relay->writer) return;
    while ((done = writer_try_pop(relay->writer)) != NULL) {
        relay_apply_writer_done(relay, done);
        writer_done_free(done);
    }
}

static void relay_drain_writer(relay_t *relay) {
    if (!relay) return;
    relay_drain_writer_queue(relay);
    /* Stale-inflight watchdog: a lost completion (24-byte OOM in the
     * writer) must not wedge durability forever. 30s is orders of
     * magnitude past any legitimate flush. */
    if (relay->flush_in_flight &&
        now_us() - relay->flush_started_us > 30000000ULL) {
        log_storage_error("EVENT_CACHE", "stale writer flush, resetting");
        relay->flush_in_flight = false;
        relay_request_flush(relay);
    }
}

/* Request an async flush: snapshot a borrowed-pointer batch and hand it
 * to the writer. No-op when a batch is already outstanding, nothing is
 * pending, or there is no writer (legacy path uses event_cache_flush_sync
 * directly and never calls here). */
static void relay_request_flush(relay_t *relay) {
    event_cache_batch_t batch = {0};
    if (!relay || !relay->writer || !relay->event_cache) return;
    if (relay->flush_in_flight) return;
    if (event_cache_pending_count(relay->event_cache) == 0) return;
    if (!event_cache_snapshot_batch(relay->event_cache,
                                    (size_t)relay->event_cache->flush_batch,
                                    &batch)) {
        return;
    }
    relay->flush_in_flight = true;
    relay->flush_started_us = now_us();
    if (!writer_submit(relay->writer, &batch)) {
        relay->flush_in_flight = false;
        event_cache_batch_free(&batch);
    }
}

/* Wait until no flush is outstanding (special-kind pre-flush, shutdown).
 * Applies completions inline (wakeup can't run: the loop is blocked).
 * Bounded by timeout: never hang forever, degrade loudly. */
static void relay_wait_flush(relay_t *relay) {
    uint64_t start;
    bool waited = false;
    if (!relay || !relay->writer) return;
    if (!relay->flush_in_flight) return;
    start = now_us();
    rmutex_lock(&relay->flush_lock);
    for (;;) {
        writer_done_t *done;
        /* Apply whatever completed (releases run inside apply). */
        while ((done = writer_try_pop(relay->writer)) != NULL) {
            /* Drop the flush lock while applying: apply may request the
             * next flush (queue lock only, no order issue). */
            rmutex_unlock(&relay->flush_lock);
            relay_apply_writer_done(relay, done);
            writer_done_free(done);
            rmutex_lock(&relay->flush_lock);
            waited = true;
        }
        if (!relay->flush_in_flight) break;
        if (waited) {
            /* One round done; a chained batch (if any) belongs to the
             * triggers, not to this waiter. */
            relay->flush_in_flight = false;
            break;
        }
        if (now_us() - start > 5000000ULL) {
            log_storage_error("EVENT_CACHE", "flush wait timed out");
            break;
        }
        rcond_timedwait_ms(&relay->flush_cond, &relay->flush_lock, 50);
    }
    rmutex_unlock(&relay->flush_lock);
}

static void relay_flush_sync_all(relay_t *relay) {
    uint64_t start;
    if (!relay || !relay->writer || !relay->event_cache) return;
    start = now_us();
    /* Drain everything pending, one batch per round. */
    for (;;) {
        relay_request_flush(relay);
        if (!relay->flush_in_flight) {
            if (event_cache_pending_count(relay->event_cache) == 0) break;
            /* Request failed (OOM): avoid a hot spin. */
            log_storage_error("EVENT_CACHE", "shutdown flush request failed");
            break;
        }
        relay_wait_flush(relay);
        if (event_cache_pending_count(relay->event_cache) == 0 &&
            !relay->flush_in_flight) {
            break;
        }
        if (now_us() - start > 30000000ULL) {
            log_storage_error("EVENT_CACHE", "shutdown flush timed out");
            break;
        }
    }
}

void relay_destroy(relay_t *relay) {
    if (!relay) return;
    relay_stop(relay);

    /* Join workers first: they borrow the subscription manager and must
     * be gone before subscriptions / cache / registry teardown. */
    relay_runtime_stop(relay);
    rmutex_destroy(&relay->flush_lock);
    rcond_destroy(&relay->flush_cond);

    /* Clean up NHR runtime if initialized */
    if (relay->host_runtime) {
        nhr_runtime_shutdown(relay->host_runtime);
        free(relay->host_runtime);
        relay->host_runtime = NULL;
    }

    /* Run NIP lifecycle shutdown hooks before dropping the registry. */
    if (relay->nip_registry) {
        nip_composition_run_shutdown(relay->nip_registry);
    }

    /* Destroy event cache */
    if (relay->event_cache) {
        event_cache_destroy(relay->event_cache);
        relay->event_cache = NULL;
    }

    mg_mgr_free(&relay->manager);
    subscription_manager_destroy(relay->subscriptions);
    nip_registry_destroy(relay->nip_registry);
    connection_session_cleanup_all();
    free(relay);
}

/* Initialize NHR (hot reload) runtime with the given module path */
bool relay_init_hot_reload(relay_t *relay, const char *module_path) {
    if (!relay || !module_path) return false;
    
    relay->host_runtime = calloc(1, sizeof(Nhr_Runtime));
    if (!relay->host_runtime) return false;
    
    if (!nhr_runtime_init(relay->host_runtime, relay->storage, &relay->config, module_path)) {
        free(relay->host_runtime);
        relay->host_runtime = NULL;
        return false;
    }

    /* Hot mode: the module is the sole NIP provider. Replace the statically
     * registered set with the module's generation so add/remove/change of a
     * NIP file is reflected without restart. Registry nodes are host-owned
     * deep copies; the module keeps its own registry for its lifetime. */
    relay_hot_swap_capabilities(relay);

    snprintf(relay->watched_module_path, sizeof(relay->watched_module_path), "%s", module_path);
    
    /* Initialize fingerprint for change detection */
    struct stat st;
    uint64_t hash;
    if (module_file_fingerprint(module_path, &st, &hash)) {
        relay->watched_module_mtime = st.st_mtime;
        relay->watched_module_size = (long)st.st_size;
        relay->watched_module_hash = hash;
    }
    
    /* NOTE: the reload-watch timer is NOT armed here. The Mongoose manager
     * is not initialized until the event loop starts; arming earlier
     * would be wiped by mg_mgr_init. relay_run calls
     * relay_arm_hot_watch() once the loop is up. Fingerprint state above is
     * plain data and is safe to record here. */
    return true;
}

/* Arm the module reload watcher. Called by the event loop after
 * mg_mgr_init + listen (see relay_run). No-op without hot reload. */
void relay_arm_hot_watch(relay_t *relay) {
    if (!relay || !relay->host_runtime) return;
    mg_timer_add(&relay->manager, 1000, MG_TIMER_REPEAT,
                 nhr_check_candidate_timer, relay);
}

/* Arm the event-cache flush timer after the final mg_mgr_init.
 * Called by the event loop; relay_create also arms it for embedders that
 * drive the manager themselves. */
void relay_arm_event_cache_flush(relay_t *relay) {
    if (!relay || !relay->event_cache || relay->event_cache->flush_ms == 0) return;
    mg_timer_add(&relay->manager, relay->event_cache->flush_ms,
                 MG_TIMER_REPEAT, event_cache_flush_timer, relay);
}

void relay_on_connect(relay_t *relay, struct mg_connection *connection) {
    if (!relay || !connection) return;
    log_conn_info(0, "CONNECT", "client connected (websocket open)");
    log_conn_debug(0, "CONNECT", "connection=%p", (void*)connection);
    
    /* Sessions are owned by the connection_session module; the relay hands
     * out IDs from a range that never collides with "no session" (0). */
    connection_id_t conn_id = connection_session_create(relay->next_connection_id++, connection);
    log_conn_debug(conn_id, "CONNECT", "conn_id=%llu next_connection_id=%llu", 
                     (unsigned long long)conn_id, (unsigned long long)relay->next_connection_id);
    if (!conn_id) {
        log_conn_warn(0, "CONNECT", "failed to create session");
        return;
    }
    
    /* Notify NIP capabilities */
    nip_composition_notify_connect(relay->nip_registry, conn_id);
}

void relay_on_disconnect(relay_t *relay, struct mg_connection *connection) {
    if (!relay || !connection) return;
    log_conn_info(0, "DISCONNECT", "client disconnected");
    log_conn_debug(0, "DISCONNECT", "connection=%p", (void*)connection);
    
    /* Find connection ID */
    connection_session_t *session = connection_session_get_by_mg_connection(connection);
    connection_id_t conn_id = session ? connection_session_get_id(session) : 0;
    
    remove_subscriptions(relay, connection, NULL);
    
    /* Notify NIP capabilities */
    if (conn_id) {
        nip_composition_notify_disconnect(relay->nip_registry, conn_id);
    }
    
    /* Destroy connection session */
    if (session) {
        log_conn_debug(conn_id, "DISCONNECT", "destroying session");
        connection_session_destroy(session);
    }
}

bool relay_handle_http(relay_t *relay, struct mg_connection *connection,
                       struct mg_http_message *request) {
    if (!relay || !connection || !request) return false;
    
    struct mg_str *accept = mg_http_get_header(request, "Accept");
    bool served_info = false;
    
    if (accept && mg_str_contains(*accept, "application/nostr+json")) {
        /* Deterministic metadata composition: first non-NULL wins. HTTP
         * handling owns the response; the NIP only provides the payload. */
        const char *doc = nip_composition_get_info_document(relay->nip_registry);
        if (doc) {
            mg_http_reply(connection, 200,
                "Content-Type: application/nostr+json\r\nAccess-Control-Allow-Origin: *\r\n",
                "%s", doc);
            served_info = true;
        }
    }
    
    if (!served_info) {
        mg_ws_upgrade(connection, request, NULL);
    }
    return true;
}

/* ============================================================================
 * Internal Implementation
 * ============================================================================ */

void relay_event_handler(struct mg_connection *connection, int event, void *event_data) {
    relay_t *relay = (relay_t *)connection->fn_data;
    if (!relay) return;
    
    if (event == MG_EV_HTTP_MSG) {
        relay_handle_http(relay, connection, event_data);
    } else if (event == MG_EV_WS_OPEN) {
        connection->fn_data = relay; /* Ensure fn_data is set for later events */
        relay_on_connect(relay, connection);
    } else if (event == MG_EV_WS_MSG) {
        handle_message(relay, connection, event_data);
    } else if (event == MG_EV_WAKEUP) {
        /* Worker-pool completions (validation + fanout). Drains run the
         * pipeline tails, vetoes and sends on this loop thread. */
        relay_drain_runtime(relay, event_data);
    } else if (event == MG_EV_CLOSE) {
        relay_on_disconnect(relay, connection);
    }
}

static void remove_subscriptions(relay_t *relay, struct mg_connection *connection, const char *id) {
    if (!relay) return;
    
    /* Find connection ID */
    connection_session_t *session = connection ? connection_session_get_by_mg_connection(connection) : NULL;
    connection_id_t conn_id = session ? connection_session_get_id(session) : 0;
    
    if (connection && id) {
        subscription_manager_close_subscription(relay->subscriptions, conn_id, id);
    } else if (connection) {
        subscription_manager_remove_connection(relay->subscriptions, conn_id);
    }
}

/* Publication policy: single path via NIP composition (legacy
 * plugins_accept_publish wrapper deleted). */



/* Wrapper for delivery check that captures the registry */
static bool relay_can_deliver(const event_t *event, connection_id_t connection_id, void *ctx) {
    nip_registry_t *registry = (nip_registry_t *)ctx;
    return nip_composition_check_delivery(registry, event, connection_id);
}

/* Flush pending cache entries so DB-touching kind handlers (replaceable /
 * addressable upserts, deletion / vanish deletes) observe every accepted
 * event. Rare kinds only; regular kinds never pay this cost. */
static void event_cache_flush_sync(relay_t *relay) {
    if (!relay || !relay->event_cache || !relay->storage) return;
    event_cache_flush(relay->event_cache, relay->storage);
    release_durable_oks(relay);
    release_seq_waiters(relay);
}

/* Sender for released durable OKs: OK frame via the relay transport bridge
 * (opaque connection ID; no-op when the connection is gone). */
static void relay_send_durable_ok(connection_id_t connection_id,
                                  const char *event_id,
                                  bool accepted,
                                  const char *message) {
    char *ok;
    if (!event_id) return;
    ok = protocol_serialize_ok(event_id, accepted, message ? message : "");
    if (ok) {
        relay_send_json(connection_id, ok);
        protocol_free_string(ok);
    }
}

/* Sender for reached wait_for_seq barriers (test hook). */
static void relay_send_seq_synced(connection_id_t connection_id, uint64_t seq) {
    char *synced = protocol_serialize_seq_synced(seq);
    if (synced) {
        relay_send_json(connection_id, synced);
        protocol_free_string(synced);
    }
}

/* Release durable-at-ack OKs up to the highest persisted sequence. Called
 * after every flush attempt; a no-op when nothing newly persisted. */
static void release_durable_oks(relay_t *relay) {
    if (!relay || !relay->event_cache) return;
    connection_session_flush_durable_oks(
        event_cache_persisted_seq(relay->event_cache), relay_send_durable_ok);
}

/* Release wait_for_seq barriers up to the highest persisted sequence. */
static void release_seq_waiters(relay_t *relay) {
    if (!relay || !relay->event_cache) return;
    connection_session_release_seq_waiters(
        event_cache_persisted_seq(relay->event_cache), relay_send_seq_synced);
}

/* After a special-kind event was accepted, drop any cached copies it
 * supersedes or deletes so cache+DB never diverge. */
static void event_cache_purge_for_special(relay_t *relay, const event_t *event) {
    event_cache_t *cache;
    if (!relay || !event || !(cache = relay->event_cache)) return;
    int kind = event->kind;
    if (kind == 5) {
        size_t n = 0;
        char ***all = event_tag_get_all(event, "e", &n);
        if (all) {
            for (size_t t = 0; t < n; t++) {
                if (!all[t]) continue;
                for (size_t i = 0; all[t][i]; i++) {
                    if (all[t][i][0]) event_cache_invalidate_by_id(cache, all[t][i]);
                }
            }
            event_tag_free_all(all, n);
        }
        size_t na = 0;
        char ***aa = event_tag_get_all(event, "a", &na);
        if (aa) {
            for (size_t t = 0; t < na; t++) {
                if (!aa[t]) continue;
                for (size_t i = 0; aa[t][i]; i++) {
                    /* a-tag form: kind:pubkey[:d]. Purge matching cached
                     * addressable/replaceable versions. */
                    const char *a = aa[t][i];
                    char *sep1, *sep2;
                    long k;
                    if (!a || !a[0]) continue;
                    k = strtol(a, &sep1, 10);
                    if (sep1 == a || *sep1 != ':' || k < 0 || k > 999999999) continue;
                    sep2 = strchr(sep1 + 1, ':');
                    if (!sep2) {
                        event_cache_invalidate(cache, sep1 + 1, (int)k, NULL);
                    } else {
                        *sep2 = '\0';
                        event_cache_invalidate(cache, sep1 + 1, (int)k,
                                               *(sep2 + 1) ? sep2 + 1 : "");
                        *sep2 = ':';
                    }
                }
            }
            event_tag_free_all(aa, na);
        }
    } else if (kind == 62) {
        event_cache_invalidate_by_pubkey(cache, event->pubkey, event->created_at);
    } else if (kind == 0 || kind == 3 || (kind >= 10000 && kind <= 19999)) {
        event_cache_invalidate(cache, event->pubkey, kind, NULL);
    } else if (kind >= 30000 && kind < 40000) {
        char *d = event_tag_value(event, "d");
        event_cache_invalidate(cache, event->pubkey, kind, d ? d : "");
        free(d);
    }
}

static bool relay_kind_needs_sync(int kind) {
    if (kind == 5 || kind == 62) return true;
    if (kind == 0 || kind == 3) return true;
    if (kind >= 10000 && kind <= 19999) return true;
    if (kind >= 30000 && kind < 40000) return true;
    return false;
}

static void broadcast_event(relay_t *relay, const event_t *event) {
    if (!relay) return;
    log_event_info(0, event->id, event->kind, "BROADCAST", "kind=%d id=%.16s", event->kind, event->id);
    /* Fanout worker on: match+serialize off-loop on an owned copy; the
     * veto+send drain runs on wakeup. Submit failure (OOM) falls through
     * to the synchronous deliver below. Zero live subscriptions skips the
     * worker entirely (no thread hop/wakeup for a no-op broadcast). */
    if (relay->fanout_worker &&
        subscription_manager_count_total(relay->subscriptions) > 0) {
        event_t *copy = event_dup(event);
        if (copy && fanout_worker_submit(relay->fanout_worker, copy)) {
            return;
        }
        event_free(copy); /* NULL-safe */
    }
    subscription_manager_match_and_deliver(relay->subscriptions, event,
        relay_can_deliver,
        relay->nip_registry,
        send_event_json);
}

static void send_event_json(connection_id_t connection_id, const char *sub, const char *event_json) {
    (void)sub; /* unused; kept for interface compatibility */
    if (event_json) {
        relay_send_json(connection_id, event_json);
    }
}

/* Wrapper functions for protocol response builders that capture the registry
 * via the context parameter (passed by subscription_manager_query). */
static char *relay_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    return nip_composition_build_eose((nip_registry_t *)ctx, sub, has_more, auth_hint);
}

static char *relay_build_count(const char *sub, unsigned long count, void *ctx) {
    return nip_composition_build_count((nip_registry_t *)ctx, sub, count);
}

static bool relay_needs_auth_hint(const filter_t *filters, size_t count,
                                  connection_id_t conn_id, void *ctx) {
    return nip_composition_needs_auth_hint((nip_registry_t *)ctx, filters, count, conn_id);
}

static void relay_send_auth_challenge(connection_id_t conn_id, void *ctx) {
    nip_composition_send_auth_challenge((nip_registry_t *)ctx, conn_id);
}

static bool relay_authorize_query(connection_id_t connection_id, filter_t *filters,
                                   size_t filters_count, char *reason, size_t reason_size,
                                   void *ctx) {
    nip_registry_t *registry = (nip_registry_t *)ctx;
    return nip_composition_authorize_query(registry, connection_id, filters, filters_count, reason, reason_size);
}

static void send_query_json(connection_id_t connection_id, const char *json) {
    relay_send_json(connection_id, json);
}

/* Send batch OK responses in a single WS frame */
static bool query_events(relay_t *relay, connection_id_t connection_id, const char *sub,
                          filter_t *filters, size_t count, bool do_count,
                          char *reject_reason, size_t reason_size) {
    if (!relay) return true;
    log_proto_debug(0, "QUERY_EVENTS", "sub=%s filter_count=%zu do_count=%d", sub, count, do_count);
    for (size_t i = 0; i < count; i++) {
        log_proto_debug(0, "QUERY_EVENTS", "filter[%zu]: ids=%zu authors=%zu kinds=%zu since=%lld until=%lld limit=%d",
                    i, filters[i].ids_count, filters[i].authors_count, filters[i].kinds_count,
                    (long long)filters[i].since, (long long)filters[i].until, filters[i].limit);
    }

    bool allowed = subscription_manager_query(relay->subscriptions, relay->storage, relay->event_cache, connection_id, sub, filters, count, do_count,
        send_query_json,
        relay_can_deliver,
        relay->nip_registry,
        relay_build_eose,
        relay_build_count,
        relay_needs_auth_hint,
        relay_send_auth_challenge,
        relay_authorize_query,
        relay->nip_registry,
        relay->nip_registry,
        reject_reason, reason_size);
    
    if (!allowed) {
        /* subscription_manager_query fills reject_reason with the specific
         * NIP-42 prefix (auth-required: / restricted:) via composition.
         * Fall back to generic only if no NIP provided a reason. */
        if ((!reject_reason || !reject_reason[0]) && reason_size > 0) {
            snprintf(reject_reason, reason_size, "auth-required: authentication required");
        }
        log_proto_debug(connection_id, "QUERY_EVENTS", "query rejected: %s",
                        reject_reason ? reject_reason : "(no reason)");
    }
    return allowed;
}

static void handle_req(relay_t *relay, struct mg_connection *connection,
                        protocol_message_t *proto_msg, bool do_count) {
    /* Find connection ID */
    connection_session_t *session = connection_session_get_by_mg_connection(connection);
    connection_id_t conn_id = session ? connection_session_get_id(session) : 0;
    
    const char *sub = do_count ? proto_msg->payload.count.subscription_id : proto_msg->payload.req.subscription_id;
    filter_t *filters = do_count ? proto_msg->payload.count.filters : proto_msg->payload.req.filters;
    size_t filter_count = do_count ? proto_msg->payload.count.filters_count : proto_msg->payload.req.filters_count;
    
    log_sub_debug(conn_id, sub, "HANDLE_REQ", "ENTRY filter_count=%zu do_count=%d filters_ptr=%p", 
                filter_count, do_count, (void*)filters);
    
    if (!sub || strlen(sub) > (size_t)relay->config.max_subscription_id_length || filter_count == 0) {
        log_sub_warn(conn_id, sub, "HANDLE_REQ", "invalid filter len=%zu filter_count=%zu", sub ? strlen(sub) : 0, filter_count);
        send_closed(connection, sub, "error: invalid filter");
        /* DO NOT free filters here - protocol_message_free will handle it */
        log_sub_debug(conn_id, sub, "HANDLE_REQ", "EXIT early (invalid filter), filters still owned by proto_msg");
        return;
    }

    /* Enforce max_query_limit (previously advertised in NIP-11 only):
     * clamp each filter's limit so one REQ cannot demand an unbounded scan. */
    if (!do_count && relay->config.max_query_limit > 0) {
        for (size_t i = 0; i < filter_count; i++) {
            if (filters[i].limit <= 0 || filters[i].limit > relay->config.max_query_limit) {
                filters[i].limit = relay->config.max_query_limit;
            }
        }
    }
    
    if (!do_count) {
        /* REQ: authorize BEFORE mutating subscription state (capability
         * composition is the authorization gate). Creating first would
         * leak a live subscription for live broadcasts via
         * match_and_deliver even after CLOSED. */
        char pre_reason[256] = {0};
        if (!relay_authorize_query(conn_id, filters, filter_count,
                                   pre_reason, sizeof(pre_reason),
                                   relay->nip_registry)) {
            /* NIP-42 flow: client must have a stored challenge to act on
             * auth-required CLOSED. Refresh it before CLOSED. */
            if (strncmp(pre_reason, "auth-required:", 14) == 0) {
                nip_composition_send_auth_challenge(relay->nip_registry, conn_id);
            }
            send_closed(connection, sub,
                        pre_reason[0] ? pre_reason : "auth-required: authentication required");
            return;
        }
        size_t subscriptions_count = subscription_manager_count_for_connection(relay->subscriptions, conn_id);
        if (subscriptions_count >= (size_t)relay->config.max_subscriptions_per_connection) {
            log_sub_warn(conn_id, sub, "HANDLE_REQ", "too many subscriptions (%zu >= %d)", subscriptions_count, relay->config.max_subscriptions_per_connection);
            send_closed(connection, sub, "error: too many subscriptions");
            /* DO NOT free filters - protocol_message_free will handle it */
            log_sub_debug(conn_id, sub, "HANDLE_REQ", "EXIT early (too many subscriptions), filters still owned by proto_msg");
            return;
        }
        log_sub_debug(conn_id, sub, "HANDLE_REQ", "calling subscription_manager_create_subscription, transferring filters ownership");
        if (!subscription_manager_create_subscription(relay->subscriptions, conn_id, sub, filters, filter_count)) {
            log_sub_warn(conn_id, sub, "HANDLE_REQ", "failed to create subscription");
            send_closed(connection, sub, "error: server unavailable");
            /* DO NOT free filters - protocol_message_free will handle it (ownership NOT transferred) */
            log_sub_debug(conn_id, sub, "HANDLE_REQ", "EXIT early (create failed), filters still owned by proto_msg");
            return;
        }
        /* Subscription created successfully - subscription manager now owns the filters.
         * NULL out the filters in proto_msg so protocol_message_free doesn't double-free them. */
        log_sub_debug(conn_id, sub, "HANDLE_REQ", "subscription created, NULLing proto_msg filters to transfer ownership");
        proto_msg->payload.req.filters = NULL;
        proto_msg->payload.req.filters_count = 0;
        char reject_reason[256] = {0};
        if (!query_events(relay, conn_id, sub, filters, filter_count, false, reject_reason, sizeof(reject_reason))) {
            /* Query failed after subscription creation (e.g. auth revoked
             * between pre-check and query). Close the just-created
             * subscription so live broadcasts cannot leak to it. */
            subscription_manager_close_subscription(relay->subscriptions, conn_id, sub);
            if (strncmp(reject_reason, "auth-required:", 14) == 0) {
                nip_composition_send_auth_challenge(relay->nip_registry, conn_id);
            }
            send_closed(connection, sub,
                        reject_reason[0] ? reject_reason : "auth-required: authentication required");
        }
    } else {
        /* COUNT: query only, no subscription created. Filters remain owned by proto_msg.
         * protocol_message_free will free them. */
        log_sub_debug(conn_id, sub, "HANDLE_REQ", "COUNT query, filters borrowed (proto_msg retains ownership)");
        char reject_reason[256] = {0};
        if (!query_events(relay, conn_id, sub, filters, filter_count, true, reject_reason, sizeof(reject_reason))) {
            if (strncmp(reject_reason, "auth-required:", 14) == 0) {
                nip_composition_send_auth_challenge(relay->nip_registry, conn_id);
            }
            send_closed(connection, sub,
                        reject_reason[0] ? reject_reason : "auth-required: authentication required");
        }
    }
    log_sub_debug(conn_id, sub, "HANDLE_REQ", "EXIT");
}

/* Validation stage of the EVENT pipeline: structure,
 * event ID, Schnorr signature, delegation, relay timestamps.
 * Runs AFTER NIP publication policies (matching the legacy order where
 * accept_publish hooks ran before nip01_process_event validation) and BEFORE
 * kind dispatch. Reasons preserve the legacy wire messages.
 * 
 * NOTE: Proof of Work (NIP-13) is checked by NIP-13's publication policy,
 * NOT here, to avoid duplicate computation.
 * 
 * BORROWS event - does NOT take ownership. Caller (proto_msg) retains ownership.
 */
static bool validate_event_for_publish(relay_t *relay, const event_t *event,  /* BORROWED */
                                       char *reason, size_t reason_size) {
    /* Thin wrapper over the shared crypto core (runtime/validation_pool.c),
     * also used by pool workers: verdicts and reason strings agree
     * byte-for-byte between the sync loop path and the async pool path. */
    uint64_t validate_us = 0;
    bool ok;
    const char *id = event ? event->id : "null";
    int kind = event ? event->kind : 0;
    log_event_debug(0, id, kind, "VALIDATE_EVENT", "ENTRY event_ptr=%p (BORROWED)", (void*)event);
    if (event) {
        log_event_debug(0, event->id, event->kind, "VALIDATE_EVENT", "kind=%d id=%.16s pubkey=%.16s created_at=%lld",
                    event->kind, event->id, event->pubkey, (long long)event->created_at);
    }

    ok = validate_event_crypto(event,
                               relay->config.max_event_content_length,
                               relay->config.max_event_tags,
                               relay->config.created_at_lower_limit,
                               relay->config.created_at_upper_limit,
                               reason, reason_size, &validate_us);
    if (!ok) {
        log_event_error(0, id, kind, "VALIDATE_EVENT", "FAIL - %s",
                        (reason && reason[0]) ? reason : "rejected");
        log_debug("EVENT", "VALIDATE_EVENT", "EXIT (rejected)");
        return false;
    }

    log_event_info(0, id, kind, "VALIDATE_EVENT", "PASS");
    log_debug("EVENT", "VALIDATE_EVENT", "EXIT (PASS), event still owned by caller");
    return true;
}

static void handle_event(relay_t *relay, struct mg_connection *connection, const event_t *event) {
    /* BORROWED: event is owned by proto_msg, will be freed by protocol_message_free().
     * Do NOT call event_release - proto_msg owns the event and will free it via protocol_message_free. */
    const event_t *event_borrowed = event;
    char reject_reason[256] = {0};

    log_event_debug(0, event_borrowed->id, event_borrowed->kind, "HANDLE_EVENT", "ENTRY kind=%d id=%.16s pubkey=%.16s created_at=%lld", 
                event_borrowed->kind, event_borrowed->id, event_borrowed->pubkey,
                (long long)event_borrowed->created_at);
    
    /* Find connection ID */
    connection_session_t *session = connection_session_get_by_mg_connection(connection);
    connection_id_t conn_id = session ? connection_session_get_id(session) : 0;
    
    log_conn_debug(conn_id, "HANDLE_EVENT", "conn_id=%u", (unsigned)conn_id);

    /* 0. Duplicate pre-screen (both paths): bloom + exact index check, ~ns.
     * An exact hit was signature-verified when first accepted (the ring
     * only holds validated events), so the ~60µs Schnorr round-trip is
     * skipped and the tail runs with valid=true. Downstream detects the
     * duplicate again and produces the identical accept/broadcast outcome;
     * only the re-validation is skipped. */
    bool skip_validation = false;
    uint64_t pre_us = 0;
    if (relay->event_cache) {
        uint64_t t_pre = now_us();
        if (event_cache_is_duplicate(relay->event_cache, event_borrowed->id)) {
            skip_validation = true;
            log_conn_debug(conn_id, "HANDLE_EVENT", "step 0 - exact duplicate, skipping validation");
        }
        pre_us = now_us() - t_pre;
    }

    /* 1. Validate FIRST. Pool on: queue crypto validation and return; the
     * tail runs from the wakeup drain, in per-connection ws_seq order.
     * Pool off (or submit OOM): validate inline, exactly as before. */
    if (relay->validation_pool && session) {
        if (skip_validation) {
            /* Ordered inline-done job: identical outcome, no worker trip. */
            if (relay_submit_inline_result(relay, session, conn_id, event_borrowed,
                                           true, "", pre_us)) {
                log_conn_debug(conn_id, "HANDLE_EVENT", "duplicate queued inline, tail runs on advance");
                return;
            }
            log_conn_debug(conn_id, "HANDLE_EVENT", "inline submit failed, sync fallback");
        } else {
            log_conn_debug(conn_id, "HANDLE_EVENT", "step 1 - submit to validation pool");
            if (relay_submit_validation(relay, session, conn_id, event_borrowed)) {
                log_conn_debug(conn_id, "HANDLE_EVENT", "queued, tail runs on wakeup");
                return;
            }
            log_conn_debug(conn_id, "HANDLE_EVENT", "pool submit failed, sync fallback");
        }
    }
    log_conn_debug(conn_id, "HANDLE_EVENT", "step 1 - validate_event_for_publish");
    {
        bool valid;
        uint64_t validate_us;
        if (skip_validation) {
            valid = true;
            validate_us = pre_us;
            log_conn_debug(conn_id, "HANDLE_EVENT", "step 1 - SKIP (duplicate)");
        } else {
            uint64_t t_validate = now_us();
            valid = validate_event_for_publish(relay, event_borrowed, reject_reason, sizeof(reject_reason));
            validate_us = now_us() - t_validate;
            log_conn_debug(conn_id, "HANDLE_EVENT", "step 1 - %s", valid ? "PASS" : "FAIL");
        }
        /* take=false: tail never mutates; const cast is safe. */
        handle_event_tail(relay, connection, session, conn_id, (event_t *)event_borrowed,
                          valid, reject_reason, validate_us, false);
    }
    /* DO NOT call event_release - proto_msg owns the event and will free it via protocol_message_free */
}

/* Insert an event synchronously, with its full tag index.
 *
 * The fallback for events the cache will not take (a durable kind, a
 * failed append). The indexed tags come from the shared growable
 * extractor, so this path indexes the SAME set as the cache flush: a
 * follow list with thousands of p tags stays fully searchable here too.
 * (The old fixed 64-entry array clipped the set, so a list inserted
 * synchronously answered #p only for its first 64 follows.) */
static storage_insert_result_t relay_insert_with_index(relay_t *relay,
                                                       const event_t *event) {
    event_tags_index_list_t indexed = {0};
    if (!event_tags_collect_indexed(event, &indexed)) {
        /* Out of memory building the tag index: refuse the event rather
         * than store it unindexed (the cache path keeps it unflushed and
         * retries instead). */
        storage_insert_result_t failed = {0};
        failed.result = STORAGE_ERROR;
        snprintf(failed.error_message, sizeof(failed.error_message), "out of memory");
        return failed;
    }
    /* Writer path: brief write-lock hold on the shared write connection
     * (the handler section already holds it for special kinds; the
     * recursive lock nests safely). */
    storage_write_lock_acquire();
    storage_insert_result_t result = relay->storage->insert_record(
        event, indexed.items, indexed.count);
    storage_write_lock_release();
    event_tags_index_free(&indexed);
    return result;
}

/* Pipeline tail: policy -> kind dispatch -> dedup/append -> OK ->
 * broadcast. Runs inline (sync path) or from the validation drain (async
 * path), always on the loop thread. BORROWS event; async callers free the
 * job copy afterwards. `valid`/`reason` are the validation verdict. */
static bool handle_event_tail(relay_t *relay,
                              struct mg_connection *connection,
                              connection_session_t *session,
                              connection_id_t conn_id,
                              event_t *event,
                              bool valid, const char *reason,
                              uint64_t validate_us,
                              bool take_ownership) {
    char reject_reason[256] = {0};
    /* Deferred OK: with durable_writes, a freshly cached event's OK waits
     * for the flush containing its seq (tail send skipped below). */
    bool deferred_ok = false;
    /* Adopted by the cache on the append path (async owned events only);
     * every early return below must return this flag. */
    bool adopted = false;
    event_t *event_borrowed = event;

    if (!valid) {
        log_conn_warn(conn_id, "HANDLE_EVENT", "validation FAILED - %s",
                      reason ? reason : "");
        send_ok(connection, event_borrowed->id, false, reason ? reason : "");
        log_conn_debug(conn_id, "HANDLE_EVENT", "EXIT early (validation failed)");
        return adopted;
    }    g_timings.validate_us += validate_us;

    /* 2. Then check NIP publication policies (NIP-13 PoW, NIP-26 delegation, NIP-42 auth, etc.) */
    log_conn_debug(conn_id, "HANDLE_EVENT", "step 2 - nip_composition_check_publication");
    uint64_t t_policy = now_us();
    log_event_debug(conn_id, event_borrowed->id, event_borrowed->kind, "CHECK_PUBLICATION",
                    "conn_id=%u event_kind=%d event_id=%.16s",
                    (unsigned)conn_id, event_borrowed->kind, event_borrowed->id);
    if (!nip_composition_check_publication(relay->nip_registry, conn_id, event_borrowed, reject_reason, sizeof(reject_reason))) {
        log_conn_warn(conn_id, "HANDLE_EVENT", "policy FAILED - %s", reject_reason);
        send_ok(connection, event_borrowed->id, false, reject_reason);
        /* Tail owns the event in neither mode here (proto_msg original on
         * the sync path, pool job copy on the async path); callers free. */
        log_conn_debug(conn_id, "HANDLE_EVENT", "EXIT early (policy failed)");
        return adopted;
    }
    log_conn_debug(conn_id, "HANDLE_EVENT", "step 2 - PASS");
    uint64_t t_dispatch = now_us();
    g_timings.policy_us += t_dispatch - t_policy;
    
    /* 3. Process via kind handler (NIP-01 replaceable/addressable, etc.)
     * Special kinds touch the DB directly (upsert/delete). With the writer,
     * complete any in-flight flush first so handlers observe every
     * accepted event, then hold the write lock across the whole section
     * (handler writes + purge + durable fallback below share the single
     * write connection with the writer's transactions). Legacy path keeps
     * the synchronous flush. Rare kinds only; regular kinds never wait. */
    log_conn_debug(conn_id, "HANDLE_EVENT", "step 3 - nip_composition_process_kind");
    bool kind_section = relay->writer && relay_kind_needs_sync(event_borrowed->kind);
    if (relay_kind_needs_sync(event_borrowed->kind)) {
        if (relay->writer) {
            relay_wait_flush(relay);
        } else {
            event_cache_flush_sync(relay);
        }
    }
    if (kind_section) storage_write_lock_acquire();
    nip_kind_composition_result_t kind_result = nip_composition_process_kind(
        relay->nip_registry, conn_id, event_borrowed, relay->storage, relay->config.service_url);
    uint64_t t_after_dispatch = now_us();
    g_timings.dispatch_us += t_after_dispatch - t_dispatch;

    nip01_process_result_t result;
    if (kind_result.any_handler_matched) {
        result = kind_result.result;
        if (result.accepted && relay_kind_needs_sync(event_borrowed->kind)) {
            event_cache_purge_for_special(relay, event_borrowed);
        }
        log_event_debug(conn_id, event_borrowed->id, event_borrowed->kind, "HANDLE_EVENT", "kind handler matched, accepted=%d broadcast=%d msg=%s",
                    result.accepted, result.should_broadcast, result.response_msg);
    }
    /* Handler-matched REGULAR kinds may delegate storage: kind handlers such
     * as NIP-10 (kind 1) and NIP-17 (kinds 14/15) only vote in the composed
     * result, while NIP-01's replaceable/addressable listeners write storage
     * themselves (those kinds are always needs_sync). Delegated regular kinds
     * must flow through the default append path below, or they end up
     * validated, OK'd, broadcast - and silently invisible to every query. */
    bool default_store_path = !kind_result.any_handler_matched
        || (result.accepted && result.should_store &&
            !relay_kind_needs_sync(event_borrowed->kind));
    if (default_store_path) {
        if (kind_result.any_handler_matched) {
            log_conn_debug(conn_id, "HANDLE_EVENT", "regular kind via handler: delegated store through default path");
        } else {
            log_conn_debug(conn_id, "HANDLE_EVENT", "no kind handler, using default NIP-01");
        }
        /* Default NIP-01 behavior for kinds without handlers */
        if (event_borrowed->kind >= 20000 && event_borrowed->kind < 30000) {
            /* Ephemeral kinds: accept+broadcast without storing */
            result.accepted = true;
            result.should_broadcast = true;
            result.response_msg[0] = '\0';
        } else {
            /* Dedup: cache index only. The per-event DB SELECT used to live
             * here, but it serialized every accept against the flush
             * transaction's write lock (throughput pinned ~160/s, latency
             * growing with publisher count). Duplicates already persisted
             * are caught at flush time by the id UNIQUE constraint
             * (STORAGE_DUPLICATE advances persisted_seq without writing),
             * so the DB stays clean and the hot path stays off SQLite. */
            uint64_t t_dedup = now_us();
            bool is_dup = false;
            if (relay->event_cache) {
                event_t *hit = event_cache_get_by_id(relay->event_cache, event_borrowed->id);
                if (hit) { event_free(hit); is_dup = true; }
            }
            g_timings.dedup_cache_us += now_us() - t_dedup;
            if (is_dup) {
                result.accepted = true;
                result.should_broadcast = true;
                snprintf(result.response_msg, sizeof(result.response_msg), "duplicate: event already exists");
            } else {
            uint64_t t_store = now_us();
            /* Regular kinds: use event cache (write-behind). Async owned
             * events move straight into the ring (no second deep copy);
             * on failure the caller still owns the event (sync-insert
             * below borrows it, drain frees it). */
            uint64_t seq = 0;
            if (relay->event_cache) {
                if (take_ownership) {
                    seq = event_cache_append_owned(relay->event_cache, event_borrowed);
                    adopted = (seq != 0);
                } else {
                    seq = event_cache_append(relay->event_cache, event_borrowed);
                }
            }

            if (seq > 0) {
                /* Successfully cached */
                result.accepted = true;
                result.should_broadcast = true;
                result.response_msg[0] = '\0';
                log_conn_debug(conn_id, "HANDLE_EVENT", "cached seq=%llu", (unsigned long long)seq);
                if (relay->config.durable_writes && session) {
                    /* Durable-at-ack: OK waits for the flush containing seq.
                     * Broadcast still goes out immediately (plan hot path). */
                    connection_session_enqueue_durable_ok(session, event_borrowed->id, seq);
                    deferred_ok = true;
                }
                /* Count-based flush trigger: a full batch never waits for
                 * the timer. Drain ready completions first so the mirror
                 * (and backpressure signal) is prompt even if a wakeup is
                 * still queued behind socket traffic. */
                if (event_cache_pending_count(relay->event_cache) >= relay->event_cache->flush_batch) {
                    if (relay->writer) {
                        relay_drain_writer(relay);
                        relay_request_flush(relay);
                    } else {
                        event_cache_flush_sync(relay);
                    }
                }
            } else if (relay->event_cache && event_cache_is_full(relay->event_cache)) {
                /* Backpressure: cache full of unflushed events */
                result.accepted = false;
                result.should_broadcast = false;
                snprintf(result.response_msg, sizeof(result.response_msg), "rate-limited: cache full");
            } else {
                /* Fallback to synchronous insert (e.g., durable kind). */
                storage_insert_result_t insert_result =
                    relay_insert_with_index(relay, event_borrowed);
                log_conn_debug(conn_id, "HANDLE_EVENT", "storage insert result=%d", insert_result.result);
                if (insert_result.result == STORAGE_OK) {
                    result.accepted = true;
                    result.should_broadcast = true;
                    result.response_msg[0] = '\0';
                } else if (insert_result.result == STORAGE_DUPLICATE) {
                    result.accepted = true;
                    result.should_broadcast = true;
                    snprintf(result.response_msg, sizeof(result.response_msg), "duplicate: event already exists");
                } else {
                    result.accepted = false;
                    result.should_broadcast = false;
                    snprintf(result.response_msg, sizeof(result.response_msg), "error: %s", insert_result.error_message);
                }
            }
            g_timings.store_us += now_us() - t_store;
            }
        }
        log_event_debug(conn_id, event_borrowed->id, event_borrowed->kind, "HANDLE_EVENT", "default result accepted=%d broadcast=%d msg=%s",
                    result.accepted, result.should_broadcast, result.response_msg);
    }
    
    log_conn_info(conn_id, "HANDLE_EVENT", "sending OK response accepted=%d msg=%s", result.accepted, result.response_msg);
    /* End of the kind-handler section (special kinds only): releases the
     * write connection before socket IO. */
    if (kind_section) storage_write_lock_release();
    uint64_t t_ok = now_us();
    /* Send OK directly unless deferred for durability (flushed later) */
    if (!deferred_ok) {
        send_ok(connection, event_borrowed->id, result.accepted, result.response_msg);
    }
    uint64_t t_broadcast = now_us();
    g_timings.ok_us += t_broadcast - t_ok;

    if (result.accepted && result.should_broadcast) {
        log_conn_debug(conn_id, "HANDLE_EVENT", "broadcasting event");
        broadcast_event(relay, event_borrowed);
    }
    g_timings.broadcast_us += now_us() - t_broadcast;
    g_timings.n++;
    timing_maybe_report(relay);

    log_conn_debug(conn_id, "HANDLE_EVENT", "END");
    return adopted;
}

/* wait_for_seq test barrier: reply SEQ_SYNCED once persisted_seq reaches
 * the target. Bare form targets the current tip (everything accepted so
 * far); explicit N must not exceed the tip (fail fast, never hang). */
static void handle_wait_for_seq(relay_t *relay, struct mg_connection *connection,
                                bool has_seq, uint64_t req_seq) {
    connection_session_t *session = connection_session_get_by_mg_connection(connection);
    connection_id_t conn_id = session ? connection_session_get_id(session) : 0;
    uint64_t tip = 0;
    uint64_t persisted = 0;
    uint64_t target;
    if (relay && relay->event_cache) {
        uint64_t next = event_cache_next_seq(relay->event_cache);
        tip = next > 0 ? next - 1 : 0;
        persisted = event_cache_persisted_seq(relay->event_cache);
    }
    log_proto_debug(conn_id, "WAIT_FOR_SEQ", "has_seq=%d req=%llu tip=%llu persisted=%llu",
                    has_seq, (unsigned long long)req_seq,
                    (unsigned long long)tip, (unsigned long long)persisted);
    if (has_seq && req_seq > tip) {
        send_notice(connection, "error: unknown seq");
        return;
    }
    target = has_seq ? req_seq : tip;
    if (target <= persisted) {
        char *synced = protocol_serialize_seq_synced(target);
        if (synced) {
            relay_send_frame(connection, synced);
            protocol_free_string(synced);
        }
        return;
    }
    if (!session) {
        send_notice(connection, "error: unknown seq");
        return;
    }
    connection_session_arm_seq_waiter(session, target);
}

/* send_refused_event_ok - Answer a refused EVENT with the OK NIP-01 requires.
 *
 * A publisher waits for an OK carrying its event id. Without one it waits
 * forever (or until its own timeout) and never learns why the relay said
 * no -- the difference between "too many tags" and "the relay went quiet".
 * Only frames whose id could be trusted are answered this way.
 */
static void send_refused_event_ok(struct mg_connection *connection,
                                  const char *event_id, const char *reason) {
    if (!connection || !event_id || !event_id[0]) return;
    send_ok(connection, event_id, false,
            (reason && reason[0]) ? reason : "error: invalid event");
}

static void handle_message(relay_t *relay, struct mg_connection *connection, struct mg_ws_message *message) {
    char reject_reason[256] = {0};
    protocol_message_t proto_msg;
    bool proto_valid;
    bool consumed = false;

    log_proto_debug(0, "HANDLE_MESSAGE", "ENTRY len=%zu data=%.100s", message->data.len, message->data.buf);

    /* Find connection ID (needed by both the pool fast path and dispatch). */
    connection_session_t *session = connection_session_get_by_mg_connection(connection);
    connection_id_t conn_id = session ? connection_session_get_id(session) : 0;

    /* Fast path: probable EVENT frames go to the pool unparsed (parse +
     * validate on the worker). Peek is conservative: anything doubtful
     * falls through to the normal path below. NIP interceptors only
     * consume AUTH (nip42_message_intercept_fn), never EVENTs, so skipping
     * on_message here changes nothing observable. */
    if (relay->validation_pool && session &&
        vpool_peek_is_event(message->data.buf, message->data.len)) {
        if (relay_submit_bytes(relay, session, conn_id,
                               message->data.buf, message->data.len)) {
            return;
        }
        log_proto_debug(conn_id, "HANDLE_MESSAGE", "pool submit failed, sync fallback");
    }

    /* Parse using the protocol parser with config limits */
    uint64_t t_parse = now_us();
    proto_valid = protocol_parse_client_message(message->data.buf, message->data.len,
                                                 &relay->config, &proto_msg, reject_reason, sizeof(reject_reason));
    /* Attribute parse cost to EVENTs only (n counts EVENTs): the ingest
     * path is what we are optimizing; REQ/CLOSE parse is off the chart. */
    if (proto_valid && proto_msg.command == PROTOCOL_CMD_EVENT) {
        g_timings.parse_us += now_us() - t_parse;
    }

    log_proto_debug(0, "HANDLE_MESSAGE", "parse result=%d command=%d proto_msg_ptr=%p", proto_valid, proto_msg.command, (void*)&proto_msg);

    /* session/conn_id resolved above (pool fast path needs them pre-parse). */

    if (!proto_valid) {
        log_proto_warn(conn_id, "HANDLE_MESSAGE", "INVALID proto - %s", reject_reason);
        if (reject_reason[0]) {
            send_notice(connection, reject_reason);
        }
        if (proto_msg.has_rejected_event_id) {
            send_refused_event_ok(connection, proto_msg.rejected_event_id, reject_reason);
        }
        log_debug("PROTOCOL", "HANDLE_MESSAGE", "EXIT early (invalid proto), no proto_msg to free");
        return;
    }

    /* Log ownership state after successful parse */
    log_debug("PROTOCOL", "HANDLE_MESSAGE", "proto_msg owns - event: %s, filters: %s, sub_id: %s",
                proto_msg.command == PROTOCOL_CMD_EVENT ? "yes" : "no",
                (proto_msg.command == PROTOCOL_CMD_REQ || proto_msg.command == PROTOCOL_CMD_COUNT) ? "yes" : "no",
                (proto_msg.command == PROTOCOL_CMD_REQ || proto_msg.command == PROTOCOL_CMD_COUNT || proto_msg.command == PROTOCOL_CMD_CLOSE) ? "yes" : "no");

    /* Offer to message intercept capabilities (e.g. NIP-42 AUTH) */
    consumed = nip_composition_on_message(relay->nip_registry, conn_id, &proto_msg);
    if (consumed) {
        log_proto_info(conn_id, "HANDLE_MESSAGE", "message consumed by interceptor");
    }

    if (!consumed) {
        log_debug("PROTOCOL", "HANDLE_MESSAGE", "dispatching command=%d", proto_msg.command);
        switch (proto_msg.command) {
            case PROTOCOL_CMD_REQ:
                log_proto_info(conn_id, "HANDLE_MESSAGE", "dispatching REQ sub=%s", proto_msg.payload.req.subscription_id);
                handle_req(relay, connection, &proto_msg, false);
                break;
            case PROTOCOL_CMD_COUNT:
                log_proto_info(conn_id, "HANDLE_MESSAGE", "dispatching COUNT sub=%s", proto_msg.payload.count.subscription_id);
                handle_req(relay, connection, &proto_msg, true);
                break;
            case PROTOCOL_CMD_CLOSE:
                log_proto_info(conn_id, "HANDLE_MESSAGE", "dispatching CLOSE sub=%s", proto_msg.payload.close.subscription_id);
                if (proto_msg.payload.close.subscription_id) {
                    remove_subscriptions(relay, connection, proto_msg.payload.close.subscription_id);
                }
                break;
            case PROTOCOL_CMD_EVENT:
                log_proto_info(conn_id, "HANDLE_MESSAGE", "dispatching EVENT");
                handle_event(relay, connection, &proto_msg.payload.event.event);
                break;
            case PROTOCOL_CMD_WAIT_FOR_SEQ:
                log_proto_info(conn_id, "HANDLE_MESSAGE", "dispatching WAIT_FOR_SEQ");
                handle_wait_for_seq(relay, connection,
                                    proto_msg.payload.wait_for_seq.has_seq,
                                    proto_msg.payload.wait_for_seq.seq);
                break;
            case PROTOCOL_CMD_AUTH:
                /* AUTH was already offered to interceptors above (NIP-42 owns
                 * the challenge flow and answers OK itself). Reaching here
                 * means no capability consumed it: malformed AUTH or no AUTH
                 * provider in this module generation. */
                log_proto_warn(conn_id, "HANDLE_MESSAGE", "AUTH not consumed by interceptor, sending error");
                send_notice(connection, "error: invalid auth");
                break;
            default:
                log_proto_warn(conn_id, "HANDLE_MESSAGE", "UNKNOWN command=%d", proto_msg.command);
                send_notice(connection, "error: invalid request");
                break;
        }
    } else {
        log_debug("PROTOCOL", "HANDLE_MESSAGE", "message consumed by interceptor, proto_msg still owned here");
    }

    log_debug("PROTOCOL", "HANDLE_MESSAGE", "calling protocol_message_free, proto_msg_ptr=%p", (void*)&proto_msg);
    protocol_message_free(&proto_msg);
    log_debug("RELAY", "HANDLE_MESSAGE", "EXIT");
}

static bool module_file_fingerprint(const char *path, struct stat *metadata, uint64_t *hash) {
    FILE *file;
    unsigned char buffer[8192];
    size_t count;
    uint64_t value = UINT64_C(1469598103934665603);
    if (!path || !metadata || !hash || stat(path, metadata) != 0) return false;
    file = fopen(path, "rb");
    if (!file) return false;
    while ((count = fread(buffer, 1, sizeof(buffer), file)) != 0) {
        for (size_t index = 0; index < count; ++index) {
            value ^= buffer[index];
            value *= UINT64_C(1099511628211);
        }
    }
    if (ferror(file)) {
        fclose(file);
        return false;
    }
    fclose(file);
    *hash = value;
    return true;
}

static void nhr_check_candidate_timer(void *arg) {
    relay_t *relay = (relay_t *)arg;
    if (!relay || !relay->host_runtime) return;
    
    struct stat st;
    uint64_t module_hash;
    if (!relay->watched_module_path[0] ||
        !module_file_fingerprint(relay->watched_module_path, &st, &module_hash)) return;
    
    if (st.st_mtime == relay->watched_module_mtime && st.st_size == relay->watched_module_size &&
        module_hash == relay->watched_module_hash) {
        relay->watched_module_pending = false;
        return;
    }
    
    if (!relay->watched_module_pending || st.st_mtime != relay->pending_module_mtime ||
        st.st_size != relay->pending_module_size || module_hash != relay->pending_module_hash) {
        relay->watched_module_pending = true;
        relay->pending_module_mtime = st.st_mtime;
        relay->pending_module_size = (long)st.st_size;
        relay->pending_module_hash = module_hash;
    }
    
    Nhr_Library candidate;
    if (!nhr_runtime_build_candidate(relay->host_runtime, relay->watched_module_path, &candidate)) {
        log_nhr_warn("RELOAD", "candidate rejected; continuing current module");
        return;
    }
    
    /* Activation swaps module code synchronously on this event-loop thread;
     * no dispatch runs concurrently. Re-point the host capability table at
     * the new generation (or the rollback generation on failure) so
     * changed/added/removed NIPs take effect without restart. Nodes are
     * host-owned deep copies; old function pointers never survive the swap. */
    bool activated = nhr_runtime_activate_candidate(relay->host_runtime, &candidate);
    relay_hot_swap_capabilities(relay);
    if (activated) {
        relay->watched_module_mtime = st.st_mtime;
        relay->watched_module_size = (long)st.st_size;
        relay->watched_module_hash = module_hash;
        relay->watched_module_pending = false;
        log_nhr_info("RELOAD", "loaded new module generation");
    } else {
        log_nhr_warn("RELOAD", "candidate rejected; retrying published artifact");
    }
}

static void plugin_timer_fn(void *arg) {
    relay_t *relay = (relay_t *)arg;
    if (!relay) return;

    /* Shared delivery path: ALL maintenance handlers run (see composition
     * rules). Interval is fixed at startup; per-generation intervals are
     * honored on next reload via fresh timer registration. */
    nip_composition_run_maintenance(relay->nip_registry, relay->storage);
}

/* Event cache flush timer callback */
static void event_cache_flush_timer(void *arg) {
    relay_t *relay = (relay_t *)arg;
    if (!relay || !relay->event_cache || !relay->storage) return;

    if (relay->writer) {
        /* Writer path: releases run on the mirror (also after every
         * completion); the timer only triggers the next batch and resets
         * a wedged flag. Drain first: prompt mirror under flood. */
        relay_drain_writer(relay);
        release_durable_oks(relay);
        release_seq_waiters(relay);
        if (relay->flush_in_flight &&
            now_us() - relay->flush_started_us > 30000000ULL) {
            log_storage_error("EVENT_CACHE", "stale writer flush, resetting");
            relay->flush_in_flight = false;
        }
        relay_request_flush(relay);
        return;
    }

    uint64_t t0 = now_us();
    size_t flushed = event_cache_flush(relay->event_cache, relay->storage);
    uint64_t dt_flush = now_us() - t0;
    if (flushed > 0) {
        /* One log line per flush COMMIT (max_seq rode along inside it, so
         * flush lines also serve as the fsync counter for bench analysis). */
        const char *path = getenv("TIMINGS_PATH");
        FILE *f;
        if (!path || !path[0]) path = "build/event_timings.log";
        f = fopen(path, "a");
        if (f) {
            fprintf(f, "port=%d flush batch=%zu flush_us=%llu\n",
                    relay ? relay->config.port : 0, flushed,
                    (unsigned long long)dt_flush);
            fclose(f);
        }
    }
    release_durable_oks(relay);
    release_seq_waiters(relay);
}

/* NOTE: relay_send_frame() is the sole WebSocket frame sender. Relay and
 * NIP code resolve opaque connection IDs to connections and delegate here
 * — no Mongoose frame sends outside this module. */

void relay_send_frame(struct mg_connection *connection, const char *json) {
    if (connection && json) {
        mg_ws_send(connection, json, strlen(json), WEBSOCKET_OP_TEXT);
    }
}

void relay_send_json(connection_id_t connection_id, const char *json) {
    connection_session_t *session = connection_session_get(connection_id);
    struct mg_connection *connection = session ?
        connection_session_get_mg_connection(session) : NULL;
    if (connection && json) {
        relay_send_frame(connection, json);
    }
}

void relay_hot_swap_capabilities(relay_t *relay) {
    if (!relay || !relay->nip_registry || !relay->host_runtime) return;
    if (!relay->host_runtime->library.handle ||
        !relay->host_runtime->active.register_capabilities) return;
    nip_registry_clear(relay->nip_registry);
    relay->host_runtime->active.register_capabilities(relay->nip_registry);
}