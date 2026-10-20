#ifndef FANOUT_WORKER_H_
#define FANOUT_WORKER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nostrogotho.h"
#include "subscriptions/subscription_manager.h"

/* ============================================================================
 * FANOUT_WORKER.H - Live-broadcast match+serialize worker.
 *
 * A single worker thread runs subscription_manager_match_collect (match +
 * per-sub frame serialize under the manager lock) on thread-owned event
 * copies. The delivery veto (can_deliver) and all socket sends stay on the
 * event-loop thread, which drains completions on MG_EV_WAKEUP, vetoes, sends,
 * and frees.
 *
 * The worker never touches sessions, the event cache, storage, the NIP
 * registry, or Mongoose. Like the validation pool it signals the loop
 * through a wake callback (mg_wakeup), never directly.
 * ============================================================================ */

/* One completed broadcast. Heap-allocated; worker transfers ownership to
 * the loop on try_pop. */
typedef struct {
    event_t *event; /* OWNED: needed on the loop for the can_deliver veto */
    sub_delivery_t *deliveries; /* OWNED array (free with free_deliveries) */
    size_t delivery_count;
    uint64_t match_us; /* measured on worker; loop folds into broadcast_us */
} fanout_done_t;

typedef struct fanout_worker fanout_worker_t;

/* Create + start the worker (subs is BORROWED: must outlive the worker;
 * relay stops the worker before destroying subscriptions). wake/wake_ctx
 * is called after every completion push (may be NULL for tests). */
fanout_worker_t *fanout_worker_create(subscription_manager_t *subs,
                                      void (*wake)(void *wake_ctx),
                                      void *wake_ctx);

/* Stop the thread, join, free queued events. In-flight event finishes
 * first; undrained completions are freed here. */
void fanout_worker_destroy(fanout_worker_t *worker);

/* Submit an owned event copy for broadcast (false = OOM/shutdown, caller
 * keeps the event). */
bool fanout_worker_submit(fanout_worker_t *worker, event_t *event_owned);

/* Pop one completed broadcast (ownership to caller), or NULL when empty.
 * Loop-thread only. */
fanout_done_t *fanout_worker_try_pop(fanout_worker_t *worker);

/* Free a completion (event + deliveries). NULL-safe. */
void fanout_done_free(fanout_done_t *done);

#endif /* FANOUT_WORKER_H_ */
