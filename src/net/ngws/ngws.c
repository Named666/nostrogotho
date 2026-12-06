/* ngws - see ngws.h. MIT, in-tree. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ngws_internal.h"

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define NGWS_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define NGWS_SANITIZED 1
#endif
#endif
#ifndef NGWS_SANITIZED
#define NGWS_SANITIZED 0
#endif

#include <stdlib.h>
#ifdef __GLIBC__
/* glibc's own entry point (malloc is an alias of it). Weak: absent -> no trim. */
extern void *__libc_malloc(size_t n) __attribute__((weak));
/* Runtime check that glibc malloc is the allocator: a preloaded allocator
 * (jemalloc, mimalloc, a sanitizer) interposes malloc, so the address the
 * dynamic linker binds for malloc is no longer glibc's. */
static bool glibc_malloc_active(void) {
    void *(*volatile m)(size_t) = malloc;
    return !NGWS_SANITIZED && __libc_malloc && m == __libc_malloc;
}
#endif

#include <arpa/inet.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <pthread.h>
#include <signal.h>
#include "platform/ng_atomic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>

#include "libusockets.h"
#include "internal/internal.h"          /* LIBUS_SOCKET_READABLE/WRITABLE for read pausing */
#include "platform/ng_alloc.h"

size_t ngws_buffered(ngws_socket_t *ws) { sockx_t *x = X((struct us_socket_t *) ws); return x->io->olen - x->io->ooff + x->qbytes; }
void *ngws_user(ngws_socket_t *ws) { return (char *) X((struct us_socket_t *) ws) + USER_OFF; }
ngws_loop_t *ngws_socket_loop(ngws_socket_t *ws) { return LOOP(X((struct us_socket_t *) ws)); }

int ngws_remote_address(ngws_socket_t *ws, char *buf, size_t cap) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    char ip[16]; int iplen = sizeof(ip);
    char txt[64] = "";
    us_socket_remote_address(0, s, ip, &iplen);
    if (iplen == 4) inet_ntop(AF_INET, ip, txt, sizeof(txt));
    else if (iplen == 16) inet_ntop(AF_INET6, ip, txt, sizeof(txt));
    /* "[v6]:port": a bare v6 address followed by ":port" is ambiguous. */
    return snprintf(buf, cap, iplen == 16 ? "[%s]:%d" : "%s:%d", txt, us_socket_remote_port(0, s));
}


/* ------------------------------------------------------ read pausing ---
 * A paused socket's frames are not parsed: input that still arrives (one
 * read at most, see nx_read_off) is kept in rbuf, and the poll stops asking
 * for readability, so further input waits in the kernel (TCP flow control
 * pushes back on the client). */
#define NX_READABLE ((int) LIBUS_SOCKET_READABLE)
#define NX_WRITABLE ((int) LIBUS_SOCKET_WRITABLE)
void nx_read_off(sockx_t *x) {
    struct us_poll_t *p = (struct us_poll_t *) S(x);          /* the poll is the socket's first member */
    int ev = us_poll_events(p);
    if (ev & NX_READABLE) us_poll_change(p, LOOP(x)->loop, ev & NX_WRITABLE);
}

static void paused_del(sockx_t *x) {
    if (!x->ppos) return;
    NX_SET_DEL(&LOOP(x)->paused, x, ppos);
}

void ngws_pause(ngws_socket_t *ws) {
    sockx_t *x = X((struct us_socket_t *) ws);
    if (x->ppos || x->state != ST_WS) return;
    if (!nx_set_add(&LOOP(x)->paused, x, &x->ppos)) return;   /* no room: keep reading */
    nx_read_off(x);
}

bool ngws_paused(ngws_socket_t *ws) { return X((struct us_socket_t *) ws)->ppos != 0; }

void ngws_resume(ngws_socket_t *ws) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    sockx_t *x = X(s);
    if (!x->ppos || LOOP(x)->frozen) return;      /* frozen for a live restart: stays paused */
    paused_del(x);
    if (x->state != ST_WS || us_socket_is_closed(0, s)) return;
    struct us_poll_t *p = (struct us_poll_t *) s;
    us_poll_change(p, LOOP(x)->loop, us_poll_events(p) | NX_READABLE);
    if (x->io->rlen && !x->in_data) {                  /* frames that arrived while paused */
        x->in_data = 1;
        nx_ws_feed(x, NULL, 0);
        x->in_data = 0;
        if (us_socket_is_closed(0, s)) { nx_free_inputs(x); return; }
    }
}

