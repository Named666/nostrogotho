/* ============================================================================
 * NIP-77: Negentropy syncing (NEG-OPEN / NEG-MSG / NEG-CLOSE / NEG-ERR)
 *
 * The relay is the responder. NEG-OPEN takes one filter: the stored events
 * it selects that this connection could read (relay_core_scan: the REQ
 * rate limit, admission, query and delivery policy - so DMs, gift wraps,
 * private groups and expired events never enter the set) are copied as
 * (created_at, id) into a session, at most sync_max_items; the read
 * snapshot ends before the first reply, so no read transaction waits on
 * the network. The set is the snapshot: later writes are not seen by an
 * open session (reopen to resync); deleted or replaced events are simply
 * absent, so a sync never resurrects them here (NIP-77 carries no
 * deletion state; the initiator's own policy decides what to fetch).
 *
 * Bounds (spec section 9/12): sync_enabled (default 0), sync_max_sessions
 * relay-wide (default 4), sync_max_items per session (40 bytes each),
 * sync_frame_limit per reply, sync_idle_secs before an idle session may be
 * reclaimed by another NEG-OPEN when every slot is taken.
 *
 * Threading: sessions live in a fixed global slot table. Each slot has one
 * atomic word (generation << 2 | state): FREE, IDLE (owned by a connection
 * between messages) or BUSY (one thread is using it). A connection keeps
 * (slot, generation) per subscription id; to use its session it moves
 * IDLE -> BUSY with its own generation, so a reclaimed slot (generation
 * bumped) is noticed as "closed: sync session timed out". Whoever holds
 * BUSY is the only thread touching the slot's storage.
 * ============================================================================ */
#include "nip_plugin.h"
#include "../negentropy.h"
#include "../relay_core.h"
#include "../ng_config.h"
#include "../crypto.h"
#include "../platform/ng_atomic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SYNC_SLOTS_MAX 64
#define SYNC_PER_CONN 4

enum { S_FREE = 0, S_IDLE = 1, S_BUSY = 2 };

typedef struct {
    ng_atomic_ullong word;          /* gen << 2 | state */
    ng_atomic_llong last;           /* time of the last message */
    neg_storage_t st;               /* only the BUSY holder touches these */
    neg_t ne;
} sync_slot_t;

static sync_slot_t slots[SYNC_SLOTS_MAX];

typedef struct {
    char *sub[SYNC_PER_CONN];
    int slot[SYNC_PER_CONN];
    unsigned long long gen[SYNC_PER_CONN];
} sync_conn_t;

static int nip77_slot = -1;

#define W(gen, st) (((unsigned long long) (gen) << 2) | (unsigned long long) (st))
#define W_GEN(w) ((w) >> 2)
#define W_ST(w) ((int) ((w) & 3))

static bool cas_strong(sync_slot_t *s, unsigned long long expect, unsigned long long want) {
    for (;;) {
        unsigned long long e = expect;
        if (ng_atomic_cas_weak_explicit(&s->word, &e, want, NG_MO_ACQ_REL, NG_MO_ACQUIRE)) return true;
        if (e != expect) return false;
    }
}

/* Release a BUSY slot back to FREE (storage freed, generation bumped). */
static void slot_free(sync_slot_t *s, unsigned long long gen) {
    neg_storage_free(&s->st);
    ng_atomic_store(&s->word, W(gen + 1, S_FREE));
}

/* Claim a free slot (or reclaim one idle past sync_idle_secs): BUSY, its
 * generation in *gen; -1 when every slot is in use. */
static int slot_claim(unsigned long long *gen) {
    int n = ng_limits.sync_max_sessions < SYNC_SLOTS_MAX ? ng_limits.sync_max_sessions : SYNC_SLOTS_MAX;
    for (int i = 0; i < n; i++) {
        unsigned long long w = ng_atomic_load(&slots[i].word);
        if (W_ST(w) == S_FREE && cas_strong(&slots[i], w, W(W_GEN(w), S_BUSY))) { *gen = W_GEN(w); return i; }
    }
    long long now = (long long) time(NULL);
    for (int i = 0; i < n; i++) {
        unsigned long long w = ng_atomic_load(&slots[i].word);
        if (W_ST(w) != S_IDLE || now - ng_atomic_load(&slots[i].last) < ng_limits.sync_idle_secs) continue;
        if (!cas_strong(&slots[i], w, W(W_GEN(w), S_BUSY))) continue;
        neg_storage_free(&slots[i].st);              /* the old owner sees the new generation */
        *gen = W_GEN(w) + 1;
        ng_atomic_store(&slots[i].word, W(*gen, S_BUSY));
        return i;
    }
    return -1;
}

