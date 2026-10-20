#ifndef WRITER_H_
#define WRITER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "event_cache.h"

/* ============================================================================
 * WRITER.H - Single SQLite writer thread.
 *
 * The SOLE writer to the database: owns the write connection's transaction
 * stream (one BEGIN..COMMIT per batch = one fsync), the persisted_seq
 * truth, and meta(max_seq). The event cache ring is the queue: the loop
 * snapshots borrowed-pointer batches (no copies) and the writer inserts
 * them, then reports completions the loop applies to its mirror.
 *
 * The loop never writes while the writer runs (kind-handler sections take
 * storage_write_lock around the shared write connection instead).
 * Completions ride the same wakeup mechanism as the other pools: after
 * queueing a completion the writer calls wake (mg_wakeup); the loop drains
 * via writer_try_pop(). A second notify callback feeds the synchronous
 * pre-flush waiter (special kinds) via condvar, since the loop is blocked
 * and cannot process wakeups meanwhile.
 * ============================================================================ */

/* One committed batch report. Heap-allocated; writer transfers ownership
 * to the loop on try_pop. */
typedef struct {
    size_t flushed;    /* committed prefix length */
    uint64_t frontier; /* committed prefix frontier (apply iff committed) */
    bool committed;    /* false: tx failed, nothing advanced, retry later */
    uint64_t flush_us; /* writer-measured batch span (log parity) */
} writer_done_t;

typedef struct writer writer_t;

/* Create + start the writer (storage BORROWED, outlives the writer;
 * storage itself is shut down after relay destroy). wake/notify may be
 * NULL for tests (poll try_pop). */
writer_t *writer_create(storage_context_t *storage,
                        void (*wake)(void *wake_ctx), void *wake_ctx,
                        void (*notify)(void *notify_ctx), void *notify_ctx);

/* Signal shutdown, join, free queued batches (arrays only, never events).
 * Undrained completions are freed here. */
void writer_destroy(writer_t *w);

/* Submit a snapshot batch; writer takes ownership of the ARRAYS
 * (events stay ring-owned). False on OOM/shutdown (caller frees arrays). */
bool writer_submit(writer_t *w, event_cache_batch_t *batch);

/* Pop one completion (ownership to caller), or NULL when empty. */
writer_done_t *writer_try_pop(writer_t *w);

/* Free a completion. NULL-safe. */
void writer_done_free(writer_done_t *done);

#endif /* WRITER_H_ */
