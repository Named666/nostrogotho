/* ngws_send - send queue (see ngws_internal.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ngws_internal.h"
#include <time.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "platform/ng_alloc.h"
#include "ws_proto.h"

/* ------------------------------------------------------------- frames --- */
size_t ngws_frame_overhead(size_t len) { return len < 126 ? 2 : len <= 0xFFFF ? 4 : 10; }


size_t ngws_frame_build(void *out, int op, const void *data, size_t len) {
    size_t h = ws_frame_header((unsigned char *) out, op, len);
    memcpy((char *) out + h, data, len);
    return h + len;
}

/* ------------------------------------------------------------- output --- */
/* Output model
 *   During a loop iteration every send becomes an iovec node on the socket's
 *   queue. Node bytes live in the loop arena (copied once, contiguous, reused
 *   every iteration so it stays in cache) or, for ngws_send_shared(), point at
 *   caller memory shared by many sockets (zero copy broadcast). At the end of
 *   the iteration each dirty socket is flushed with one writev(). Whatever the
 *   kernel does not take is copied into the socket's private backlog buffer
 *   (obuf); while a backlog exists, new sends append to it to keep order. */
const nx_io_t nx_io_empty;

bool nx_io_own(sockx_t *x) {
    if (nx_io_private(x)) return true;
    nx_io_t *io = (nx_io_t *) calloc(1, sizeof(*io));
    if (!io) return false;
    x->io = io;
    return true;
}

void nx_io_trim(sockx_t *x) {
    nx_io_t *io = x->io;
    if (io == &nx_io_empty || io->rbuf || io->msg || io->obuf || io->skip) return;
    free(io);
    x->io = (nx_io_t *) (void *) &nx_io_empty;
}

bool nx_set_add(xset_t *s, sockx_t *x, uint32_t *pos) {
    if (*pos) return true;
    if (s->n == s->cap) {
        uint32_t nc = s->cap ? s->cap * 2 : 64;
        sockx_t **v = (sockx_t **) realloc(s->v, (size_t) nc * sizeof(*v));
        if (!v) return false;
        s->v = v; s->cap = nc;
    }
    s->v[s->n++] = x;
    *pos = s->n;
    return true;
}
void nx_set_del(xset_t *s, sockx_t *x, size_t pos_off) {
    uint32_t *pos = (uint32_t *) (void *) ((char *) x + pos_off);
    if (!*pos) return;
    sockx_t *last = s->v[--s->n];
    s->v[*pos - 1] = last;
    *(uint32_t *) (void *) ((char *) last + pos_off) = *pos;
    *pos = 0;
}

void nx_dirty_add(sockx_t *x) {
    if (x->dpos) return;
    if (!nx_set_add(&LOOP(x)->dirty, x, &x->dpos)) nx_flush(x);   /* no room: flush now (bytes are in place) */
}
void nx_dirty_del(sockx_t *x) {
    if (x->dpos) NX_SET_DEL(&LOOP(x)->dirty, x, dpos);
}

static void *arena_alloc(ngws_loop_t *l, size_t n);

void *ngws_loop_alloc_frame(ngws_loop_t *l, size_t n) { return arena_alloc(l, n); }

/* Unaligned bump allocation (frame bytes need no alignment), so that a
 * socket's consecutive frames in one iteration land back to back and can
 * be coalesced into a single iovec. */
static void *arena_alloc(ngws_loop_t *l, size_t n) {
    arena_chunk_t *c = l->arena_cur;
    if (c && c->used + n <= c->cap) { void *p = c->data + c->used; c->used += n; return p; }
    /* next chunk: reuse a retained one or allocate */
    arena_chunk_t *nc = c ? c->next : l->arena;
    if (nc && nc->cap >= n) { nc->used = n; l->arena_cur = nc; return nc->data; }
    size_t cap = n > ARENA_CHUNK ? n : ARENA_CHUNK;
    arena_chunk_t *a = (arena_chunk_t *) ng_malloc_add(sizeof(*a), cap);
    if (!a) return NULL;
    a->cap = cap; a->used = n;
    if (c) { a->next = c->next; c->next = a; } else { a->next = l->arena; l->arena = a; }
    l->arena_cur = a;
    return a->data;
}

