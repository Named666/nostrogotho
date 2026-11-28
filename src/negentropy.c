/* negentropy - see negentropy.h. Port of hoytech/negentropy cpp/negentropy.h
 * (Negentropy::reconcileAux / splitRange / encoding) and storage/Vector.h,
 * (C) 2023 Doug Hoyte, MIT license. */
#include "negentropy.h"

#include <stdlib.h>
#include <string.h>

#include "crypto.h"

#define NEG_MAX_U64 UINT64_MAX

typedef struct { uint64_t ts; uint8_t id[NEG_ID_SIZE]; size_t idlen; } neg_bound_t;
typedef struct { const uint8_t *p; size_t n; bool bad; } neg_rd_t;

/* ------------------------------------------------------------ storage -- */
void neg_storage_init(neg_storage_t *s) { memset(s, 0, sizeof *s); }
void neg_storage_free(neg_storage_t *s) { free(s->items); memset(s, 0, sizeof *s); }

bool neg_storage_reserve(neg_storage_t *s, size_t n) {
    if (n <= s->cap) return true;
    if (n > SIZE_MAX / sizeof(neg_item_t)) return false;
    neg_item_t *v = (neg_item_t *) realloc(s->items, n * sizeof *v);
    if (!v) return false;
    s->items = v; s->cap = n;
    return true;
}

bool neg_storage_add(neg_storage_t *s, uint64_t ts, const uint8_t id[NEG_ID_SIZE]) {
    if (s->sealed) return false;
    if (s->n == s->cap && !neg_storage_reserve(s, s->cap ? s->cap * 2 : 64)) return false;
    s->items[s->n].ts = ts;
    memcpy(s->items[s->n].id, id, NEG_ID_SIZE);
    s->n++;
    return true;
}

static int item_cmp(const neg_item_t *a, const neg_item_t *b) {
    if (a->ts != b->ts) return a->ts < b->ts ? -1 : 1;
    return memcmp(a->id, b->id, NEG_ID_SIZE);
}
static int item_qcmp(const void *a, const void *b) { return item_cmp((const neg_item_t *) a, (const neg_item_t *) b); }

void neg_storage_seal(neg_storage_t *s) {
    if (s->sealed) return;
    if (s->n > 1) {
        qsort(s->items, s->n, sizeof *s->items, item_qcmp);
        size_t w = 1;
        for (size_t r = 1; r < s->n; r++)
            if (item_cmp(&s->items[r], &s->items[w - 1]) != 0) s->items[w++] = s->items[r];
        s->n = w;
    }
    s->sealed = true;
}

