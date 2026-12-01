/* acquire - see acquire.h. */
#include "acquire.h"
#include "relay_wire.h"

#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "acquire_tls.h"
#include "crypto.h"
#include "json_lite.h"
#include "libusockets.h"
#include "internal/internal.h"          /* LIBUS_SOCKET_READABLE/WRITABLE for read pausing */
#define AQ_READABLE ((int) LIBUS_SOCKET_READABLE)
#define AQ_WRITABLE ((int) LIBUS_SOCKET_WRITABLE)
#include "ngb_conn.h"
#include "ngb_workers.h"
#include "ngb_writer.h"
#include "platform/ng_alloc.h"
#include "platform/ng_atomic.h"
#include "relay_conn_internal.h"
#include "relay_core.h"
#include "storage.h"
#include "ws_proto.h"
#include "negentropy.h"
#include "json_util.h"
#include "hex.h"

#define TICK_MS        100
#define PERSIST_MS     1000
#define PING_MS        60000
#define SOCK_TIMEOUT_S 300          /* nothing received for this long: reconnect */
#define HS_MAX         8192         /* upstream handshake response bytes */
#define SUB_LIVE       "ngl"
#define SUB_BACK       "ngb"
#define SUB_TGT        "ngt"        /* + chunk index: targeted (author interest) REQs */
#define T_MAX_SUBS     16
#define SUB_FETCH      "ngf"        /* on-demand fetch of what a local REQ missed (Phase D) */
#define F_MAX_PENDING  256          /* ids / authors waiting for the next fetch REQ (each list) */
#define F_PER_REQ      100          /* ids and authors per fetch REQ (each) */
#define F_TIMEOUT_MS   15000        /* a fetch REQ without EOSE by then is closed */
#define F_RECENT       4096         /* recently asked items (dedupe / negative cache) */
#define F_RECENT_S     600          /* an item asked is not asked again for this long */
#define SUB_REPAIR     "ngr"        /* NIP-77 repair session (acquire_repair_secs) */
#define R_TIMEOUT_MS   30000        /* a repair step without an answer by then is abandoned */
#define R_FRAME_LIMIT  60000
#define HINT_MAX_FAILURES 3         /* consecutive failures: a hinted session retires; the relay is proposed
                                     * again after its backoff (relay_source.retry_at: 2^failures min, <= 24 h) */

enum { S_IDLE = 0, S_CONNECTING, S_HANDSHAKE, S_OPEN };
enum { BF_NONE = 0, BF_ACTIVE = 1, BF_DONE = 2 };

/* The connection-like producer the worker sees for one upstream socket.
 * Freed by its last reference (vc_destroy); the session it names is static. */
typedef struct {
    ng_conn_t c;                    /* must be first */
    int sess;
    int64_t relay_id;               /* the session's relay when opened (a hinted slot can be reused) */
    ng_atomic_int inflight;         /* EVENTs queued to the worker without an answer yet */
} vconn_t;

typedef struct {
    /* configuration: immutable after acquire_prepare for the configured
     * upstreams; a hinted slot is (re)initialised on the acquisition thread
     * under int_mu (int_run reads relay_id / retired under it) */
    bool dyn, retired;                           /* hinted session; retired (slot reusable) */
    int fails;                                   /* consecutive connect / handshake failures */
    char url[256], host[256], path[256];
    bool v6;                                     /* host is an IPv6 literal (bracketed in Host:) */
    bool tls, ip_lit;                            /* wss://; host is an IP literal (no SNI / name check) */
    int port;
    int64_t relay_id;
    /* acquisition thread only */
    struct us_socket_t *s;
    int state;
    aq_tls_t *tl;                                /* wss: the TLS engine while the socket is open */
    bool tl_busy, tl_drop, tl_dead;              /* in tls_pump / freed by sess_reset meanwhile / close at the next tick */
    vconn_t *vc;
    char key[32];
    unsigned char *rbuf; size_t rlen, rcap;      /* handshake bytes / partial frame */
    unsigned char *msg; size_t mlen, mcap;       /* fragmented message */
    bool in_msg;
    char *obuf; size_t olen, ocap;               /* output the kernel did not take */
    long long next_connect_ms, last_rx_ms, last_ping_ms, last_persist_ms, sec_start_ms;
    int backoff_ms;
    bool paused, paused_rate;
    size_t sec_bytes;
    storage_cursor_t live, bf;                   /* durable state as last persisted */
    bool have_live;
    long long live_sent_max;                     /* newest created_at sent on this socket (live) */
    long long live_req_wall;                     /* wall clock when the live REQ was sent */
    bool live_eose, live_open;
    int live_hist_n; long long live_hist_min;    /* events before the live EOSE */
    bool bf_open;
    int bf_page_n; long long bf_page_min, bf_req_until, bf_next_until;
    bool bf_pending;                             /* a finished page waits for its OKs before persisting */
    long long resub_at_ms; int resub_backoff_ms; /* after an upstream CLOSED */
    int bf_pending_state;
    /* targeted subscriptions (Phase C): the authors of interest for this relay */
    char *t_list; int t_count;                   /* applied list: "hex","hex",... */
    uint8_t t_fp[32];
    int t_nsubs; unsigned t_open, t_eose;        /* chunk bitmasks */
    long long t_req_wall, t_persist_ms;
    storage_cursor_t tcur; bool have_t;
    /* handed over by the writer (int_run), under int_mu */
    char *t_new; int t_new_count; bool t_new_ready;
    /* on-demand fetch: one REQ at a time (acquisition thread) */
    bool f_open; long long f_sent_ms;
    /* NIP-77 repair (acquisition thread): the local snapshot and initiator */
    neg_storage_t r_st; neg_t r_ne; bool r_open; long long r_next_ms, r_sent_ms; int r_fails;
    /* any thread */
    ng_atomic_bool refused;                      /* an EVENT was not stored: replay */
} sess_t;

static ng_acquire_t A;
static bool targeted_on;                         /* acquire_interest set and the filter names no authors */
static int t_max_subs;                           /* REQs per relay left for targeted chunks */
static pthread_mutex_t int_mu = PTHREAD_MUTEX_INITIALIZER;
static bool int_pending, int_closed;
static long long next_interest_ms;
static sess_t sess[NG_ACQ_MAX_RELAYS];
static int n_sess;                               /* slots in use (written under int_mu) */
static int n_static;                             /* the configured upstreams: sess[0, n_static) */
/* hinted relays proposed by int_run, taken by the acquisition thread (int_mu) */
typedef struct { int64_t relay_id; char url[256]; char *list; int count; storage_cursor_t tcur; bool have_t; int authors; } hint_t;
static hint_t hints[NG_ACQ_MAX_RELAYS];
static int n_hints;
static char filter_body[480];                    /* acquire_filter without its outer braces */
static uint8_t filter_fp[32];
static long long start_s;

static struct us_loop_t *loop;
static struct us_socket_context_t *ctx;
static struct us_timer_t *timer;
static pthread_t th;
static bool started;
static ng_atomic_bool stopping;
static bool stopped_sockets;

static ng_atomic_ullong st_events, st_accepted, st_dup, st_rejected, st_refused, st_connects, st_disconnects, st_eose,
                        st_paused, st_closed, st_t_reqs, st_t_dropped,
                        st_f_asked, st_f_reqs, st_f_events, st_f_timeouts,
                        st_r_runs, st_r_done, st_r_failed, st_r_need;

void acquire_stats(acquire_stats_t *o) {
    o->events = ng_atomic_load(&st_events); o->accepted = ng_atomic_load(&st_accepted);
    o->duplicate = ng_atomic_load(&st_dup); o->rejected = ng_atomic_load(&st_rejected);
    o->refused = ng_atomic_load(&st_refused); o->connects = ng_atomic_load(&st_connects);
    o->disconnects = ng_atomic_load(&st_disconnects); o->eose = ng_atomic_load(&st_eose);
    o->paused = ng_atomic_load(&st_paused); o->closed = ng_atomic_load(&st_closed);
    o->targeted_reqs = ng_atomic_load(&st_t_reqs); o->targeted_dropped = ng_atomic_load(&st_t_dropped);
    o->fetch_asked = ng_atomic_load(&st_f_asked); o->fetch_reqs = ng_atomic_load(&st_f_reqs);
    o->fetch_events = ng_atomic_load(&st_f_events); o->fetch_timeouts = ng_atomic_load(&st_f_timeouts);
    o->repair_runs = ng_atomic_load(&st_r_runs); o->repair_done = ng_atomic_load(&st_r_done);
    o->repair_failed = ng_atomic_load(&st_r_failed); o->repair_need = ng_atomic_load(&st_r_need);
}

static void ws_send(sess_t *s, int op, const char *data, size_t len);
static void send_close(sess_t *s, const char *sub);
static long long wall_s(void);

/* ------------------------------------------------ on-demand fetch ------ */
/* Workers enqueue keys, the acquisition thread rechecks current signed
 * preferences before it writes a per-relay REQ. Peer ids survive slot reuse. */
#if NG_ACQ_MAX_RELAYS > 64
#error "on-demand fetch destination masks hold 64 relay slots"
#endif
typedef struct { char hex[65]; int64_t source; } fetch_item_t;
typedef struct { fetch_item_t items[F_MAX_PENDING]; int count; } fetch_queue_t;
static fetch_queue_t f_ids, f_authors;
static pthread_mutex_t f_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint64_t key; long long at; } f_recent[F_RECENT];
static bool fetch_on;
static ng_atomic_int n_open;
static bool reader_open;                         /* acquisition thread only */

static bool acquire_reader(storage_context_t *st) {
    if (!reader_open && st) reader_open = !st->thread_open || st->thread_open(true);
    return reader_open;
}

static uint64_t f_key(char type, const char *hex, uint64_t scope) {
    uint64_t h = (UINT64_C(1469598103934665603) ^ scope) * UINT64_C(1099511628211) ^ (unsigned char) type;
    for (int i = 0; i < 64; i++) { h ^= (unsigned char) hex[i]; h *= UINT64_C(1099511628211); }
    return h;
}

