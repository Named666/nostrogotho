/* pushq - see pushq.h. */
#include "pushq.h"

#include <stdlib.h>
#include <string.h>

bool pushq_init(pushq_t *q, int cap, int64_t cur) {
    memset(q, 0, sizeof(*q));
    if (cap < 1 || !(q->v = (pq_ent_t *) calloc((size_t) cap, sizeof(pq_ent_t)))) return false;
    q->cap = cap; q->cur = q->pos = cur;
    return true;
}

void pushq_free(pushq_t *q) { free(q->v); q->v = NULL; q->cap = q->n = 0; }

static pq_ent_t *at(pushq_t *q, int k) { return &q->v[(q->head + k) % q->cap]; }

static void advance(pushq_t *q) {
    while (q->n && at(q, 0)->st == PQ_DONE) { q->head = (q->head + 1) % q->cap; q->n--; }
    q->cur = q->n ? at(q, 0)->seq - 1 : q->pos;
}

void pushq_sent(pushq_t *q, int64_t seq, const uint8_t id[32], long long t) {
    if (pushq_full(q) || seq <= q->pos) return;
    pq_ent_t *e = at(q, q->n++);
    e->seq = seq; e->t = t; e->st = PQ_SENT; memcpy(e->id, id, 32);
    q->pos = seq;
}

void pushq_skip(pushq_t *q, int64_t seq) {
    if (seq <= q->pos) return;
    q->pos = seq;
    if (!q->n) q->cur = seq;
}

bool pushq_answer(pushq_t *q, const uint8_t id[32], pq_verdict_t v) {
    for (int k = 0; k < q->n; k++) {             /* answers come in order: usually k == 0 */
        pq_ent_t *e = at(q, k);
        if (e->st != PQ_SENT || memcmp(e->id, id, 32)) continue;
        if (v == PQ_AGAIN || v == PQ_AUTH) { e->st = PQ_RETRY; q->nretry++; return true; }
        e->st = PQ_DONE;
        advance(q);
        return true;
    }
    return false;
}

int64_t pushq_take_retry(pushq_t *q, long long t) {
    if (!q->nretry) return 0;
    for (int k = 0; k < q->n; k++) {
        pq_ent_t *e = at(q, k);
        if (e->st != PQ_RETRY) continue;
        e->st = PQ_SENT; e->t = t; q->nretry--;
        return e->seq;
    }
    return 0;
}

void pushq_settle(pushq_t *q, int64_t seq) {
    for (int k = 0; k < q->n; k++) {
        pq_ent_t *e = at(q, k);
        if (e->seq != seq) continue;
        if (e->st == PQ_RETRY) q->nretry--;
        e->st = PQ_DONE;
        advance(q);
        return;
    }
}

long long pushq_oldest_sent(const pushq_t *q) {
    long long t = 0;
    for (int k = 0; k < q->n; k++) {
        const pq_ent_t *e = &q->v[(q->head + k) % q->cap];
        if (e->st == PQ_SENT && (!t || e->t < t)) t = e->t;
    }
    return t;
}

void pushq_restart(pushq_t *q) { q->n = 0; q->head = 0; q->nretry = 0; q->pos = q->cur; }

void pushq_reused(pushq_t *q, int64_t seq) {
    if (seq > q->pos) return;                    /* not taken yet: it is read like any other */
    if (q->cur >= seq) q->cur = seq - 1;
    pushq_restart(q);
}

static bool prefix(const char *m, size_t n, const char *p) {
    size_t l = strlen(p);
    return n >= l && !memcmp(m, p, l);
}

pq_verdict_t pushq_verdict(bool ok, const char *msg, size_t len) {
    if (!msg) len = 0;
    if (prefix(msg, len, "duplicate:")) return PQ_DUP;
    if (ok) return PQ_OK;
    if (prefix(msg, len, "rate-limited:") || prefix(msg, len, "error:")) return PQ_AGAIN;
    if (prefix(msg, len, "auth-required:")) return PQ_AUTH;
    return PQ_REJECT;                            /* blocked, invalid, pow, restricted, mute, anything else */
}
