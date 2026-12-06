/* ngload - multithreaded epoll WebSocket / Nostr load generator (pure C, MIT).
 *
 *   ngload [options] <mode>
 * modes
 *   hold          open -c connections, hold them -d seconds, report memory/CPU
 *   echo          -c connections each keep -P messages of -m bytes in flight
 *   bcast         -c subscribers; -n publishers each send -R msgs/s (0 = closed
 *                 loop, -P in flight); payload carries a send timestamp, every
 *                 delivery's latency goes in a histogram
 *   nostr-pub     publish pre-signed events from -f (one ["EVENT",..] per line),
 *                 -c connections, -P in flight each, dealt round-robin (conn i
 *                 sends events i, i+c, ...: file order); counts OK replies
 *   churn         -c concurrent slots: connect + WS handshake + RST close, repeat;
 *                 msgs_s = completed handshakes/s, latency = connect->101
 *   echo -R r     open loop: r msgs/s total spread over conns (latency at fixed load)
 *   nostr-fanout  -c subscribers send REQ {"kinds":[1],"limit":0}; -n
 *                 publishers send events from -f at -R events/s total; latency
 *                 per delivery (content must be the decimal event index)
 *   nostr-real    realistic mix (tools/bench/realgen.py): -n publishers send -f
 *                 at -R events/s; every other conn is a subscriber that sends one
 *                 -S scenario line's REQs on connect (class TAB frame TAB ...; ids
 *                 "P*" are closed at EOSE, the rest stay open). -b browse REQs/s
 *                 (filters from -B, active subscribers, CLOSE at EOSE). -X s:frac
 *                 reconnect storm: s seconds into the run frac of the subscribers
 *                 drop (RST) and reconnect, re-sending their REQs. Reports live
 *                 deliveries (latency = publish -> delivery), backfill events,
 *                 REQ->EOSE and browse latency, storm recovery time.
 * options
 *   -H host (127.0.0.1)  -p port (9001)  -c conns  -t threads (nproc/2)
 *   -i source IPs (127.0.0.2..; default conns/20000+1)  -d seconds (10)
 *   -m msg bytes (64)  -P pipeline (1)  -n publishers (1)  -R rate (0)
 *   -f events file  -x server pid (RSS/CPU sampling)  -w warmup s (1)
 *   -k connect batch per thread (256)  -q quiet
 *   -T cert.pem  wss://: TLS 1.2 (BearSSL), the server must present this
 *                certificate's key (no chain check); full handshake per
 *                connection (no resumption), so churn measures handshakes
 * Output: one "key=value ..." summary line. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "platform/ng_platform.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include "platform/ng_atomic.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "bearssl.h"

enum { M_HOLD, M_ECHO, M_BCAST, M_NPUB, M_NFAN, M_CHURN, M_REAL };
enum { C_CONNECTING, C_HANDSHAKE, C_OPEN, C_DEAD };
enum { R_SUB, R_PUB };

static const char *host = "127.0.0.1";
static int port = 9001, nconns = 100, nthreads, nsrc, duration = 10, msgsize = 64, pipel = 1, npubs = 1;
static double rate; static int warmup = 1, cbatch = 256, quiet, server_pid, mode;
static const char *evfile;
static char **events; static size_t nevents;
static uint64_t *ev_sent_ns;        /* fanout: send time per event index */
static uint64_t *ev_max_ns;         /* fanout: slowest delivery per event (NGLOAD_EVLAT=1 prints them) */
static ng_atomic_size ev_next;        /* next event index to send */
/* nostr-real */
static const char *scenfile, *browsefile, *stormspec;
static char ***scen; static int *scen_n; static char *scen_cls; static size_t nscen;
static char **browse; static size_t nbrowse;
static double browse_rate;
static ng_atomic_size browse_next;
static ng_atomic_int storm_left;        /* storm conns still recovering */
static ng_atomic_ullong storm_t0, storm_done_ns;

static const uint8_t MASK[4] = { 0x37, 0xfa, 0x21, 0x3d };

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t) t.tv_sec * 1000000000ull + (uint64_t) t.tv_nsec; }

/* ---------------------------------------------------------- histogram -- */
#define HSUB 64
#define HB (40 * HSUB)
typedef struct { uint64_t b[HB]; uint64_t n, sum, max; } hist_t;
static int hidx(uint64_t v) {                 /* v in ns */
    if (v < HSUB) return (int) v;
    int e = 63 - __builtin_clzll(v);          /* >= 6 */
    int sub = (int) ((v >> (e - 6)) & (HSUB - 1));
    int i = (e - 5) * HSUB + sub;
    return i < HB ? i : HB - 1;
}
static uint64_t hval(int i) {
    if (i < HSUB) return (uint64_t) i;
    int e = i / HSUB + 5, sub = i % HSUB;
    return ((uint64_t) (HSUB + sub)) << (e - 6);
}
static void hadd(hist_t *h, uint64_t v) { h->b[hidx(v)]++; h->n++; h->sum += v; if (v > h->max) h->max = v; }
static double hq(const hist_t *h, double q) {
    if (!h->n) return 0;
    uint64_t want = (uint64_t) ceil(q * (double) h->n), acc = 0;
    for (int i = 0; i < HB; i++) { acc += h->b[i]; if (acc >= want) return (double) hval(i); }
    return (double) h->max;
}

/* ---------------------------------------------------------- connection -- */
typedef struct {
    int fd, state, role;
    uint8_t *rb; size_t rlen, rcap;
    uint8_t *wb; size_t wlen, woff, wcap;
    int inflight;
    bool want_out;
    uint64_t next_send_ns;
    size_t ev_pos, ev_step, ev_hi;  /* nostr-pub: events pos, pos+step, ... < hi */
    uint64_t sent[256]; unsigned sh, st;  /* nostr-pub / nostr-real publishers: send times, OKs arrive in order */
    int gi; uint64_t conn_start_ns;      /* churn */
    int line, pend_eose; uint64_t bundle_ns, browse_ns; bool in_storm;   /* nostr-real */
    struct ngl_tls *tls;                 /* -T: the TLS engine (kept across churn reconnects) */
} conn_t;

typedef struct {
    int idx, ep;
    pthread_t th;
    conn_t *c; int n;
    int open, failed, connecting;
    int next_to_connect;
    uint64_t msgs, bytes, oks, fails;
    uint64_t backfill, bfbytes, eoses, browses, closed, notices;
    hist_t hist, ehist, bhist, ohist;    /* nostr-real: REQ->EOSE, browse, EVENT->OK */
    bool measuring;
    pthread_mutex_t hmu;
} thr_t;

static thr_t *T;
static ng_atomic_int phase;          /* 0 connect, 1 run, 2 stop */
static ng_atomic_int total_open, total_failed;
static ng_atomic_uint connect_errno[256];
static ng_atomic_bool measuring;
static ng_atomic_ullong npub_acked;     /* every OK, warmup included (main's early stop when the file is done) */
static struct sockaddr_in dst;