static bool f_enqueue(fetch_queue_t *q, const char *hex, int64_t source, uint64_t key, long long now_s) {
    /* One recent revision per author, so a known -> absent transition also
     * replaces an earlier negative discovery result for that author. */
    uint64_t item = q == &f_authors ? f_key('a', hex, 0) : key;
    size_t slot = (size_t) (item % F_RECENT);
    pthread_mutex_lock(&f_mu);
    if (f_recent[slot].key == key && now_s - f_recent[slot].at < F_RECENT_S) {
        bool pending = now_s - f_recent[slot].at <= F_TIMEOUT_MS / 1000;
        pthread_mutex_unlock(&f_mu);
        return pending;
    }
    /* A newer signed list may arrive while the same author is queued.
     * Dispatch resolves the winner again, so one copy suffices. */
    int i = 0;
    while (i < q->count && (q->items[i].source != source || memcmp(q->items[i].hex, hex, 64))) i++;
    if (i == F_MAX_PENDING) { pthread_mutex_unlock(&f_mu); return false; }
    if (i == q->count) {
        memcpy(q->items[i].hex, hex, 65);
        q->items[i].source = source;
        q->count++;
        ng_atomic_fetch_add(&st_f_asked, 1);
    }
    f_recent[slot].key = key; f_recent[slot].at = now_s;
    pthread_mutex_unlock(&f_mu);
    return true;
}

bool acquire_fetch_enabled(void) { return A.enabled && fetch_on; }

bool acquire_fetch(const char (*ids)[65], int nids, const char (*authors)[65], int naut) {
    if (!fetch_on || ng_atomic_load(&n_open) <= 0) return false;
    long long now_s = wall_s();
    bool any = false;
    for (int i = 0; i < nids; i++)
        any |= f_enqueue(&f_ids, ids[i], 0, f_key('i', ids[i], 0), now_s);
    storage_context_t *st = relay_core_storage();
    uint64_t connections = ng_atomic_load(&st_connects);
    for (int i = 0; i < naut && st && st->author_outbox; i++) {
        char winner[65];
        ng_status_t rc = st->author_outbox(authors[i], winner, NULL, 0, NULL);
        if (rc != NG_OK && rc != NG_E_UNKNOWN) continue;
        /* A replacement or a newly connected outbox can make a miss
         * answerable before the negative cache expires. */
        uint64_t key = rc == NG_OK ? f_key('w', winner, connections) : f_key('a', authors[i], connections);
        any |= f_enqueue(&f_authors, authors[i], 0, key, now_s);
    }
    if (any && loop) us_wakeup_loop(loop);
    return any;
}

static int f_take(fetch_queue_t *q, fetch_item_t batch[F_PER_REQ]) {
    int n = q->count < F_PER_REQ ? q->count : F_PER_REQ;
    memcpy(batch, q->items, (size_t) n * sizeof *batch);
    q->count -= n;
    memmove(q->items, q->items + n, (size_t) q->count * sizeof *batch);
    return n;
}

/* Append one NIP-01 filter if this relay has any keys in it. Each quoted
 * key plus separator fits in 67 bytes; the caller reserves both filters. */
static size_t f_filter(char *out, const char *prefix, const char *suffix, const fetch_item_t *items,
                       const uint64_t *masks, int count, uint64_t relay) {
    size_t n = 0;
    for (int i = 0; i < count; i++) {
        if (!(masks[i] & relay)) continue;
        if (!n) { n = strlen(prefix); memcpy(out, prefix, n); }
        else out[n++] = ',';
        out[n++] = '"'; memcpy(out + n, items[i].hex, 64); n += 64; out[n++] = '"';
    }
    if (n) { size_t len = strlen(suffix); memcpy(out + n, suffix, len); n += len; }
    return n;
}

static void take_fetch(long long now) {
    for (int i = 0; i < n_sess; i++) {
        sess_t *s = &sess[i];
        if (s->f_open && now - s->f_sent_ms >= F_TIMEOUT_MS) {
            send_close(s, SUB_FETCH);
            s->f_open = false;
            ng_atomic_fetch_add(&st_f_timeouts, 1);
        }
    }
    static fetch_item_t ids[F_PER_REQ], authors[F_PER_REQ];
    pthread_mutex_lock(&f_mu);
    int ni = f_take(&f_ids, ids), na = f_take(&f_authors, authors);
    pthread_mutex_unlock(&f_mu);
    if (!ni && !na) return;

    const char *urls[NG_ACQ_MAX_RELAYS] = {0};
    uint64_t seeds = 0, id_relays[F_PER_REQ] = {0}, author_relays[F_PER_REQ] = {0};
    for (int i = 0; i < n_sess; i++) {
        const sess_t *s = &sess[i];
        if (s->retired || s->state != S_OPEN || !s->vc) continue;
        uint64_t bit = UINT64_C(1) << i;
        urls[i] = s->url;
        if (!s->dyn) seeds |= bit;
        for (int j = 0; j < ni; j++)
            if (ids[j].source == s->relay_id || (!ids[j].source && !s->dyn)) id_relays[j] |= bit;
    }
    storage_context_t *st = relay_core_storage();
    if (na && st && st->author_outbox && acquire_reader(st)) {
        for (int j = 0; j < na; j++) {
            uint64_t matches = 0;
            ng_status_t rc = st->author_outbox(authors[j].hex, NULL, urls, n_sess, &matches);
            if (rc == NG_OK) author_relays[j] = matches;
            else if (rc == NG_E_UNKNOWN) author_relays[j] = seeds;
        }
    }
    for (int i = 0; i < n_sess; i++) {
        if (!urls[i]) continue;
        uint64_t bit = UINT64_C(1) << i;
        char b[2 * F_PER_REQ * 67 + 128];
        static const char req[] = "[\"REQ\",\"" SUB_FETCH "\"";
        size_t n = sizeof req - 1;
        memcpy(b, req, n);
        size_t nf = f_filter(b + n, ",{\"ids\":[", "]}", ids, id_relays, ni, bit);
        nf += f_filter(b + n + nf, ",{\"authors\":[", "],\"kinds\":[0,3,10002]}", authors, author_relays, na, bit);
        if (!nf) continue;
        n += nf; b[n++] = ']';
        ws_send(&sess[i], WS_OP_TEXT, b, n);
        sess[i].f_open = true; sess[i].f_sent_ms = now;
        ng_atomic_fetch_add(&st_f_reqs, 1);
    }
}

static long long mono_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static long long wall_s(void) { return (long long) time(NULL); }

/* ---------------------------------------------------- NIP-77 repair ---- */
/* Every acquire_repair_secs per configured upstream (after its live EOSE):
 * reconcile the acquire_filter window [now - acquire_repair_window_secs,
 * now - 60] with the upstream over NIP-77 and queue what it has and we do
 * not on the on-demand fetch path (bounded: F_MAX_PENDING, asked once per
 * F_RECENT_S). This catches what live + backfill cannot see: events
 * published upstream late with a created_at before the live REQ's since
 * (backdated or delayed). The local set is read on this thread's own
 * read-only connection in one statement (bounded: acquire_repair_max_items)
 * before anything is sent, so no read transaction waits on the network.
 * Events are never uploaded (direction down only). An upstream without
 * NIP-77 (NEG-ERR, a NOTICE and no answer) backs off exponentially. */

static void r_end(sess_t *s, bool ok, long long now) {
    if (s->r_open && s->state == S_OPEN) {
        char b[48]; int n = snprintf(b, sizeof b, "[\"NEG-CLOSE\",\"" SUB_REPAIR "\"]");
        ws_send(s, WS_OP_TEXT, b, (size_t) n);
    }
    s->r_open = false;
    neg_storage_free(&s->r_st);
    if (ok) { s->r_fails = 0; ng_atomic_fetch_add(&st_r_done, 1); }
    else { if (s->r_fails < 6) s->r_fails++; ng_atomic_fetch_add(&st_r_failed, 1); }
    s->r_next_ms = now + (long long) A.repair_secs * 1000 * (1LL << (ok ? 0 : s->r_fails));
}

static neg_storage_t *r_cur;                     /* the snapshot r_start is filling */

static void r_add(const char *json, const event_t *ev) {
    (void) json;
    uint8_t id[32]; size_t n = 0;
    if (!r_cur || ev->created_at < 0 || !hex_to_bytes(ev->id, 64, id, sizeof id, &n) || n != 32) return;
    if (!neg_storage_add(r_cur, (uint64_t) ev->created_at, id)) r_cur = NULL;   /* OOM: abandon */
}
static void r_send_msg(sess_t *s, bool open, const char *flt, const neg_buf_t *out) {
    char *hex = bytes_to_hex(out->p, out->len);
    if (!hex) return;
    size_t cap = strlen(hex) + (flt ? strlen(flt) : 0) + 64;
    char *b = (char *) malloc(cap);
    if (b) {
        int n = open ? snprintf(b, cap, "[\"NEG-OPEN\",\"" SUB_REPAIR "\",%s,\"%s\"]", flt, hex)
                     : snprintf(b, cap, "[\"NEG-MSG\",\"" SUB_REPAIR "\",\"%s\"]", hex);
        if (n > 0 && (size_t) n < cap) ws_send(s, WS_OP_TEXT, b, (size_t) n);
        free(b);
    }
    free(hex);
}

static void r_start(sess_t *s, long long now) {
    storage_context_t *st = relay_core_storage();
    s->r_next_ms = now + (long long) A.repair_secs * 1000;
    if (!st || !st->scan_records || !acquire_reader(st)) return;
    long long until = wall_s() - 60, since = until - A.repair_window_secs;
    char flt[640];
    int fl = snprintf(flt, sizeof flt, "{%s%s\"since\":%lld,\"until\":%lld}", filter_body, filter_body[0] ? "," : "",
                      since < 0 ? 0 : since, until);
    if (fl <= 0 || (size_t) fl >= sizeof flt) return;
    filter_t f;
    if (!json_parse_filter(flt, &f)) return;
    neg_storage_init(&s->r_st);
    r_cur = &s->r_st;
    bool over = false;
    ng_status_t rc = st->scan_records(&f, (size_t) A.repair_max_items, r_add, &over);
    bool oom = r_cur == NULL;
    r_cur = NULL;
    filter_release(&f);
    ng_atomic_fetch_add(&st_r_runs, 1);
    if (rc != NG_OK || over || oom) {
        if (over) fprintf(stderr, "acquire: %s repair window holds more than acquire_repair_max_items: skipped\n", s->url);
        r_end(s, false, now);
        return;
    }
    neg_storage_seal(&s->r_st);
    const char *err = NULL;
    neg_buf_t out = {0};
    if (!neg_init(&s->r_ne, &s->r_st, R_FRAME_LIMIT, &err) || !neg_initiate(&s->r_ne, &out, &err)) {
        neg_buf_free(&out); r_end(s, false, now); return;
    }
    s->r_open = true; s->r_sent_ms = now;
    r_send_msg(s, true, flt, &out);
    neg_buf_free(&out);
}