static sync_conn_t *conn_state(relay_conn_t *c, bool create) {
    sync_conn_t *sc = (sync_conn_t *) relay_conn_get_slot(c, nip77_slot);
    if (!sc && create) {
        sc = (sync_conn_t *) calloc(1, sizeof *sc);
        if (sc) {
            for (int i = 0; i < SYNC_PER_CONN; i++) sc->slot[i] = -1;
            if (!relay_conn_set_slot(c, nip77_slot, sc)) { free(sc); sc = NULL; }
        }
    }
    return sc;
}

static int find_sub(sync_conn_t *sc, const char *sub) {
    for (int i = 0; sc && i < SYNC_PER_CONN; i++) if (sc->sub[i] && strcmp(sc->sub[i], sub) == 0) return i;
    return -1;
}

/* Close the connection's session i: free its slot if still ours. */
static void close_sub(sync_conn_t *sc, int i) {
    int si = sc->slot[i];
    if (si >= 0) {
        sync_slot_t *s = &slots[si];
        if (cas_strong(s, W(sc->gen[i], S_IDLE), W(sc->gen[i], S_BUSY))) slot_free(s, sc->gen[i]);
    }
    free(sc->sub[i]);
    sc->sub[i] = NULL; sc->slot[i] = -1; sc->gen[i] = 0;
}

static void send_err(relay_conn_t *c, const char *sub, const char *reason) {
    json_builder_t b;
    json_builder_start(&b);
    json_builder_append_string(&b, "NEG-ERR");
    json_builder_append_string(&b, sub);
    json_builder_append_string(&b, reason);
    const char *j = json_builder_finish(&b);
    if (j) nip_plugin_send_json(c, j);
    json_builder_free(&b);
}

static bool send_msg(relay_conn_t *c, const char *sub, const neg_buf_t *out) {
    char *hex = bytes_to_hex(out->p, out->len);
    if (!hex) return false;
    json_builder_t b;
    json_builder_start(&b);
    json_builder_append_string(&b, "NEG-MSG");
    json_builder_append_string(&b, sub);
    json_builder_append_string(&b, hex);
    const char *j = json_builder_finish(&b);
    if (j) nip_plugin_send_json(c, j);
    json_builder_free(&b);
    free(hex);
    return j != NULL;
}

/* Decode the hex message (malloc'd) or NULL with *why. */
static uint8_t *decode(const char *hex, size_t *n, const char **why) {
    size_t hl = hex ? strlen(hex) : 0;
    if (!hex || hl == 0 || (hl & 1)) { *why = "invalid: message must be non-empty hex"; return NULL; }
    uint8_t *q = (uint8_t *) malloc(hl / 2);
    if (!q) { *why = "error: out of memory"; return NULL; }
    if (!hex_to_bytes(hex, hl, q, hl / 2, n)) { free(q); *why = "invalid: message must be non-empty hex"; return NULL; }
    return q;
}

typedef struct { neg_storage_t *st; bool oom; } scan_ctx_t;

static void scan_add(const event_t *ev, void *arg) {
    scan_ctx_t *x = (scan_ctx_t *) arg;
    uint8_t id[32]; size_t n = 0;
    if (x->oom || ev->created_at < 0) return;
    if (!hex_to_bytes(ev->id, 64, id, sizeof id, &n) || n != 32) return;
    if (!neg_storage_add(x->st, (uint64_t) ev->created_at, id)) x->oom = true;
}

/* Run one reconcile step on a BUSY slot and answer; false = session over. */
static bool step(relay_conn_t *c, const char *sub, sync_slot_t *s, const char *hex) {
    const char *why = NULL;
    size_t qn = 0;
    uint8_t *q = decode(hex, &qn, &why);
    if (!q) { send_err(c, sub, why); return false; }
    neg_buf_t out = {0};
    bool ok = neg_reconcile(&s->ne, q, qn, &out, &why);
    free(q);
    if (!ok) { send_err(c, sub, why && strchr(why, ':') ? why : "invalid: malformed negentropy message"); neg_buf_free(&out); return false; }
    ok = send_msg(c, sub, &out);
    neg_buf_free(&out);
    if (!ok) send_err(c, sub, "error: out of memory");
    return ok;
}