static void wb_append(conn_t *c, const void *p, size_t n) {
    if (c->wlen + n > c->wcap) {
        if (c->woff) { memmove(c->wb, c->wb + c->woff, c->wlen - c->woff); c->wlen -= c->woff; c->woff = 0; }
        if (c->wlen + n > c->wcap) {
            size_t nc = c->wcap ? c->wcap * 2 : 4096; while (nc < c->wlen + n) nc *= 2;
            c->wb = realloc(c->wb, nc); c->wcap = nc;
        }
    }
    memcpy(c->wb + c->wlen, p, n); c->wlen += n;
}

static void set_out(thr_t *t, conn_t *c, bool on) {
    if (c->want_out == on) return;
    c->want_out = on;
    struct epoll_event e = { .events = EPOLLIN | (on ? EPOLLOUT : 0), .data.ptr = c };
    epoll_ctl(t->ep, EPOLL_CTL_MOD, c->fd, &e);
}

static void kill_conn(thr_t *t, conn_t *c) {
    if (c->state == C_DEAD) return;
    if (c->state == C_CONNECTING) {
        int err = 0; socklen_t el = sizeof(err);
        if (!getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el) && err > 0 && err < 256)
            ng_atomic_fetch_add(&connect_errno[err], 1);
    }
    if (c->state == C_OPEN) { t->open--; ng_atomic_fetch_sub(&total_open, 1); }
    else { t->connecting--; }
    t->failed++; ng_atomic_fetch_add(&total_failed, 1);
    epoll_ctl(t->ep, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd); c->state = C_DEAD;
}

/* ------------------------------------------------------------- TLS (-T) -- */
static const char *tls_cert;
static br_x509_pkey tls_pk;              /* the server's key (from -T) */
static unsigned char tls_q[160];
typedef struct ngl_tls {
    br_ssl_client_context sc;
    br_x509_minimal_context xm;          /* required by init_full; replaced by kk */
    br_x509_knownkey_context kk;
    unsigned char buf[BR_SSL_BUFSIZE_BIDI];
} ngl_tls_t;

typedef struct { unsigned char *p; size_t n, cap; } dbuf_t;
static void dbuf_push(void *ctx, const void *d, size_t n) {
    dbuf_t *b = ctx;
    if (b->n + n > b->cap) { b->cap = (b->n + n) * 2; b->p = realloc(b->p, b->cap); }
    memcpy(b->p + b->n, d, n); b->n += n;
}
static void x509_push(void *ctx, const void *d, size_t n) { br_x509_decoder_push(ctx, d, n); }
/* The first certificate of a PEM file -> tls_pk (EC or RSA). */
static bool tls_load_key(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    static char pem[65536]; size_t n = fread(pem, 1, sizeof pem, f); fclose(f);
    br_pem_decoder_context pc; br_pem_decoder_init(&pc);
    dbuf_t der = {0}; bool in = false, done = false;
    for (size_t off = 0; off < n && !done;) {
        off += br_pem_decoder_push(&pc, pem + off, n - off);
        switch (br_pem_decoder_event(&pc)) {
        case BR_PEM_BEGIN_OBJ: in = !strcmp(br_pem_decoder_name(&pc), "CERTIFICATE"); br_pem_decoder_setdest(&pc, in ? dbuf_push : NULL, &der); break;
        case BR_PEM_END_OBJ: if (in && der.n) done = true; break;
        case BR_PEM_ERROR: free(der.p); return false;
        default: break;
        }
    }
    if (!done) { free(der.p); return false; }
    static br_x509_decoder_context xd;
    br_x509_decoder_init(&xd, NULL, NULL);
    x509_push(&xd, der.p, der.n); free(der.p);
    br_x509_pkey *pk = br_x509_decoder_get_pkey(&xd);
    if (!pk) return false;
    tls_pk = *pk;
    if (pk->key_type == BR_KEYTYPE_EC) {
        if (pk->key.ec.qlen > sizeof tls_q) return false;
        memcpy(tls_q, pk->key.ec.q, pk->key.ec.qlen); tls_pk.key.ec.q = tls_q;
    } else {
        static unsigned char nb[1024], eb[16];
        if (pk->key.rsa.nlen > sizeof nb || pk->key.rsa.elen > sizeof eb) return false;
        memcpy(nb, pk->key.rsa.n, pk->key.rsa.nlen); memcpy(eb, pk->key.rsa.e, pk->key.rsa.elen);
        tls_pk.key.rsa.n = nb; tls_pk.key.rsa.e = eb;
    }
    return true;
}