static void r_on_msg(sess_t *s, jstr_t hexv) {
    long long now = mono_ms();
    char *hex = NULL; size_t hl = 0;
    uint8_t *q = NULL; size_t qn = 0;
    if (hexv.len >= 2 && hexv.buf[0] == '"') { hex = (char *) hexv.buf + 1; hl = hexv.len - 2; }
    if (!hex || !hl || (hl & 1) || !(q = (uint8_t *) malloc(hl / 2)) || !hex_to_bytes(hex, hl, q, hl / 2, &qn)) {
        free(q); r_end(s, false, now); return;
    }
    neg_buf_t out = {0};
    neg_ids_t have = {0}, need = {0};
    const char *err = NULL;
    bool ok = neg_reconcile_ids(&s->r_ne, q, qn, &out, &have, &need, &err);
    free(q);
    if (ok && need.n) {
        long long now_s = wall_s();
        char h[65];
        for (size_t i = 0; i < need.n; i++) {
            hex_encode(need.v[i], 32, h);
            f_enqueue(&f_ids, h, s->relay_id, f_key('i', h, (uint64_t) s->relay_id), now_s);
        }
        ng_atomic_fetch_add(&st_r_need, (unsigned long long) need.n);
    }
    neg_ids_free(&have); neg_ids_free(&need);
    if (!ok) { neg_buf_free(&out); r_end(s, false, now); return; }
    if (out.len <= 1) { neg_buf_free(&out); r_end(s, true, now); return; }   /* reconciled */
    s->r_sent_ms = now;
    r_send_msg(s, false, NULL, &out);
    neg_buf_free(&out);
}

/* ------------------------------------------------- writer metadata jobs -- */
typedef struct { int64_t relay_id; int64_t now; char id[65]; } obs_job_t;
static void obs_run(struct storage_context *st, void *arg, bool in_tx) {
    obs_job_t *j = (obs_job_t *) arg;
    if (in_tx && st->source_observe) (void) st->source_observe(j->id, j->relay_id, j->now);
    free(j);
}

typedef struct { int64_t relay_id; char stream[16]; storage_cursor_t c; } cur_job_t;
static void cur_run(struct storage_context *st, void *arg, bool in_tx) {
    cur_job_t *j = (cur_job_t *) arg;
    if (in_tx && st->cursor_put) (void) st->cursor_put(j->relay_id, j->stream, &j->c);
    free(j);
}

typedef struct { int64_t relay_id; int64_t now; bool ok; char err[96]; } stat_job_t;
static void stat_run(struct storage_context *st, void *arg, bool in_tx) {
    stat_job_t *j = (stat_job_t *) arg;
    if (in_tx && st->relay_status) (void) st->relay_status(j->relay_id, j->now, j->ok, j->err);
    free(j);
}

static void persist_cursor(sess_t *s, const char *stream, const storage_cursor_t *c) {
    cur_job_t *j = (cur_job_t *) malloc(sizeof(*j));
    if (!j) return;                      /* retried at the next persist tick */
    j->relay_id = s->relay_id;
    snprintf(j->stream, sizeof(j->stream), "%s", stream);
    j->c = *c;
    if (!ngb_writer_meta(cur_run, j)) free(j);
}

static void persist_status(sess_t *s, bool ok, const char *err) {
    stat_job_t *j = (stat_job_t *) calloc(1, sizeof(*j));
    if (!j) return;
    j->relay_id = s->relay_id; j->now = wall_s(); j->ok = ok;
    if (err) snprintf(j->err, sizeof(j->err), "%s", err);
    if (!ngb_writer_meta(stat_run, j)) free(j);
}

/* -------------------------------------------- the producer connection --- */
/* The core's answers to one upstream EVENT (worker or writer thread). */
static void vc_send(relay_conn_t *rc, const char *json, size_t len) {
    vconn_t *v = (vconn_t *) (void *) rc;
    sess_t *s = &sess[v->sess];
    relay_reply_t r;
    relay_reply_kind_t k = relay_wire_parse_reply(json, len, &r);
    if (k == RELAY_REPLY_NOTICE) {                    /* unparsable EVENT: answered by NOTICE */
        ng_atomic_fetch_sub(&v->inflight, 1);
        ng_atomic_fetch_add(&st_rejected, 1);
        return;
    }
    if (k != RELAY_REPLY_OK) return;                  /* AUTH challenge etc. */
    const char *id = r.id;
    bool ok = r.ok, dup = relay_reply_is(&r, "duplicate:");
    bool refused = !ok && relay_reply_is(&r, "error:");   /* overload / storage: retry later */
    ng_atomic_fetch_sub(&v->inflight, 1);
    if (ok || dup) {
        ng_atomic_fetch_add(dup ? &st_dup : &st_accepted, 1);
        obs_job_t *j = (obs_job_t *) malloc(sizeof(*j));
        if (j) {
            j->relay_id = v->relay_id; j->now = wall_s();
            memcpy(j->id, id, 64); j->id[64] = '\0';
            if (!ngb_writer_meta(obs_run, j)) free(j);
        }
    } else if (refused) {
        ng_atomic_fetch_add(&st_refused, 1);
        ng_atomic_store(&s->refused, true);
    } else {
        ng_atomic_fetch_add(&st_rejected, 1);
    }
}
static void vc_close(relay_conn_t *rc) { ng_atomic_store(&rc->closed, true); }
static void vc_destroy(relay_conn_t *rc) { free(rc); }
static const relay_backend_ops_t vc_ops = { "acquire", vc_send, vc_close, vc_destroy, NULL };


static vconn_t *vc_open(int si) {
    vconn_t *v = (vconn_t *) calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->sess = si;
    v->relay_id = sess[si].relay_id;
    v->c.base.ops = &vc_ops;
    v->c.base.shard = (uint16_t) (si % ngb_workers_count());
    ng_atomic_init(&v->c.base.refs, 1);             /* ours, handed to the close job */
    if (!ngb_queue_open_direct(&v->c)) { free(v); return NULL; }
    return v;
}

static void vc_close_ours(sess_t *s) {
    vconn_t *v = s->vc;
    if (!v) return;
    s->vc = NULL;                    /* queued EVENTs still run, then on_close */
    if (!ngb_queue_close_direct(&v->c)) relay_conn_unref(&v->c.base);
}

/* ------------------------------------------------------------ output --- */
static bool tls_pump(sess_t *s, const unsigned char *in, size_t inl);

static void out_flush(sess_t *s) {
    if (s->tl) {                                 /* wss: obuf is plaintext for the engine */
        if (!s->tl_busy && s->s && !tls_pump(s, NULL, 0)) s->tl_dead = true;
        return;                                  /* inside tls_pump: its loop takes obuf */
    }
    while (s->olen && s->s) {
        int w = us_socket_write(0, s->s, s->obuf, s->olen > (1u << 30) ? 1 << 30 : (int) s->olen, 0);
        if (w <= 0) return;
        memmove(s->obuf, s->obuf + w, s->olen - (size_t) w);
        s->olen -= (size_t) w;
    }
}

static bool out_append(sess_t *s, const void *d, size_t n) {
    if (s->olen + n > s->ocap) {
        size_t nc = s->ocap ? s->ocap : 4096;
        while (nc < s->olen + n) nc *= 2;
        char *nb = (char *) realloc(s->obuf, nc);
        if (!nb) return false;
        s->obuf = nb; s->ocap = nc;
    }
    memcpy(s->obuf + s->olen, d, n);
    s->olen += n;
    return true;
}

static uint32_t mask_state = 0x9e3779b9u;
static void ws_send(sess_t *s, int op, const char *data, size_t len) {
    unsigned char h[14];
    size_t hl = ws_frame_header(h, op, len);
    h[1] |= 0x80;                                    /* client frames are masked */
    mask_state ^= mask_state << 13; mask_state ^= mask_state >> 17; mask_state ^= mask_state << 5;
    unsigned char mk[4]; memcpy(mk, &mask_state, 4);
    memcpy(h + hl, mk, 4); hl += 4;
    if (!out_append(s, h, hl)) return;
    size_t base = s->olen;
    if (!out_append(s, data, len)) { s->olen -= hl; return; }
    for (size_t i = 0; i < len; i++) s->obuf[base + i] = (char) (s->obuf[base + i] ^ mk[i & 3]);
    out_flush(s);
}

/* ------------------------------------------------------ subscriptions --- */
/* ["REQ",sub,{<filter>,"since":..,"until":..,"limit":..}] */
static void send_req(sess_t *s, const char *sub, long long since, long long until, int limit) {
    char b[1024];
    int n = snprintf(b, sizeof(b), "[\"REQ\",\"%s\",{%s%s", sub, filter_body, filter_body[0] ? "," : "");
    if (since > 0) n += snprintf(b + n, sizeof(b) - (size_t) n, "\"since\":%lld,", since);
    if (until > 0) n += snprintf(b + n, sizeof(b) - (size_t) n, "\"until\":%lld,", until);
    n += snprintf(b + n, sizeof(b) - (size_t) n, "\"limit\":%d}]", limit);
    if (n > 0 && (size_t) n < sizeof(b)) ws_send(s, WS_OP_TEXT, b, (size_t) n);
}

static void send_close(sess_t *s, const char *sub) {
    char b[64];
    int n = snprintf(b, sizeof(b), "[\"CLOSE\",\"%s\"]", sub);
    ws_send(s, WS_OP_TEXT, b, (size_t) n);
}

static void start_backfill_page(sess_t *s) {
    if (A.backfill_jobs <= 0 || A.max_subs_per_relay < 2 || s->bf.reconcile_state != BF_ACTIVE || s->bf_open || s->bf_pending) return;
    s->bf_open = true; s->bf_page_n = 0; s->bf_page_min = 0;
    s->bf_req_until = s->bf.until;
    send_req(s, SUB_BACK, s->bf.since, s->bf.until, A.backfill_limit);
}

static long long start_live(sess_t *s) {
    long long since = s->have_live ? s->live.since - A.cursor_overlap_secs : start_s - A.cursor_overlap_secs;
    if (since < 0) since = 0;
    s->live_open = true; s->live_eose = false; s->live_hist_n = 0; s->live_hist_min = 0;
    s->live_sent_max = s->have_live ? s->live.since : 0;
    s->live_req_wall = wall_s();
    send_req(s, SUB_LIVE, since, 0, A.backfill_limit);
    return since;
}

