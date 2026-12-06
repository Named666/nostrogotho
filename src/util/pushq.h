/* pushq - the in-flight window of one push upstream (mirroring,
 * docs/ARCHITECTURE.md "Mirroring"). Pure bookkeeping, no I/O; one thread.
 *
 * Events go out in seq (commit) order. Each sent event waits in a ring in
 * that order until the upstream's OK settles it: accepted or duplicate
 * (done), rejected for good (done, counted by the caller), or refused for
 * now (rate-limited / error / auth-required: retried later, still holding
 * the cursor back). Events the filter does not take are skipped without a
 * slot. The cursor is the seq up to which everything is done:
 *     cur = (ring empty) ? pos : seq of the oldest unsettled entry - 1
 * so persisting cur and resuming from it after a crash or a disconnect
 * resends at most the window (at-least-once, never a gap). */
#ifndef PUSHQ_H_
#define PUSHQ_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { PQ_SENT = 0, PQ_DONE = 1, PQ_RETRY = 2 };
typedef enum { PQ_OK, PQ_DUP, PQ_AGAIN, PQ_AUTH, PQ_REJECT } pq_verdict_t;

typedef struct { int64_t seq; long long t; uint8_t id[32]; uint8_t st; } pq_ent_t;
typedef struct {
    pq_ent_t *v;
    int cap, head, n;       /* ring: n entries from head, oldest first */
    int nretry;             /* entries in PQ_RETRY */
    int64_t cur;            /* every seq <= cur is settled */
    int64_t pos;            /* the newest seq taken (sent or skipped) */
} pushq_t;

bool pushq_init(pushq_t *q, int cap, int64_t cur);
void pushq_free(pushq_t *q);
static inline bool pushq_full(const pushq_t *q) { return q->n >= q->cap; }
/* seq was sent at time t (seq > pos). */
void pushq_sent(pushq_t *q, int64_t seq, const uint8_t id[32], long long t);
/* seq was read and not sent (filter, protected, from that upstream). */
void pushq_skip(pushq_t *q, int64_t seq);
/* The upstream answered id: PQ_AGAIN / PQ_AUTH mark it for a retry, the
 * others settle it. false when id is not in flight (a late answer from
 * before a restart, or a stray OK). */
bool pushq_answer(pushq_t *q, const uint8_t id[32], pq_verdict_t v);
/* The oldest entry waiting for a retry: its seq (0 if none); it counts as
 * sent again at time t. */
int64_t pushq_take_retry(pushq_t *q, long long t);
/* The entry for seq is settled without an answer (its row is gone). */
void pushq_settle(pushq_t *q, int64_t seq);
/* The oldest unsettled entry still waiting for its answer: its send time,
 * or 0 when nothing is waiting. */
long long pushq_oldest_sent(const pushq_t *q);
/* The connection ended: forget the window; resume after cur. */
void pushq_restart(pushq_t *q);
/* The database handed out seq again (its earlier row, the newest, was
 * deleted): if it was already taken, go back to just before it. */
void pushq_reused(pushq_t *q, int64_t seq);
/* NIP-01 OK prefix -> verdict. */
pq_verdict_t pushq_verdict(bool ok, const char *msg, size_t len);

#endif