void ngws_loop_foreach_paused(ngws_loop_t *l, void (*fn)(ngws_socket_t *ws, void *arg), void *arg) {
    /* backwards: fn may remove the current socket (the last one moves into its place, already visited) */
    for (uint32_t i = l->paused.n; i-- > 0;) if (i < l->paused.n) fn((ngws_socket_t *) S(l->paused.v[i]), arg);
}

void ngws_loop_foreach_ws(ngws_loop_t *l, void (*fn)(ngws_socket_t *ws, void *arg), void *arg) {
    if (!l->ctx) return;
    for (struct us_socket_t *s = l->ctx->head_sockets, *nx; s; s = nx) {
        nx = s->next;                           /* fn may close s (it leaves the list) */
        if (!us_socket_is_closed(0, s) && X(s)->state == ST_WS) fn((ngws_socket_t *) s, arg);
    }
}

/* Bytes of the HTTP / WebSocket stream: straight from TCP, or the
 * plaintext of opened TLS records (ngws_tls.c), possibly several calls per
 * read. */
void nx_plain_input(sockx_t *x, unsigned char *data, size_t length) {
    struct us_socket_t *s = S(x);
    if (!length || x->state == ST_CLOSED || x->state == ST_HTTP_WAIT) return;
    if (x->state == ST_CLOSING) {
        if (x->drain) nx_drain_input(x, data, length);
        return;
    }
    if (x->state == ST_HTTP) {
        if (!nx_io_own(x)) { us_socket_close(0, s, 0, NULL); return; }
        if (x->io->rlen + length > x->io->rcap) {        /* header block: bounded by MAX_HTTP_HEADER */
            size_t nc = ng_grow_cap(x->io->rcap, x->io->rlen + length, 1024);
            unsigned char *nb = (unsigned char *) realloc(x->io->rbuf, nc);
            if (!nb) { us_socket_close(0, s, 0, NULL); return; }
            x->io->rbuf = nb; x->io->rcap = (uint32_t) nc;
        }
        memcpy(x->io->rbuf + x->io->rlen, data, length); x->io->rlen += (uint32_t) length;
        long used = nx_handle_http(x, (const char *) x->io->rbuf, x->io->rlen);
        if (used > 0 && !us_socket_is_closed(0, s) && x->state == ST_WS) {
            if (LOOP(x)->frozen) nx_freeze_sock(x);  /* upgraded during a live restart's freeze */
            if (us_socket_is_closed(0, s)) return;
            size_t rest = x->io->rlen - (size_t) used;
            unsigned char *hb = x->io->rbuf;
            x->io->rbuf = NULL; x->io->rlen = x->io->rcap = 0;
            if (rest) nx_ws_feed(x, hb + used, rest);
            free(hb);
            if (!us_socket_is_closed(0, s)) nx_io_trim(x);
        }
    } else {
        x->ping_sent = 0;
        if (SRV(x)->cfg.idle_timeout) us_socket_timeout(0, s, SRV(x)->cfg.idle_timeout);
        nx_ws_feed(x, data, length);
    }
}