/* ---------------------------------------------------- targeted REQs ---- */
/* Writer thread: recompute every session's author list from the
 * projections and hand the lists over. */
static bool parse_url(sess_t *s);

/* A hinted URL we may dial: wss:// with a host name (verified TLS), and
 * unless acquire_hinted_private no obviously local name (the address is
 * checked again once connected: on_open). */
static bool hint_url_ok(const char *url) {
    static sess_t t;                             /* writer thread only */
    memset(&t, 0, sizeof t);
    snprintf(t.url, sizeof t.url, "%s", url);
    if (!parse_url(&t) || !t.tls || t.ip_lit) return false;
    if (A.hinted_private) return true;
    size_t hl = strlen(t.host);
    static const char *const local[] = { ".localhost", ".local", ".internal", ".lan", ".home.arpa" };
    if (!strcmp(t.host, "localhost")) return false;
    for (size_t i = 0; i < sizeof local / sizeof local[0]; i++) {
        size_t l = strlen(local[i]);
        if (hl > l && !strcmp(t.host + hl - l, local[i])) return false;
    }
    return strchr(t.host, '.') != NULL;          /* a bare name resolves through the local search domain */
}

/* Writer thread: recompute every session's author list from the
 * projections and hand the lists over; with acquire_hinted_relays, also
 * propose the relays most authors of interest write to (NIP-65) for the
 * free connection slots, each with its list and its targeted cursor. */
static void int_run(struct storage_context *st, void *arg, bool in_tx) {
    (void) arg; (void) in_tx;
    char *lists[NG_ACQ_MAX_RELAYS] = { 0 };
    int counts[NG_ACQ_MAX_RELAYS] = { 0 };
    int64_t ids[NG_ACQ_MAX_RELAYS];
    int idx[NG_ACQ_MAX_RELAYS], n = 0, n_all = 0, dyn_live = 0;
    pthread_mutex_lock(&int_mu);
    for (int i = 0; i < n_sess; i++) {
        if (sess[i].retired) continue;
        idx[n] = i; ids[n++] = sess[i].relay_id;
        if (i < n_static) n_all = n; else dyn_live++;
    }
    pthread_mutex_unlock(&int_mu);
    int slots = A.hinted_relays - dyn_live;
    if (slots > A.max_connections - n_static - dyn_live) slots = A.max_connections - n_static - dyn_live;
    int nc = 0;
    char (*curls)[256] = NULL;
    int cauth[NG_ACQ_MAX_RELAYS];
    if (slots > 0 && st->hinted && (curls = (char (*)[256]) malloc((size_t) slots * 256)) != NULL) {
        int64_t cids[NG_ACQ_MAX_RELAYS];
        int got = st->hinted(A.interest, A.interest_max, (int64_t) wall_s(), ids, n, slots, cids, curls, cauth);
        for (int k = 0; k < got; k++) {
            if (!hint_url_ok(curls[k])) continue;
            if (nc != k) { memcpy(curls[nc], curls[k], 256); cauth[nc] = cauth[k]; }
            ids[n + nc++] = cids[k];
        }
    }
    bool ok = st->interest && st->interest(A.interest, A.interest_max, ids, n + nc, n_all, lists, counts) == NG_OK;
    storage_cursor_t tc[NG_ACQ_MAX_RELAYS];
    bool have_t[NG_ACQ_MAX_RELAYS];
    for (int k = 0; ok && k < nc; k++) {
        have_t[k] = st->cursor_get && st->cursor_get(ids[n + k], "targeted", &tc[k]) == NG_OK;
        if (!have_t[k]) memset(&tc[k], 0, sizeof tc[k]);
    }
    pthread_mutex_lock(&int_mu);
    for (int j = 0; j < n; j++) {
        sess_t *s = &sess[idx[j]];
        if (!ok || int_closed || s->retired || s->relay_id != ids[j]) { free(lists[j]); continue; }
        free(s->t_new);
        s->t_new = lists[j]; s->t_new_count = counts[j]; s->t_new_ready = true;
    }
    for (int i = 0; i < n_hints; i++) free(hints[i].list);   /* not taken yet: superseded */
    n_hints = 0;
    for (int k = 0; k < nc; k++) {
        if (!ok || int_closed || !counts[n + k]) { free(lists[n + k]); continue; }
        hint_t *h = &hints[n_hints++];
        h->relay_id = ids[n + k];
        memcpy(h->url, curls[k], sizeof h->url);
        h->list = lists[n + k]; h->count = counts[n + k];
        h->tcur = tc[k]; h->have_t = have_t[k]; h->authors = cauth[k];
    }
    int_pending = false;
    pthread_mutex_unlock(&int_mu);
    free(curls);
}

static int targeted_idx(jstr_t sub) {            /* "ngtK" -> K, else -1 */
    if (sub.len < 6 || sub.len > 7 || memcmp(sub.buf, "\"" SUB_TGT, 4) != 0 || sub.buf[sub.len - 1] != '"') return -1;
    int k = 0;
    for (size_t i = 4; i < sub.len - 1; i++) {
        if (sub.buf[i] < '0' || sub.buf[i] > '9') return -1;
        k = k * 10 + (sub.buf[i] - '0');
    }
    return k < T_MAX_SUBS ? k : -1;
}

/* Chunk k of t_list: authors [k*per, (k+1)*per). Each entry is 66 bytes
 * plus a comma. */
static void send_targeted(sess_t *s, int k, long long since) {
    size_t per = (size_t) A.authors_per_req, ent = 67;
    size_t from = (size_t) k * per;
    if (from >= (size_t) s->t_count) return;
    size_t cnt = (size_t) s->t_count - from < per ? (size_t) s->t_count - from : per;
    size_t alen = cnt * ent - 1;
    size_t cap = strlen(filter_body) + alen + 128;
    char *b = (char *) malloc(cap);
    if (!b) return;
    int n = snprintf(b, cap, "[\"REQ\",\"" SUB_TGT "%d\",{%s%s\"authors\":[", k, filter_body, filter_body[0] ? "," : "");
    if (n < 0 || (size_t) n + alen + 64 > cap) { free(b); return; }
    memcpy(b + n, s->t_list + from * ent, alen); n += (int) alen;
    n += snprintf(b + n, cap - (size_t) n, "],\"since\":%lld,\"limit\":%d}]", since, A.backfill_limit);
    ws_send(s, WS_OP_TEXT, b, (size_t) n);
    free(b);
    s->t_open |= 1u << k; s->t_eose &= ~(1u << k);
    ng_atomic_fetch_add(&st_t_reqs, 1);
}

static long long targeted_since(const sess_t *s) {
    long long since = s->have_t && !memcmp(s->tcur.fingerprint, s->t_fp, 32)
                    ? s->tcur.since - A.cursor_overlap_secs : wall_s() - A.targeted_lookback_secs;
    return since < 0 ? 0 : since;
}

static void start_targeted(sess_t *s) {
    s->t_open = s->t_eose = 0; s->t_nsubs = 0;
    if (!s->t_list || !s->t_count || t_max_subs <= 0) return;
    int need = (s->t_count + A.authors_per_req - 1) / A.authors_per_req;
    s->t_nsubs = need < t_max_subs ? need : t_max_subs;
    if (need > s->t_nsubs) {
        int dropped = s->t_count - s->t_nsubs * A.authors_per_req;
        ng_atomic_fetch_add(&st_t_dropped, (unsigned long long) dropped);
        fprintf(stderr, "acquire: %s: %d authors of interest over the REQ budget (%d x %d)\n", s->url, dropped,
                s->t_nsubs, A.authors_per_req);
    }
    long long since = targeted_since(s);
    s->t_req_wall = wall_s();
    for (int k = 0; k < s->t_nsubs; k++) send_targeted(s, k, since);
}

/* A hinted session leaves: its socket closes and its slot can be reused
 * (take_hints). Not while a connect is in flight (that socket would land
 * in the reused slot); the callers only retire idle or open sessions. */
static void sess_reset(sess_t *s);
static void retire(sess_t *s, const char *why) {
    if (s->state == S_CONNECTING) return;
    pthread_mutex_lock(&int_mu);
    s->retired = true;                           /* before the close: no reconnect, no failure recorded */
    pthread_mutex_unlock(&int_mu);
    if (s->s) us_socket_close(0, s->s, 0, NULL);
    else sess_reset(s);
    fprintf(stderr, "acquire: hinted relay %s retired (%s)\n", s->url, why);
}

/* Acquisition thread: start the hinted relays int_run proposed, in a
 * retired slot or a new one, within acquire_hinted_relays and
 * acquire_max_connections. */
static void take_hints(long long now) {
    pthread_mutex_lock(&int_mu);
    for (int k = 0; k < n_hints; k++) {
        hint_t *h = &hints[k];
        int slot = -1, dyn_live = 0;
        bool dup = false;
        for (int i = 0; i < n_sess; i++) {
            if (sess[i].retired) { if (slot < 0) slot = i; continue; }
            if (sess[i].relay_id == h->relay_id) dup = true;
            if (sess[i].dyn) dyn_live++;
        }
        if (slot < 0 && n_sess < A.max_connections && n_sess < NG_ACQ_MAX_RELAYS) slot = n_sess;
        if (dup || slot < 0 || dyn_live >= A.hinted_relays) { free(h->list); continue; }
        sess_t *s = &sess[slot];
        free(s->rbuf); free(s->msg); free(s->obuf); free(s->t_list); free(s->t_new);
        memset(s, 0, offsetof(sess_t, refused));  /* refused: atomic, a late OK may still touch it */
        ng_atomic_store(&s->refused, false);
        snprintf(s->url, sizeof s->url, "%s", h->url);
        s->dyn = true;
        if (slot == n_sess) n_sess++;
        if (!parse_url(s)) { s->retired = true; free(h->list); continue; }
        s->relay_id = h->relay_id;
        s->t_list = h->list; s->t_count = h->count;
        sha256((const uint8_t *) h->list, strlen(h->list), s->t_fp);
        s->tcur = h->tcur; s->have_t = h->have_t;
        s->next_connect_ms = now; s->sec_start_ms = now;
        fprintf(stderr, "acquire: hinted relay %s (NIP-65 write relay of %d authors of interest)\n", s->url, h->authors);
    }
    n_hints = 0;
    pthread_mutex_unlock(&int_mu);
}