void nx_arena_reset(ngws_loop_t *l) {
    /* keep the first two standard chunks, free the rest (large/oversized) */
    int kept = 0;
    arena_chunk_t **pp = &l->arena;
    while (*pp) {
        arena_chunk_t *c = *pp;
        if (kept < 2 && c->cap == ARENA_CHUNK) { c->used = 0; kept++; pp = &c->next; }
        else { *pp = c->next; free(c); }
    }
    l->arena_cur = l->arena;
    l->n_nodes = 0;
}

/* After a second without output, hand the iteration scratch (arena, iovec
 * nodes, dirty set, defer list) back to malloc: an idle loop should cost
 * nothing beyond its sockets. Regrown on the next burst. */
void nx_loop_trim(ngws_loop_t *l, bool busy) {
    struct timespec ts;
#ifdef CLOCK_MONOTONIC_COARSE
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    int64_t now = (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (busy) { l->busy_ms = now; return; }
    if (now - l->busy_ms < 1000 || !(l->arena || l->nodes || l->dirty.v || l->defer || l->tls_buf)) return;
    while (l->arena) { arena_chunk_t *c = l->arena; l->arena = c->next; free(c); }
    l->arena_cur = NULL;
    free(l->nodes); l->nodes = NULL; l->cap_nodes = 0;
    free(l->dirty.v); l->dirty.v = NULL; l->dirty.cap = 0;
    free(l->defer); l->defer = NULL; l->cap_defer = 0;
    free(l->tls_buf); l->tls_buf = NULL;
#ifdef __GLIBC__
    if (l->srv->trim) malloc_trim(0);   /* freed heap pages are otherwise still resident */
#endif
}

static bool node_add(sockx_t *x, const void *p, size_t n) {
    ngws_loop_t *l = LOOP(x);
    /* join the dirty set first: the caller may fill the bytes only after we
     * return, so no immediate-flush fallback here */
    if (!x->dpos && !nx_set_add(&l->dirty, x, &x->dpos)) return false;
    if (l->n_nodes == l->cap_nodes) {
        if (l->cap_nodes > UINT32_MAX / 2) return false;          /* node index is 32-bit */
        uint32_t nc = l->cap_nodes ? l->cap_nodes * 2 : 4096;
        ionode_t *nn = (ionode_t *) ng_realloc_array(l->nodes, nc, sizeof(ionode_t));
        if (!nn) return false;
        l->nodes = nn; l->cap_nodes = nc;
    }
    uint32_t i = l->n_nodes++;
    l->nodes[i].p = p; l->nodes[i].len = n; l->nodes[i].next = 0;
    if (x->qtail) l->nodes[x->qtail - 1].next = i + 1; else x->qhead = i + 1;
    x->qtail = i + 1;
    x->qbytes += (uint32_t) n;
    return true;
}

/* Grow the private backlog so that `need` bytes fit after compaction.
 * Enforces the per-socket limit (max_backpressure) and the process-wide
 * budget (max_total_backlog): once the budget is exhausted a socket that
 * wants a backlog above the drain watermark is a slow reader and is refused
 * (the caller terminates it). Capacity is accounted, not bytes in use, so
 * the budget tracks real memory. */
static bool obuf_room(sockx_t *x, size_t n) {
    ngws_server_t *srv = SRV(x);
    if (!nx_io_own(x)) return false;
    size_t pending = x->io->olen - x->io->ooff;
    if (pending + n > srv->cfg.max_backpressure) { ng_atomic_fetch_add_explicit(&srv->closed_conn_limit, 1, NG_MO_RELAXED); return false; }
    if (x->io->olen + n <= x->io->ocap) return true;
    if (x->io->ooff) { memmove(x->io->obuf, x->io->obuf + x->io->ooff, pending); x->io->olen = (uint32_t) pending; x->io->ooff = 0; }
    size_t want;
    if (!ng_size_add(x->io->olen, n, &want)) return false;
    if (want <= x->io->ocap) return true;
    size_t nc = ng_grow_cap(x->io->ocap, want, 4096);
    size_t grow = nc - x->io->ocap;
    if (srv->cfg.max_total_backlog && pending + n > SEND_WATERMARK &&
        ng_atomic_load_explicit(&srv->backlog_total, NG_MO_RELAXED) + grow > srv->cfg.max_total_backlog) {
        ng_atomic_fetch_add_explicit(&srv->closed_total_limit, 1, NG_MO_RELAXED);
        return false;
    }
    if (!x->io->ocap && !nx_set_add(&LOOP(x)->blog, x, &x->bpos)) return false;   /* join the backlog set */
    char *nb = (char *) realloc(x->io->obuf, nc);
    if (!nb) { if (!x->io->ocap) NX_SET_DEL(&LOOP(x)->blog, x, bpos); return false; }
    ng_atomic_fetch_add_explicit(&srv->backlog_total, grow, NG_MO_RELAXED);
    x->io->obuf = nb; x->io->ocap = (uint32_t) nc;
    return true;
}

/* Append to the private backlog buffer. */
static bool backlog_append(sockx_t *x, const void *p, size_t n) {
    if (!obuf_room(x, n)) return false;
    memcpy(x->io->obuf + x->io->olen, p, n); x->io->olen += (uint32_t) n;
    return true;
}

bool nx_backlog_restore(sockx_t *x, const void *p, size_t n) { return backlog_append(x, p, n); }

void nx_out_release(sockx_t *x) {
    if (!nx_io_private(x)) return;
    if (x->io->ocap) {
        ng_atomic_fetch_sub_explicit(&SRV(x)->backlog_total, x->io->ocap, NG_MO_RELAXED);
        NX_SET_DEL(&LOOP(x)->blog, x, bpos);
    }
    free(x->io->obuf);
    x->io->obuf = NULL; x->io->olen = x->io->ooff = x->io->ocap = 0;
    nx_io_trim(x);
}

/* Reserve n writable bytes for this socket's output. NULL = limit/oom (socket terminated). */
char *nx_out_reserve(sockx_t *x, size_t n) {
    if (x->io->olen > x->io->ooff && !x->tls) {            /* backlog: keep order (TLS: the backlog is sealed records; queue, sealed at flush) */
        if (!obuf_room(x, n)) goto fail;
        char *p = x->io->obuf + x->io->olen; x->io->olen += (uint32_t) n;
        return p;
    }
    if (x->qbytes + n > SRV(x)->cfg.max_backpressure) { ng_atomic_fetch_add_explicit(&SRV(x)->closed_conn_limit, 1, NG_MO_RELAXED); goto fail; }
    ngws_loop_t *l = LOOP(x);
    arena_chunk_t *c = l->arena_cur;
    if (x->qtail && c && c->used + n <= c->cap) {
        ionode_t *t = &l->nodes[x->qtail - 1];
        if ((const unsigned char *) t->p + t->len == c->data + c->used) {   /* extend our tail iovec */
            char *p = (char *) c->data + c->used;
            c->used += n; t->len += n; x->qbytes += (uint32_t) n;
            return p;
        }
    }
    char *p = (char *) arena_alloc(l, n);
    if (!p || !node_add(x, p, n)) goto fail;
    return p;
fail:
    ngws_terminate((ngws_socket_t *) S(x));
    return NULL;
}

void nx_shutdown(sockx_t *x) {
    if (x->tls) nx_tls_close_notify(x);
    us_socket_shutdown(0, S(x));
}

/* TLS: seal queued nodes from (*j, *off) into records in buf (at most cap
 * bytes, records of up to 16 KiB plaintext). Returns the bytes produced. */
static size_t tls_seal_some(sockx_t *x, ngws_loop_t *l, uint32_t *j, size_t *off, unsigned char *buf, size_t cap) {
    size_t used = 0, ov = nx_tls_overhead(x);
    while (*j && used + ov < cap) {
        unsigned char *rec = buf + used, *p = nx_tls_payload(x, rec);
        size_t room = cap - used - ov, n = 0;
        if (room > NX_TLS_MAX_PLAIN) room = NX_TLS_MAX_PLAIN;
        while (*j && n < room) {
            const ionode_t *nd = &l->nodes[*j - 1];
            size_t k = nd->len - *off;
            if (k > room - n) k = room - n;
            memcpy(p + n, (const char *) nd->p + *off, k); n += k; *off += k;
            if (*off == nd->len) { *j = nd->next; *off = 0; }
        }
        if (!n) break;
        used += nx_tls_seal(x, rec, n);
    }
    return used;
}

/* nx_flush for a TLS socket. The backlog (obuf) holds sealed records: a
 * record's sequence number is spent when it is sealed, so it must go out
 * before anything sealed later. Queued nodes are sealed into the loop's
 * scratch buffer and sent; what the kernel does not take, and every node
 * after it, is sealed into the backlog (nodes live only for this
 * iteration). */
static bool tls_flush(sockx_t *x) {
    struct us_socket_t *s = S(x);
    ngws_loop_t *l = LOOP(x);
    if (nx_tls_handshaking(x)) {                        /* nothing can be sealed yet */
        if (x->qhead) { x->qhead = x->qtail = 0; x->qbytes = 0; ngws_terminate((ngws_socket_t *) s); return false; }
        return true;
    }
    while (x->io->ooff < x->io->olen) {                 /* backlog first */
        size_t n = x->io->olen - x->io->ooff;
        int w = us_socket_write(0, s, x->io->obuf + x->io->ooff, n > 0x40000000 ? 0x40000000 : (int) n, 0);
        if (w <= 0) break;
        x->io->ooff += (uint32_t) w;
        if ((size_t) w < n) break;
    }
    bool blocked = x->io->ooff < x->io->olen, armed = blocked;   /* us_socket_write armed the writable poll */
    if (!blocked && x->io->obuf) {
        nx_out_release(x);
        if (x->state == ST_WS && SRV(x)->cfg.on_drain) SRV(x)->cfg.on_drain((ngws_socket_t *) s);
    }
    if (x->qhead) {
        if (!l->tls_buf && !(l->tls_buf = (unsigned char *) malloc(NX_TLS_SCRATCH))) {
            x->qhead = x->qtail = 0; x->qbytes = 0; ngws_terminate((ngws_socket_t *) s); return false;
        }
        int fd = (int) (intptr_t) us_socket_get_native_handle(0, s);
        uint32_t j = x->qhead; size_t off = 0;
        while (j) {
            size_t n = tls_seal_some(x, l, &j, &off, l->tls_buf, NX_TLS_SCRATCH);
            if (!n) break;
            size_t done = 0;
            if (!blocked) {
                ssize_t w = us_socket_is_closed(0, s) || us_socket_is_shut_down(0, s) ? -1 : send(fd, l->tls_buf, n, MSG_NOSIGNAL);
                if (w == (ssize_t) n) continue;
                if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    x->qhead = x->qtail = 0; x->qbytes = 0; ngws_terminate((ngws_socket_t *) s); return false;
                }
                done = w > 0 ? (size_t) w : 0;
                blocked = true;
            }
            if (!backlog_append(x, l->tls_buf + done, n - done)) {
                x->qhead = x->qtail = 0; x->qbytes = 0; ngws_terminate((ngws_socket_t *) s); return false;
            }
        }
        x->qhead = x->qtail = 0; x->qbytes = 0;
    }
    if (blocked) {
        if (!armed) {                                   /* let uSockets arm the writable poll */
            int w2 = us_socket_write(0, s, x->io->obuf + x->io->ooff, (int) (x->io->olen - x->io->ooff), 0);
            if (w2 > 0) x->io->ooff += (uint32_t) w2;
            if (x->io->ooff == x->io->olen) { nx_out_release(x); blocked = false; }
        }
        if (blocked) return false;
    }
    if (x->shutdown_after_flush && !us_socket_is_closed(0, s)) nx_shutdown(x);
    return true;
}

