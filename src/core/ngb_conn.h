/* ngb_conn.h - the ngws backend's connection object, shared by the backend
 * modules (backend_ngws.c, ngb_outbox.c, ngb_workers.c, ngb_writer.c).
 * Not a public API: the relay core sees only relay_conn_t.
 *
 * Lifetime: allocated by the I/O loop in on_open with one reference held by
 * the socket; every queued job and writer entry holds another. The last
 * relay_conn_unref() calls ngb_destroy (ngb_outbox.c), which frees the
 * object on its own loop after every outbox record that may point at it
 * has run (see ngb_outbox.h).
 *
 * Field ownership:
 *   base     relay_conn_t; base.closed is the cross-thread "socket gone" flag.
 *   ws       owning loop thread only; NULL once the socket closed.
 *   task     posted at most once by the first thread whose outbox could
 *            not queue a record for this connection (ngb_outbox.c; it holds
 *            a reference, so it has run before the last unref), then once
 *            by ngb_destroy to free the object on its loop.
 *   base.bfailed  false -> true when that happens (atomic); later records are refused.
 *   pending  messages queued to the worker and not yet handled (atomic).
 *   out_buffered  socket output backlog as last seen by its loop (atomic,
 *            relaxed: an admission hint, not a synchronization point).
 */
#ifndef NGB_CONN_H_
#define NGB_CONN_H_

#include <stdbool.h>
#include <stdint.h>
#include "ngws/ngws.h"
#include "platform/ng_atomic.h"
#include "relay_conn_internal.h"
#include "relay_core.h"

/* Reason sent with every load-shedding refusal. JSON-safe. */
#define NGB_OVERLOAD_MSG "error: relay overloaded, try again later"

typedef struct {
    relay_conn_t base;              /* must be first; base.lidx = owning loop */
    ngws_socket_t *ws;
    ngws_task_t task;               /* fail (at most once, holds a ref), then free */
    ng_atomic_int pending;
    ng_atomic_int out_buffered;     /* <= max_backpressure (< 2 GiB) */
    /* query state (ngb_workers.c), allocated at its first REQ/COUNT so an
     * idle connection pays one pointer; freed with the connection */
    struct ngb_qstate *q;
} ng_conn_t;

/* Worker thread only, except qvtime (written by the query thread before it
 * queues J_QDONE, read by the worker after). */
typedef struct ngb_qstate {
    void *park_head, *park_tail;    /* jobs waiting for the running query, in order */
    bool parked;                    /* a query of this connection is on a query thread */
    uint64_t qvtime;                /* fair queuing: virtual finish of its last query (ns) */
    uint64_t cost_ns;               /* CPU per query, EWMA (heavy connections: ngb_workers.c) */
} ngb_qstate_t;

/* The connection's I/O loop (ngb_outbox.c holds the server). */
ngws_loop_t *ngb_conn_loop(const ng_conn_t *c);

/* relay_conn_t* -> ng_conn_t* (base is the first member). */
static inline ng_conn_t *ngb_conn(relay_conn_t *rc) { return (ng_conn_t *) (void *) rc; }

/* Admission check shared by the core hook and batch pre-verification
 * (backend_ngws.c). Thread-safe, never blocks, no side effects.
 * false: *why is set to an "error: ..." reason. */
bool ngb_admit(relay_conn_t *rc, relay_admit_kind_t kind, const char **why);

#endif /* NGB_CONN_H_ */