/* A new list from the writer: re-subscribe only when it changed. */
static void take_targeted(sess_t *s) {
    char *nl = NULL; int nc = 0;
    pthread_mutex_lock(&int_mu);
    if (s->t_new_ready) { nl = s->t_new; nc = s->t_new_count; s->t_new = NULL; s->t_new_ready = false; }
    else { pthread_mutex_unlock(&int_mu); return; }
    pthread_mutex_unlock(&int_mu);
    uint8_t fp[32];
    sha256((const uint8_t *) (nl ? nl : ""), nl ? strlen(nl) : 0, fp);
    if (!memcmp(fp, s->t_fp, 32) && (s->t_list != NULL) == (nl != NULL)) { free(nl); return; }
    if (s->dyn && (!nl || !nc)) { free(nl); retire(s, "no author of interest names it any more"); return; }
    for (int k = 0; k < s->t_nsubs; k++) if (s->t_open & (1u << k)) {
        char sub[8]; snprintf(sub, sizeof sub, SUB_TGT "%d", k); send_close(s, sub);
    }
    free(s->t_list);
    s->t_list = nl; s->t_count = nc; memcpy(s->t_fp, fp, 32);
    start_targeted(s);
}

static void start_streams(sess_t *s) {
    if (s->t_list) start_targeted(s);
    if (!A.firehose || s->dyn) return;           /* targeted only (hinted relays always are) */
    long long since = start_live(s);
    if (!s->have_live && A.backfill_jobs > 0 && A.max_subs_per_relay >= 2 && s->bf.reconcile_state == BF_NONE) {
        /* first contact: the history before the live window */
        memcpy(s->bf.fingerprint, filter_fp, 32);
        s->bf.since = 0; s->bf.until = since; s->bf.reconcile_state = BF_ACTIVE;
        persist_cursor(s, "backfill", &s->bf);
    }
    s->bf_open = false; s->bf_pending = false;
    start_backfill_page(s);
}

/* --------------------------------------------------------- messages ---- */
static void on_upstream_event(sess_t *s, jstr_t sub, const char *obj, size_t olen) {
    bool live = jl_tok_eq(sub, SUB_LIVE), back = jl_tok_eq(sub, SUB_BACK);
    bool fetch = !live && !back && s->f_open && jl_tok_eq(sub, SUB_FETCH);
    int tk = live || back || fetch ? -1 : targeted_idx(sub);
    if (!live && !back && !fetch && (tk < 0 || !(s->t_open & (1u << tk)))) return;
    if (fetch) ng_atomic_fetch_add(&st_f_events, 1);
    double ca = 0;
    if (!jl_get_num(jl_str_n(obj, olen), "$.created_at", &ca)) ca = 0;
    long long c = (long long) ca;
    /* ["EVENT",<obj>] exactly as a client would publish it */
    size_t n = 9 + olen + 1;
    char *m = (char *) ng_malloc_add(n, 1);
    if (!m || !s->vc) { free(m); return; }
    memcpy(m, "[\"EVENT\",", 9); memcpy(m + 9, obj, olen); m[n - 1] = ']'; m[n] = '\0';
    ng_atomic_fetch_add(&s->vc->inflight, 1);
    if (!ngb_queue_message_direct(&s->vc->c, m, n)) {
        ng_atomic_fetch_sub(&s->vc->inflight, 1);
        ng_atomic_store(&s->refused, true);
    }
    free(m);
    ng_atomic_fetch_add(&st_events, 1);
    if (live) {
        if (c > s->live_sent_max && c <= wall_s() + 900) s->live_sent_max = c;
        if (!s->live_eose) { s->live_hist_n++; if (!s->live_hist_min || c < s->live_hist_min) s->live_hist_min = c; }
    } else if (back) {
        s->bf_page_n++;
        if (!s->bf_page_min || c < s->bf_page_min) s->bf_page_min = c;
    }
    if (ng_atomic_load(&s->vc->inflight) >= A.queue_max && !s->paused && s->s) {
        s->paused = true;                       /* backpressure: stop reading this upstream */
        ng_atomic_fetch_add(&st_paused, 1);
        struct us_poll_t *p = (struct us_poll_t *) s->s;
        us_poll_change(p, loop, us_poll_events(p) & AQ_WRITABLE);
    }
}

static void on_eose(sess_t *s, jstr_t sub) {
    ng_atomic_fetch_add(&st_eose, 1);
    s->resub_backoff_ms = 0;
    if (jl_tok_eq(sub, SUB_FETCH)) { if (s->f_open) { send_close(s, SUB_FETCH); s->f_open = false; } return; }
    int tk = targeted_idx(sub);
    if (tk >= 0) { s->t_eose |= 1u << tk; return; }
    if (jl_tok_eq(sub, SUB_LIVE)) {
        s->live_eose = true;
        if (s->live_hist_n >= A.backfill_limit && A.backfill_jobs > 0 && A.max_subs_per_relay >= 2) {
            /* the live window held more than one page: backfill the rest */
            long long floor = s->have_live ? s->live.since - A.cursor_overlap_secs : 0;
            if (floor < 0) floor = 0;
            if (s->bf.reconcile_state == BF_ACTIVE) {
                if (floor < s->bf.since) s->bf.since = floor;
                if (s->live_hist_min > s->bf.until) s->bf.until = s->live_hist_min;
            } else {
                memcpy(s->bf.fingerprint, filter_fp, 32);
                s->bf.since = floor; s->bf.until = s->live_hist_min; s->bf.reconcile_state = BF_ACTIVE;
            }
            persist_cursor(s, "backfill", &s->bf);
            start_backfill_page(s);
        }
    } else if (jl_tok_eq(sub, SUB_BACK) && s->bf_open) {
        s->bf_open = false;
        send_close(s, SUB_BACK);
        if (s->bf_page_n < A.backfill_limit) { s->bf_pending_state = BF_DONE; s->bf_next_until = s->bf_req_until; }
        else {
            s->bf_pending_state = BF_ACTIVE;
            /* until is inclusive: the next page repeats the oldest second
             * (deduplicated); a whole page of one second steps past it. */
            s->bf_next_until = s->bf_page_min < s->bf_req_until ? s->bf_page_min : s->bf_req_until - 1;
        }
        s->bf_pending = true;                    /* persisted once this page's OKs are in */
    }
}

static void on_closed(sess_t *s, jstr_t sub, jstr_t why) {
    char reason[96] = "";
    size_t rl = sizeof(reason) - 1;
    if (why.buf && jl_unescape(why, reason, &rl)) reason[rl] = '\0'; else reason[0] = '\0';
    fprintf(stderr, "acquire: %s closed %.*s: %s\n", s->url, (int) sub.len, sub.buf, reason);
    if (jl_tok_eq(sub, SUB_LIVE)) s->live_open = false;
    if (jl_tok_eq(sub, SUB_BACK)) s->bf_open = false;
    if (jl_tok_eq(sub, SUB_FETCH)) { s->f_open = false; ng_atomic_fetch_add(&st_closed, 1); return; }   /* no resubscribe */
    int tk = targeted_idx(sub);
    if (tk >= 0) s->t_open &= ~(1u << tk);
    ng_atomic_fetch_add(&st_closed, 1);
    /* resubscribe after a backoff (rate limits, restarts, auth-required) */
    s->resub_backoff_ms = s->resub_backoff_ms ? s->resub_backoff_ms * 2 : A.reconnect_min_ms;
    if (s->resub_backoff_ms > A.reconnect_max_ms) s->resub_backoff_ms = A.reconnect_max_ms;
    s->resub_at_ms = mono_ms() + s->resub_backoff_ms;
    persist_status(s, false, reason);
}

/* Elements of a top-level JSON array message. */
static void on_text(sess_t *s, const char *m, size_t n) {
    jstr_t el[4]; int k = 0;
    size_t i = 0;
    while (i < n && (m[i] == ' ' || m[i] == '\n' || m[i] == '\r' || m[i] == '\t')) i++;
    if (i >= n || m[i] != '[') return;
    i++;
    while (k < 4 && i < n) {
        while (i < n && (m[i] == ' ' || m[i] == '\n' || m[i] == '\r' || m[i] == '\t' || m[i] == ',')) i++;
        if (i >= n || m[i] == ']') break;
        size_t vl = jl_value_len(m + i, n - i);
        if (!vl) return;
        el[k++] = jl_str_n(m + i, vl);
        i += vl;
    }
    if (k < 1) return;
    if (jl_tok_eq(el[0], "EVENT") && k >= 3 && el[2].len && el[2].buf[0] == '{') on_upstream_event(s, el[1], el[2].buf, el[2].len);
    else if (jl_tok_eq(el[0], "EOSE") && k >= 2) on_eose(s, el[1]);
    else if (jl_tok_eq(el[0], "CLOSED") && k >= 2) on_closed(s, el[1], k >= 3 ? el[2] : jl_str_n(NULL, 0));
    else if (s->r_open && k >= 3 && jl_tok_eq(el[1], SUB_REPAIR)) {
        if (jl_tok_eq(el[0], "NEG-MSG")) r_on_msg(s, el[2]);
        else if (jl_tok_eq(el[0], "NEG-ERR")) { s->r_open = false; r_end(s, false, mono_ms()); }   /* no NEG-CLOSE after NEG-ERR */
    }
    /* NOTICE / AUTH / OK / COUNT: nothing to do */
}

/* ------------------------------------------------------------ frames --- */
static bool frames_feed(sess_t *s) {
    size_t off = 0;
    size_t maxmsg = ng_lim()->max_message_length;
    while (off < s->rlen) {
        ws_frame_t f;
        ng_status_t r = ws_parse_header(s->rbuf + off, s->rlen - off, &f);
        if (r == NG_E_AGAIN) break;
        if (r != NG_OK || f.len > maxmsg) return false;
        if (s->rlen - off - f.header_len < f.len) break;
        unsigned char *p = s->rbuf + off + f.header_len;
        size_t pl = (size_t) f.len;
        if (f.masked) ws_unmask(p, pl, f.mask);
        off += f.header_len + pl;
        switch (f.opcode) {
        case WS_OP_PING: ws_send(s, WS_OP_PONG, (const char *) p, pl); break;
        case WS_OP_PONG: break;
        case WS_OP_CLOSE: return false;
        case WS_OP_TEXT: case WS_OP_BIN: case WS_OP_CONT:
            if (f.opcode != WS_OP_CONT) s->mlen = 0, s->in_msg = true;
            else if (!s->in_msg) return false;
            if (f.fin && s->mlen == 0) { on_text(s, (const char *) p, pl); s->in_msg = false; break; }
            if (s->mlen + pl > maxmsg) return false;
            if (s->mlen + pl > s->mcap) {
                size_t nc = s->mcap ? s->mcap : 65536;
                while (nc < s->mlen + pl) nc *= 2;
                unsigned char *nb = (unsigned char *) realloc(s->msg, nc);
                if (!nb) return false;
                s->msg = nb; s->mcap = nc;
            }
            memcpy(s->msg + s->mlen, p, pl); s->mlen += pl;
            if (f.fin) { on_text(s, (const char *) s->msg, s->mlen); s->mlen = 0; s->in_msg = false; }
            break;
        default: return false;
        }
        if (!s->s) return true;                  /* closed while handling */
    }
    memmove(s->rbuf, s->rbuf + off, s->rlen - off);
    s->rlen -= off;
    return true;
}