/* Write pending output. Returns true if everything was flushed. */
bool nx_flush(sockx_t *x) {
    struct us_socket_t *s = S(x);
    ngws_loop_t *l = LOOP(x);
    if (x->tls) return tls_flush(x);
    while (x->io->ooff < x->io->olen) {                     /* backlog first */
        size_t n = x->io->olen - x->io->ooff;
        int w = us_socket_write(0, s, x->io->obuf + x->io->ooff, n > 0x40000000 ? 0x40000000 : (int) n, 0);
        if (w <= 0) break;
        x->io->ooff += (uint32_t) w;
        if ((size_t) w < n) break;
    }
    if (x->io->ooff < x->io->olen) {
        /* still backlogged: move queued nodes behind it */
        for (uint32_t i = x->qhead; i; i = l->nodes[i - 1].next)
            if (!backlog_append(x, l->nodes[i - 1].p, l->nodes[i - 1].len)) { x->qhead = x->qtail = 0; x->qbytes = 0; ngws_terminate((ngws_socket_t *) s); return false; }
        x->qhead = x->qtail = 0; x->qbytes = 0;
        return false;
    }
    if (x->io->obuf) {
        nx_out_release(x);
        if (x->state == ST_WS && SRV(x)->cfg.on_drain) SRV(x)->cfg.on_drain((ngws_socket_t *) s);
    }
    if (x->qhead) {
        int fd = (int) (intptr_t) us_socket_get_native_handle(0, s);
        uint32_t i = x->qhead;
        while (i) {
            struct iovec iov[64]; int k = 0; size_t want = 0;
            uint32_t j = i;
            for (; j && k < 64; j = l->nodes[j - 1].next, k++) {
                iov[k].iov_base = (void *) l->nodes[j - 1].p; iov[k].iov_len = l->nodes[j - 1].len; want += iov[k].iov_len;
            }
            /* one iovec (the common case: a socket's frames coalesce): send() skips the iovec import */
            ssize_t w = us_socket_is_closed(0, s) || us_socket_is_shut_down(0, s) ? -1 :
                        k == 1 ? send(fd, iov[0].iov_base, iov[0].iov_len, MSG_NOSIGNAL) : writev(fd, iov, k);
            if (w == (ssize_t) want) { i = j; continue; }
            /* partial: copy the unsent rest of this batch and all later nodes to the backlog */
            size_t done = w > 0 ? (size_t) w : 0;
            bool ok = true;
            for (int m = 0; m < k && ok; m++) {
                if (done >= iov[m].iov_len) { done -= iov[m].iov_len; continue; }
                ok = backlog_append(x, (char *) iov[m].iov_base + done, iov[m].iov_len - done);
                done = 0;
            }
            for (; j && ok; j = l->nodes[j - 1].next) ok = backlog_append(x, l->nodes[j - 1].p, l->nodes[j - 1].len);
            x->qhead = x->qtail = 0; x->qbytes = 0;
            if (!ok) { ngws_terminate((ngws_socket_t *) s); return false; }
            if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { ngws_terminate((ngws_socket_t *) s); return false; }
            /* let uSockets arm the writable poll */
            if (x->io->olen > x->io->ooff) {
                int w2 = us_socket_write(0, s, x->io->obuf + x->io->ooff, (int) (x->io->olen - x->io->ooff), 0);
                if (w2 > 0) x->io->ooff += (uint32_t) w2;
                if (x->io->ooff == x->io->olen) { nx_out_release(x); break; }
            }
            return false;
        }
        x->qhead = x->qtail = 0; x->qbytes = 0;
    }
    if (x->shutdown_after_flush && !us_socket_is_closed(0, s)) nx_shutdown(x);
    return true;
}

