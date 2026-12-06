/* nip05 - NIP-05 "verified users": the write policy of nostr-rs-relay's
 * [verified_users] table (docs/user-verification-nip05.md there), opt-in.
 *
 * NIP-05 itself defines no relay behavior (it maps names to keys for
 * clients); this is a relay-side policy built on it, so it is advertised in
 * NIP-11 supported_nips only while it constrains writes (mode = enabled).
 *
 * Keys (nrr's names under a verified_users_ prefix, ng_verified_t):
 *   verified_users_mode                      disabled (default) | passive | enabled
 *   verified_users_domain_whitelist          only these domains may verify (wins over the blacklist)
 *   verified_users_domain_blacklist          these domains never verify
 *   verified_users_verify_expiration         a success stays valid this long (1 week)
 *   verified_users_verify_update_frequency   re-check an author this often (24 hours)
 *   verified_users_max_consecutive_failures  failed checks in a row before the record is dropped (20)
 * and ours: verified_users_tls_ca_file, verified_users_connect_to,
 * verified_users_allow_private (see ng_config.h). All startup-only.
 *
 * Semantics, as nrr:
 *   disabled  nothing happens.
 *   passive   kind 0 events with a nip05 are checked; nobody is ever blocked.
 *   enabled   an event is accepted only from an author with a current
 *             record: a successful check no older than verify_expiration,
 *             on an allowed domain. Every kind is gated.
 * A record is (pubkey -> name, the kind 0 created_at it came from, last
 * success, last failure, failures in a row). A kind 0 with a nip05 from an
 * author without a current record (or with a different name, newer than the
 * record's event) is a candidate: queued (256, newest wins per author,
 * dropped when full), checked at most 4 a second by the verifier thread,
 * and a success creates the record (and removes another author's record of
 * the same name). Candidates are never stored: nrr persists the event once
 * verified; here the first publish is answered "restricted: ... queued" and
 * the author publishes it again after the check (the repeat is accepted:
 * the record exists). The thread also re-checks the record that has waited
 * longest past verify_update_frequency, one a second: success refreshes it
 * (failures reset); a failed lookup counts a failure and past
 * max_consecutive_failures drops the record; an answer that no longer names
 * the author drops it at once.
 *
 * Lookup (05.md): HTTPS GET /.well-known/nostr.json?name=<local>; no
 * redirect is followed (our rule, as nostr-rs-relay's client: a stranger's
 * domain must not steer the relay elsewhere), 5 s, body at most 1 MiB, only
 * status 200 counts, certificate verified, a domain that resolves to a
 * private address refused (https_get.h). The local part is a-z0-9-_. (05.md
 * MUST) and the domain an ordinary host name (no IP literals, no port), so
 * the request line can only name that one well-known path.
 *
 * Admission (accept_publish, any worker): one hash lookup under a read
 * lock, O(1), no I/O. The operator, the relay's own key and NIP-86 allowed
 * authors and admins are exempt. Reasons: "restricted: ..." (no record,
 * expired, queued) or "blocked: ..." (the domain is not allowed).
 *
 * Persistence: records live in the mgmt table (list "nip05", key = pubkey,
 * value = "name event_created last_success last_failure failures"), changed
 * only by writer jobs (one per verifier step, in the writer's batch
 * transaction, synchronous=FULL); memory follows once the COMMIT is
 * durable. Loaded at startup. Not implemented: re-checking at the writer
 * (commit_check), the NIP-05 metadata of other authors in query results. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "nip05.h"
#include "nip_plugin.h"
#include "nip86.h"
#include "crypto.h"
#include "hex.h"
#include "keyset.h"
#include "ng_config.h"
#include "relay_core.h"
#include "platform/ng_atomic.h"

#define CAND_MAX        256
#define STEP_MS         250             /* between two lookups: at most 4 a second */
#define IDLE_MS         1000
#define IDLE_SCAN_MAX   600             /* s: longest wait before looking for a due record again */
#define JOB_WAIT_S      15
#define LIST            "nip05"