static bool rbuf_append(sess_t *s, const char *d, size_t n) {
    if (s->rlen + n > s->rcap) {
        size_t nc = s->rcap ? s->rcap : 65536;
        while (nc < s->rlen + n) nc *= 2;
        unsigned char *nb = (unsigned char *) realloc(s->rbuf, nc);
        if (!nb) return false;
        s->rbuf = nb; s->rcap = nc;
    }
    memcpy(s->rbuf + s->rlen, d, n);
    s->rlen += n;
    return true;
}

/* Returns false on a bad handshake. */
static bool handshake_feed(sess_t *s) {
    const char *b = (const char *) s->rbuf;
    const char *end = NULL;
    for (size_t i = 3; i < s->rlen; i++) if (!memcmp(b + i - 3, "\r\n\r\n", 4)) { end = b + i + 1; break; }
    if (!end) return s->rlen < HS_MAX;
    size_t hl = (size_t) (end - b);
    if (hl < 12 || memcmp(b, "HTTP/1.1 101", 12) != 0) return false;
    char want[29];
    ws_accept_key(s->key, strlen(s->key), want);
    bool ok = false;
    for (const char *l = b; l < end; ) {
        const char *e = memchr(l, '\n', (size_t) (end - l));
        if (!e) break;
        static const char h[] = "sec-websocket-accept:";
        if ((size_t) (e - l) > sizeof(h) - 1) {
            bool match = true;
            for (size_t i = 0; i < sizeof(h) - 1; i++)
                if ((l[i] | 0x20) != h[i] && !(h[i] == ':' && l[i] == ':') && !(h[i] == '-' && l[i] == '-')) { match = false; break; }
            if (match) {
                const char *v = l + sizeof(h) - 1;
                while (*v == ' ') v++;
                ok = !strncmp(v, want, 28);
            }
        }
        l = e + 1;
    }
    if (!ok) return false;
    memmove(s->rbuf, s->rbuf + hl, s->rlen - hl);
    s->rlen -= hl;
    s->state = S_OPEN;
    ng_atomic_fetch_add(&n_open, 1);
    s->backoff_ms = 0;
    s->fails = 0;
    s->vc = vc_open((int) (s - sess));
    if (!s->vc) return false;
    ng_atomic_store(&s->refused, false);
    ng_atomic_fetch_add(&st_connects, 1);
    persist_status(s, true, NULL);
    fprintf(stderr, "acquire: connected to %s\n", s->url);
    start_streams(s);
    return frames_feed(s);
}

/* ------------------------------------------------------ socket events --- */
/* Loopback, private, link-local, CGNAT, unspecified, multicast (v4, v6,
 * v4-mapped), or an address we could not read. */
static bool addr_local(const unsigned char *a, int il) {
    static const unsigned char v4m[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    if (il == 16 && !memcmp(a, v4m, 12)) { a += 12; il = 4; }
    if (il == 16) {
        static const unsigned char z[15] = { 0 };
        return !memcmp(a, z, 15) || (a[0] & 0xfe) == 0xfc || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) || a[0] == 0xff;
    }
    if (il != 4) return true;
    return a[0] == 0 || a[0] == 10 || a[0] == 127 || (a[0] == 169 && a[1] == 254) || (a[0] == 172 && (a[1] & 0xf0) == 16) ||
           (a[0] == 192 && a[1] == 168) || (a[0] == 100 && (a[1] & 0xc0) == 64) || a[0] >= 224;
}

static sess_t *S(struct us_socket_t *so) { return &sess[*(int *) us_socket_ext(0, so)]; }

static void schedule_reconnect(sess_t *s, const char *why) {
    s->backoff_ms = s->backoff_ms ? s->backoff_ms * 2 : A.reconnect_min_ms;
    if (s->backoff_ms > A.reconnect_max_ms) s->backoff_ms = A.reconnect_max_ms;
    s->next_connect_ms = mono_ms() + s->backoff_ms;
    if (why) persist_status(s, false, why);
}

static void sess_reset(sess_t *s) {
    vc_close_ours(s);
    if (s->tl) {
        if (s->tl_busy) s->tl_drop = true;      /* tls_pump frees it when it unwinds */
        else { aq_tls_free(s->tl); s->tl = NULL; }
    }
    s->tl_dead = false;
    if (s->state == S_OPEN) ng_atomic_fetch_sub(&n_open, 1);
    s->f_open = false;
    if (s->r_open || s->r_st.items) { s->r_open = false; neg_storage_free(&s->r_st); }
    s->s = NULL; s->state = S_IDLE;
    s->rlen = s->mlen = s->olen = 0; s->in_msg = false;
    s->paused = s->paused_rate = false;
    s->live_open = s->bf_open = s->bf_pending = false;
    s->t_open = s->t_eose = 0; s->t_nsubs = 0;
}

static struct us_socket_t *on_open(struct us_socket_t *so, int is_client, char *ip, int ipl) {
    (void) is_client; (void) ip; (void) ipl;
    sess_t *s = S(so);
    s->s = so; s->state = S_HANDSHAKE;
    if (s->dyn && !A.hinted_private) {           /* a hinted name must not lead to a local service */
        char ra[16]; int rl = (int) sizeof ra;
        us_socket_remote_address(0, so, ra, &rl);
        if (addr_local((const unsigned char *) ra, rl)) {
            fprintf(stderr, "acquire: hinted relay %s resolves to a local / private address: refused\n", s->url);
            s->fails = HINT_MAX_FAILURES;
            return us_socket_close(0, so, 0, NULL);
        }
    }
    if (s->tls && !(s->tl = aq_tls_new(s->host, s->ip_lit))) return us_socket_close(0, so, 0, NULL);
    uint8_t rnd[32]; char seed[64];
    snprintf(seed, sizeof(seed), "%lld/%p/%d", mono_ms(), (void *) s, (int) wall_s());
    sha256((const uint8_t *) seed, strlen(seed), rnd);
    ws_base64(rnd, 16, s->key);
    char req[1024], port[8] = "";
    if (s->port != (s->tls ? 443 : 80)) snprintf(port, sizeof port, ":%d", s->port);
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: %s%s%s%s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nUser-Agent: nostrogotho-acquire\r\n\r\n",
                     s->path, s->v6 ? "[" : "", s->host, s->v6 ? "]" : "", port, s->key);
    if (n > 0 && (size_t) n < sizeof(req)) out_append(s, req, (size_t) n);
    out_flush(s);
    s->last_rx_ms = mono_ms();
    us_socket_timeout(0, so, 30);
    return so;
}

/* Plaintext from the upstream (the socket for ws://, the TLS engine for wss://). */
static bool plain_in(sess_t *s, const char *data, size_t len) {
    if (!rbuf_append(s, data, len)) return false;
    return s->state == S_HANDSHAKE ? handshake_feed(s) : frames_feed(s);
}

/* wss: move bytes through the engine until nothing progresses. in: the
 * ciphertext just read (what the engine cannot take now waits in its
 * backlog); obuf: plaintext to send. Records go straight to the socket;
 * when the kernel buffer is full uSockets polls for writable and
 * on_writable pumps again. false: the engine closed or failed, or the
 * plaintext was bad (the caller closes the socket). Not reentrant: a
 * ws_send from inside plain_in only appends to obuf (out_flush sees
 * tl_busy) and this loop sends it. */
static bool tls_pump(sess_t *s, const unsigned char *in, size_t inl) {
    aq_tls_t *t = s->tl;
    aq_tls_backlog_t *bk = aq_tls_backlog(t);
    bool ok = true;
    s->tl_busy = true;
    for (;;) {
        if (!s->s || s->tl_drop) { ok = false; break; }    /* closed from a callback */
        unsigned st = aq_tls_state(t);
        if (st & AQ_TLS_CLOSED) {
            int e = aq_tls_error(t);
            fprintf(stderr, "acquire: TLS %s %s: %s (%d)\n", s->state == S_OPEN ? "closed by" : "handshake with",
                    s->url, aq_tls_error_str(e), e);
            ok = false;
            break;
        }
        size_t n;
        unsigned char *b;
        if (st & AQ_TLS_SENDREC) {
            b = aq_tls_sendrec_buf(t, &n);
            int w = us_socket_write(0, s->s, (const char *) b, n > INT_MAX ? INT_MAX : (int) n, 0);
            if (w > 0) { aq_tls_sendrec_ack(t, (size_t) w); continue; }
        }
        if (st & AQ_TLS_RECVAPP) {
            b = aq_tls_recvapp_buf(t, &n);
            bool pok = plain_in(s, (const char *) b, n);
            if (!s->s || s->tl_drop) { ok = false; break; }
            aq_tls_recvapp_ack(t, n);
            if (!pok) { ok = false; break; }
            continue;
        }
        if ((st & AQ_TLS_SENDAPP) && s->olen) {
            b = aq_tls_sendapp_buf(t, &n);
            size_t m = n < s->olen ? n : s->olen;
            memcpy(b, s->obuf, m);
            aq_tls_sendapp_ack(t, m);
            memmove(s->obuf, s->obuf + m, s->olen - m);
            s->olen -= m;
            if (!s->olen) aq_tls_flush(t);
            continue;
        }
        if (st & AQ_TLS_RECVREC) {
            const unsigned char *src = bk->len ? bk->buf : in;
            size_t avail = bk->len ? bk->len : inl;
            if (avail) {
                b = aq_tls_recvrec_buf(t, &n);
                size_t m = n < avail ? n : avail;
                memcpy(b, src, m);
                aq_tls_recvrec_ack(t, m);
                if (bk->len) { memmove(bk->buf, bk->buf + m, bk->len - m); bk->len -= m; }
                else { in += m; inl -= m; }
                continue;
            }
        }
        break;
    }
    if (ok && inl) {                             /* the engine waits for a record write first */
        if (bk->len + inl > bk->cap) {
            size_t nc = bk->cap ? bk->cap : 16384;
            while (nc < bk->len + inl) nc *= 2;
            unsigned char *nb = (unsigned char *) realloc(bk->buf, nc);
            if (!nb) ok = false;
            else { bk->buf = nb; bk->cap = nc; }
        }
        if (ok) { memcpy(bk->buf + bk->len, in, inl); bk->len += inl; }
    } else if (ok && !bk->len && bk->cap > 65536) {
        free(bk->buf); bk->buf = NULL; bk->cap = 0;
    }
    s->tl_busy = false;
    if (s->tl_drop) { aq_tls_free(t); s->tl = NULL; s->tl_drop = false; ok = false; }
    return ok;
}