static bool tls_begin(conn_t *c) {
    if (!c->tls && !(c->tls = malloc(sizeof *c->tls))) return false;
    ngl_tls_t *s = c->tls;
    br_ssl_client_init_full(&s->sc, &s->xm, NULL, 0);
    if (tls_pk.key_type == BR_KEYTYPE_EC) br_x509_knownkey_init_ec(&s->kk, &tls_pk.key.ec, BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN);
    else br_x509_knownkey_init_rsa(&s->kk, &tls_pk.key.rsa, BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN);
    br_ssl_engine_set_x509(&s->sc.eng, &s->kk.vtable);
    br_ssl_engine_set_versions(&s->sc.eng, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_buffer(&s->sc.eng, s->buf, sizeof s->buf, 1);
    return br_ssl_client_reset(&s->sc, "localhost", 0) != 0;
}

static void kill_conn(thr_t *t, conn_t *c);
/* Move bytes: wb -> engine -> socket, socket -> engine -> rb. */
static void tls_pump(thr_t *t, conn_t *c) {
    br_ssl_engine_context *e = &c->tls->sc.eng;
    for (;;) {
        unsigned st = br_ssl_engine_current_state(e);
        if (st & BR_SSL_CLOSED) { kill_conn(t, c); return; }
        if (st & BR_SSL_SENDREC) {
            size_t len; unsigned char *b = br_ssl_engine_sendrec_buf(e, &len);
            ssize_t w = send(c->fd, b, len, MSG_NOSIGNAL);
            if (w < 0) { if (errno == EAGAIN) { set_out(t, c, true); return; } kill_conn(t, c); return; }
            br_ssl_engine_sendrec_ack(e, (size_t) w);
            continue;
        }
        if ((st & BR_SSL_RECVAPP)) {
            size_t len; unsigned char *b = br_ssl_engine_recvapp_buf(e, &len);
            if (c->rcap - c->rlen < len) { while (c->rcap - c->rlen < len) c->rcap = c->rcap ? c->rcap * 2 : 4096; c->rb = realloc(c->rb, c->rcap); }
            memcpy(c->rb + c->rlen, b, len); c->rlen += len;
            br_ssl_engine_recvapp_ack(e, len);
            continue;
        }
        if ((st & BR_SSL_SENDAPP) && c->woff < c->wlen) {
            size_t len; unsigned char *b = br_ssl_engine_sendapp_buf(e, &len);
            size_t k = c->wlen - c->woff < len ? c->wlen - c->woff : len;
            memcpy(b, c->wb + c->woff, k); br_ssl_engine_sendapp_ack(e, k);
            c->woff += k;
            if (c->woff == c->wlen) { c->woff = c->wlen = 0; br_ssl_engine_flush(e, 0); }
            continue;
        }
        if (st & BR_SSL_RECVREC) {
            size_t len; unsigned char *b = br_ssl_engine_recvrec_buf(e, &len);
            ssize_t r = recv(c->fd, b, len, 0);
            if (r == 0) { kill_conn(t, c); return; }
            if (r < 0) { if (errno == EAGAIN) break; kill_conn(t, c); return; }
            br_ssl_engine_recvrec_ack(e, (size_t) r);
            continue;
        }
        break;
    }
    if (c->want_out && !(br_ssl_engine_current_state(e) & BR_SSL_SENDREC)) set_out(t, c, false);
}

static void parse_rb(thr_t *t, conn_t *c);
static void tls_io(thr_t *t, conn_t *c) {
    for (int i = 0; i < 64 && (c->state == C_HANDSHAKE || c->state == C_OPEN); i++) {   /* churn: parse_rb may recycle it */
        size_t before = c->rlen;
        tls_pump(t, c);
        if (c->state == C_DEAD || c->rlen == before) return;
        parse_rb(t, c);
    }
}

static void do_write(thr_t *t, conn_t *c) {
    if (c->tls && c->state != C_CONNECTING) { tls_io(t, c); return; }
    while (c->woff < c->wlen) {
        ssize_t w = send(c->fd, c->wb + c->woff, c->wlen - c->woff, MSG_NOSIGNAL);
        if (w < 0) { if (errno == EAGAIN) { set_out(t, c, true); return; } kill_conn(t, c); return; }
        c->woff += (size_t) w;
    }
    c->woff = c->wlen = 0;
    set_out(t, c, false);
    /* Hold clients need no permanent handshake output allocation. */
    if (mode == M_HOLD) { free(c->wb); c->wb = NULL; c->wcap = 0; }
}

/* masked client frame */
static void send_frame(conn_t *c, int op, const uint8_t *p, size_t n) {
    uint8_t h[14]; size_t hl = 2;
    h[0] = (uint8_t) (0x80 | op);
    if (n < 126) h[1] = (uint8_t) (0x80 | n);
    else if (n <= 0xFFFF) { h[1] = 0x80 | 126; h[2] = (uint8_t) (n >> 8); h[3] = (uint8_t) n; hl = 4; }
    else { h[1] = 0x80 | 127; for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t) ((uint64_t) n >> (56 - 8 * i)); hl = 10; }
    memcpy(h + hl, MASK, 4); hl += 4;
    wb_append(c, h, hl);
    wb_append(c, p, n);         /* may compact the buffer (woff > 0): find the payload after it */
    size_t o = c->wlen - n;
    for (size_t i = 0; i < n; i++) c->wb[o + i] ^= MASK[i & 3];
}

static uint8_t *echo_payload;
/* CLI tool: allocation failure is fatal (exit 1 with a message). */
static void *need(void *p) { if (!p) { fputs("ngload: out of memory\n", stderr); exit(1); } return p; }
static void recycle(thr_t *t, conn_t *c);
static NG_THREAD_LOCAL uint8_t *tl_echo;
static void send_echo(conn_t *c) {
    if (!tl_echo) { tl_echo = need(malloc((size_t) msgsize + 8)); memcpy(tl_echo, echo_payload, (size_t) msgsize); }
    if (msgsize >= 8) { uint64_t ts = now_ns(); memcpy(tl_echo, &ts, 8); }   /* latency stamp */
    send_frame(c, 2, tl_echo, (size_t) msgsize); c->inflight++;
}

static void send_bcast(conn_t *c) {
    uint8_t buf[65536]; size_t n = (size_t) msgsize < 8 ? 8 : (size_t) msgsize;
    if (n > sizeof(buf)) n = sizeof(buf);
    memset(buf, 'b', n);
    uint64_t ts = now_ns(); memcpy(buf, &ts, 8);
    send_frame(c, 2, buf, n); c->inflight++;
}

static bool send_next_event(conn_t *c, bool fanout) {
    size_t i;
    if (fanout) { i = ng_atomic_fetch_add(&ev_next, 1); if (i >= nevents) return false; ev_sent_ns[i] = now_ns(); c->sent[c->st++ & 255] = ev_sent_ns[i]; }
    else { if (c->ev_pos >= c->ev_hi) return false; i = c->ev_pos; c->ev_pos += c->ev_step; c->sent[c->st++ & 255] = now_ns(); }
    send_frame(c, 1, (const uint8_t *) events[i], strlen(events[i]));
    c->inflight++;
    return true;
}

static void real_bundle(conn_t *c) {
    if (c->line < 0) return;
    c->pend_eose = 0;
    for (int i = 0; i < scen_n[c->line]; i++) { const char *f = scen[c->line][i]; send_frame(c, 1, (const uint8_t *) f, strlen(f)); c->pend_eose++; }
    c->bundle_ns = now_ns();
}

/* CLOSED reasons seen (first 8 distinct, by their first 48 bytes), printed at exit. */
static pthread_mutex_t cr_mu = PTHREAD_MUTEX_INITIALIZER;
static char cr_text[8][49]; static unsigned long cr_n[8]; static int cr_k;
static void closed_reason(const uint8_t *p, size_t n) {
    const uint8_t *r = memmem(p, n, ",\"", 2), *q = r ? memmem(r + 2, n - (size_t) (r + 2 - p), ",\"", 2) : NULL;
    if (!q) return;
    q += 2;
    size_t l = (size_t) (p + n - q); if (l > 48) l = 48;
    pthread_mutex_lock(&cr_mu);
    int i = 0;
    for (; i < cr_k; i++) if (!strncmp(cr_text[i], (const char *) q, l) && strlen(cr_text[i]) == l) break;
    if (i == cr_k && cr_k < 8) { memcpy(cr_text[cr_k], q, l); cr_text[cr_k][l] = 0; cr_k++; }
    if (i < cr_k) cr_n[i]++;
    pthread_mutex_unlock(&cr_mu);
}

/* One startup REQ answered (EOSE, or CLOSED refusing it). */
static void real_answered(conn_t *c, uint64_t now) {
    if (c->pend_eose > 0 && --c->pend_eose == 0 && c->in_storm) {
        c->in_storm = false;
        if (ng_atomic_fetch_sub(&storm_left, 1) == 1) ng_atomic_store(&storm_done_ns, now);
    }
}

static void on_open(thr_t *t, conn_t *c) {
    c->state = C_OPEN; t->connecting--; t->open++; ng_atomic_fetch_add(&total_open, 1);
    if (mode == M_REAL && c->role == R_SUB) real_bundle(c);
    if (mode == M_NFAN && c->role == R_SUB) {
        static const char req[] = "[\"REQ\",\"f\",{\"kinds\":[1],\"limit\":0}]";
        send_frame(c, 1, (const uint8_t *) req, sizeof(req) - 1);
    }
}

