#ifndef VALIDATION_POOL_H_
#define VALIDATION_POOL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "nostrogotho.h"
#include "relay/connection_id.h"
#include "relay/config.h"

/* ============================================================================
 * VALIDATION_POOL.H - Crypto-only EVENT validation thread pool.
 *
 * Workers run the pure-CPU part of validate_event_for_publish (structure,
 * bounds, canonical digest, id compare, Schnorr, timestamp window) on
 * thread-owned event copies. Everything else (NIP policy, kind dispatch,
 * dedup, cache append, broadcast, OK sends, sessions, storage, registry)
 * stays on the event-loop thread.
 *
 * Ordering: jobs carry (conn_id, ws_seq). Completions may return in any
 * order across connections; the loop re-serializes per connection through
 * vpool_inbox_t (all inbox ops are loop-thread-only).
 *
 * Wakeup: the pool never touches Mongoose. After queueing a completion it
 * calls the wake callback (set by the relay layer to mg_wakeup); the loop
 * drains via validation_pool_try_pop().
 * ============================================================================ */

/* One validation job. Heap-allocated; pool takes ownership on submit and
 * transfers ownership of completed jobs back on try_pop. Two modes:
 * - Bytes mode (msg != NULL): worker parses the raw WS frame, bloom-screens
 *   the ID, and validates. Outcomes: parse_error | maybe_dup (parsed but
 *   UNVALIDATED: loop exact-checks, resubmits on miss) | validated.
 * - Event mode (msg == NULL, event != NULL): worker validates a pre-parsed
 *   event (resubmit path + legacy direct submit).
 * The loop peek (vpool_peek_is_event) routes probable EVENT frames here;
 * anything else takes the synchronous handle_message path. */
typedef struct {
    /* Bytes-mode inputs (loop -> worker). msg is OWNED; config is BORROWED
     * read-only relay config (parse limits only; never mutated at runtime;
     * relay outlives the pool via join-before-destroy). */
    char *msg;
    size_t msg_len;
    const relay_config_t *config;
    /* Bloom pre-screen (event_cache_bloom_probe + cache). Miss-safe under
     * concurrent loop mutation: a stale miss only costs a full validation. */
    bool (*bloom_probe)(void *bloom_ctx, const char *id);
    void *bloom_ctx;
    /* Event input: parsed on worker (bytes mode) or submitted pre-parsed
     * (event mode). OWNED in both cases once submitted. */
    event_t *event;
    connection_id_t conn_id; /* numeric only: never a session/mg pointer */
    uint64_t ws_seq;         /* per-connection order tag */
    /* Validation config snapshot (plain values, no relay pointer). */
    size_t max_content_length;
    int max_event_tags;
    time_t created_at_lower_limit;
    time_t created_at_upper_limit;
    /* Outcomes (worker -> loop). */
    bool parsed_ok;   /* bytes mode: event parsed into event */
    bool parse_error; /* bytes mode: frame unparseable (reason set, verbatim) */
    bool maybe_dup;   /* bytes mode: bloom hit, validation SKIPPED */
    bool valid;
    /* Bytes mode: the id of the refused EVENT, when the frame carried a
     * well-formed one. The loop answers with an OK (NIP-01) instead of
     * leaving the publisher waiting for one that never comes. */
    char rejected_event_id[MAX_ID_SIZE + 1];
    bool has_rejected_event_id;
    char reason[256];
    uint64_t parse_us;    /* worker-measured parse span (0 in event mode) */
    uint64_t validate_us; /* worker-measured span: validate (event mode) or parse+validate (bytes mode) */
} validation_job_t;

/* Shared crypto validation core: the exact checks validate_event_for_publish
 * performs, minus relay/logging coupling. Used by pool workers AND (via thin
 * wrapper) the synchronous loop path so both agree byte-for-byte on verdicts
 * and reason strings. Thread-safe on thread-owned ev (pure + crypto only). */
bool validate_event_crypto(const event_t *ev,
                           size_t max_content_length,
                           int max_event_tags,
                           time_t created_at_lower_limit,
                           time_t created_at_upper_limit,
                           char *reason, size_t reason_size,
                           uint64_t *validate_us_out);

/* Conservative EVENT detector for routing raw WS frames to the pool.
 * Returns true only for an unambiguous ["EVENT",...] prefix; anything
 * doubtful returns false and the frame takes the normal synchronous path
 * (which produces the exact error behavior). Never misroutes: a true
 * EVENT missed here is just parsed on the loop. */
bool vpool_peek_is_event(const char *data, size_t len);

typedef struct validation_pool validation_pool_t;

/* Create a pool with `workers` threads (workers < 1 returns NULL: caller
 * keeps the synchronous loop path). wake/wake_ctx is called after every
 * completion push (may be NULL for tests that poll). */
validation_pool_t *validation_pool_create(int workers,
                                          void (*wake)(void *wake_ctx),
                                          void *wake_ctx);

/* Stop threads, join, free queued jobs. Safe with in-flight worker jobs:
 * workers finish their current job before exiting; unfinished queued jobs
 * are freed. */
void validation_pool_destroy(validation_pool_t *pool);

/* Submit a heap job; pool takes ownership (false = OOM, caller keeps job).
 * Thread-safe; callable from the loop thread only by convention. */
bool validation_pool_submit(validation_pool_t *pool, validation_job_t *job);

/* Pop one completed job (ownership to caller), or NULL when empty.
 * Call repeatedly on MG_EV_WAKEUP. Loop-thread only. */
validation_job_t *validation_pool_try_pop(validation_pool_t *pool);

/* ---- Per-connection reorder inbox (loop-thread only) ---- */

typedef struct vpool_node vpool_node_t;

/* FIFO of submitted jobs for one connection, in ws_seq order. */
typedef struct {
    vpool_node_t *head;
    vpool_node_t *tail;
    uint64_t next_seq; /* ws_seq to assign to the next submitted EVENT */
} vpool_inbox_t;

void vpool_inbox_init(vpool_inbox_t *inbox);
/* Append a submitted job (must have job->ws_seq == inbox->next_seq).
 * Returns false on OOM (job NOT queued; caller frees it). */
bool vpool_inbox_push(vpool_inbox_t *inbox, validation_job_t *job);
/* Mark a completed job done (matched by pointer). Returns false when the
 * job is not queued (disconnect-cleared or push-OOM): the drain path frees
 * such completions instead of leaking them. */
bool vpool_inbox_mark_done(vpool_inbox_t *inbox, validation_job_t *job);
/* Pop the head job iff it is done (ready to run the pipeline tail).
 * Returns NULL when the head is still in flight. */
validation_job_t *vpool_inbox_pop_ready(vpool_inbox_t *inbox);
/* True when no jobs are outstanding. */
bool vpool_inbox_empty(const vpool_inbox_t *inbox);

/* Number of queued jobs (in flight + completed-but-blocked). Loop-thread
 * only; used for backpressure (sync inline past the cap). */
size_t vpool_inbox_depth(const vpool_inbox_t *inbox);
/* Drop all queued jobs (disconnect path); frees job + owned event. */
void vpool_inbox_clear(vpool_inbox_t *inbox);

#endif /* VALIDATION_POOL_H_ */