/* ---- pure helpers ------------------------------------------------------- */
bool nip05_name_parse(const char *s, char *local, char *domain) {
    const char *at = strchr(s, '@');
    if (!at || strchr(at + 1, '@')) return false;
    size_t ll = (size_t) (at - s), dl = strlen(at + 1);
    if (ll == 0 || ll >= NIP05_LOCAL_MAX || dl == 0 || dl >= NIP05_DOMAIN_MAX) return false;
    for (size_t i = 0; i < ll; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;   /* 05.md: a-z0-9-_. */
    }
    const char *d = at + 1;
    bool has_dot = false, all_num = true;
    size_t label = 0;
    for (size_t i = 0; i < dl; i++) {
        char c = d[i];
        if (c == '.') {
            if (label == 0 || d[i - 1] == '-') return false;
            has_dot = true; label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
        if (c == '-' && label == 0) return false;
        if (!(c >= '0' && c <= '9')) all_num = false;
        if (++label > 63) return false;
    }
    if (!has_dot || label == 0 || d[dl - 1] == '-' || all_num) return false;       /* "1.2.3.4" is an address, not a name */
    memcpy(local, s, ll); local[ll] = '\0';
    for (size_t i = 0; i < dl; i++) domain[i] = (char) (d[i] >= 'A' && d[i] <= 'Z' ? d[i] + 32 : d[i]);
    domain[dl] = '\0';
    return true;
}

static bool in_list(const char *list, const char *domain) {
    size_t n = strlen(domain);
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ' || *p == '\t') p++;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ' && *e != '\t') e++;
        if ((size_t) (e - p) == n && !strncasecmp(p, domain, n)) return true;
        p = e;
    }
    return false;
}

static bool list_empty(const char *list) {
    for (; *list; list++) if (*list != ',' && *list != ' ' && *list != '\t') return false;
    return true;
}

bool nip05_domain_allowed(const char *domain, const char *whitelist, const char *blacklist) {
    if (whitelist && !list_empty(whitelist)) return in_list(whitelist, domain);
    if (blacklist && !list_empty(blacklist)) return !in_list(blacklist, domain);
    return true;
}

/* 1 = names local -> pubkey, 0 = a names object without it (or another key),
 * -1 = not a NIP-05 document. */
static int body_lookup(const char *body, size_t len, const char *local, const char *pubkey) {
    if (!jl_valid(body, len)) return -1;
    jstr_t doc = jl_str_n(body, len);
    int tl = 0, off = jl_get(doc, "$.names", &tl);
    if (off < 0 || tl < 2 || body[off] != '{') return -1;
    jstr_t names = jl_str_n(body + off, (size_t) tl), key, val;
    size_t ll = strlen(local), pl = strlen(pubkey), at = 0;
    while ((at = jl_next(names, at, &key, &val)) != 0) {
        if (key.len != ll + 2 || key.buf[0] != '"' || memcmp(key.buf + 1, local, ll)) continue;
        return val.len == pl + 2 && val.buf[0] == '"' && !memcmp(val.buf + 1, pubkey, pl);
    }
    return 0;
}

bool nip05_body_has(const char *body, size_t len, const char *local, const char *pubkey) {
    return body_lookup(body, len, local, pubkey) == 1;
}

/* ---- the lookup --------------------------------------------------------- */
#define LOOKUP_TIMEOUT_MS 5000
#define LOOKUP_MAX_BODY   (1024 * 1024)

nip05_result_t nip05_check(const char *domain, const char *local, const char *pubkey) {
    const ng_verified_t *v = &ng_cfg()->verified;
    if (!nip05_domain_allowed(domain, v->domain_whitelist, v->domain_blacklist)) return NIP05_DENIED;
    const nip_https_service_t *https = nip_plugin_https();
    char path[NIP05_LOCAL_MAX + 40], *body = NULL;
    size_t len = 0;
    snprintf(path, sizeof path, "/.well-known/nostr.json?name=%s", local);
    if (!https || !https->get(domain, v->connect_to, path, LOOKUP_TIMEOUT_MS, LOOKUP_MAX_BODY, v->allow_private != 0, &body, &len))
        return NIP05_UNKNOWN;
    int r = body_lookup(body, len, local, pubkey);
    free(body);
    return r < 0 ? NIP05_UNKNOWN : r ? NIP05_VERIFIED : NIP05_UNVERIFIED;
}