static struct us_socket_t *on_data(struct us_socket_t *so, char *data, int len) {
    sess_t *s = S(so);
    if (len <= 0) return so;
    s->last_rx_ms = mono_ms();
    us_socket_timeout(0, so, SOCK_TIMEOUT_S);
    s->sec_bytes += (size_t) len;
    bool ok = s->tl ? tls_pump(s, (const unsigned char *) data, (size_t) len) : plain_in(s, data, (size_t) len);
    if (!ok && s->s) return us_socket_close(0, so, 0, NULL);
    if (s->s && A.max_bytes_per_sec && s->sec_bytes >= A.max_bytes_per_sec && !s->paused_rate) {
        s->paused_rate = true;                  /* rate budget: resume next second */
        struct us_poll_t *p = (struct us_poll_t *) so;
        us_poll_change(p, loop, us_poll_events(p) & AQ_WRITABLE);
    }
    return so;
}

static struct us_socket_t *on_writable(struct us_socket_t *so) {
    sess_t *s = S(so);
    if (s->tl && !s->tl_busy) return tls_pump(s, NULL, 0) || !s->s ? so : us_socket_close(0, so, 0, NULL);
    out_flush(s);
    return so;
}

static struct us_socket_t *on_close(struct us_socket_t *so, int code, void *reason) {
    (void) code; (void) reason;
    sess_t *s = S(so);
    bool was_open = s->state == S_OPEN;
    sess_reset(s);
    if (was_open) { ng_atomic_fetch_add(&st_disconnects, 1); fprintf(stderr, "acquire: disconnected from %s\n", s->url); }
    else s->fails++;
    if (!ng_atomic_load(&stopping) && !s->retired) schedule_reconnect(s, was_open ? "disconnected" : "connect/handshake failed");
    return so;
}

static struct us_socket_t *on_end(struct us_socket_t *so) { return us_socket_close(0, so, 0, NULL); }
static struct us_socket_t *on_timeout(struct us_socket_t *so) { return us_socket_close(0, so, 0, NULL); }
static struct us_socket_t *on_connect_error(struct us_socket_t *so, int code) {
    (void) code;
    sess_t *s = S(so);
    sess_reset(s);
    s->fails++;
    if (!ng_atomic_load(&stopping)) schedule_reconnect(s, "connect failed");
    return so;
}

static void sess_connect(sess_t *s) {
    s->state = S_CONNECTING;
    struct us_socket_t *so = us_socket_context_connect(0, ctx, s->host, s->port, NULL, 0, sizeof(int));
    if (!so) { s->state = S_IDLE; schedule_reconnect(s, "connect failed"); return; }
    *(int *) us_socket_ext(0, so) = (int) (s - sess);
}

/* -------------------------------------------------------------- tick ---- */
static void resume_reads(sess_t *s) {
    struct us_poll_t *p = (struct us_poll_t *) s->s;
    us_poll_change(p, loop, us_poll_events(p) | AQ_READABLE);
}

static void tick_sess(sess_t *s, long long now) {
    if (s->retired) return;
    if (s->tl_dead && s->s) { us_socket_close(0, s->s, 0, NULL); return; }   /* a TLS send failed (out_flush) */
    if (s->state == S_IDLE && s->dyn && s->fails >= HINT_MAX_FAILURES) { retire(s, "unreachable"); return; }
    if (s->state == S_IDLE) {
        if (now >= s->next_connect_ms) sess_connect(s);
        return;
    }
    if (s->state != S_OPEN || !s->vc) return;
    int infl = ng_atomic_load(&s->vc->inflight);
    if (now - s->sec_start_ms >= 1000) {
        s->sec_start_ms = now; s->sec_bytes = 0;
        if (s->paused_rate) { s->paused_rate = false; if (!s->paused) resume_reads(s); }
    }
    if (s->paused && infl <= A.queue_max / 2) { s->paused = false; if (!s->paused_rate) resume_reads(s); }
    if (now - s->last_ping_ms >= PING_MS) { s->last_ping_ms = now; ws_send(s, WS_OP_PING, "", 0); }
    if (ng_atomic_exchange(&s->refused, false)) {
        /* something was not stored: replay both streams from the durable cursors */
        if (s->live_open) send_close(s, SUB_LIVE);
        if (s->bf_open) send_close(s, SUB_BACK);
        for (int k = 0; k < s->t_nsubs; k++) if (s->t_open & (1u << k)) {
            char sub[8]; snprintf(sub, sizeof sub, SUB_TGT "%d", k); send_close(s, sub);
        }
        s->bf_pending = false;
        start_streams(s);
        return;
    }
    if (targeted_on) take_targeted(s);
    if (s->r_open && now - s->r_sent_ms >= R_TIMEOUT_MS) r_end(s, false, now);   /* no NIP-77 there, or stalled */
    if (A.repair_secs > 0 && fetch_on && A.firehose && !s->dyn && s->live_eose && !s->r_open && now >= s->r_next_ms) {
        if (!s->r_next_ms) s->r_next_ms = now + (long long) A.repair_secs * 1000;   /* first run one period after the live EOSE */
        else r_start(s, now);
    }
    if (now >= s->resub_at_ms) {
        if (!s->live_open && A.firehose && !s->dyn) start_live(s);
        start_backfill_page(s);                  /* no-op unless a window waits */
        for (int k = 0; k < s->t_nsubs; k++)
            if (!(s->t_open & (1u << k))) send_targeted(s, k, targeted_since(s));
    }
    /* targeted: every chunk past its EOSE, nothing outstanding or refused
     * (own timer: a list change must not use up the live stream's turn) */
    unsigned all = s->t_nsubs ? (s->t_nsubs >= 32 ? ~0u : (1u << s->t_nsubs) - 1) : 0;
    if (infl == 0 && all && (s->t_eose & all) == all && (s->t_open & all) == all &&
        now - s->t_persist_ms >= PERSIST_MS && wall_s() > s->tcur.since) {
        s->t_persist_ms = now;
        memcpy(s->tcur.fingerprint, s->t_fp, 32);
        s->tcur.since = wall_s();
        s->tcur.last_eose_at = s->tcur.last_success_at = wall_s();
        s->have_t = true;
        persist_cursor(s, "targeted", &s->tcur);
    }
    if (infl != 0 || now - s->last_persist_ms < PERSIST_MS) return;
    s->last_persist_ms = now;
    /* After the live EOSE (with a complete first page, else the backfill
     * covers the rest) everything the upstream had up to the REQ is here,
     * and since then it streamed live: with no answer outstanding and
     * nothing refused, the stream is covered up to now. */
    long long covered = s->live_eose && !(s->live_hist_n >= A.backfill_limit && s->bf.reconcile_state == BF_ACTIVE)
                      ? wall_s() : s->live_sent_max;
    if (s->live_eose && s->live_sent_max > covered) covered = s->live_sent_max;
    if (s->live_eose && covered > s->live.since) {
        memcpy(s->live.fingerprint, filter_fp, 32);
        s->live.since = covered;
        s->live.last_eose_at = wall_s(); s->live.last_success_at = wall_s();
        s->live.error[0] = '\0';
        s->have_live = true;
        persist_cursor(s, "live", &s->live);
    }
    if (s->bf_pending) {
        s->bf_pending = false;
        s->bf.until = s->bf_next_until;
        s->bf.reconcile_state = s->bf_pending_state;
        s->bf.last_eose_at = wall_s();
        persist_cursor(s, "backfill", &s->bf);
        if (s->bf.reconcile_state == BF_DONE) fprintf(stderr, "acquire: %s backfill complete\n", s->url);
        start_backfill_page(s);
    }
}

static void on_tick(struct us_timer_t *t) {
    (void) t;
    if (ng_atomic_load(&stopping)) {
        if (!stopped_sockets) {
            stopped_sockets = true;
            for (int i = 0; i < n_sess; i++) {
                if (sess[i].s) us_socket_close(0, sess[i].s, 0, NULL);
                else sess_reset(&sess[i]);
            }
            us_timer_close(timer); timer = NULL;
        }
        return;
    }
    long long now = mono_ms();
    if (targeted_on && now >= next_interest_ms) {
        next_interest_ms = now + (long long) A.interest_refresh_secs * 1000;
        pthread_mutex_lock(&int_mu);
        bool post = !int_pending;
        if (post) int_pending = true;
        pthread_mutex_unlock(&int_mu);
        if (post && !ngb_writer_meta(int_run, NULL)) {
            pthread_mutex_lock(&int_mu); int_pending = false; pthread_mutex_unlock(&int_mu);
        }
    }
    if (A.hinted_relays > 0) take_hints(now);
    if (fetch_on) take_fetch(now);
    for (int i = 0; i < n_sess; i++) tick_sess(&sess[i], now);
}

static void on_wakeup(struct us_loop_t *l) { (void) l; }
static void on_pre(struct us_loop_t *l) { (void) l; }
static void on_post(struct us_loop_t *l) { (void) l; }

static void *acq_thread(void *arg) {
    (void) arg;
#ifdef __linux__
    pthread_setname_np(pthread_self(), "ng-acquire");
#endif
    us_loop_run(loop);
    if (reader_open) { storage_context_t *st = relay_core_storage(); if (st && st->thread_close) st->thread_close(); reader_open = false; }
    return NULL;
}