static void neg_open(relay_conn_t *c, json_value_t *v, size_t count) {
    const char *sub = json_array_get_string(v, count, 1);
    const char *hex = json_array_get_string(v, count, 3);
    if (!sub || !*sub || strlen(sub) > (size_t) ng_limits.max_subid_length) { send_err(c, sub ? sub : "", "invalid: subscription id must be 1 to max_subid_length characters"); return; }
    if (count != 4 || v[2].type != JSON_TYPE_OBJECT || !hex) { send_err(c, sub, "invalid: expected [\"NEG-OPEN\", <sub>, <filter>, <hex message>]"); return; }
    if (!ng_limits.sync_enabled) { send_err(c, sub, "blocked: negentropy sync is disabled on this relay"); return; }
    sync_conn_t *sc = conn_state(c, true);
    if (!sc) { send_err(c, sub, "error: out of memory"); return; }
    int i = find_sub(sc, sub);
    if (i >= 0) close_sub(sc, i);                    /* NIP-77: a reused id replaces the session */
    for (i = 0; i < SYNC_PER_CONN && sc->sub[i]; i++) {}
    if (i == SYNC_PER_CONN) { send_err(c, sub, "blocked: too many concurrent sync sessions on this connection"); return; }
    unsigned long long gen = 0;
    int si = slot_claim(&gen);
    if (si < 0) { send_err(c, sub, "blocked: too many concurrent sync sessions, try again later"); return; }
    sync_slot_t *s = &slots[si];
    neg_storage_init(&s->st);
    scan_ctx_t x = { &s->st, false };
    const char *why = relay_core_scan(c, v[2].value.string_val, (size_t) ng_limits.sync_max_items, scan_add, &x);
    if (!why && x.oom) why = "error: out of memory";
    if (why) { slot_free(s, gen); send_err(c, sub, why); return; }
    neg_storage_seal(&s->st);
    uint64_t fl = (uint64_t) ng_limits.sync_frame_limit;
    if (fl && fl < 4096) fl = 4096;                  /* the protocol minimum */
    if (!neg_init(&s->ne, &s->st, fl, &why)) { slot_free(s, gen); send_err(c, sub, "error: sync unavailable"); return; }
    if (!(sc->sub[i] = string_dup(sub))) { slot_free(s, gen); send_err(c, sub, "error: out of memory"); return; }
    ng_atomic_store(&s->last, (long long) time(NULL));
    if (!step(c, sub, s, hex)) { slot_free(s, gen); free(sc->sub[i]); sc->sub[i] = NULL; return; }
    sc->slot[i] = si; sc->gen[i] = gen;
    ng_atomic_store(&s->word, W(gen, S_IDLE));
}

static void neg_msg(relay_conn_t *c, json_value_t *v, size_t count) {
    const char *sub = json_array_get_string(v, count, 1);
    const char *hex = json_array_get_string(v, count, 2);
    if (!sub) { send_err(c, "", "invalid: expected [\"NEG-MSG\", <sub>, <hex message>]"); return; }
    sync_conn_t *sc = conn_state(c, false);
    int i = find_sub(sc, sub);
    if (i < 0) { send_err(c, sub, "closed: no open sync session with this id"); return; }
    sync_slot_t *s = &slots[sc->slot[i]];
    unsigned long long gen = sc->gen[i];
    if (!cas_strong(s, W(gen, S_IDLE), W(gen, S_BUSY))) {
        sc->slot[i] = -1; close_sub(sc, i);           /* reclaimed while idle */
        send_err(c, sub, "closed: sync session timed out");
        return;
    }
    if (count != 3 || !hex || !step(c, sub, s, hex)) {
        if (count != 3 || !hex) send_err(c, sub, "invalid: expected [\"NEG-MSG\", <sub>, <hex message>]");
        slot_free(s, gen); sc->slot[i] = -1; close_sub(sc, i);
        return;
    }
    ng_atomic_store(&s->last, (long long) time(NULL));
    ng_atomic_store(&s->word, W(gen, S_IDLE));
}

static bool nip77_on_message(relay_conn_t *c, json_value_t *v, size_t count, void *ctx) {
    (void) ctx;
    const char *m = json_array_get_string(v, count, 0);
    if (!m || strncmp(m, "NEG-", 4) != 0) return false;
    if (strcmp(m, "NEG-OPEN") == 0) neg_open(c, v, count);
    else if (strcmp(m, "NEG-MSG") == 0) neg_msg(c, v, count);
    else if (strcmp(m, "NEG-CLOSE") == 0) {
        const char *sub = json_array_get_string(v, count, 1);
        sync_conn_t *sc = conn_state(c, false);
        int i = sub ? find_sub(sc, sub) : -1;
        if (i >= 0) close_sub(sc, i);                  /* no reply (NIP-77) */
    } else return false;                               /* unknown NEG-*: the core answers */
    return true;
}

static void nip77_on_disconnect(relay_conn_t *c, void *ctx) {
    (void) ctx;
    sync_conn_t *sc = conn_state(c, false);
    if (!sc) return;
    for (int i = 0; i < SYNC_PER_CONN; i++) if (sc->sub[i]) close_sub(sc, i);
    free(sc);
    relay_conn_set_slot(c, nip77_slot, NULL);
}

static nip_plugin_t nip77_plugin = {
    .name = "nip77",
    .on_message = nip77_on_message,
    .on_disconnect = nip77_on_disconnect,
};

__attribute__((constructor)) static void nip77_register_at_startup(void) {
    nip77_slot = relay_conn_slot_alloc();
    nip_plugin_register(&nip77_plugin);
}