static int send_status(sockx_t *x) {
    return (x->io->olen - x->io->ooff) + x->qbytes > SEND_WATERMARK ? NGWS_SEND_BACKPRESSURE : NGWS_SEND_OK;
}

/* Large frame with nothing queued ahead of it: write it straight from the
 * caller's buffer (header + payload in one writev) instead of copying it
 * into the arena first; only what the kernel does not take is copied, to
 * the backlog. Saves one full copy per large message. Smaller frames keep
 * the arena path so a socket's frames coalesce into one writev. */
static int send_direct(sockx_t *x, int op, const void *data, size_t len) {
    struct us_socket_t *s = S(x);
    unsigned char hdr[10];
    size_t h = ws_frame_header(hdr, op, len), total = h + len;
    if (total > SRV(x)->cfg.max_backpressure) { ng_atomic_fetch_add_explicit(&SRV(x)->closed_conn_limit, 1, NG_MO_RELAXED); ngws_terminate((ngws_socket_t *) s); return NGWS_SEND_DROPPED; }
    struct iovec iov[2] = { { hdr, h }, { (void *) data, len } };
    ssize_t w = writev((int) (intptr_t) us_socket_get_native_handle(0, s), iov, 2);
    if (w == (ssize_t) total) return NGWS_SEND_OK;
    if (w < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { ngws_terminate((ngws_socket_t *) s); return NGWS_SEND_DROPPED; }
        w = 0;
    }
    size_t done = (size_t) w;
    bool ok = done < h ? backlog_append(x, hdr + done, h - done) && backlog_append(x, data, len)
                       : backlog_append(x, (const char *) data + (done - h), len - (done - h));
    if (!ok) { ngws_terminate((ngws_socket_t *) s); return NGWS_SEND_DROPPED; }
    /* let uSockets arm the writable poll (on_writable drains the backlog) */
    int w2 = us_socket_write(0, s, x->io->obuf + x->io->ooff, (int) (x->io->olen - x->io->ooff), 0);
    if (w2 > 0) x->io->ooff += (uint32_t) w2;
    if (x->io->ooff == x->io->olen) { nx_out_release(x); return NGWS_SEND_OK; }
    return send_status(x);
}

