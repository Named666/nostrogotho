/* ngws_handover.c - live restart: hand the open WebSockets to the next
 * image of this process across execve (see ngws.h, ngws_server_freeze, and
 * docs/TLS.md, "Live handover").
 *
 * A WebSocket is plain data once frozen: its fd (kept open, not
 * close-on-exec), the frame parser's input (partial frame, fragmented
 * message), the output the kernel did not take yet, the TLS record state
 * (ngws_tls.c) and the application's bytes. The saved state:
 *
 *   "NGHO" u32 version u32 n_fds u32 fd[n_fds]       version-independent:
 *                                                    an image that cannot
 *                                                    read the rest closes
 *                                                    these fds
 *   then per socket: u32 len, then len bytes:
 *     u32 fd, u32 loop, u8 flags (1 TLS, 2 ping sent), u8 msg_op,
 *     u32+bytes partial frame, u32+bytes message, u32+bytes unsent output,
 *     [TLS record state], u32+bytes application state
 * All integers little-endian. Every function runs on the loop's thread,
 * except ngws_server_freeze / frozen / handover / handover_data.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ngws_internal.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HO_VERSION NGWS_HANDOVER_VERSION
#define F_TLS 1u
#define F_PING 2u
#define F_HTTP 4u                  /* an HTTP connection between requests (or mid-request) */

/* Handed over as it is: a WebSocket, or an HTTP connection with no reply
 * pending and no TLS handshake in progress (the BearSSL engine is not
 * carried over). A socket we are already closing is neither handed over
 * nor a loss: it is flushed and closed (closing()). Anything else gets the
 * quiesce wait and the grace period, then is closed. */
static bool portable(sockx_t *x) {
    if (x->state == ST_WS) return true;
    return x->state == ST_HTTP && !nx_tls_handshaking(x) && !x->shutdown_after_flush && !us_socket_is_shut_down(0, S(x));
}
static bool closing(sockx_t *x) {
    return x->state == ST_CLOSING || x->shutdown_after_flush || (x->state == ST_HTTP && us_socket_is_shut_down(0, S(x)));
}
/* In flight: finishing it is worth waiting for (a handshake, a reply to
 * come, a closing socket's last bytes still in user space). */
static bool in_flight(sockx_t *x) {
    if (closing(x)) return x->io->olen > x->io->ooff || x->qbytes;
    return !portable(x);
}

/* ------------------------------------------------------------ bytes --- */
void nx_put(nx_wbuf_t *w, const void *d, size_t n) {
    if (w->oom || !n) return;
    if (w->len + n > w->cap) {
        size_t nc = w->cap ? w->cap : 4096;
        while (nc < w->len + n) nc *= 2;
        unsigned char *np = (unsigned char *) realloc(w->p, nc);
        if (!np) { w->oom = true; return; }
        w->p = np; w->cap = nc;
    }
    memcpy(w->p + w->len, d, n); w->len += n;
}
void nx_put_u32(nx_wbuf_t *w, uint32_t v) {
    unsigned char b[4] = { (unsigned char) v, (unsigned char) (v >> 8), (unsigned char) (v >> 16), (unsigned char) (v >> 24) };
    nx_put(w, b, 4);
}
void nx_put_u64(nx_wbuf_t *w, uint64_t v) { nx_put_u32(w, (uint32_t) v); nx_put_u32(w, (uint32_t) (v >> 32)); }
const unsigned char *nx_get(nx_rbuf_t *r, size_t n) {
    if (r->bad || r->n < n) { r->bad = true; return NULL; }
    const unsigned char *d = r->p;
    r->p += n; r->n -= n;
    return d;
}
uint32_t nx_get_u32(nx_rbuf_t *r) {
    const unsigned char *b = nx_get(r, 4);
    return b ? (uint32_t) b[0] | (uint32_t) b[1] << 8 | (uint32_t) b[2] << 16 | (uint32_t) b[3] << 24 : 0;
}
uint64_t nx_get_u64(nx_rbuf_t *r) { uint64_t lo = nx_get_u32(r); return lo | (uint64_t) nx_get_u32(r) << 32; }

/* ----------------------------------------------------------- freeze --- */
void nx_freeze_sock(sockx_t *x) {
    if (x->state == ST_HTTP && portable(x)) { nx_read_off(x); return; }   /* its next request waits in the kernel */
    if (x->state != ST_WS || x->ppos) return;
    if (!nx_set_add(&LOOP(x)->paused, x, &x->ppos)) { us_socket_close(0, S(x), 0, NULL); return; }
    nx_read_off(x);
}