static struct us_socket_t *on_data(struct us_socket_t *s, char *data, int length) {
    sockx_t *x = X(s);
    if (length <= 0 || x->state == ST_CLOSED) return s;
    /* TLS: chosen by the first byte of a connection (a handshake record),
     * while credentials are installed; anything else is plain HTTP */
    if (!x->tls && x->state == ST_HTTP && !x->io->rlen && (unsigned char) data[0] == 0x16 &&
        ng_atomic_load_explicit(&SRV(x)->tls_on, NG_MO_RELAXED)) {
        if (!nx_tls_start(x)) return us_socket_close(0, s, 0, NULL);
    }
    if (!x->tls && x->state == ST_HTTP && !x->plain_ok) {
        x->plain_ok = 1;
        if (SRV(x)->cfg.plain_ok) {
            char peer[64];
            ngws_remote_address((ngws_socket_t *) s, peer, sizeof peer);
            if (!SRV(x)->cfg.plain_ok(peer)) {
                static const char msg[] = "This relay serves TLS only: connect with wss:// (or https://).\n";
                ngws_http_respond((ngws_socket_t *) s, "426 Upgrade Required", "Upgrade: TLS/1.2, HTTP/1.1\r\n", "text/plain", msg, sizeof msg - 1);
                if (x->dpos && !us_socket_is_closed(0, s)) { nx_dirty_del(x); nx_flush(x); }
                return s;
            }
        }
    }
    x->in_data = 1;
    if (x->tls) nx_tls_input(x, (unsigned char *) data, (size_t) length);
    else nx_plain_input(x, (unsigned char *) data, (size_t) length);
    x->in_data = 0;
    if (us_socket_is_closed(0, s)) { nx_free_inputs(x); return s; }
    /* Uncork: replies produced while handling this read go out now instead
     * of at the end of the loop iteration (lower latency; same writev
     * count, since a socket's frames from one read are already coalesced).
     * Sends from other sockets' callbacks/tasks still batch until loop_post. */
    if (x->dpos && SRV(x)->uncork) { nx_dirty_del(x); nx_flush(x); }
    return s;
}

static struct us_socket_t *on_writable(struct us_socket_t *s) {
    sockx_t *x = X(s);
    if (x->tls && nx_tls_handshaking(x)) {
        x->in_data = 1;
        bool done = nx_tls_writable(x);
        x->in_data = 0;
        if (us_socket_is_closed(0, s)) { nx_free_inputs(x); return s; }
        if (!done) return s;
    }
    bool had = x->io->olen > x->io->ooff || x->qbytes;
    if (nx_flush(x)) {
        nx_dirty_del(x);
        if (had && x->state == ST_WS && SRV(x)->cfg.on_drain) SRV(x)->cfg.on_drain((ngws_socket_t *) s);
    }
    return s;
}

static struct us_socket_t *on_open(struct us_socket_t *s, int is_client, char *ip, int ip_length) {
    (void) is_client; (void) ip; (void) ip_length;
    sockx_t *x = X(s);
    ngws_loop_t *l = *(ngws_loop_t **) us_loop_ext(us_socket_context_loop(0, us_socket_context(0, s)));
    memset(x, 0, USER_OFF + l->srv->cfg.user_size);
    x->io = (nx_io_t *) (void *) &nx_io_empty;
    us_socket_timeout(0, s, l->srv->cfg.handshake_timeout);
    return s;
}

static struct us_socket_t *on_close(struct us_socket_t *s, int code, void *reason) {
    (void) code; (void) reason;
    sockx_t *x = X(s);
    int was = x->state;
    if (was == ST_HTTP_WAIT) nx_http_later_detach(x);
    x->state = ST_CLOSED;
    paused_del(x);
    nx_dirty_del(x);
    nx_out_release(x);
    if (!x->in_data) nx_free_inputs(x);
    (void) was;
    if (x->opened && SRV(x)->cfg.on_close) SRV(x)->cfg.on_close((ngws_socket_t *) s, 1006);
    return s;
}

static struct us_socket_t *on_end(struct us_socket_t *s) { return us_socket_close(0, s, 0, NULL); }

static struct us_socket_t *on_timeout(struct us_socket_t *s) {
    sockx_t *x = X(s);
    unsigned it = SRV(x)->cfg.idle_timeout;
    if (x->state == ST_WS && it && x->ppos) {   /* we are not reading it: not idle */
        us_socket_timeout(0, s, it);
        return s;
    }
    if (x->state == ST_WS && it && !x->ping_sent) {
        x->ping_sent = 1;
        nx_queue_frame(x, NGWS_OP_PING, "", 0);
        us_socket_timeout(0, s, it);
        return s;
    }
    if (x->state == ST_WS && !it) return s;
    return us_socket_close(0, s, 0, NULL);
}
static struct us_socket_t *on_long_timeout(struct us_socket_t *s) { return s; }

/* ------------------------------------------------------------- loop ----- */
/* Load shedding: when the process-wide backlog passes 75% of
 * max_total_backlog, close this loop's slowest readers (largest backlog
 * first, only those above the drain watermark) until it is back under 50%.
 * Without this, a few clients that never read could pin the budget and keep
 * the relay refusing new work indefinitely. */