static void start_traffic(thr_t *t, conn_t *c) {
    if (c->state != C_OPEN) return;
    if (mode == M_CHURN) { recycle(t, c); return; }
    if (mode == M_ECHO && rate <= 0) for (int i = 0; i < pipel; i++) send_echo(c);
    else if (mode == M_BCAST && c->role == R_PUB && rate <= 0) for (int i = 0; i < pipel; i++) send_bcast(c);
    else if (mode == M_NPUB) for (int i = 0; i < pipel; i++) if (!send_next_event(c, false)) break;
    do_write(t, c);
}

/* subscription id of ["EVENT"|"EOSE"|"CLOSED","<id>"...]: p points after the verb's comma */
static size_t sub_id(const uint8_t *p, size_t n, const uint8_t **id) {
    if (n < 2 || p[0] != '"') return 0;
    const uint8_t *e = memchr(p + 1, '"', n - 1);
    if (!e) return 0;
    *id = p + 1; return (size_t) (e - p - 1);
}

static long parse_index_from_event(const uint8_t *p, size_t n) {
    static const char key[] = "\"content\":\"";
    const uint8_t *e = memmem(p, n, key, sizeof(key) - 1);
    if (!e) return -1;
    e += sizeof(key) - 1;
    long v = 0; int d = 0;
    while (e < p + n && *e >= '0' && *e <= '9') { v = v * 10 + (*e - '0'); e++; d++; }
    return d ? v : -1;
}