static void freeze_timer_cb(struct us_timer_t *t) {
    ngws_loop_t *l = *(ngws_loop_t **) us_timer_ext(t);
    for (struct us_socket_t *s = l->ctx->head_sockets, *nx; s; s = nx) {
        nx = s->next;
        if (!us_socket_is_closed(0, s) && !portable(X(s)) && !closing(X(s))) us_socket_close(0, s, 0, NULL);
    }
    nx_loop_freeze_check(l);
}

void nx_loop_freeze(ngws_loop_t *l) {
    if (l->frozen || !l->ctx) return;
    l->frozen = true;
    if (l->quiet_timer) { us_timer_close(l->quiet_timer); l->quiet_timer = NULL; }
    nx_close_listeners(l);
    for (struct us_socket_t *s = l->ctx->head_sockets, *nx; s; s = nx) {
        nx = s->next;
        if (!us_socket_is_closed(0, s)) nx_freeze_sock(X(s));
    }
    unsigned ms = l->srv->cfg.stop_grace_ms ? l->srv->cfg.stop_grace_ms : 1000;
    if ((l->freeze_timer = us_create_timer(l->loop, 0, sizeof(ngws_loop_t *))) != NULL) {
        *(ngws_loop_t **) us_timer_ext(l->freeze_timer) = l;
        us_timer_set(l->freeze_timer, freeze_timer_cb, (int) ms, 0);
    } else {
        freeze_timer_cb(NULL);                  /* cannot wait: close them now */
    }
    nx_loop_freeze_check(l);
}

/* ---------------------------------------------------------- quiesce --- */
static void quiet_scan(ngws_loop_t *l) {
    int n = 0;
    for (struct us_socket_t *s = l->ctx ? l->ctx->head_sockets : NULL; s; s = s->next)
        if (!us_socket_is_closed(0, s) && in_flight(X(s))) n++;
    ng_atomic_fetch_add(&l->srv->n_inflight, n - l->inflight);
    l->inflight = n;
    if (n || l->quiet) return;
    l->quiet = true;
    if (l->quiet_timer) { us_timer_close(l->quiet_timer); l->quiet_timer = NULL; }
    ng_atomic_fetch_add(&l->srv->n_quiet, 1);
}

static void quiet_timer_cb(struct us_timer_t *t) { quiet_scan(*(ngws_loop_t **) us_timer_ext(t)); }

void nx_loop_quiesce(ngws_loop_t *l) {
    if (l->quiescing || !l->ctx) return;
    l->quiescing = true;
    nx_close_listeners(l);
    if (!l->frozen && (l->quiet_timer = us_create_timer(l->loop, 0, sizeof(ngws_loop_t *))) != NULL) {
        *(ngws_loop_t **) us_timer_ext(l->quiet_timer) = l;
        us_timer_set(l->quiet_timer, quiet_timer_cb, 5, 5);
    }
    quiet_scan(l);
}

bool ngws_server_quiesce(ngws_server_t *srv) {
    if (ng_atomic_load(&srv->stopping) || ng_atomic_exchange(&srv->quiescing, true)) return false;
    ng_atomic_store(&srv->handover, true);       /* nx_close_listeners keeps copies */
    for (int i = 0; i < srv->n_loops; i++) if (srv->loops[i].loop) us_wakeup_loop(srv->loops[i].loop);
    return true;
}
bool ngws_server_quiet(ngws_server_t *srv) { return ng_atomic_load(&srv->n_quiet) >= srv->n_loops; }
int ngws_server_inflight(ngws_server_t *srv) { return ng_atomic_load(&srv->n_inflight); }

void nx_loop_freeze_check(ngws_loop_t *l) {
    if (!l->frozen || l->settled) return;
    for (struct us_socket_t *s = l->ctx->head_sockets; s; s = s->next)
        if (!us_socket_is_closed(0, s) && !portable(X(s)) && !closing(X(s))) return;
    l->settled = true;
    if (l->freeze_timer) { us_timer_close(l->freeze_timer); l->freeze_timer = NULL; }
    ng_atomic_fetch_add(&l->srv->n_settled, 1);
}