typedef struct { size_t pending; sockx_t *x; } shed_t;
static int shed_cmp(const void *a, const void *b) {
    size_t x = ((const shed_t *) a)->pending, y = ((const shed_t *) b)->pending;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void shed_sweep(ngws_loop_t *l) {
    ngws_server_t *srv = l->srv;
    size_t cap = srv->cfg.max_total_backlog;
    if (!cap || ng_atomic_load_explicit(&srv->backlog_total, NG_MO_RELAXED) < cap / 4 * 3) return;
    size_t n = l->blog.n, k = 0;
    shed_t *v = n ? (shed_t *) ng_malloc_array(n, sizeof(*v)) : NULL;
    if (!v) return;
    for (uint32_t i = 0; i < l->blog.n; i++) {
        sockx_t *x = l->blog.v[i];
        size_t p = x->io->olen - x->io->ooff + x->qbytes;
        if (p > SEND_WATERMARK) { v[k].pending = p; v[k].x = x; k++; }
    }
    qsort(v, k, sizeof(*v), shed_cmp);
    for (size_t i = 0; i < k && ng_atomic_load_explicit(&srv->backlog_total, NG_MO_RELAXED) > cap / 2; i++) {
        ng_atomic_fetch_add_explicit(&srv->closed_total_limit, 1, NG_MO_RELAXED);
        ngws_terminate((ngws_socket_t *) S(v[i].x));
    }
    free(v);
}

static void grace_done(ngws_loop_t *l);
static void loop_pre(struct us_loop_t *ul) { (void) ul; }
static void loop_post(struct us_loop_t *ul) {
    ngws_loop_t *l = *(ngws_loop_t **) us_loop_ext(ul);
    while (l->dirty.n) {
        sockx_t *x = l->dirty.v[l->dirty.n - 1];
        nx_dirty_del(x);
        if (!us_socket_is_closed(0, S(x))) nx_flush(x);   /* partial: writable event resumes */
    }
    shed_sweep(l);
    for (uint32_t i = 0; i < l->n_defer; i++) l->defer[i].fn(l->defer[i].arg);
    bool busy = l->n_defer || l->n_nodes || l->arena_cur != l->arena || (l->arena && l->arena->used);
    if (busy) nx_arena_reset(l);
    l->n_defer = 0;
    nx_loop_trim(l, busy);
    if (l->grace && !l->ctx->head_sockets) grace_done(l);     /* everyone answered: no need to wait */
    if (l->frozen && !l->settled) nx_loop_freeze_check(l);
}

/* Stop (the loop thread): close the listeners (a handover stop first keeps a
 * copy of each, so the kernel keeps queuing connections for the successor),
 * ask every WebSocket to close with 1001 and wait for the answers; what has
 * not answered after the grace period is closed, then the loop runs out of
 * polls. A TCP close with no Close frame would show a client 1006. */
static void grace_done(ngws_loop_t *l) {
    if (l->grace) { us_timer_close(l->grace); l->grace = NULL; }
}
static void grace_cb(struct us_timer_t *t) {
    ngws_loop_t *l = *(ngws_loop_t **) us_timer_ext(t);
    us_socket_context_close(0, l->ctx);
    grace_done(l);
}
void nx_close_listeners(ngws_loop_t *l) {
    ngws_server_t *srv = l->srv;
    const bool keep = ng_atomic_load(&srv->handover);
    for (int i = 0; i < l->n_ls; i++) {
        if (keep) {
            int fd = dup(us_poll_fd((struct us_poll_t *) l->ls[i]));      /* not close-on-exec: survives execve */
            int k = ng_atomic_fetch_add(&srv->n_exp, 1);
            if (fd >= 0 && k < MAX_LOOPS) srv->exp_fd[k] = fd; else if (fd >= 0) close(fd);
        }
        us_listen_socket_close(0, l->ls[i]);
    }
    free(l->ls); l->ls = NULL; l->n_ls = 0;
}
static void loop_stop_listening(ngws_loop_t *l) {
    if (!l->ctx || l->ctx_closed) return;
    l->ctx_closed = true;
    ngws_server_t *srv = l->srv;
    nx_close_listeners(l);
    unsigned n = 0;
    for (struct us_socket_t *s = l->ctx->head_sockets, *next; s; s = next, n++) {
        next = s->next;
        if (X(s)->state == ST_WS) ngws_close((ngws_socket_t *) s, 1001, "going away");
    }
    unsigned ms = srv->cfg.stop_grace_ms ? srv->cfg.stop_grace_ms : 1000;
    if (n && (l->grace = us_create_timer(l->loop, 0, sizeof(ngws_loop_t *))) != NULL) {
        *(ngws_loop_t **) us_timer_ext(l->grace) = l;
        us_timer_set(l->grace, grace_cb, (int) ms, 0);
    } else {
        us_socket_context_close(0, l->ctx);
    }
}

static void wakeup_cb(struct us_loop_t *ul) {
    ngws_loop_t *l = *(ngws_loop_t **) us_loop_ext(ul);
    ng_atomic_store(&l->wake_pending, false);
    pthread_mutex_lock(&l->mu);
    ngws_task_t *t = l->head;
    l->head = l->tail = NULL;
    pthread_mutex_unlock(&l->mu);
    while (t) { ngws_task_t *n = t->next; t->run(t, l); t = n; }
    if (ng_atomic_load(&l->srv->quiescing) && !l->quiescing) nx_loop_quiesce(l);
    if (ng_atomic_load(&l->srv->freezing) && !l->frozen) nx_loop_freeze(l);
    if (ng_atomic_load(&l->srv->stopping)) loop_stop_listening(l);
}

void ngws_loop_post(ngws_loop_t *l, ngws_task_t *t) {
    t->next = NULL;
    pthread_mutex_lock(&l->mu);
    if (l->tail) l->tail->next = t; else l->head = t;
    l->tail = t;
    pthread_mutex_unlock(&l->mu);
    if (!ng_atomic_exchange(&l->wake_pending, true)) us_wakeup_loop(l->loop);
}

int ngws_loop_index(ngws_loop_t *l) { return l->idx; }

static void *loop_thread(void *arg) {
    ngws_loop_t *l = (ngws_loop_t *) arg;
#ifdef __linux__
    char name[16]; snprintf(name, sizeof(name), "ng-io-%d", l->idx);
    pthread_setname_np(pthread_self(), name);
#endif
    if (l->srv->cfg.on_loop_start) l->srv->cfg.on_loop_start(l);
    /* A stop that arrived while later loops were still being created (the
     * first listeners already accept) skipped them in ngws_server_stop:
     * stopping was stored before it read the not-yet-set loop pointer, so it
     * is visible here. Without this check those loops never exited. */
    if (l->srv->restore_ok) nx_loop_restore(l);   /* live restart: the previous image's connections */
    nx_restore_barrier(l);                         /* every loop restored (or had nothing): cfg.on_restored */
    if (ng_atomic_load(&l->srv->quiescing)) nx_loop_quiesce(l);
    if (ng_atomic_load(&l->srv->freezing)) nx_loop_freeze(l);
    if (ng_atomic_load(&l->srv->stopping)) loop_stop_listening(l);
    us_loop_run(l->loop);
    if (l->srv->cfg.on_loop_stop) l->srv->cfg.on_loop_stop(l);
    return NULL;
}

/* ------------------------------------------------------------- server --- */
ngws_server_t *ngws_server_create(const ngws_config_t *cfg) {
    ngws_server_t *srv = (ngws_server_t *) calloc(1, sizeof(*srv));
    if (!srv) return NULL;
    srv->cfg = *cfg;
    pthread_mutex_init(&srv->tls_mu, NULL);
#ifdef __GLIBC__
    /* Large frames / backlogs (64 KiB .. max_payload) would otherwise be
     * mmap'd and munmap'd per message by glibc (threshold 128 KiB), paying
     * page faults on every large send/receive. Serve them from the heap and
     * keep freed memory for reuse. NGWS_NO_MALLOPT=1 leaves glibc alone. */
    { const char *nm = getenv("NGWS_NO_MALLOPT"); if (!nm || strcmp(nm, "1") != 0) {
        mallopt(M_MMAP_THRESHOLD, (int) (srv->cfg.max_payload + (1u << 20) < (1u << 30) ? srv->cfg.max_payload + (1u << 20) : (1u << 30)));
        mallopt(M_TRIM_THRESHOLD, 256 << 20);
        /* malloc_trim walks glibc's arenas: only when glibc malloc is the
         * allocator. A sanitizer or a preloaded allocator replaces malloc
         * and can leave those arenas uninitialised (malloc_trim then
         * crashes); NGWS_NO_MALLOPT=1 also turns it off. */
        srv->trim = glibc_malloc_active();
    } }
#endif
    { const char *c = getenv("NGWS_CORK"); srv->uncork = !(c && strcmp(c, "1") == 0); }
    if (!srv->cfg.max_payload) srv->cfg.max_payload = 16u << 20;
    if (!srv->cfg.max_backpressure) srv->cfg.max_backpressure = 16u << 20;
    /* per-socket sizes are 32-bit (sockx_t) */
    if (srv->cfg.max_payload > (1u << 30)) srv->cfg.max_payload = 1u << 30;
    if (srv->cfg.max_backpressure > (1u << 30)) srv->cfg.max_backpressure = 1u << 30;
    if (!srv->cfg.handshake_timeout) srv->cfg.handshake_timeout = 12;
    srv->n_loops = cfg->loops > 0 ? (cfg->loops > MAX_LOOPS ? MAX_LOOPS : cfg->loops) : 1;
    return srv;
}

/* SO_REUSEPORT (used so every loop can accept) would also let a second
 * process silently share the port. Probe with a plain bind first. */
static bool port_free(const char *host, int port) {
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    bool v6 = fd >= 0;
    if (!v6) fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return true;
    int one = 1, zero = 0;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int r;
    if (v6 && !host) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
        struct sockaddr_in6 a; memset(&a, 0, sizeof(a));
        a.sin6_family = AF_INET6; a.sin6_port = htons((uint16_t) port); a.sin6_addr = in6addr_any;
        r = bind(fd, (struct sockaddr *) &a, sizeof(a));
    } else {
        if (v6) { close(fd); fd = socket(AF_INET, SOCK_STREAM, 0); setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)); }
        struct sockaddr_in a; memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET; a.sin_port = htons((uint16_t) port);
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (host) inet_pton(AF_INET, host, &a.sin_addr);
        r = bind(fd, (struct sockaddr *) &a, sizeof(a));
    }
    bool ok = r == 0 || errno != EADDRINUSE;
    close(fd);
    return ok;
}