int nx_queue_frame(sockx_t *x, int op, const void *data, size_t len) {
    if (len >= DIRECT_MIN && !x->tls && !x->qhead && x->io->olen == x->io->ooff && !us_socket_is_closed(0, S(x)) &&
        !us_socket_is_shut_down(0, S(x)))
        return send_direct(x, op, data, len);
    char *p = nx_out_reserve(x, len + ngws_frame_overhead(len));
    if (!p) return NGWS_SEND_DROPPED;
    size_t h = ws_frame_header((unsigned char *) p, op, len);
    memcpy(p + h, data, len);
    return send_status(x);
}

int ngws_send(ngws_socket_t *ws, const void *data, size_t len, int opcode) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    sockx_t *x = X(s);
    if (x->state != ST_WS) return NGWS_SEND_DROPPED;
    return nx_queue_frame(x, opcode, data, len);
}

int ngws_send_raw3(ngws_socket_t *ws, const void *a, size_t an, const void *b, size_t bn, const void *c, size_t cn) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    sockx_t *x = X(s);
    if (x->state != ST_WS) return NGWS_SEND_DROPPED;
    char *p = nx_out_reserve(x, an + bn + cn);
    if (!p) return NGWS_SEND_DROPPED;
    memcpy(p, a, an); memcpy(p + an, b, bn); memcpy(p + an + bn, c, cn);
    return send_status(x);
}