bool ngws_server_freeze(ngws_server_t *srv) {
    if (ng_atomic_load(&srv->stopping) || ng_atomic_exchange(&srv->freezing, true)) return false;
    ng_atomic_store(&srv->handover, true);       /* nx_close_listeners keeps copies */
    for (int i = 0; i < srv->n_loops; i++) if (srv->loops[i].loop) us_wakeup_loop(srv->loops[i].loop);
    return true;
}

bool ngws_server_frozen(ngws_server_t *srv) { return ng_atomic_load(&srv->n_settled) >= srv->n_loops; }

/* ------------------------------------------------------------- save --- */
static bool save_one(ngws_loop_t *l, sockx_t *x, int fd) {
    nx_wbuf_t *w = l->ho;
    size_t at = w->len;
    nx_put_u32(w, 0);                            /* length, patched below */
    nx_put_u32(w, (uint32_t) fd);
    nx_put_u32(w, (uint32_t) l->idx);
    const bool ws = x->state == ST_WS;
    unsigned char b[2] = { (unsigned char) ((x->tls ? F_TLS : 0) | (x->ping_sent ? F_PING : 0) | (ws ? 0 : F_HTTP)), x->msg_op };
    nx_put(w, b, 2);
    nx_put_u32(w, x->io->rlen); nx_put(w, x->io->rbuf, x->io->rlen);
    nx_put_u32(w, x->io->mlen); nx_put(w, x->io->msg, x->io->mlen);
    nx_put_u32(w, x->io->olen - x->io->ooff); nx_put(w, x->io->obuf + x->io->ooff, x->io->olen - x->io->ooff);
    bool ok = !x->tls || nx_tls_save(x, w);
    size_t app = w->len;
    nx_put_u32(w, 0);
    ngws_server_t *srv = l->srv;
    if (ok && ws && srv->cfg.on_save) ok = srv->cfg.on_save((ngws_socket_t *) S(x), &w->p, &w->len, &w->cap);
    if (!ok || w->oom || w->len - at - 4 > UINT32_MAX) { if (!w->oom) w->len = at; return false; }
    uint32_t al = (uint32_t) (w->len - app - 4), rl = (uint32_t) (w->len - at - 4);
    for (int i = 0; i < 4; i++) { w->p[app + (size_t) i] = (unsigned char) (al >> (8 * i)); w->p[at + (size_t) i] = (unsigned char) (rl >> (8 * i)); }
    return true;
}

/* The loop's last task: everything the application produced was posted
 * before it (the application stopped first), so it is all queued here. */
static void loop_save(ngws_task_t *t, ngws_loop_t *l) {
    (void) t;
    unsigned saved = 0, closed = 0, winding = 0;
    size_t unsent = 0;
    if (!l->ho && (l->ho = (nx_wbuf_t *) calloc(1, sizeof *l->ho)) == NULL) fprintf(stderr, "ngws: handover: out of memory\n");
    for (struct us_socket_t *s = l->ctx ? l->ctx->head_sockets : NULL, *nx; s; s = nx) {
        nx = s->next;
        if (us_socket_is_closed(0, s)) continue;
        sockx_t *x = X(s);
        if ((portable(x) && l->ho) || closing(x)) {
            if (x->dpos) nx_dirty_del(x);
            nx_flush(x);                         /* the kernel takes what it can; the rest is saved (closing: lost with it) */
        }
        int fd = -1;
        if (!us_socket_is_closed(0, s) && portable(x) && l->ho && !l->ho->oom && !x->qhead) {
            fd = fcntl((int) (intptr_t) us_socket_get_native_handle(0, s), F_DUPFD, 3);   /* not close-on-exec */
            if (fd >= 0 && !save_one(l, x, fd)) { close(fd); fd = -1; }
        }
        if (us_socket_is_closed(0, s)) continue;
        if (fd >= 0) { x->opened = 0; saved++; unsent += x->io->olen - x->io->ooff; }   /* handed over: no on_close, the fd stays open */
        else if (closing(x)) winding++;
        else closed++;
        us_socket_close(0, s, 0, NULL);
    }
    if (l->freeze_timer) { us_timer_close(l->freeze_timer); l->freeze_timer = NULL; }
    if (l->grace) { us_timer_close(l->grace); l->grace = NULL; }
    if (l->ctx && !l->ctx_closed) nx_close_listeners(l);
    if (l->ctx) us_socket_context_close(0, l->ctx);
    l->ctx_closed = true;                        /* a later stop has nothing to close here */
    if (saved || closed || winding) fprintf(stderr, "ngws: handover: loop %d saved %u connection(s) (%zu bytes unsent), %u already closing (flushed, not counted), closed %u\n", l->idx, saved, unsent, winding, closed);
}