/* A socket bound to a kernel-chosen port, SO_REUSEPORT so the loops can
 * listen on the same port, same address family as port_free / uSockets
 * (IPv6 any, dual stack, unless host is given). fd, or -1. */
static int reserve_port(const char *host, int *port) {
    int one = 1, zero = 0;
    int fd = host ? -1 : socket(AF_INET6, SOCK_STREAM, 0);
    if (fd >= 0) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in6 a; memset(&a, 0, sizeof(a));
        a.sin6_family = AF_INET6; a.sin6_addr = in6addr_any;
        socklen_t al = sizeof(a);
        if (bind(fd, (struct sockaddr *) &a, sizeof(a)) == 0 && getsockname(fd, (struct sockaddr *) &a, &al) == 0) {
            *port = ntohs(a.sin6_port);
            return fd;
        }
        close(fd);
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (host && inet_pton(AF_INET, host, &a.sin_addr) != 1) { close(fd); return -1; }
    socklen_t al = sizeof(a);
    if (bind(fd, (struct sockaddr *) &a, sizeof(a)) == 0 && getsockname(fd, (struct sockaddr *) &a, &al) == 0) {
        *port = ntohs(a.sin_port);
        return fd;
    }
    close(fd);
    return -1;
}

/* Effective listen backlog: configured, else the kernel maximum
 * (net.core.somaxconn), else 4096. Values above somaxconn are capped by the
 * kernel, so the result is also capped here to report the real value. */
