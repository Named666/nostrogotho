/* qcache - see qcache.h. One mutex guards the table, the LRU list and the
 * refcounts; bodies are sent outside it (an entry is immutable once
 * ready and stays allocated while referenced). */
#include "qcache.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ng_config.h"
#include "platform/ng_alloc.h"
#include "platform/ng_platform.h"

#define QC_MAX_KEY      (16u * 1024u)
#define QC_WAIT_MS      5000          /* a follower waits at most this for its leader */
#define QC_NBUCKETS     4096u
#define QC_GHOSTS       16384u        /* admission: recently missed key hashes */
#define QC_ADMIT_FRAC   64u           /* admit replies up to max_bytes / 64 (>= 64 fit) */

enum { ST_PENDING = 0, ST_READY = 1, ST_DEAD = 2 };

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static size_t max_bytes, cur_bytes, n_entries;
static int64_t ttl_ms;
static qc_entry_t *table[QC_NBUCKETS];
static qc_entry_t *lru_head, *lru_tail;          /* head = most recent; READY entries only */
static qcache_stats_t st;
/* Admission (under mu): a key is cached only on its second miss within
 * 2 x TTL, so one-off queries (most home feeds) never pay for capture,
 * copies and evictions. Direct-mapped by hash; a collision only delays or
 * advances admission. */
static struct { uint64_t hash; int64_t ms; size_t bytes; } ghost[QC_GHOSTS];
static NG_THREAD_LOCAL uint64_t cold_hash;          /* this thread's last cold miss */

void qcache_configure(size_t bytes, int ttl_s) {
    max_bytes = bytes;
    ttl_ms = (int64_t) (ttl_s > 0 ? ttl_s : 1) * 1000;
}
bool qcache_enabled(void) { return max_bytes > 0; }

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------ key ---- */
typedef struct { char *b; size_t len, cap; bool bad; } kb_t;

static void kb_put(kb_t *k, const void *p, size_t n) {
    if (k->bad) return;
    if (k->len + n + 1 > QC_MAX_KEY) { k->bad = true; return; }
    if (k->len + n + 1 > k->cap) {
        size_t c = k->cap ? k->cap * 2 : 256;
        while (c < k->len + n + 1) c *= 2;
        char *nb = (char *) realloc(k->b, c);
        if (!nb) { k->bad = true; return; }
        k->b = nb; k->cap = c;
    }
    memcpy(k->b + k->len, p, n);
    k->len += n;
    k->b[k->len] = '\0';
}
static void kb_num(kb_t *k, char tag, long long v) {   /* tag, decimal, ';' (no snprintf: hot) */
    char t[32];
    char *e = t + sizeof t, *p = e;
    unsigned long long u = v < 0 ? 0ull - (unsigned long long) v : (unsigned long long) v;
    *--p = ';';
    do { *--p = (char) ('0' + u % 10); u /= 10; } while (u);
    if (v < 0) *--p = '-';
    *--p = tag;
    kb_put(k, p, (size_t) (e - p));
}
static void kb_str(kb_t *k, const char *s) {          /* length-prefixed: any byte is safe */
    size_t n = s ? strlen(s) : 0;
    kb_num(k, '$', (long long) n);
    kb_put(k, s ? s : "", n);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *) a, *(char *const *) b); }
static int cmp_int(const void *a, const void *b) {
    int x = *(const int *) a, y = *(const int *) b;
    return (x > y) - (x < y);
}
static void kb_strs(kb_t *k, char tag, char *const *v, size_t n) {
    if (!n) return;
    char **c = (char **) ng_malloc_array(n, sizeof(char *));
    if (!c) { k->bad = true; return; }
    memcpy(c, v, n * sizeof(char *));
    qsort(c, n, sizeof(char *), cmp_str);
    kb_num(k, tag, (long long) n);
    for (size_t i = 0; i < n; i++) kb_str(k, c[i]);
    free(c);
}
static int cmp_tag(const void *a, const void *b) {
    const tag_t *x = *(const tag_t *const *) a, *y = *(const tag_t *const *) b;
    return strcmp(x->elements[0], y->elements[0]);
}