void ngws_server_handover(ngws_server_t *srv) {
    for (int i = 0; i < srv->n_loops; i++) {
        ngws_loop_t *l = &srv->loops[i];
        if (!l->loop) continue;
        l->save_task.run = loop_save;
        ngws_loop_post(l, &l->save_task);
    }
}

/* After the loops exited. */
const void *ngws_server_handover_data(ngws_server_t *srv, size_t *len) {
    *len = 0;
    if (srv->ho_data) { *len = srv->ho_len; return srv->ho_data; }
    nx_wbuf_t w = {0}, fds = {0};
    uint32_t n = 0;
    for (int i = 0; i < srv->n_loops; i++) {         /* the fd list first */
        nx_wbuf_t *h = srv->loops[i].ho;
        nx_rbuf_t r = { h ? h->p : NULL, h ? h->len : 0, false };
        while (r.n && !r.bad) {
            uint32_t rl = nx_get_u32(&r);
            nx_rbuf_t rec = { nx_get(&r, rl), rl, false };
            if (r.bad) break;
            nx_put_u32(&fds, nx_get_u32(&rec)); n++;
        }
    }
    if (!n) { free(fds.p); return NULL; }
    nx_put(&w, "NGHO", 4); nx_put_u32(&w, HO_VERSION); nx_put_u32(&w, n); nx_put(&w, fds.p, fds.len);
    free(fds.p);
    for (int i = 0; i < srv->n_loops; i++) {
        nx_wbuf_t *h = srv->loops[i].ho;
        if (h) { nx_put(&w, h->p, h->len); free(h->p); free(h); srv->loops[i].ho = NULL; }
    }
    if (w.oom) { free(w.p); return NULL; }
    srv->ho_data = w.p; srv->ho_len = w.len;
    *len = w.len;
    return w.p;
}

/* ---------------------------------------------------------- restore --- */
static bool own_copy(unsigned char **dst, uint32_t *len, uint32_t *cap, const unsigned char *src, uint32_t n) {
    if (!n) return true;
    if (!(*dst = (unsigned char *) malloc(n))) return false;
    memcpy(*dst, src, n); *len = n; *cap = n;
    return true;
}