int ngws_listen_backlog(const ngws_config_t *cfg) {
    int max = 0;
    FILE *f = fopen("/proc/sys/net/core/somaxconn", "r");
    if (f) { if (fscanf(f, "%d", &max) != 1) max = 0; fclose(f); }
    int b = cfg->listen_backlog > 0 ? cfg->listen_backlog : max > 0 ? max : 4096;
    if (max > 0 && b > max) b = max;
    return b;
}

/* Inherited listening sockets (a restart): all must be listening sockets
 * bound to one port. Returns the count to use, 0 to bind as usual; closes
 * what it does not use. */
static int adopt_inherited(ngws_server_t *srv, int *fds) {
    int n = srv->cfg.n_inherit > MAX_LOOPS ? MAX_LOOPS : srv->cfg.n_inherit, port = -1;
    for (int i = 0; i < srv->cfg.n_inherit; i++) {
        int fd = srv->cfg.inherit_fds[i], acc = 0, bad = i >= n;
        socklen_t al = sizeof(acc);
        struct sockaddr_storage a; socklen_t sl = sizeof(a);
        if (!bad && (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &acc, &al) != 0 || !acc ||
                     getsockname(fd, (struct sockaddr *) &a, &sl) != 0)) bad = true;
        if (!bad) {
            int p = a.ss_family == AF_INET6 ? ntohs(((struct sockaddr_in6 *) &a)->sin6_port)
                  : a.ss_family == AF_INET ? ntohs(((struct sockaddr_in *) &a)->sin_port) : -1;
            if (p <= 0 || (port >= 0 && p != port)) bad = true; else port = p;
        }
        if (bad) {
            fprintf(stderr, "ngws: inherited fd %d is not a listening socket of one port, binding instead\n", fd);
            n = 0;
        }
    }
    if (n > 0 && srv->cfg.port != 0 && srv->cfg.port != port) {
        fprintf(stderr, "ngws: inherited port %d differs from the configured port %d, binding instead (not hitless)\n", port, srv->cfg.port);
        n = 0;
    }
    if (n == 0) { for (int i = 0; i < srv->cfg.n_inherit; i++) if (srv->cfg.inherit_fds[i] > 2) close(srv->cfg.inherit_fds[i]); return 0; }
    for (int i = 0; i < n; i++) {
        fds[i] = srv->cfg.inherit_fds[i];
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    }
    srv->cfg.port = port;
    return n;
}