char *qcache_key(const filter_t *f, size_t n, char mode, int hll_offset, size_t *len) {
    /* cheap lower bound first: a filter set naming many ids / authors
     * (follow-list feeds) would only be built to be thrown away */
    size_t est = 0;
    for (size_t i = 0; i < n; i++) est += (f[i].ids_count + f[i].authors_count) * 66u;
    if (est >= QC_MAX_KEY) return NULL;
    kb_t k = { NULL, 0, 0, false };
    char m[2] = { mode, 0 };
    kb_put(&k, m, 1);
    kb_num(&k, 'o', hll_offset);
    for (size_t i = 0; i < n && !k.bad; i++) {
        const filter_t *x = &f[i];
        /* NIP-50: the index is fed after OK (no change generation marks it),
         * so search results are never cached */
        if (x->search) { k.bad = true; break; }
        kb_put(&k, "{", 1);
        kb_strs(&k, 'i', x->ids, x->ids_count);
        kb_strs(&k, 'a', x->authors, x->authors_count);
        if (x->kinds_count) {
            int *c = (int *) ng_malloc_array(x->kinds_count, sizeof(int));
            if (!c) { k.bad = true; break; }
            memcpy(c, x->kinds, x->kinds_count * sizeof(int));
            qsort(c, x->kinds_count, sizeof(int), cmp_int);
            kb_put(&k, "k", 1);                          /* sorted, duplicates dropped */
            for (size_t j = 0; j < x->kinds_count; j++)
                if (j == 0 || c[j] != c[j - 1]) kb_num(&k, ',', c[j]);
            free(c);
        }
        if (x->tags_count) {
            const tag_t **t = (const tag_t **) ng_malloc_array(x->tags_count, sizeof(tag_t *));
            if (!t) { k.bad = true; break; }
            for (size_t j = 0; j < x->tags_count; j++) t[j] = &x->tags[j];
            qsort(t, x->tags_count, sizeof(tag_t *), cmp_tag);
            for (size_t j = 0; j < x->tags_count; j++) {
                kb_put(&k, "#", 1);
                kb_str(&k, t[j]->elements[0]);
                kb_strs(&k, 'v', t[j]->elements + 1, t[j]->count - 1);
            }
            free(t);
        }
        int lim = !x->limit_set ? ng_lim()->default_limit
                : x->limit < ng_lim()->max_limit ? x->limit : ng_lim()->max_limit;
        kb_num(&k, 's', (long long) x->since);
        kb_num(&k, 'u', (long long) x->until);
        kb_num(&k, 'l', lim);
        kb_num(&k, 'g', x->hide_gift_wraps);
        if (x->search) { kb_put(&k, "q", 1); kb_str(&k, x->search); }
        kb_put(&k, "}", 1);
    }
    if (k.bad) { free(k.b); return NULL; }
    *len = k.len;
    return k.b;
}

/* ---------------------------------------------------------- table ---- */
static uint64_t hash_key(const char *k, size_t n) {
    uint64_t h = 1469598103934665603ull;                /* FNV-1a 64 */
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char) k[i]; h *= 1099511628211ull; }
    return h;
}

static void lru_unlink(qc_entry_t *e) {
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next; else if (lru_head == e) lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev; else if (lru_tail == e) lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}
static void lru_front(qc_entry_t *e) {
    e->lru_next = lru_head; e->lru_prev = NULL;
    if (lru_head) lru_head->lru_prev = e;
    lru_head = e;
    if (!lru_tail) lru_tail = e;
}

static void entry_free(qc_entry_t *e) {
    for (size_t i = 0; i < e->n; i++) relay_body_release(e->bodies[i]);
    free(e->bodies);
    free(e->key);
    free(e);
}

/* under mu: drop a reference; returns the entry to free outside, or NULL */
static qc_entry_t *unref_locked(qc_entry_t *e) { return --e->refs == 0 ? e : NULL; }

/* under mu: take e out of the table (and the LRU / accounting) */
static qc_entry_t *remove_locked(qc_entry_t *e) {
    qc_entry_t **pp = &table[e->hash % QC_NBUCKETS];
    while (*pp && *pp != e) pp = &(*pp)->chain;
    if (!*pp) return NULL;                               /* already removed */
    *pp = e->chain; e->chain = NULL;
    if (e->state == ST_READY) { lru_unlink(e); cur_bytes -= e->bytes; }
    n_entries--;
    return unref_locked(e);                              /* the table's reference */
}

static qc_entry_t *find_locked(const char *key, size_t klen, uint64_t h) {
    for (qc_entry_t *e = table[h % QC_NBUCKETS]; e; e = e->chain)
        if (e->hash == h && e->klen == klen && memcmp(e->key, key, klen) == 0) return e;
    return NULL;
}