static void on_message(thr_t *t, conn_t *c, int op, uint8_t *p, size_t n) {
    bool m = ng_atomic_load_explicit(&measuring, NG_MO_RELAXED);
    if (op == 9) { send_frame(c, 10, p, n); return; }
    if (op >= 8) return;
    switch (mode) {
    case M_ECHO:
        c->inflight--;
        if (m) {
            t->msgs++; t->bytes += n;
            if (n >= 8) { uint64_t ts; memcpy(&ts, p, 8); hadd(&t->hist, now_ns() - ts); }
        }
        if (ng_atomic_load(&phase) == 1 && rate <= 0) send_echo(c);
        break;
    case M_BCAST:
        if (n >= 8) {
            uint64_t ts; memcpy(&ts, p, 8);
            if (m) { t->msgs++; t->bytes += n; hadd(&t->hist, now_ns() - ts); }
        }
        if (c->role == R_PUB && rate <= 0) {
            /* closed loop: each own message echoed back releases a slot */
            c->inflight--;
            if (ng_atomic_load(&phase) == 1) send_bcast(c);
        }
        break;
    case M_NPUB:
        if (n > 5 && memcmp(p, "[\"OK\"", 5) == 0) {
            c->inflight--;
            bool ok = memmem(p, n, "\",true,", 7) != NULL;
            uint64_t sent_at = c->sh != c->st ? c->sent[c->sh++ & 255] : 0;
            if (m) { if (ok) t->oks++; else t->fails++; t->msgs++; if (sent_at) hadd(&t->hist, now_ns() - sent_at); }
            ng_atomic_fetch_add_explicit(&npub_acked, 1, NG_MO_RELAXED);
            if (ng_atomic_load(&phase) == 1) send_next_event(c, false);
        }
        break;
    case M_REAL: {
        const uint8_t *id = NULL; size_t il;
        if (n > 10 && memcmp(p, "[\"EVENT\",", 9) == 0 && (il = sub_id(p + 9, n - 9, &id)) > 0) {
            if (id[0] == 'L' && c->pend_eose == 0) {          /* live delivery */
                long i = parse_index_from_event(p, n);
                if (m) { t->msgs++; t->bytes += n; if (i >= 0 && (size_t) i < nevents && ev_sent_ns[i]) hadd(&t->hist, now_ns() - ev_sent_ns[i]); }
            } else if (m) { t->backfill++; t->bfbytes += n; }
        } else if (n > 9 && memcmp(p, "[\"EOSE\",", 8) == 0 && (il = sub_id(p + 8, n - 8, &id)) > 0) {
            uint64_t now = now_ns();
            if (id[0] == 'b' && il == 1) {
                if (m && c->browse_ns) { t->browses++; hadd(&t->bhist, now - c->browse_ns); }
                c->browse_ns = 0;
                send_frame(c, 1, (const uint8_t *) "[\"CLOSE\",\"b\"]", 13);
            } else {
                t->eoses++; hadd(&t->ehist, now - c->bundle_ns);    /* startup bundles too (before measuring) */
                real_answered(c, now);
                if (id[0] == 'P') {
                    char cl[96]; int k = snprintf(cl, sizeof(cl), "[\"CLOSE\",\"%.*s\"]", (int) (il < 64 ? il : 64), (const char *) id);
                    send_frame(c, 1, (const uint8_t *) cl, (size_t) k);
                }
            }
        } else if (n > 11 && memcmp(p, "[\"CLOSED\",", 10) == 0) {
            if (m) t->closed++;
            if ((il = sub_id(p + 10, n - 10, &id)) == 1 && id[0] == 'b') c->browse_ns = 0;
            else real_answered(c, now_ns());                 /* a refused REQ (the relay does not ack CLOSE) */
            closed_reason(p, n);
        } else if (n > 5 && memcmp(p, "[\"OK\"", 5) == 0) {
            c->inflight--;
            uint64_t sent_at = c->sh != c->st ? c->sent[c->sh++ & 255] : 0;
            if (m) { if (memmem(p, n, "\",true,", 7)) t->oks++; else t->fails++; if (sent_at) hadd(&t->ohist, now_ns() - sent_at); }
        } else if (n > 10 && memcmp(p, "[\"NOTICE\"", 10) == 0) { if (m) t->notices++; }
        break;
    }
    case M_NFAN:
        if (n > 12 && memcmp(p, "[\"EVENT\",\"f\"", 12) == 0) {
            long i = parse_index_from_event(p, n);
            if (i >= 0 && (size_t) i < nevents && ev_sent_ns[i]) {
                uint64_t d = now_ns() - ev_sent_ns[i], cur = __atomic_load_n(&ev_max_ns[i], __ATOMIC_RELAXED);
                while (d > cur && !__atomic_compare_exchange_n(&ev_max_ns[i], &cur, d, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
                if (m) { t->msgs++; hadd(&t->hist, d); }
            }
        } else if (n > 5 && memcmp(p, "[\"OK\"", 5) == 0) {
            c->inflight--;
            if (m) { if (memmem(p, n, "\",true,", 7)) t->oks++; else t->fails++; }
        }
        break;
    }
}

static void do_read(thr_t *t, conn_t *c) {
    if (c->tls) { tls_io(t, c); return; }
    for (;;) {
        if (c->rcap - c->rlen < 2048) { c->rcap = c->rcap ? c->rcap * 2 : 4096; c->rb = realloc(c->rb, c->rcap); }
        ssize_t r = recv(c->fd, c->rb + c->rlen, c->rcap - c->rlen, 0);
        if (r == 0) { kill_conn(t, c); return; }
        if (r < 0) { if (errno == EAGAIN) break; kill_conn(t, c); return; }
        c->rlen += (size_t) r;
        if ((size_t) r < c->rcap - c->rlen) break;
    }
    parse_rb(t, c);
}

static void parse_rb(thr_t *t, conn_t *c) {
    size_t off = 0;
    if (c->state == C_HANDSHAKE) {
        uint8_t *e = memmem(c->rb, c->rlen, "\r\n\r\n", 4);
        if (!e) return;
        if (c->rlen < 12 || memcmp(c->rb + 9, "101", 3) != 0) { kill_conn(t, c); return; }
        off = (size_t) (e + 4 - c->rb);
        on_open(t, c);
        if (mode == M_CHURN && ng_atomic_load(&phase) == 1) {
            if (ng_atomic_load_explicit(&measuring, NG_MO_RELAXED)) { t->msgs++; hadd(&t->hist, now_ns() - c->conn_start_ns); }
            recycle(t, c);
            return;
        }
        if (ng_atomic_load(&phase) == 1) start_traffic(t, c);
    }
    while (c->rlen - off >= 2) {
        uint8_t *b = c->rb + off; size_t avail = c->rlen - off;
        int op = b[0] & 0x0F; uint64_t len = b[1] & 0x7F; size_t hl = 2;
        if (len == 126) { if (avail < 4) break; len = (uint64_t) b[2] << 8 | b[3]; hl = 4; }
        else if (len == 127) { if (avail < 10) break; len = 0; for (int i = 0; i < 8; i++) len = len << 8 | b[2 + i]; hl = 10; }
        if (avail < hl + len) break;
        on_message(t, c, op, b + hl, (size_t) len);
        off += hl + (size_t) len;
        if (c->state == C_DEAD) return;
    }
    if (off) { memmove(c->rb, c->rb + off, c->rlen - off); c->rlen -= off; }
    if (c->rcap > 262144 && c->rlen < 4096) { c->rcap = 4096; c->rb = realloc(c->rb, c->rcap); }
    if (c->wlen > c->woff && !c->tls) do_write(t, c);      /* TLS: tls_io pumps it next */
    /* At scale retaining two 4 KiB handshake buffers per idle client
     * exhausts the generator before the server. Reallocate on ping only. */
    if (mode == M_HOLD && !c->rlen) { free(c->rb); c->rb = NULL; c->rcap = 0; }
}

static void start_connect(thr_t *t, conn_t *c, int global_idx);
/* churn: abort (RST, so neither side accumulates TIME_WAIT) and reconnect */
static void recycle(thr_t *t, conn_t *c) {
    struct linger lg = { 1, 0 };
    setsockopt(c->fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    epoll_ctl(t->ep, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    if (c->state == C_OPEN) { t->open--; ng_atomic_fetch_sub(&total_open, 1); } else t->connecting--;
    c->rlen = 0; c->wlen = c->woff = 0; c->pend_eose = 0; c->browse_ns = 0;
    start_connect(t, c, c->gi);
}

static void start_connect(thr_t *t, conn_t *c, int global_idx) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) { if (errno < 256) ng_atomic_fetch_add(&connect_errno[errno], 1); c->state = C_DEAD; t->failed++; ng_atomic_fetch_add(&total_failed, 1); return; }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef IP_BIND_ADDRESS_NO_PORT
    setsockopt(fd, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &one, sizeof(one));
#endif
    if (nsrc > 0) {
        struct sockaddr_in src = { .sin_family = AF_INET };
        src.sin_addr.s_addr = htonl(0x7F000002u + (uint32_t) (global_idx % nsrc));
        if (bind(fd, (struct sockaddr *) &src, sizeof(src)) < 0) {
            if (errno < 256) ng_atomic_fetch_add(&connect_errno[errno], 1);
            close(fd); c->state = C_DEAD; t->failed++; ng_atomic_fetch_add(&total_failed, 1); return;
        }
    }
    c->fd = fd; c->state = C_CONNECTING; t->connecting++; c->gi = global_idx; c->conn_start_ns = now_ns();
    int r = connect(fd, (struct sockaddr *) &dst, sizeof(dst));
    if (r < 0 && errno != EINPROGRESS) { if (errno < 256) ng_atomic_fetch_add(&connect_errno[errno], 1); close(fd); c->state = C_DEAD; t->connecting--; t->failed++; ng_atomic_fetch_add(&total_failed, 1); return; }
    struct epoll_event e = { .events = EPOLLOUT | EPOLLIN, .data.ptr = c };
    c->want_out = true;
    epoll_ctl(t->ep, EPOLL_CTL_ADD, fd, &e);
}

static void handshake_send(thr_t *t, conn_t *c) {
    int err = 0; socklen_t el = sizeof(err);
    getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el);
    if (err) { if (err < 256) ng_atomic_fetch_add(&connect_errno[err], 1); kill_conn(t, c); return; }
    char req[256];
    int n = snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n", host, port);
    c->state = C_HANDSHAKE;
    if (tls_cert && !tls_begin(c)) { kill_conn(t, c); return; }
    wb_append(c, req, (size_t) n);
    do_write(t, c);
}

/* nostr-real per-thread tick: browse REQs at browse_rate (this thread's share), storm. */
static NG_THREAD_LOCAL uint64_t rt_last, rt_debt_ns; static NG_THREAD_LOCAL int rt_cursor, rt_storm_done;
static void real_tick(thr_t *t) {
    uint64_t now = now_ns();
    if (!rt_last) { rt_last = now; return; }
    if (now - rt_last < 10000000) return;          /* 10 ms */
    uint64_t dt = now - rt_last; rt_last = now;
    if (stormspec && !rt_storm_done && ng_atomic_load(&storm_t0) && now >= ng_atomic_load(&storm_t0)) {
        rt_storm_done = 1;
        double frac = atof(strchr(stormspec, ':') ? strchr(stormspec, ':') + 1 : "0.5");
        for (int i = 0; i < t->n; i++) {
            conn_t *c = &t->c[i];
            if (c->role != R_SUB || c->state != C_OPEN || (double) (((unsigned) c->gi * 2654435761u) % 10000u) >= frac * 10000) continue;
            c->in_storm = true; ng_atomic_fetch_add(&storm_left, 1);
            recycle(t, c);
        }
    }
    if (browse_rate <= 0 || !nbrowse) return;
    double per_thread = browse_rate / nthreads;
    rt_debt_ns += dt;
    uint64_t gap = (uint64_t) (1e9 / per_thread);
    int sent = 0;
    while (rt_debt_ns >= gap && sent < 1000) {
        rt_debt_ns -= gap;
        for (int tries = 0; tries < t->n; tries++) {
            conn_t *c = &t->c[rt_cursor++ % t->n];
            if (c->role != R_SUB || c->state != C_OPEN || c->line < 0 || scen_cls[c->line] != 'a' || c->browse_ns || c->pend_eose) continue;
            size_t bi = ng_atomic_fetch_add_explicit(&browse_next, 1, NG_MO_RELAXED) % nbrowse;
            char *f = browse[bi]; size_t fl = strlen(f);
            char *msg = need(malloc(fl + 16)); int k = snprintf(msg, fl + 16, "[\"REQ\",\"b\",%s]", f);
            send_frame(c, 1, (const uint8_t *) msg, (size_t) k); free(msg);
            c->browse_ns = now; do_write(t, c); sent++;
            break;
        }
    }
}

static void *thr_main(void *arg) {
    thr_t *t = arg;
    t->ep = epoll_create1(0);
    struct epoll_event ev[512];
    bool started = false;
    uint64_t last_tick = now_ns();
    for (;;) {
        int ph = ng_atomic_load(&phase);
        if (ph == 2) break;
        while (t->next_to_connect < t->n && t->connecting < cbatch) {
            int i = t->next_to_connect++;
            start_connect(t, &t->c[i], t->idx + i * nthreads);
        }
        if (ph == 1 && !started) {
            started = true;
            for (int i = 0; i < t->n; i++) start_traffic(t, &t->c[i]);
        }
        int timeout = mode == M_HOLD ? 100 : 1;
        int n = epoll_wait(t->ep, ev, 512, timeout);
        for (int i = 0; i < n; i++) {
            conn_t *c = ev[i].data.ptr;
            if (c->state == C_DEAD) continue;
            if (ev[i].events & (EPOLLERR | EPOLLHUP)) { if (c->state == C_CONNECTING) { kill_conn(t, c); continue; } }
            if (c->state == C_CONNECTING) { if (ev[i].events & EPOLLOUT) handshake_send(t, c); continue; }
            if (ev[i].events & EPOLLOUT) do_write(t, c);
            if (c->state != C_DEAD && (ev[i].events & EPOLLIN)) do_read(t, c);
        }
        /* rate-driven publishers */
        if (ph == 1 && mode == M_REAL) real_tick(t);
        if (ph == 1 && rate > 0 && (mode == M_BCAST || mode == M_NFAN || mode == M_ECHO || mode == M_REAL)) {
            uint64_t now = now_ns();
            if (now - last_tick >= 200000) {
                last_tick = now;
                for (int i = 0; i < t->n; i++) {
                    conn_t *c = &t->c[i];
                    if ((mode != M_ECHO && c->role != R_PUB) || c->state != C_OPEN) continue;
                    double per = mode == M_ECHO ? rate / nconns : rate / npubs;
                    uint64_t gap = (uint64_t) (1e9 / per);
                    if (!c->next_send_ns) c->next_send_ns = now;
                    int burst = 0;
                    while (c->next_send_ns <= now && burst < 1000) {
                        if (mode == M_ECHO) send_echo(c); else if (mode == M_BCAST) send_bcast(c); else if (!send_next_event(c, true)) { c->next_send_ns = UINT64_MAX; break; }
                        c->next_send_ns += gap; burst++;
                    }
                    if (burst) do_write(t, c);
                }
            }
        }
    }
    free(tl_echo); tl_echo = NULL;
    return NULL;
}

/* ---------------------------------------------------------- proc stats -- */
/* field: "VmRSS:" (all resident) or "RssAnon:" (heap/stacks only; excludes
 * file pages such as SQLite's mmap of the database, which the kernel can
 * reclaim and which do not scale with connections). */
static long proc_kb(int pid, const char *field) {
    char p[64]; snprintf(p, sizeof(p), "/proc/%d/status", pid);
    FILE *f = fopen(p, "r"); if (!f) return -1;
    char line[256]; long v = -1; size_t fl = strlen(field);
    while (fgets(line, sizeof(line), f)) if (!strncmp(line, field, fl)) { v = atol(line + fl); break; }
    fclose(f); return v;
}
static long rss_kb(int pid) { return proc_kb(pid, "VmRSS:"); }
static double cpu_s(int pid) {
    char p[64]; snprintf(p, sizeof(p), "/proc/%d/stat", pid);
    FILE *f = fopen(p, "r"); if (!f) return -1;
    char buf[1024]; size_t n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f); buf[n] = 0;
    char *s = strrchr(buf, ')'); if (!s) return -1;
    unsigned long ut = 0, st = 0;
    sscanf(s + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st);
    return (double) (ut + st) / (double) sysconf(_SC_CLK_TCK);
}
static double self_cpu_s(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return (double) (u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double) (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6; }

static void load_events(void) {
    FILE *f = fopen(evfile, "r");
    if (!f) { perror(evfile); exit(1); }
    size_t cap = 1024; events = need(calloc(cap, sizeof(char *)));
    char *line = NULL; size_t lc = 0; ssize_t n;
    while ((n = getline(&line, &lc, f)) > 0) {
        while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
        if (!n) continue;
        if (nevents == cap) { cap *= 2; char **ne = need(realloc(events, cap * sizeof(char *))); events = ne; }
        events[nevents++] = need(strndup(line, (size_t) n));
    }
    free(line); fclose(f);
    ev_sent_ns = calloc(nevents, sizeof(uint64_t));
    ev_max_ns = calloc(nevents, sizeof(uint64_t));
}

static char **load_lines(const char *path, size_t *n) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(1); }
    size_t cap = 1024; char **v = need(calloc(cap, sizeof(char *))); *n = 0;
    char *line = NULL; size_t lc = 0; ssize_t r;
    while ((r = getline(&line, &lc, f)) > 0) {
        while (r && (line[r-1] == '\n' || line[r-1] == '\r')) line[--r] = 0;
        if (!r) continue;
        if (*n == cap) { cap *= 2; v = need(realloc(v, cap * sizeof(char *))); }
        v[(*n)++] = need(strndup(line, (size_t) r));
    }
    free(line); fclose(f);
    return v;
}
static void load_scenario(void) {
    char **lines = load_lines(scenfile, &nscen);
    scen = need(calloc(nscen, sizeof(char **))); scen_n = need(calloc(nscen, sizeof(int))); scen_cls = need(calloc(nscen, 1));
    for (size_t i = 0; i < nscen; i++) {
        char *sv = NULL, *tok = strtok_r(lines[i], "\t", &sv);
        scen_cls[i] = tok ? tok[0] : '?';
        int cap = 8; scen[i] = need(calloc((size_t) cap, sizeof(char *)));
        while ((tok = strtok_r(NULL, "\t", &sv))) {
            if (scen_n[i] == cap) { cap *= 2; scen[i] = need(realloc(scen[i], (size_t) cap * sizeof(char *))); }
            scen[i][scen_n[i]++] = tok;               /* points into lines[i] (kept) */
        }
    }
    free(lines);                                      /* the strings stay referenced */
}