bool ngws_server_run(ngws_server_t *srv) {
    signal(SIGPIPE, SIG_IGN);
    int hold = -1, inh_fd[MAX_LOOPS], n_inh = srv->cfg.n_inherit > 0 ? adopt_inherited(srv, inh_fd) : 0;
    if (n_inh > 0) {
        /* the successor of a running relay: the sockets are already bound */
        fprintf(stderr, "ngws: adopted %d inherited listening socket(s) on :%d\n", n_inh, srv->cfg.port);
    } else if (srv->cfg.port == 0) {
        /* any free port: the kernel picks one for a SO_REUSEPORT socket kept
         * bound until every loop listens on it (uSockets sets SO_REUSEPORT
         * only for a nonzero port), so no other process can take it between
         * the pick and the listen */
        hold = reserve_port(srv->cfg.host, &srv->cfg.port);
        if (hold < 0) { fprintf(stderr, "ngws: no free port\n"); return false; }
    } else if (!port_free(srv->cfg.host, srv->cfg.port)) {
        fprintf(stderr, "ngws: port %d is already in use\n", srv->cfg.port);
        return false;
    }
    const int backlog = ngws_listen_backlog(&srv->cfg);
    us_set_listen_backlog(backlog);
    const int n_listen = n_inh > srv->n_loops ? n_inh : srv->n_loops;   /* inherited: every fd is served, every loop has one */
    for (int i = 0; i < srv->n_loops; i++) {
        ngws_loop_t *l = &srv->loops[i];
        l->idx = i; l->srv = srv;
        pthread_mutex_init(&l->mu, NULL);
        l->loop = us_create_loop(NULL, wakeup_cb, loop_pre, loop_post, sizeof(ngws_loop_t *));
        *(ngws_loop_t **) us_loop_ext(l->loop) = l;
        struct us_socket_context_options_t opts; memset(&opts, 0, sizeof(opts));
        l->ctx = us_create_socket_context(0, l->loop, sizeof(ngws_loop_t *), opts);
        if (l->ctx) *(ngws_loop_t **) us_socket_context_ext(0, l->ctx) = l;   /* LOOP(x) */
        us_socket_context_on_open(0, l->ctx, on_open);
        us_socket_context_on_data(0, l->ctx, on_data);
        us_socket_context_on_writable(0, l->ctx, on_writable);
        us_socket_context_on_close(0, l->ctx, on_close);
        us_socket_context_on_end(0, l->ctx, on_end);
        us_socket_context_on_timeout(0, l->ctx, on_timeout);
        us_socket_context_on_long_timeout(0, l->ctx, on_long_timeout);
        const int ext = (int) (USER_OFF + srv->cfg.user_size);
        l->ls = (struct us_listen_socket_t **) calloc((size_t) (n_listen / srv->n_loops + 1), sizeof(*l->ls));
        if (!l->ls) return false;
        if (n_inh == 0) {
            l->ls[0] = us_socket_context_listen(0, l->ctx, srv->cfg.host, srv->cfg.port, 0, ext);
            if (!l->ls[0]) { fprintf(stderr, "ngws: listen on :%d failed\n", srv->cfg.port); return false; }
            l->n_ls = 1;
            continue;
        }
        for (int j = i; j < n_listen; j += srv->n_loops) {
            /* the first copy of an fd is the fd itself; more loops than fds each get a dup
             * (same queue, own descriptor: closing one never closes another's) */
            int fd = j < n_inh ? inh_fd[j] : fcntl(inh_fd[j % n_inh], F_DUPFD_CLOEXEC, 3);
            if (fd >= 0) listen(fd, backlog);                      /* refresh the backlog */
            l->ls[l->n_ls] = fd >= 0 ? us_socket_context_listen_fd(0, l->ctx, fd, ext) : NULL;
            if (!l->ls[l->n_ls]) { fprintf(stderr, "ngws: could not adopt an inherited listening socket\n"); return false; }
            l->n_ls++;
        }
    }
    if (hold >= 0) close(hold);                      /* the loops hold the port now */
    srv->restore_ok = nx_handover_check(srv);
    if (srv->cfg.on_listen) srv->cfg.on_listen(srv->cfg.port);
    for (int i = 0; i < srv->n_loops; i++) pthread_create(&srv->loops[i].th, NULL, loop_thread, &srv->loops[i]);
    /* Loop threads were created with the caller's mask; from now on the
     * calling thread (idle in join) is the one that takes SIGINT/SIGTERM. */
    sigset_t stop_sigs;
    sigemptyset(&stop_sigs); sigaddset(&stop_sigs, SIGINT); sigaddset(&stop_sigs, SIGTERM);
    pthread_sigmask(SIG_UNBLOCK, &stop_sigs, NULL);
    for (int i = 0; i < srv->n_loops; i++) pthread_join(srv->loops[i].th, NULL);
    return true;
}