/* ------------------------------------------------------------ public --- */
static bool parse_url(sess_t *s) {
    const char *u = s->url;
    s->tls = strncmp(u, "wss://", 6) == 0;
    if (!s->tls && strncmp(u, "ws://", 5) != 0) return false;
    const char *h = u + (s->tls ? 6 : 5), *slash = strchr(h, '/');
    size_t hl = slash ? (size_t) (slash - h) : strlen(h);
    snprintf(s->path, sizeof(s->path), "%s", slash ? slash : "/");
    const char *colon;
    size_t nl;
    s->v6 = h[0] == '[';
    if (s->v6) {                                 /* ws://[2001:db8::1]:7447/ */
        const char *rb = memchr(h, ']', hl);
        if (!rb || rb == h + 1) return false;
        nl = (size_t) (rb - h - 1);
        if (nl >= sizeof(s->host)) return false;
        for (size_t i = 0; i < nl; i++) {
            char c = h[1 + i];
            if (!(c == ':' || c == '.' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
                return false;                    /* no zone ids (%eth0) */
        }
        memcpy(s->host, h + 1, nl); s->host[nl] = '\0';
        size_t rest = hl - nl - 2;               /* after ']' */
        colon = rest ? rb + 1 : NULL;
        if (colon && *colon != ':') return false;
        nl += 2;                                 /* bracketed length, for the port math below */
    } else {
        colon = memchr(h, ':', hl);
        nl = colon ? (size_t) (colon - h) : hl;
        if (!nl || nl >= sizeof(s->host)) return false;
        memcpy(s->host, h, nl); s->host[nl] = '\0';
    }
    s->ip_lit = s->v6 || strspn(s->host, "0123456789.") == strlen(s->host);
    s->port = s->tls ? 443 : 80;
    if (colon) {
        char pb[8] = ""; size_t pl = hl - nl - 1;
        if (!pl || pl >= sizeof(pb)) return false;
        memcpy(pb, colon + 1, pl);
        char *e; long p = strtol(pb, &e, 10);
        if (*e || p < 1 || p > 65535) return false;
        s->port = (int) p;
    }
    return true;
}

bool acquire_prepare(const ng_acquire_t *cfg) {
    A = *cfg;
    if (!A.enabled) return true;
    storage_context_t *st = relay_core_storage();
    if (!st || !st->relay_source_ensure || !st->begin_batch) return false;
    /* filter: an object without since/until/limit (this module sets them) */
    const char *f = A.filter;
    while (*f == ' ') f++;
    size_t fl = strlen(f);
    while (fl && f[fl - 1] == ' ') fl--;
    if (fl) {
        if (f[0] != '{' || f[fl - 1] != '}' || jl_value_len(f, fl) != fl) {
            fprintf(stderr, "acquire_filter: not a JSON object\n"); return false;
        }
        jstr_t obj = jl_str_n(f, fl), k, v;
        for (size_t o = 0; (o = jl_next(obj, o, &k, &v)) != 0; )
            if (jl_tok_eq(k, "since") || jl_tok_eq(k, "until") || jl_tok_eq(k, "limit")) {
                fprintf(stderr, "acquire_filter: since/until/limit are set by the acquirer\n"); return false;
            }
        size_t bl = fl - 2;
        while (bl && (f[1] == ' ')) { f++; bl--; }
        if (bl >= sizeof(filter_body)) return false;
        memcpy(filter_body, f + 1, bl); filter_body[bl] = '\0';
        while (bl && filter_body[bl - 1] == ' ') filter_body[--bl] = '\0';
    }
    sha256((const uint8_t *) filter_body, strlen(filter_body), filter_fp);
    int n = 0;
    (void) ng_acquire_check(&A, &n);
    start_s = wall_s();
    if (!st->begin_batch()) return false;
    for (int i = 0; i < n && i < NG_ACQ_MAX_RELAYS; i++) {
        sess_t *s = &sess[n_sess];
        memset(s, 0, sizeof(*s));
        char raw[256];
        if (!ng_acquire_relay(&A, i, raw, sizeof raw) || !storage_relay_url_canon(raw, s->url, sizeof s->url) ||
            !parse_url(s)) {
            fprintf(stderr, "acquire_relays: '%s' is not a valid ws:// or wss:// relay URL\n", raw);
            if (st->rollback_batch) st->rollback_batch();
            return false;
        }
        if (s->tls && s->ip_lit && !A.tls_insecure) {
            fprintf(stderr, "acquire_relays: '%s': a wss:// IP address cannot be verified (certificates are checked "
                            "against DNS names); use the relay's host name\n", raw);
            if (st->rollback_batch) st->rollback_batch();
            return false;
        }
        if (st->relay_source_ensure(s->url, wall_s(), &s->relay_id) != NG_OK) {
            if (st->rollback_batch) st->rollback_batch();
            return false;
        }
        /* a cursor from a different filter does not apply */
        if (st->cursor_get(s->relay_id, "live", &s->live) == NG_OK && !memcmp(s->live.fingerprint, filter_fp, 32)) s->have_live = true;
        else memset(&s->live, 0, sizeof(s->live));
        if (st->cursor_get(s->relay_id, "backfill", &s->bf) != NG_OK || memcmp(s->bf.fingerprint, filter_fp, 32) != 0)
            memset(&s->bf, 0, sizeof(s->bf));
        s->have_t = st->cursor_get(s->relay_id, "targeted", &s->tcur) == NG_OK;
        if (!s->have_t) memset(&s->tcur, 0, sizeof(s->tcur));
        n_sess++;
    }
    if (!st->commit_batch()) return false;
    n_static = n_sess;
    /* targeted REQs: what the sub budget leaves after live (1) and backfill (1) */
    if (!A.firehose) A.backfill_jobs = 0;
    t_max_subs = A.max_subs_per_relay - (A.firehose ? 1 + (A.backfill_jobs > 0 && A.max_subs_per_relay >= 2 ? 1 : 0) : 0);
    targeted_on = A.interest[0] != '\0';
    if (targeted_on && strstr(filter_body, "\"authors\"")) {
        fprintf(stderr, "acquire: acquire_filter names authors: targeted subscriptions off\n");
        targeted_on = false;
    }
    /* the on-demand fetch REQ takes one, leaving targeted at least one */
    fetch_on = A.fetch_misses && t_max_subs >= (targeted_on ? 2 : 1);
    if (fetch_on) t_max_subs--;
    else if (A.fetch_misses)
        fprintf(stderr, "acquire: acquire_max_subs_per_relay leaves no REQ for on-demand fetches: off\n");
    if (t_max_subs > T_MAX_SUBS) t_max_subs = T_MAX_SUBS;
    if (targeted_on && t_max_subs <= 0)
        fprintf(stderr, "acquire: acquire_max_subs_per_relay leaves no REQ for targeted subscriptions\n");
    if (A.hinted_relays > 0 && !targeted_on) {
        fprintf(stderr, "acquire: acquire_hinted_relays needs acquire_interest (targeted subscriptions): off\n");
        A.hinted_relays = 0;
    }
    bool any_tls = A.hinted_relays > 0;
    for (int i = 0; i < n_sess; i++) any_tls |= sess[i].tls;
    if (any_tls) {
        if (!aq_tls_init(A.tls_ca_file, A.tls_insecure != 0)) return false;
        fprintf(stderr, "acquire: TLS (BearSSL) %zu bytes per wss:// connection (+%zu during its handshake)\n", aq_tls_conn_bytes(), aq_tls_handshake_bytes());
    }
    fprintf(stderr, "acquire: %d upstream relay(s), filter {%s}%s\n", n_sess, filter_body,
            targeted_on ? ", targeted by author interest" : "");
    return true;
}

bool acquire_start(void) {
    if (!A.enabled || n_sess == 0) return true;
    loop = us_create_loop(NULL, on_wakeup, on_pre, on_post, 0);
    if (!loop) return false;
    struct us_socket_context_options_t o; memset(&o, 0, sizeof(o));
    ctx = us_create_socket_context(0, loop, 0, o);
    if (!ctx) return false;
    us_socket_context_on_open(0, ctx, on_open);
    us_socket_context_on_data(0, ctx, on_data);
    us_socket_context_on_writable(0, ctx, on_writable);
    us_socket_context_on_close(0, ctx, on_close);
    us_socket_context_on_end(0, ctx, on_end);
    us_socket_context_on_timeout(0, ctx, on_timeout);
    us_socket_context_on_connect_error(0, ctx, on_connect_error);
    timer = us_create_timer(loop, 0, 0);
    us_timer_set(timer, on_tick, TICK_MS, TICK_MS);
    long long now = mono_ms();
    for (int i = 0; i < n_sess; i++) { sess[i].next_connect_ms = now; sess[i].sec_start_ms = now; }
    started = pthread_create(&th, NULL, acq_thread, NULL) == 0;
    return started;
}

void acquire_stop(void) {
    if (!started) return;
    ng_atomic_store(&stopping, true);
    us_wakeup_loop(loop);
    pthread_join(th, NULL);
    started = false;
    us_socket_context_free(0, ctx); ctx = NULL;
    us_loop_free(loop); loop = NULL;
    pthread_mutex_lock(&int_mu);
    int_closed = true;                           /* an int_run still queued frees its own lists */
    for (int k = 0; k < n_hints; k++) free(hints[k].list);
    n_hints = 0;
    for (int i = 0; i < n_sess; i++) {
        free(sess[i].rbuf); free(sess[i].msg); free(sess[i].obuf);
        sess[i].rbuf = sess[i].msg = NULL; sess[i].obuf = NULL;
        free(sess[i].t_list); free(sess[i].t_new); sess[i].t_list = sess[i].t_new = NULL;
    }
    pthread_mutex_unlock(&int_mu);
    aq_tls_cleanup();
    acquire_stats_t a; acquire_stats(&a);
    fprintf(stderr, "acquire: events=%llu accepted=%llu duplicate=%llu rejected=%llu refused=%llu "
            "connects=%llu disconnects=%llu eose=%llu closed=%llu read_paused=%llu targeted_reqs=%llu "
            "targeted_dropped=%llu fetch_asked=%llu fetch_reqs=%llu fetch_events=%llu fetch_timeouts=%llu\n",
            a.events, a.accepted, a.duplicate, a.rejected, a.refused, a.connects,
            a.disconnects, a.eose, a.closed, a.paused, a.targeted_reqs, a.targeted_dropped,
            a.fetch_asked, a.fetch_reqs, a.fetch_events, a.fetch_timeouts);
}