/* first index in [lo, hi) whose item is >= bound (zero-padded id) */
static size_t lower_bound(const neg_storage_t *s, size_t lo, size_t hi, const neg_bound_t *b) {
    neg_item_t key;
    key.ts = b->ts;
    memset(key.id, 0, NEG_ID_SIZE);
    memcpy(key.id, b->id, b->idlen);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (item_cmp(&s->items[mid], &key) < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* -------------------------------------------------------------- bytes -- */
void neg_buf_free(neg_buf_t *b) { free(b->p); memset(b, 0, sizeof *b); }
void neg_ids_free(neg_ids_t *ids) { free(ids->v); memset(ids, 0, sizeof *ids); }

static void buf_put(neg_buf_t *b, const void *p, size_t n) {
    if (b->oom || !n) return;
    if (b->len + n > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->len + n) {
            if (c > SIZE_MAX / 2) { b->oom = true; return; }
            c *= 2;
        }
        uint8_t *q = (uint8_t *) realloc(b->p, c);
        if (!q) { b->oom = true; return; }
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->len, p, n);
    b->len += n;
}
static void buf_byte(neg_buf_t *b, uint8_t v) { buf_put(b, &v, 1); }

static void put_varint(neg_buf_t *b, uint64_t n) {
    uint8_t t[10];
    size_t k = sizeof t;
    do { t[--k] = (uint8_t) (n & 0x7F); n >>= 7; } while (n);
    for (size_t i = k; i < sizeof t - 1; i++) t[i] |= 0x80;
    buf_put(b, t + k, sizeof t - k);
}

static uint8_t rd_byte(neg_rd_t *r) {
    if (r->bad || r->n < 1) { r->bad = true; return 0; }
    uint8_t v = r->p[0];
    r->p++; r->n--;
    return v;
}
static const uint8_t *rd_bytes(neg_rd_t *r, size_t n) {
    if (r->bad || r->n < n) { r->bad = true; return NULL; }
    const uint8_t *p = r->p;
    r->p += n; r->n -= n;
    return p;
}
static uint64_t rd_varint(neg_rd_t *r) {
    uint64_t v = 0;
    for (int i = 0; ; i++) {
        if (r->bad || r->n == 0 || i >= 10) { r->bad = true; return 0; }
        uint8_t c = r->p[0];
        r->p++; r->n--;
        v = (v << 7) | (uint64_t) (c & 0x7F);
        if (!(c & 0x80)) return v;
    }
}

/* -------------------------------------------------------- fingerprint -- */
static void fingerprint(const neg_storage_t *s, size_t lo, size_t hi, uint8_t out[NEG_FP_SIZE]) {
    uint8_t acc[NEG_ID_SIZE + 10];
    memset(acc, 0, NEG_ID_SIZE);
    for (size_t i = lo; i < hi; i++) {               /* 256-bit little-endian sum */
        const uint8_t *id = s->items[i].id;
        unsigned carry = 0;
        for (size_t k = 0; k < NEG_ID_SIZE; k++) {
            unsigned v = (unsigned) acc[k] + id[k] + carry;
            acc[k] = (uint8_t) v;
            carry = v >> 8;
        }
    }
    neg_buf_t vb = { 0 };
    uint8_t vs[10];
    vb.p = vs; vb.cap = sizeof vs;                   /* fits: never reallocates */
    put_varint(&vb, (uint64_t) (hi - lo));
    memcpy(acc + NEG_ID_SIZE, vs, vb.len);
    uint8_t h[32];
    sha256(acc, NEG_ID_SIZE + vb.len, h);
    memcpy(out, h, NEG_FP_SIZE);
}

/* ------------------------------------------------------------ session -- */
bool neg_init(neg_t *ne, const neg_storage_t *st, uint64_t frame_limit, const char **err) {
    memset(ne, 0, sizeof *ne);
    if (frame_limit != 0 && frame_limit < 4096) { *err = "frameSizeLimit too small"; return false; }
    if (!st || !st->sealed) { *err = "storage not sealed"; return false; }
    ne->st = st;
    ne->frame_limit = frame_limit;
    return true;
}

static bool exceeded(const neg_t *ne, size_t n) { return ne->frame_limit && n > ne->frame_limit - 200; }

static void put_timestamp(neg_t *ne, neg_buf_t *b, uint64_t ts) {
    if (ts == NEG_MAX_U64) { ne->last_out = NEG_MAX_U64; put_varint(b, 0); return; }
    uint64_t d = ts - ne->last_out;
    ne->last_out = ts;
    put_varint(b, d + 1);
}
static void put_bound(neg_t *ne, neg_buf_t *b, const neg_bound_t *bd) {
    put_timestamp(ne, b, bd->ts);
    put_varint(b, bd->idlen);
    buf_put(b, bd->id, bd->idlen);
}
static neg_bound_t bound_ts(uint64_t ts) { neg_bound_t b; memset(&b, 0, sizeof b); b.ts = ts; return b; }
static neg_bound_t bound_item(const neg_item_t *it) {
    neg_bound_t b; b.ts = it->ts; memcpy(b.id, it->id, NEG_ID_SIZE); b.idlen = NEG_ID_SIZE; return b;
}
static neg_bound_t minimal_bound(const neg_item_t *prev, const neg_item_t *curr) {
    if (curr->ts != prev->ts) return bound_ts(curr->ts);
    size_t shared = 0;
    while (shared < NEG_ID_SIZE && curr->id[shared] == prev->id[shared]) shared++;
    neg_bound_t b = bound_ts(curr->ts);
    b.idlen = shared + 1 <= NEG_ID_SIZE ? shared + 1 : NEG_ID_SIZE;
    memcpy(b.id, curr->id, b.idlen);
    return b;
}

static bool read_bound(neg_t *ne, neg_rd_t *r, neg_bound_t *b, const char **err) {
    uint64_t t = rd_varint(r);
    t = t == 0 ? NEG_MAX_U64 : t - 1;
    t += ne->last_in;
    if (t < ne->last_in) t = NEG_MAX_U64;            /* saturate */
    ne->last_in = t;
    uint64_t len = rd_varint(r);
    if (r->bad) { *err = "parse ends prematurely"; return false; }
    if (len > NEG_ID_SIZE) { *err = "bad id size for Bound"; return false; }
    const uint8_t *id = rd_bytes(r, (size_t) len);
    if (!id) { *err = "parse ends prematurely"; return false; }
    memset(b, 0, sizeof *b);
    b->ts = t; b->idlen = (size_t) len;
    memcpy(b->id, id, (size_t) len);
    return true;
}

static void split_range(neg_t *ne, neg_buf_t *o, size_t lower, size_t upper, const neg_bound_t *ub) {
    const neg_storage_t *s = ne->st;
    uint64_t n = upper - lower;
    const uint64_t buckets = 16;
    if (n < buckets * 2) {
        put_bound(ne, o, ub);
        put_varint(o, 2);
        put_varint(o, n);
        for (size_t i = lower; i < upper; i++) buf_put(o, s->items[i].id, NEG_ID_SIZE);
        return;
    }
    uint64_t per = n / buckets, extra = n % buckets;
    size_t curr = lower;
    for (uint64_t i = 0; i < buckets; i++) {
        size_t sz = (size_t) (per + (i < extra ? 1 : 0));
        uint8_t fp[NEG_FP_SIZE];
        fingerprint(s, curr, curr + sz, fp);
        curr += sz;
        neg_bound_t nb = curr == upper ? *ub : minimal_bound(&s->items[curr - 1], &s->items[curr]);
        put_bound(ne, o, &nb);
        put_varint(o, 1);
        buf_put(o, fp, NEG_FP_SIZE);
    }
}

bool neg_initiate(neg_t *ne, neg_buf_t *out, const char **err) {
    if (ne->initiator) { *err = "already initiated"; return false; }
    ne->initiator = true;
    out->len = 0;
    buf_byte(out, NEG_PROTOCOL_VERSION);
    neg_bound_t ub = bound_ts(NEG_MAX_U64);
    split_range(ne, out, 0, ne->st->n, &ub);
    if (out->oom) { *err = "out of memory"; return false; }
    return true;
}

static int id_cmp(const void *a, const void *b) { return memcmp(a, b, NEG_ID_SIZE); }

static bool ids_push(neg_ids_t *ids, const uint8_t *id) {
    if (ids->n == ids->cap) {
        size_t c = ids->cap ? ids->cap * 2 : 64;
        if (c > SIZE_MAX / NEG_ID_SIZE) return false;
        uint8_t (*v)[NEG_ID_SIZE] = realloc(ids->v, c * NEG_ID_SIZE);
        if (!v) return false;
        ids->v = v; ids->cap = c;
    }
    memcpy(ids->v[ids->n++], id, NEG_ID_SIZE);
    return true;
}

static bool reconcile_aux(neg_t *ne, const uint8_t *q, size_t qlen, neg_buf_t *out,
                          neg_ids_t *have, neg_ids_t *need, const char **err) {
    const neg_storage_t *s = ne->st;
    neg_rd_t r = { q, qlen, false };
    neg_buf_t o = { 0 }, resp = { 0 };
    uint8_t *theirs = NULL;
    bool *seen = NULL;
    bool ok = false;
    ne->last_in = ne->last_out = 0;
    out->len = 0;
    buf_byte(out, NEG_PROTOCOL_VERSION);

    uint8_t pv = rd_byte(&r);
    if (r.bad) { *err = "parse ends prematurely"; goto done; }
    if (pv < 0x60 || pv > 0x6F) { *err = "invalid negentropy protocol version byte"; goto done; }
    if (pv != NEG_PROTOCOL_VERSION) {
        if (ne->initiator) { *err = "unsupported negentropy protocol version requested"; goto done; }
        ok = !out->oom;                                  /* reply: our version only */
        if (!ok) *err = "out of memory";
        goto done;
    }
    size_t size = s->n, prev_index = 0, emitted = 0;
    neg_bound_t prev_bound = bound_ts(0);
    bool skip = false;

    while (r.n) {
        o.len = 0;
        neg_bound_t cb;
        if (!read_bound(ne, &r, &cb, err)) goto done;
        uint64_t mode = rd_varint(&r);
        if (r.bad) { *err = "premature end of varint"; goto done; }
        size_t lower = prev_index, upper = lower_bound(s, prev_index, size, &cb);
#define DO_SKIP() do { if (skip) { skip = false; put_bound(ne, &o, &prev_bound); put_varint(&o, 0); } } while (0)
        if (mode == 0) {
            skip = true;
        } else if (mode == 1) {
            const uint8_t *their_fp = rd_bytes(&r, NEG_FP_SIZE);
            if (!their_fp) { *err = "parse ends prematurely"; goto done; }
            uint8_t our_fp[NEG_FP_SIZE];
            fingerprint(s, lower, upper, our_fp);
            if (memcmp(their_fp, our_fp, NEG_FP_SIZE) != 0) {
                DO_SKIP();
                split_range(ne, &o, lower, upper, &cb);
            } else {
                skip = true;
            }
        } else if (mode == 2) {
            uint64_t num = rd_varint(&r);
            if (r.bad || num > r.n / NEG_ID_SIZE) { *err = "parse ends prematurely"; goto done; }
            const uint8_t *ids = rd_bytes(&r, (size_t) num * NEG_ID_SIZE);
            if (ne->initiator) {
                skip = true;
                size_t tn = (size_t) num;
                free(theirs); free(seen);
                theirs = tn ? (uint8_t *) malloc(tn * NEG_ID_SIZE) : NULL;
                seen = tn ? (bool *) calloc(tn, sizeof(bool)) : NULL;
                if (tn && (!theirs || !seen)) { *err = "out of memory"; goto done; }
                if (tn) memcpy(theirs, ids, tn * NEG_ID_SIZE);
                qsort(theirs, tn, NEG_ID_SIZE, id_cmp);
                for (size_t i = lower; i < upper; i++) {
                    uint8_t *f = tn ? (uint8_t *) bsearch(s->items[i].id, theirs, tn, NEG_ID_SIZE, id_cmp) : NULL;
                    if (!f) { if (!ids_push(have, s->items[i].id)) { *err = "out of memory"; goto done; } }
                    else {
                        size_t k = (size_t) (f - theirs) / NEG_ID_SIZE;   /* mark every equal copy */
                        while (k > 0 && memcmp(theirs + (k - 1) * NEG_ID_SIZE, f, NEG_ID_SIZE) == 0) k--;
                        for (; k < tn && memcmp(theirs + k * NEG_ID_SIZE, s->items[i].id, NEG_ID_SIZE) == 0; k++) seen[k] = true;
                    }
                }
                for (size_t k = 0; k < tn; k++) {
                    if (seen[k] || (k > 0 && memcmp(theirs + k * NEG_ID_SIZE, theirs + (k - 1) * NEG_ID_SIZE, NEG_ID_SIZE) == 0)) continue;
                    if (!ids_push(need, theirs + k * NEG_ID_SIZE)) { *err = "out of memory"; goto done; }
                }
            } else {
                DO_SKIP();
                resp.len = 0;
                uint64_t nresp = 0;
                neg_bound_t end = cb;
                for (size_t i = lower; i < upper; i++) {
                    if (exceeded(ne, out->len + resp.len)) { end = bound_item(&s->items[i]); upper = i; break; }
                    buf_put(&resp, s->items[i].id, NEG_ID_SIZE);
                    nresp++;
                }
                put_bound(ne, &o, &end);
                put_varint(&o, 2);
                put_varint(&o, nresp);
                buf_put(&o, resp.p, resp.len);
                buf_put(out, o.p, o.len);
                o.len = 0;
                emitted = upper;
            }
        } else {
            *err = "unexpected mode";
            goto done;
        }
#undef DO_SKIP
        if (o.oom || resp.oom || out->oom) { *err = "out of memory"; goto done; }
        if (exceeded(ne, out->len + o.len)) {
            uint8_t fp[NEG_FP_SIZE];
            fingerprint(s, emitted, size, fp);
            neg_bound_t mx = bound_ts(NEG_MAX_U64);
            put_bound(ne, out, &mx);
            put_varint(out, 1);
            buf_put(out, fp, NEG_FP_SIZE);
            break;
        }
        if (o.len) emitted = upper;
        buf_put(out, o.p, o.len);
        prev_index = upper;
        prev_bound = cb;
    }
    if (out->oom) { *err = "out of memory"; goto done; }
    ok = true;
done:
    neg_buf_free(&o); neg_buf_free(&resp);
    free(theirs); free(seen);
    return ok;
}

bool neg_reconcile(neg_t *ne, const uint8_t *q, size_t qlen, neg_buf_t *out, const char **err) {
    if (ne->initiator) { *err = "initiator not asking for have/need IDs"; return false; }
    neg_ids_t h = { 0 }, n = { 0 };
    bool ok = reconcile_aux(ne, q, qlen, out, &h, &n, err);
    neg_ids_free(&h); neg_ids_free(&n);
    return ok;
}

bool neg_reconcile_ids(neg_t *ne, const uint8_t *q, size_t qlen, neg_buf_t *out,
                       neg_ids_t *have, neg_ids_t *need, const char **err) {
    if (!ne->initiator) { *err = "non-initiator asking for have/need IDs"; return false; }
    return reconcile_aux(ne, q, qlen, out, have, need, err);
}