void ngws_server_stop(ngws_server_t *srv) {
    ng_atomic_store(&srv->stopping, true);
    for (int i = 0; i < srv->n_loops; i++) if (srv->loops[i].loop) us_wakeup_loop(srv->loops[i].loop);
}

bool ngws_server_stop_handover(ngws_server_t *srv) {
    if (ng_atomic_load(&srv->stopping)) return false;
    ng_atomic_store(&srv->handover, true);          /* before stopping: the loops read it after seeing stopping */
    ngws_server_stop(srv);
    return true;
}

int ngws_server_listeners(ngws_server_t *srv, int *fds, int max) {
    int n = ng_atomic_load(&srv->n_exp);
    if (n > MAX_LOOPS) n = MAX_LOOPS;
    if (n > max) n = max;
    for (int i = 0; i < n; i++) fds[i] = srv->exp_fd[i];
    return n;
}

size_t ngws_server_backlog_bytes(ngws_server_t *srv) { return ng_atomic_load_explicit(&srv->backlog_total, NG_MO_RELAXED); }
void ngws_server_stats(ngws_server_t *srv, ngws_stats_t *o) {
    o->backlog_bytes = ngws_server_backlog_bytes(srv);
    o->closed_conn_limit = ng_atomic_load(&srv->closed_conn_limit);
    o->closed_total_limit = ng_atomic_load(&srv->closed_total_limit);
}
ngws_loop_t *ngws_server_loop(ngws_server_t *srv, int i) { return i >= 0 && i < srv->n_loops ? &srv->loops[i] : NULL; }