int ngws_send_shared(ngws_socket_t *ws, const void *frame, size_t len) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    sockx_t *x = X(s);
    if (x->state != ST_WS) return NGWS_SEND_DROPPED;
    if (x->io->olen > x->io->ooff && !x->tls) {
        if (!backlog_append(x, frame, len)) { ngws_terminate(ws); return NGWS_SEND_DROPPED; }
        nx_dirty_add(x);
    } else {
        if (x->qbytes + len > SRV(x)->cfg.max_backpressure) { ng_atomic_fetch_add_explicit(&SRV(x)->closed_conn_limit, 1, NG_MO_RELAXED); ngws_terminate(ws); return NGWS_SEND_DROPPED; }
        ionode_t *t = x->qtail ? &LOOP(x)->nodes[x->qtail - 1] : NULL;
        if (t && (const char *) t->p + t->len == (const char *) frame) { t->len += len; x->qbytes += (uint32_t) len; }  /* contiguous: one iovec */
        else if (!node_add(x, frame, len)) { ngws_terminate(ws); return NGWS_SEND_DROPPED; }
    }
    return send_status(x);
}

void ngws_loop_defer(ngws_loop_t *l, void (*fn)(void *), void *arg) {
    if (l->n_defer == l->cap_defer) {
        uint32_t nc = l->cap_defer ? l->cap_defer * 2 : 256;
        defer_t *nd = l->cap_defer > UINT32_MAX / 2 ? NULL : (defer_t *) ng_realloc_array(l->defer, nc, sizeof(defer_t));
        if (!nd) { fn(arg); return; }      /* cannot defer: caller must not rely on it then */
        l->defer = nd; l->cap_defer = nc;
    }
    l->defer[l->n_defer].fn = fn; l->defer[l->n_defer].arg = arg; l->n_defer++;
}