/* ---- records ------------------------------------------------------------ */
typedef struct {
    char name[NIP05_NAME_MAX];
    long long event_created, last_success, last_failure;
    unsigned failures;
} rec_t;

static pthread_rwlock_t lock = PTHREAD_RWLOCK_INITIALIZER;
static keyset_t recs;                   /* pubkey bytes -> encoded record */

static void rec_encode(const rec_t *r, char *out, size_t n) {
    snprintf(out, n, "%s %lld %lld %lld %u", r->name, r->event_created, r->last_success, r->last_failure, r->failures);
}

static bool rec_decode(const char *s, rec_t *r) {
    return sscanf(s, "%319s %lld %lld %lld %u", r->name, &r->event_created, &r->last_success, &r->last_failure, &r->failures) == 5;
}

static bool pk_key(const char *pk, uint8_t k[32]) { return pk && strlen(pk) == 64 && hex_decode(pk, 32, k); }

static bool rec_get(const char *pk, rec_t *r) {
    uint8_t k[32];
    if (!pk_key(pk, k)) return false;
    pthread_rwlock_rdlock(&lock);
    const char *v = keyset_get(&recs, k);
    bool ok = v && rec_decode(v, r);
    pthread_rwlock_unlock(&lock);
    return ok;
}

bool nip05_record_name(const char *pk, char *out) {
    rec_t r;
    if (!rec_get(pk, &r)) return false;
    snprintf(out, NIP05_NAME_MAX, "%s", r.name);
    return true;
}

static void domain_of(const char *name, char *domain) {
    const char *at = strchr(name, '@');
    snprintf(domain, NIP05_DOMAIN_MAX, "%s", at ? at + 1 : "");
}

static bool nip05_on(void) { return ng_cfg()->verified.mode != NG_VERIFIED_OFF; }
bool nip05_enforced(void) { return ng_cfg()->verified.mode == NG_VERIFIED_ENABLED; }

static int64_t next_scan;                 /* verifier thread only: no due record before this time */
static int64_t last_recheck;              /* verifier thread only: when the last re-check started */

/* ---- durable changes ---------------------------------------------------- */
typedef struct { char pk[65]; char *val; } op_t;           /* val NULL: delete */
typedef struct { op_t *v; size_t n, cap; } ops_t;

static bool ops_add(ops_t *o, const char *pk, const rec_t *r) {
    if (o->n == o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 4;
        op_t *nv = (op_t *) realloc(o->v, cap * sizeof *nv);
        if (!nv) return false;
        o->v = nv; o->cap = cap;
    }
    op_t *op = &o->v[o->n];
    snprintf(op->pk, sizeof op->pk, "%s", pk);
    op->val = NULL;
    if (r) {
        char buf[NIP05_NAME_MAX + 80];
        rec_encode(r, buf, sizeof buf);
        op->val = strdup(buf);
        if (!op->val) return false;
    }
    o->n++;
    return true;
}

static void ops_free(ops_t *o) {
    for (size_t i = 0; i < o->n; i++) free(o->v[i].val);
    free(o->v);
    memset(o, 0, sizeof *o);
}

static pthread_mutex_t jmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jcv = PTHREAD_COND_INITIALIZER;
static int inflight;

static bool job_run(struct storage_context *st, void *arg, bool in_tx) {
    ops_t *o = (ops_t *) arg;
    if (!in_tx || !st || !st->mgmt_apply) return false;
    storage_mgmt_op_t *w = (storage_mgmt_op_t *) calloc(o->n ? o->n : 1, sizeof *w);
    if (!w) return false;
    for (size_t i = 0; i < o->n; i++) { w[i].list = LIST; w[i].key = o->v[i].pk; w[i].value = o->v[i].val; }
    bool ok = st->mgmt_apply(w, o->n);
    free(w);
    return ok;
}