static void restore_one(ngws_loop_t *l, nx_rbuf_t *rec, int fd) {
    ngws_server_t *srv = l->srv;
    const unsigned char *b = nx_get(rec, 2);
    uint32_t rl = nx_get_u32(rec); const unsigned char *rb = nx_get(rec, rl);
    uint32_t ml = nx_get_u32(rec); const unsigned char *mb = nx_get(rec, ml);
    uint32_t ol = nx_get_u32(rec); const unsigned char *ob = nx_get(rec, ol);
    if (rec->bad) { close(fd); return; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    struct us_socket_t *s = us_adopt_accepted_socket(0, l->ctx, fd, (unsigned) (USER_OFF + srv->cfg.user_size), NULL, 0);
    if (!s) { close(fd); return; }
    sockx_t *x = X(s);                           /* on_open zeroed it */
    bool ok = (b[0] & F_TLS) ? nx_tls_restore(x, rec) : true;
    const bool ws = !(b[0] & F_HTTP);
    x->state = ws ? ST_WS : ST_HTTP;
    x->msg_op = b[1];
    x->ping_sent = (b[0] & F_PING) ? 1 : 0;
    ok = ok && (rl + ml == 0 || nx_io_own(x)) &&
         own_copy(&x->io->rbuf, &x->io->rlen, &x->io->rcap, rb, rl) &&
         own_copy(&x->io->msg, &x->io->mlen, &x->io->mcap, mb, ml) &&
         (!ol || nx_backlog_restore(x, ob, ol));
    uint32_t al = ok ? nx_get_u32(rec) : 0;
    const unsigned char *ab = ok ? nx_get(rec, al) : NULL;
    ok = ok && !rec->bad;
    if (ok && ws && srv->cfg.on_restore) {
        x->opened = 1;
        ok = srv->cfg.on_restore((ngws_socket_t *) s, ab, al);
        if (!ok) x->opened = 0;
    }
    if (!ok) { us_socket_close(0, s, 0, NULL); return; }
    if (ws) us_socket_timeout(0, s, srv->cfg.idle_timeout);   /* HTTP: on_open's handshake timeout */
    if (x->io->olen > x->io->ooff) nx_flush(x);
    if (ws && !us_socket_is_closed(0, s) && x->io->rlen) {  /* frames that arrived during the freeze */
        x->in_data = 1;
        nx_ws_feed(x, NULL, 0);
        x->in_data = 0;
        if (us_socket_is_closed(0, s)) nx_free_inputs(x);
    }
}

void nx_loop_restore(ngws_loop_t *l) {
    ngws_server_t *srv = l->srv;
    nx_rbuf_t r = { (const unsigned char *) srv->cfg.restore, srv->cfg.restore_len, false };
    if (!r.n) return;
    const unsigned char *magic = nx_get(&r, 4);
    uint32_t ver = nx_get_u32(&r), n = nx_get_u32(&r);
    if (r.bad || memcmp(magic, "NGHO", 4) != 0 || ver < NGWS_HANDOVER_READS_MIN || ver > HO_VERSION || !nx_get(&r, (size_t) n * 4)) return;   /* ngws_server_run closed them */
    unsigned got = 0;
    while (r.n && !r.bad) {
        uint32_t rl = nx_get_u32(&r);
        nx_rbuf_t rec = { nx_get(&r, rl), rl, false };
        if (r.bad) break;
        int fd = (int) nx_get_u32(&rec);
        uint32_t li = nx_get_u32(&rec);
        if (rec.bad || (int) (li % (uint32_t) srv->n_loops) != l->idx) continue;
        restore_one(l, &rec, fd);
        got++;
    }
    if (got) fprintf(stderr, "ngws: loop %d restored %u connection(s)\n", l->idx, got);
    ng_atomic_fetch_add(&srv->n_conn_restored, (int) got);
    /* Hand the restored connections' jobs (their subscriptions) to the
     * workers now, not at the first loop_post: see nx_restore_barrier. */
    for (uint32_t i = 0; i < l->n_defer; i++) l->defer[i].fn(l->defer[i].arg);
    l->n_defer = 0;
}

/* No loop reads a socket until every loop has restored and queued its
 * connections' subscriptions. Broadcasts reach each worker after the jobs
 * already in its queue, so an event read on one loop is never matched
 * before a subscription restored on another loop is registered (a live
 * event published right after the restart reaches every restored
 * subscriber). Bounded: a loop that never arrives costs 5 s, not a hang. */
void nx_restore_barrier(ngws_loop_t *l) {
    ngws_server_t *srv = l->srv;
    ng_atomic_fetch_add(&srv->n_restored, 1);
    for (int i = 0; i < 5000 && ng_atomic_load(&srv->n_restored) < srv->n_loops; i++) {
        struct timespec ts = { 0, 1000000L };
        nanosleep(&ts, NULL);
    }
    if (ng_atomic_load(&srv->n_restored) >= srv->n_loops && !ng_atomic_exchange(&srv->restored_said, true) && srv->cfg.on_restored)
        srv->cfg.on_restored((unsigned) ng_atomic_load(&srv->n_conn_restored));
}

/* ngws_server_run, before the loops start: an unreadable handover (another
 * version, damaged) closes every fd it names, so no socket leaks. A record
 * whose loop cannot restore it closes its own fd. Returns true when the
 * loops should restore. */
bool nx_handover_check(ngws_server_t *srv) {
    nx_rbuf_t r = { (const unsigned char *) srv->cfg.restore, srv->cfg.restore_len, false };
    if (!r.n) return false;
    const unsigned char *magic = nx_get(&r, 4);
    uint32_t ver = nx_get_u32(&r), n = nx_get_u32(&r);
    if (r.bad || memcmp(magic, "NGHO", 4) != 0) {
        fprintf(stderr, "ngws: the handover state is unreadable, its connections are lost\n");
        return false;
    }
    bool ok = ver >= NGWS_HANDOVER_READS_MIN && ver <= HO_VERSION;
    if (!ok) {
        fprintf(stderr, "ngws: handover state version %u (this image reads %u-%u): closing its %u connection(s)\n", ver, NGWS_HANDOVER_READS_MIN, HO_VERSION, n);
        for (uint32_t i = 0; i < n && !r.bad; i++) { int fd = (int) nx_get_u32(&r); if (!r.bad && fd > 2) close(fd); }
    }
    return ok;
}