int main(int argc, char **argv) {
    nthreads = (int) sysconf(_SC_NPROCESSORS_ONLN) / 2; if (nthreads < 1) nthreads = 1;
    int opt; nsrc = -1;
    while ((opt = getopt(argc, argv, "H:p:c:t:i:d:m:P:n:R:f:x:w:k:qS:B:b:X:T:")) != -1) {
        switch (opt) {
        case 'H': host = optarg; break; case 'p': port = atoi(optarg); break;
        case 'c': nconns = atoi(optarg); break; case 't': nthreads = atoi(optarg); break;
        case 'i': nsrc = atoi(optarg); break; case 'd': duration = atoi(optarg); break;
        case 'm': msgsize = atoi(optarg); break; case 'P': pipel = atoi(optarg); break;
        case 'n': npubs = atoi(optarg); break; case 'R': rate = atof(optarg); break;
        case 'f': evfile = optarg; break; case 'x': server_pid = atoi(optarg); break;
        case 'w': warmup = atoi(optarg); break; case 'k': cbatch = atoi(optarg); break;
        case 'q': quiet = 1; break;
        case 'S': scenfile = optarg; break; case 'B': browsefile = optarg; break;
        case 'b': browse_rate = atof(optarg); break; case 'X': stormspec = optarg; break;
        case 'T': tls_cert = optarg; break;
        default: fprintf(stderr, "see source header for usage\n"); return 2;
        }
    }
    if (tls_cert && !tls_load_key(tls_cert)) { fprintf(stderr, "ngload: no certificate in %s\n", tls_cert); return 2; }
    if (optind >= argc) { fprintf(stderr, "mode required\n"); return 2; }
    const char *ms = argv[optind];
    mode = !strcmp(ms, "hold") ? M_HOLD : !strcmp(ms, "echo") ? M_ECHO : !strcmp(ms, "bcast") ? M_BCAST :
           !strcmp(ms, "nostr-pub") ? M_NPUB : !strcmp(ms, "nostr-fanout") ? M_NFAN : !strcmp(ms, "churn") ? M_CHURN :
           !strcmp(ms, "nostr-real") ? M_REAL : -1;
    if (mode < 0) { fprintf(stderr, "bad mode\n"); return 2; }
    if (mode == M_NPUB && pipel > 64) { fprintf(stderr, "nostr-pub: -P max 64\n"); return 2; }
    if ((mode == M_NPUB || mode == M_NFAN) && !evfile) { fprintf(stderr, "-f events file required\n"); return 2; }
    if (mode == M_REAL && !scenfile) { fprintf(stderr, "nostr-real: -S scenario file required\n"); return 2; }
    if (evfile) load_events();
    if (scenfile) load_scenario();
    if (browsefile) browse = load_lines(browsefile, &nbrowse);
    if (nsrc < 0) nsrc = nconns / 20000 + 1;
    if (strcmp(host, "127.0.0.1") != 0) nsrc = 0;
    struct rlimit rl; getrlimit(RLIMIT_NOFILE, &rl); rl.rlim_cur = rl.rlim_max; setrlimit(RLIMIT_NOFILE, &rl);
    if ((long) rl.rlim_cur < nconns + 64) fprintf(stderr, "warning: RLIMIT_NOFILE %ld < conns\n", (long) rl.rlim_cur);
    dst.sin_family = AF_INET; dst.sin_port = htons((uint16_t) port); inet_pton(AF_INET, host, &dst.sin_addr);
    echo_payload = need(malloc((size_t) msgsize + 1)); memset(echo_payload, 'e', (size_t) msgsize);
    if (nthreads > nconns) nthreads = nconns;

    T = need(calloc((size_t) nthreads, sizeof(thr_t)));
    conn_t *all = need(calloc((size_t) nconns, sizeof(conn_t)));
    /* round-robin conns over threads; publishers are the first npubs conns */
    int *cnt = need(calloc((size_t) nthreads, sizeof(int)));
    for (int i = 0; i < nconns; i++) cnt[i % nthreads]++;
    conn_t *p = all;
    for (int k = 0; k < nthreads; k++) { T[k].idx = k; T[k].c = p; T[k].n = cnt[k]; p += cnt[k]; }
    for (int k = 0, g = 0; k < nthreads; k++)
        for (int i = 0; i < T[k].n; i++, g++) {
            conn_t *c = &T[k].c[i];
            int gi = k + i * nthreads;
            c->role = (mode == M_BCAST || mode == M_NFAN || mode == M_REAL) ? (gi < npubs ? R_PUB : R_SUB) : R_SUB;
            c->line = (mode == M_REAL && c->role == R_SUB && nscen) ? (int) ((size_t) (gi - npubs) % nscen) : -1;
            if (mode == M_NPUB) { c->ev_pos = (size_t) gi; c->ev_step = (size_t) nconns; c->ev_hi = nevents / (size_t) nconns * (size_t) nconns; }
            (void) g;
        }
    long rss0 = server_pid ? rss_kb(server_pid) : -1, anon0 = server_pid ? proc_kb(server_pid, "RssAnon:") : -1;
    long file0 = server_pid ? proc_kb(server_pid, "RssFile:") : -1;
    uint64_t t0 = now_ns();
    for (int k = 0; k < nthreads; k++) pthread_create(&T[k].th, NULL, thr_main, &T[k]);
    /* wait for connect phase */
    int last = -1; uint64_t stall = now_ns();
    for (;;) {
        usleep(20000);
        int o = ng_atomic_load(&total_open), f = ng_atomic_load(&total_failed);
        if (o + f >= nconns) break;
        if (o != last) { last = o; stall = now_ns(); }
        if (now_ns() - stall > 15000000000ull) { fprintf(stderr, "connect stalled at %d/%d\n", o, nconns); break; }
    }
    double connect_s = (double) (now_ns() - t0) / 1e9;
    if (mode == M_NFAN) usleep(500000 + (useconds_t) nconns * 20);   /* let REQs register */
    if (mode == M_REAL) {                     /* wait for the startup REQs' EOSEs (max 120 s) */
        uint64_t w = now_ns();
        for (;;) {
            int pend = 0;
            for (int k = 0; k < nthreads; k++) for (int i = 0; i < T[k].n; i++) pend += T[k].c[i].pend_eose > 0;
            if (!pend || now_ns() - w > 120000000000ull) { if (!quiet) fprintf(stderr, "startup EOSE wait %.2fs, pending %d\n", (double) (now_ns() - w) / 1e9, pend); break; }
            usleep(50000);
        }
    }
    long rss1 = server_pid ? rss_kb(server_pid) : -1, anon1 = server_pid ? proc_kb(server_pid, "RssAnon:") : -1;
    if (!quiet) fprintf(stderr, "connected %d (failed %d) in %.2fs\n", ng_atomic_load(&total_open), ng_atomic_load(&total_failed), connect_s);

    int connected = ng_atomic_load(&total_open);
    ng_atomic_store(&phase, 1);
    sleep((unsigned) warmup);
    uint64_t m0 = 0, b0 = 0;
    for (int k = 0; k < nthreads; k++) { m0 += T[k].msgs; b0 += T[k].bytes; }
    double sc0 = server_pid ? cpu_s(server_pid) : 0, cc0 = self_cpu_s();
    ng_atomic_store(&measuring, true);
    uint64_t w0 = now_ns();
    if (stormspec) { ng_atomic_store(&storm_left, 0); ng_atomic_store(&storm_t0, w0 + (uint64_t) (atof(stormspec) * 1e9)); }
    for (int s = 0; s < duration * 10; s++) {
        usleep(100000);
        if (mode == M_NPUB) {     /* stop early when all events acked */
            uint64_t m = ng_atomic_load_explicit(&npub_acked, NG_MO_RELAXED);
            if (m >= nevents - (nevents % (size_t) nconns)) break;
        }
        if ((mode == M_NFAN || mode == M_REAL) && ng_atomic_load(&ev_next) >= nevents) { usleep(300000); break; }
    }
    ng_atomic_store(&measuring, false);
    double secs = (double) (now_ns() - w0) / 1e9;
    double sc1 = server_pid ? cpu_s(server_pid) : 0, cc1 = self_cpu_s();
    long rss2 = server_pid ? rss_kb(server_pid) : -1;
    long anon2 = server_pid ? proc_kb(server_pid, "RssAnon:") : -1, file2 = server_pid ? proc_kb(server_pid, "RssFile:") : -1;
    ng_atomic_store(&phase, 2);
    for (int k = 0; k < nthreads; k++) pthread_join(T[k].th, NULL);

    uint64_t msgs = 0, bytes = 0, oks = 0, fails = 0, bf = 0, bfb = 0, eo = 0, br = 0, cl = 0, no = 0;
    hist_t *h = need(calloc(4, sizeof(hist_t))), *he = h + 1, *hb = h + 2, *ho = h + 3;
    for (int k = 0; k < nthreads; k++) {
        msgs += T[k].msgs; bytes += T[k].bytes; oks += T[k].oks; fails += T[k].fails;
        bf += T[k].backfill; bfb += T[k].bfbytes; eo += T[k].eoses; br += T[k].browses; cl += T[k].closed; no += T[k].notices;
        const hist_t *src[4] = { &T[k].hist, &T[k].ehist, &T[k].bhist, &T[k].ohist };
        for (int j = 0; j < 4; j++) {
            for (int i = 0; i < HB; i++) h[j].b[i] += src[j]->b[i];
            h[j].n += src[j]->n; h[j].sum += src[j]->sum; if (src[j]->max > h[j].max) h[j].max = src[j]->max;
        }
    }
    (void) m0; (void) b0;
    if (mode == M_NFAN && getenv("NGLOAD_EVLAT") && ev_max_ns) {     /* stderr: one line per published event */
        for (size_t i = 0; i < nevents && ev_sent_ns[i]; i++) {
            fprintf(stderr, "ev %zu sent_ms=%.1f max_ms=%.2f\n", i, (double) (ev_sent_ns[i] - ev_sent_ns[0]) / 1e6, (double) ev_max_ns[i] / 1e6);
        }
    }
    printf("mode=%s conns=%d open=%d failed=%d threads=%d src_ips=%d connect_s=%.2f",
           ms, nconns, ng_atomic_load(&total_open), ng_atomic_load(&total_failed), nthreads, nsrc, connect_s);
    printf(" connected=%d dropped=%d", connected, connected - ng_atomic_load(&total_open));
    for (int i = 1; i < 256; i++) { unsigned n = ng_atomic_load(&connect_errno[i]); if (n) printf(" errno_%d=%u", i, n); }
    if (mode != M_HOLD)
        printf(" secs=%.2f msgs=%llu msgs_s=%.0f MB_s=%.1f", secs, (unsigned long long) msgs, (double) msgs / secs, (double) bytes / secs / 1e6);
    if (mode == M_NPUB || mode == M_NFAN || mode == M_REAL) printf(" ok=%llu rejected=%llu", (unsigned long long) oks, (unsigned long long) fails);
    if (mode == M_REAL) {
        printf(" backfill_ev=%llu backfill_MB=%.1f eose=%llu eose_ms_p50=%.1f p99=%.1f browse=%llu browse_s=%.1f browse_ms_p50=%.2f p99=%.2f closed=%llu notices=%llu",
               (unsigned long long) bf, (double) bfb / 1e6, (unsigned long long) eo, hq(he, .5) / 1e6, hq(he, .99) / 1e6,
               (unsigned long long) br, (double) br / secs, hq(hb, .5) / 1e6, hq(hb, .99) / 1e6, (unsigned long long) cl, (unsigned long long) no);
        printf(" ack_ms_p50=%.2f p99=%.2f", hq(ho, .5) / 1e6, hq(ho, .99) / 1e6);
        if (stormspec) {
            uint64_t d = ng_atomic_load(&storm_done_ns), s0 = ng_atomic_load(&storm_t0);
            printf(" storm_left=%d storm_recover_s=%.2f", ng_atomic_load(&storm_left), d > s0 ? (double) (d - s0) / 1e9 : -1.0);
        }
    }
    if (h->n) printf(" lat_us_p50=%.0f p95=%.0f p99=%.0f p999=%.0f max=%.0f", hq(h, .5) / 1e3, hq(h, .95) / 1e3, hq(h, .99) / 1e3, hq(h, .999) / 1e3, (double) h->max / 1e3);
    if (server_pid) {
        printf(" srv_rss_base_mb=%.1f srv_rss_conn_mb=%.1f bytes_per_conn=%.0f srv_rss_end_mb=%.1f srv_cpu_pct=%.0f",
               (double) rss0 / 1024.0, (double) rss1 / 1024.0,
               (double) (rss1 - rss0) * 1024.0 / (double) (ng_atomic_load(&total_open) ? ng_atomic_load(&total_open) : 1),
               (double) rss2 / 1024.0, (sc1 - sc0) / secs * 100);
        printf(" anon_bytes_per_conn=%.0f",
               (double) (anon1 - anon0) * 1024.0 / (double) (ng_atomic_load(&total_open) ? ng_atomic_load(&total_open) : 1));
        /* after the run: transient connect-phase memory has been released */
        printf(" idle_bytes_per_conn=%.0f",
               (double) (rss2 - rss0) * 1024.0 / (double) (ng_atomic_load(&total_open) ? ng_atomic_load(&total_open) : 1));
        /* the same split by kind: heap/stacks vs mapped file pages (an mmap'd
         * database page counts once per reader connection that maps it) */
        printf(" end_anon_per_conn=%.0f end_file_per_conn=%.0f",
               (double) (anon2 - anon0) * 1024.0 / (double) (ng_atomic_load(&total_open) ? ng_atomic_load(&total_open) : 1),
               (double) (file2 - file0) * 1024.0 / (double) (ng_atomic_load(&total_open) ? ng_atomic_load(&total_open) : 1));
    }
    printf(" client_cpu_pct=%.0f\n", (cc1 - cc0) / secs * 100);
    for (int i = 0; i < cr_k; i++) printf("closed_reason %lu %s\n", cr_n[i], cr_text[i]);
    fflush(stdout);
    free(h); free(cnt);
    return 0;
}