void nx_close_after_flush(sockx_t *x) {
    x->state = ST_CLOSING;
    x->shutdown_after_flush = 1;
    if (x->io->olen == x->io->ooff && !x->qbytes) { if (!us_socket_is_closed(0, S(x))) nx_shutdown(x); }
    else nx_dirty_add(x);
    us_socket_timeout(0, S(x), 8);      /* don't wait forever for the peer's FIN */
}

/* Server-initiated WebSocket close: send the close frame, then wait (up to
 * 8 s) for the peer to finish its close handshake and FIN instead of sending
 * our FIN at once; a client still writing a large message would otherwise
 * see its write fail. Input is discarded meanwhile. */
static void close_wait_peer(sockx_t *x) {
    x->state = ST_CLOSING;
    x->drain = 1;
    if (nx_io_private(x)) x->io->rlen = 0;
    if (x->io->olen > x->io->ooff || x->qbytes) nx_dirty_add(x);
    us_socket_timeout(0, S(x), 8);
}

void nx_ws_fail(sockx_t *x, int code) {
    if (x->state == ST_WS) {
        unsigned char b[2] = { (unsigned char) (code >> 8), (unsigned char) code };
        nx_queue_frame(x, NGWS_OP_CLOSE, b, 2);
        if (!us_socket_is_closed(0, S(x))) close_wait_peer(x);
        return;
    }
    if (!us_socket_is_closed(0, S(x))) nx_close_after_flush(x);
}

void ngws_close(ngws_socket_t *ws, int code, const char *reason) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    sockx_t *x = X(s);
    if (x->state != ST_WS || us_socket_is_closed(0, s)) return;
    unsigned char b[125];
    size_t rl = reason ? strlen(reason) : 0; if (rl > 123) rl = 123;
    b[0] = (unsigned char) (code >> 8); b[1] = (unsigned char) code;
    if (rl) memcpy(b + 2, reason, rl);
    nx_queue_frame(x, NGWS_OP_CLOSE, b, 2 + rl);
    if (!us_socket_is_closed(0, s)) close_wait_peer(x);
}

void ngws_terminate(ngws_socket_t *ws) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    if (!us_socket_is_closed(0, s)) us_socket_close(0, s, 0, NULL);
}