qc_result_t qcache_get(const char *key, size_t klen, uint64_t gen, qc_entry_t **out) {
    *out = NULL;
    if (!max_bytes || !key) return QC_BYPASS;
    uint64_t h = hash_key(key, klen);
    qc_entry_t *dead = NULL;
    pthread_mutex_lock(&mu);
    qc_entry_t *e = find_locked(key, klen, h);
    if (e && e->state == ST_READY && (e->gen != gen || now_ms() - e->born_ms >= ttl_ms)) {
        st.stale++;
        dead = remove_locked(e);
        e = NULL;
    }
    if (e && e->state == ST_READY) {
        e->refs++;
        lru_unlink(e); lru_front(e);
        st.hits++;
        pthread_mutex_unlock(&mu);
        *out = e;
        return QC_HIT;
    }
    if (e && e->state == ST_PENDING) {
        if (e->gen != gen) { st.bypass++; pthread_mutex_unlock(&mu); return QC_BYPASS; }
        e->refs++;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += QC_WAIT_MS / 1000;
        while (e->state == ST_PENDING)
            if (pthread_cond_timedwait(&cv, &mu, &ts) == ETIMEDOUT) break;
        if (e->state == ST_READY) {
            st.coalesced++;
            pthread_mutex_unlock(&mu);
            *out = e;
            return QC_HIT;
        }
        qc_entry_t *f = unref_locked(e);
        st.bypass++;
        pthread_mutex_unlock(&mu);
        if (f) entry_free(f);
        return QC_BYPASS;
    }
    /* miss: the first one for this key within 2 x TTL only leaves a
     * ghost; a repeated one (or one whose entry just went stale) becomes
     * the leader */
    if (!dead) {
        int64_t now = now_ms();
        unsigned gi = (unsigned) (h % QC_GHOSTS);
        if (!(ghost[gi].hash == h && now - ghost[gi].ms < 2 * ttl_ms)) {
            ghost[gi].hash = h; ghost[gi].ms = now; ghost[gi].bytes = 0;   /* size unknown yet */
            cold_hash = h;
            st.cold++;
            pthread_mutex_unlock(&mu);
            return QC_COLD;
        }
        if (ghost[gi].bytes > max_bytes / QC_ADMIT_FRAC) {   /* would only churn the cache */
            st.big++;
            pthread_mutex_unlock(&mu);
            return QC_BYPASS;
        }
    }
    /* miss: become the leader */
    qc_entry_t *n = (qc_entry_t *) calloc(1, sizeof(*n));
    char *kc = n ? (char *) malloc(klen + 1) : NULL;
    if (!kc) { free(n); st.bypass++; pthread_mutex_unlock(&mu); if (dead) entry_free(dead); return QC_BYPASS; }
    memcpy(kc, key, klen); kc[klen] = '\0';
    n->key = kc; n->klen = klen; n->hash = h; n->gen = gen; n->state = ST_PENDING;
    n->refs = 2;                                         /* table + leader */
    n->chain = table[h % QC_NBUCKETS];
    table[h % QC_NBUCKETS] = n;
    n_entries++;
    st.misses++;
    pthread_mutex_unlock(&mu);
    if (dead) entry_free(dead);
    *out = n;
    return QC_LEAD;
}

void qcache_cold_done(size_t reply_bytes) {
    if (!cold_hash) return;
    pthread_mutex_lock(&mu);
    unsigned gi = (unsigned) (cold_hash % QC_GHOSTS);
    if (ghost[gi].hash == cold_hash) ghost[gi].bytes = reply_bytes ? reply_bytes : 1;
    pthread_mutex_unlock(&mu);
    cold_hash = 0;
}

void qcache_fill(qc_entry_t *e, relay_body_t **bodies, size_t n, bool more, int count, const uint8_t *hll, int64_t seq) {
    size_t bytes = sizeof(*e) + e->klen + n * sizeof(relay_body_t *);
    for (size_t i = 0; i < n; i++) bytes += sizeof(relay_body_t) + bodies[i]->len + 1;
    qc_entry_t *freeq[64];
    size_t nf = 0;
    pthread_mutex_lock(&mu);
    e->bodies = bodies; e->n = n; e->more = more; e->count = count; e->seq = seq;
    if (hll) { memcpy(e->hll, hll, 256); e->have_hll = true; }
    e->bytes = bytes;
    e->born_ms = now_ms();
    qc_entry_t *f;
    if (bytes > max_bytes / 8) {                         /* too big to keep */
        f = remove_locked(e);
        if (f) freeq[nf++] = f;
        e->state = ST_DEAD;
    } else {
        e->state = ST_READY;
        lru_front(e);
        cur_bytes += bytes;
        while (cur_bytes > max_bytes && lru_tail && lru_tail != e && nf < 63) {
            st.evictions++;
            f = remove_locked(lru_tail);
            if (f) freeq[nf++] = f;
        }
    }
    f = unref_locked(e);                                  /* the leader's reference */
    if (f) freeq[nf++] = f;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    for (size_t i = 0; i < nf; i++) entry_free(freeq[i]);
}

void qcache_abandon(qc_entry_t *e) {
    pthread_mutex_lock(&mu);
    qc_entry_t *a = remove_locked(e);
    e->state = ST_DEAD;
    qc_entry_t *b = unref_locked(e);
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    if (a) entry_free(a);
    if (b) entry_free(b);
}

void qcache_release(qc_entry_t *e) {
    if (!e) return;
    pthread_mutex_lock(&mu);
    qc_entry_t *f = unref_locked(e);
    pthread_mutex_unlock(&mu);
    if (f) entry_free(f);
}

void qcache_stats(qcache_stats_t *out) {
    pthread_mutex_lock(&mu);
    *out = st;
    out->bytes = cur_bytes;
    out->entries = n_entries;
    pthread_mutex_unlock(&mu);
}

void qcache_shutdown(void) {
    pthread_mutex_lock(&mu);
    qc_entry_t *all = NULL;
    for (size_t b = 0; b < QC_NBUCKETS; b++) {
        while (table[b]) {
            qc_entry_t *e = table[b];
            qc_entry_t *f = remove_locked(e);
            if (f) { f->chain = all; all = f; }
        }
    }
    pthread_mutex_unlock(&mu);
    while (all) { qc_entry_t *nx = all->chain; entry_free(all); all = nx; }
}