static void job_done(void *arg, bool durable) {
    ops_t *o = (ops_t *) arg;
    if (durable) {
        pthread_rwlock_wrlock(&lock);
        for (size_t i = 0; i < o->n; i++) {
            uint8_t k[32];
            if (!pk_key(o->v[i].pk, k)) continue;
            if (o->v[i].val) keyset_put(&recs, k, o->v[i].val);
            else keyset_del(&recs, k);
        }
        pthread_rwlock_unlock(&lock);
    } else {
        fprintf(stderr, "nip05: could not persist %zu verification change(s); they are retried later\n", o->n);
    }
    ops_free(o);
    free(o);
    pthread_mutex_lock(&jmu);
    inflight--;
    pthread_cond_broadcast(&jcv);
    pthread_mutex_unlock(&jmu);
}

/* Hand the changes to the writer (consumes them) and wait for the commit. */
static void flush(ops_t *ops) {
    if (!ops->n) { ops_free(ops); return; }
    ops_t *job = (ops_t *) malloc(sizeof *job);
    if (!job) { ops_free(ops); return; }
    *job = *ops;
    memset(ops, 0, sizeof *ops);
    pthread_mutex_lock(&jmu);
    inflight++;
    pthread_mutex_unlock(&jmu);
    if (!relay_core_submit_job(job_run, job_done, job)) {
        fprintf(stderr, "nip05: the writer is not available; verification changes dropped\n");
        ops_free(job); free(job);
        pthread_mutex_lock(&jmu);
        inflight--;
        pthread_mutex_unlock(&jmu);
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += JOB_WAIT_S;
    pthread_mutex_lock(&jmu);
    while (inflight > 0 && pthread_cond_timedwait(&jcv, &jmu, &ts) == 0) {}
    pthread_mutex_unlock(&jmu);
    next_scan = 0;                              /* records changed: the next step looks for what is due again */
}

/* ---- candidates --------------------------------------------------------- */
typedef struct { char pk[65]; char name[NIP05_NAME_MAX]; long long created_at; } cand_t;

static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qcv = PTHREAD_COND_INITIALIZER;
static cand_t cands[CAND_MAX];
static size_t n_cands;
static bool kick, stopping;
static ng_atomic_ullong c_queued, c_dropped, c_verified, c_unverified, c_failed, c_rechecked, c_given_up;

/* true: queued (or an equal or newer one already is). */
static bool queue_candidate(const char *pk, const char *name, long long created_at) {
    bool ok = true;
    pthread_mutex_lock(&qmu);
    size_t i = 0;
    while (i < n_cands && strcmp(cands[i].pk, pk)) i++;
    if (i < n_cands) {
        if (created_at > cands[i].created_at) {
            cands[i].created_at = created_at;
            snprintf(cands[i].name, sizeof cands[i].name, "%s", name);
        }
    } else if (n_cands == CAND_MAX) {
        ok = false;
        ng_atomic_fetch_add_explicit(&c_dropped, 1, NG_MO_RELAXED);
    } else {
        snprintf(cands[n_cands].pk, sizeof cands[n_cands].pk, "%s", pk);
        snprintf(cands[n_cands].name, sizeof cands[n_cands].name, "%s", name);
        cands[n_cands++].created_at = created_at;
        ng_atomic_fetch_add_explicit(&c_queued, 1, NG_MO_RELAXED);
        kick = true;
        pthread_cond_signal(&qcv);
    }
    pthread_mutex_unlock(&qmu);
    return ok;
}

static bool pop_candidate(cand_t *c) {
    pthread_mutex_lock(&qmu);
    bool have = n_cands > 0;
    if (have) {
        *c = cands[0];
        memmove(&cands[0], &cands[1], (n_cands - 1) * sizeof cands[0]);
        n_cands--;
    }
    pthread_mutex_unlock(&qmu);
    return have;
}

/* ---- the verifier ------------------------------------------------------- */
typedef struct { const char *name; ops_t *ops; const char *pk; } same_name_t;

/* Another author's record of the same name goes (a name has one owner). */
static void drop_same_name(const char *pk, const char *name, ops_t *ops) {
    pthread_rwlock_rdlock(&lock);
    for (size_t i = 0; i < recs.cap; i++) {
        if (!recs.slots[i].used) continue;
        rec_t r;
        if (!rec_decode(recs.slots[i].val, &r) || strcmp(r.name, name)) continue;
        char hex[65];
        static const char digits[] = "0123456789abcdef";
        for (int b = 0; b < 32; b++) { hex[2 * b] = digits[recs.slots[i].key[b] >> 4]; hex[2 * b + 1] = digits[recs.slots[i].key[b] & 15]; }
        hex[64] = '\0';
        if (strcmp(hex, pk)) ops_add(ops, hex, NULL);
    }
    pthread_rwlock_unlock(&lock);
}

static void do_candidate(const cand_t *c, int64_t now, ops_t *ops) {
    rec_t old;
    bool have = rec_get(c->pk, &old);
    if (have && c->created_at <= old.event_created && !strcmp(old.name, c->name)) return;     /* an older replay */
    char local[NIP05_LOCAL_MAX], domain[NIP05_DOMAIN_MAX];
    if (!nip05_name_parse(c->name, local, domain)) return;
    nip05_result_t r = nip05_check(domain, local, c->pk);
    if (r != NIP05_VERIFIED) {
        ng_atomic_fetch_add_explicit(r == NIP05_UNVERIFIED ? &c_unverified : &c_failed, 1, NG_MO_RELAXED);
        return;
    }
    ng_atomic_fetch_add_explicit(&c_verified, 1, NG_MO_RELAXED);
    rec_t n;
    memset(&n, 0, sizeof n);
    snprintf(n.name, sizeof n.name, "%s@%s", local, domain);
    n.event_created = c->created_at;
    n.last_success = now;
    drop_same_name(c->pk, n.name, ops);
    ops_add(ops, c->pk, &n);
}

/* The record that has waited longest since its last check, if one is due. */
static bool find_due(int64_t now, char *pk_out, rec_t *out) {
    if (now < next_scan) return false;
    const ng_verified_t *v = &ng_cfg()->verified;
    int64_t oldest = 0, soonest = 0;
    bool found = false;
    pthread_rwlock_rdlock(&lock);
    for (size_t i = 0; i < recs.cap; i++) {
        if (!recs.slots[i].used) continue;
        rec_t r;
        if (!rec_decode(recs.slots[i].val, &r)) continue;
        int64_t ts = r.last_success > r.last_failure ? r.last_success : r.last_failure;
        if (ts + v->verify_update_frequency <= now) {
            if (!found || ts < oldest) {
                static const char digits[] = "0123456789abcdef";
                for (int b = 0; b < 32; b++) { pk_out[2 * b] = digits[recs.slots[i].key[b] >> 4]; pk_out[2 * b + 1] = digits[recs.slots[i].key[b] & 15]; }
                pk_out[64] = '\0';
                *out = r; oldest = ts; found = true;
            }
        } else if (!soonest || ts + v->verify_update_frequency < soonest) {
            soonest = ts + v->verify_update_frequency;
        }
    }
    pthread_rwlock_unlock(&lock);
    if (!found) {
        int64_t cap = now + IDLE_SCAN_MAX;
        next_scan = soonest && soonest < cap ? soonest : cap;
    }
    return found;
}

static void do_recheck(const char *pk, const rec_t *r, int64_t now, ops_t *ops) {
    char local[NIP05_LOCAL_MAX], domain[NIP05_DOMAIN_MAX];
    ng_atomic_fetch_add_explicit(&c_rechecked, 1, NG_MO_RELAXED);
    if (!nip05_name_parse(r->name, local, domain)) { ops_add(ops, pk, NULL); return; }
    nip05_result_t res = nip05_check(domain, local, pk);
    rec_t n = *r;
    switch (res) {
    case NIP05_VERIFIED:
        n.last_success = now; n.failures = 0;
        ops_add(ops, pk, &n);
        break;
    case NIP05_UNVERIFIED:                      /* the domain withdrew it */
        ops_add(ops, pk, NULL);
        break;
    case NIP05_DENIED:
    case NIP05_UNKNOWN:
        if (r->failures >= (unsigned) ng_cfg()->verified.max_consecutive_failures) {
            ng_atomic_fetch_add_explicit(&c_given_up, 1, NG_MO_RELAXED);
            ops_add(ops, pk, NULL);
        } else {
            n.last_failure = now; n.failures++;
            ops_add(ops, pk, &n);
        }
        break;
    }
}

bool nip05_step(int64_t now) {
    if (!nip05_on()) return false;
    ops_t ops = { 0 };
    bool worked = false;
    cand_t c;
    if (pop_candidate(&c)) { worked = true; do_candidate(&c, now, &ops); }
    char pk[65];
    rec_t r;
    if (now > last_recheck && find_due(now, pk, &r)) {      /* one re-check a second, like nostr-rs-relay */
        last_recheck = now;
        worked = true;
        do_recheck(pk, &r, now, &ops);
    }
    flush(&ops);
    return worked;
}

static pthread_t thread;
static bool running;

static void *verifier_main(void *arg) {
    (void) arg;
    for (;;) {
        bool worked = nip05_step((int64_t) time(NULL));
        pthread_mutex_lock(&qmu);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        long ms = worked ? STEP_MS : IDLE_MS;
        ts.tv_sec += ms / 1000;
        ts.tv_nsec += (ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        kick = false;
        /* spacing after a lookup is kept even when a candidate arrives; idle, a candidate wakes it */
        while (!stopping && !(kick && !worked)) {
            if (pthread_cond_timedwait(&qcv, &qmu, &ts) != 0) break;
        }
        bool stop = stopping;
        pthread_mutex_unlock(&qmu);
        if (stop) break;
    }
    return NULL;
}

static bool start(void *ctx) {
    (void) ctx;
    if (!nip05_on() || running) return true;
    const nip_https_service_t *https = nip_plugin_https();
    if (!https || (https->prepare && !https->prepare(ng_cfg()->verified.tls_ca_file))) {
        fprintf(stderr, "nip05: no usable HTTPS client (CA bundle? see verified_users_tls_ca_file); refusing to start\n");
        return false;
    }
    pthread_mutex_lock(&qmu);
    stopping = false;
    pthread_mutex_unlock(&qmu);
    if (pthread_create(&thread, NULL, verifier_main, NULL) != 0) { fprintf(stderr, "nip05: could not start the verifier thread\n"); return false; }
    running = true;
    return true;
}

static void stop(void *ctx) {
    (void) ctx;
    if (!running) return;
    pthread_mutex_lock(&qmu);
    stopping = true;
    pthread_cond_broadcast(&qcv);
    pthread_mutex_unlock(&qmu);
    pthread_join(thread, NULL);
    running = false;
    if (nip_plugin_https() && nip_plugin_https()->release) nip_plugin_https()->release();
    fprintf(stderr, "nip05: queued=%llu dropped=%llu verified=%llu unverified=%llu failed=%llu rechecked=%llu given_up=%llu\n",
            (unsigned long long) ng_atomic_load_explicit(&c_queued, NG_MO_RELAXED), (unsigned long long) ng_atomic_load_explicit(&c_dropped, NG_MO_RELAXED),
            (unsigned long long) ng_atomic_load_explicit(&c_verified, NG_MO_RELAXED), (unsigned long long) ng_atomic_load_explicit(&c_unverified, NG_MO_RELAXED),
            (unsigned long long) ng_atomic_load_explicit(&c_failed, NG_MO_RELAXED), (unsigned long long) ng_atomic_load_explicit(&c_rechecked, NG_MO_RELAXED),
            (unsigned long long) ng_atomic_load_explicit(&c_given_up, NG_MO_RELAXED));
}

/* ---- admission ---------------------------------------------------------- */
static void load_row(const char *list, const char *key, const char *value, void *arg) {
    (void) arg;
    uint8_t k[32];
    rec_t r;
    if (!list || strcmp(list, LIST) || !key || !value) return;
    if (!pk_key(key, k) || !rec_decode(value, &r) || !keyset_put(&recs, k, value))
        fprintf(stderr, "nip05: ignoring stored row %s\n", key);
}

void nip05_load(struct storage_context *st) {
    pthread_rwlock_wrlock(&lock);
    keyset_clear(&recs);
    if (nip05_on() && st && st->mgmt_scan && !st->mgmt_scan(load_row, NULL))
        fprintf(stderr, "nip05: could not load the verification records\n");
    pthread_rwlock_unlock(&lock);
    pthread_mutex_lock(&qmu);
    n_cands = 0;
    pthread_mutex_unlock(&qmu);
    next_scan = 0;
    last_recheck = 0;
}

static void init(storage_context_t *st, void *ctx) {
    (void) ctx;
    nip05_load(st);
    if (nip05_on())
        fprintf(stderr, "nip05: verified users %s, %zu record(s)\n", nip05_enforced() ? "enabled" : "passive", recs.n);
}

/* The kind 0 content's nip05 field, parsed; false when absent or not a name. */
static bool metadata_name(const event_t *ev, char *local, char *domain, char *name) {
    if (!ev->content || ev->content_len < 8) return false;
    char *v = jl_get_str(jl_str_n(ev->content, ev->content_len), "$.nip05");
    if (!v) return false;
    bool ok = nip05_name_parse(v, local, domain);
    free(v);
    if (ok) snprintf(name, NIP05_NAME_MAX, "%s@%s", local, domain);
    return ok;
}

static bool exempt(const event_t *ev) {
    const char *self = crypto_relay_pubkey();
    return (ng_info()->pubkey[0] && !strcasecmp(ng_info()->pubkey, ev->pubkey)) || (self && !strcmp(self, ev->pubkey)) ||
           nip86_write_allowed(ev);
}

static bool accept_publish(relay_conn_t *c, const event_t *ev, char *reason, size_t rs, void *ctx) {
    (void) c; (void) ctx;
    const ng_verified_t *v = &ng_cfg()->verified;
    if (v->mode == NG_VERIFIED_OFF) return true;
    char local[NIP05_LOCAL_MAX], domain[NIP05_DOMAIN_MAX], name[NIP05_NAME_MAX];
    bool cand = ev->kind == 0 && metadata_name(ev, local, domain, name);
    bool cand_ok = cand && nip05_domain_allowed(domain, v->domain_whitelist, v->domain_blacklist);
    rec_t r;
    bool have = rec_get(ev->pubkey, &r);
    long long now = (long long) time(NULL);
    bool current = have && r.last_success > now - v->verify_expiration;
    bool queued = false;
    if (cand_ok && (!have || !current || strcmp(r.name, name)) && (!have || ev->created_at > r.event_created || !current))
        queued = queue_candidate(ev->pubkey, name, ev->created_at);
    if (v->mode != NG_VERIFIED_ENABLED || exempt(ev)) return true;
    if (have) {
        char rdomain[NIP05_DOMAIN_MAX];
        domain_of(r.name, rdomain);
        if (!nip05_domain_allowed(rdomain, v->domain_whitelist, v->domain_blacklist)) {
            snprintf(reason, rs, "blocked: the NIP-05 domain %s is not allowed on this relay", rdomain);
            return false;
        }
        if (current) return true;
    }
    if (cand && !cand_ok) {
        snprintf(reason, rs, "blocked: the NIP-05 domain %s is not allowed on this relay", domain);
    } else if (cand) {
        snprintf(reason, rs, queued ? "restricted: NIP-05 check of %s queued; publish this event again in a moment"
                                    : "restricted: NIP-05 verifier is busy; try again later", name);
    } else if (have) {
        snprintf(reason, rs, "restricted: your NIP-05 verification expired; publish a kind 0 with a nip05 to renew it");
    } else {
        snprintf(reason, rs, "restricted: NIP-05 verification needed to publish; publish a kind 0 with a nip05 first");
    }
    return false;
}

static nip_plugin_t nip05_plugin = {
    .name = "nip05",
    .init = init,
    .accept_publish = accept_publish,
    .start = start,
    .stop = stop,
};

__attribute__((constructor)) static void nip05_register(void) { nip_plugin_register(&nip05_plugin); }
