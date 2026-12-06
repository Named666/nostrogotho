/* ngws_internal.h - shared by the ngws modules only (not a public API).
 *
 *   ngws.c            event loop and server: uSockets callbacks, per-loop
 *                     task queue and wakeup, end-of-iteration flush, load
 *                     shedding, listen/run/stop, socket accessors
 *   ngws_handshake.c  HTTP request parsing, WebSocket upgrade (101), plain
 *                     HTTP responses
 *   ngws_frame.c      frame input: header validation, unmasking, message
 *                     reassembly, control frames, close-drain
 *   ngws_send.c       send queue: per-iteration iovec queue in the loop
 *                     arena, private backlog, writev flush, close frames
 *
 * Every function here runs on the socket's loop thread.
 */
#ifndef NGWS_INTERNAL_H_
#define NGWS_INTERNAL_H_

#include "ngws.h"
#include "ngws_tls.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "libusockets.h"
#include "internal/internal.h"     /* struct us_socket_t: socket <-> extension without calls */
#include "platform/ng_atomic.h"
#include "platform/ng_platform.h"

#define MAX_HTTP_HEADER   8192
#define ARENA_CHUNK       (256 * 1024)
#define SEND_WATERMARK    (64 * 1024)
#define DIRECT_MIN        (64 * 1024)  /* frames this big skip the arena copy (send_direct) */
#define MSG_CHUNK         65536      /* pooled message-assembly buffer */
#define POOL_MAX          256        /* pooled buffers kept per loop */
#define MAX_LOOPS         64

enum { ST_HTTP = 0, ST_WS, ST_CLOSING, ST_CLOSED, ST_HTTP_WAIT /* reply deferred (ngws_http_later) */ };

/* Loop-owned sets of sockets (dirty, backlog owners, read-paused) are arrays; a member socket stores its position + 1 (0 = not
 * a member), so membership costs 4 bytes per socket instead of two list
 * pointers, and add / delete stay O(1) (delete moves the last entry). */
typedef struct { struct sockx **v; uint32_t n, cap; } xset_t;

/* A socket's buffers. Idle sockets have none and share the read-only
 * nx_io_empty (reads see zeros, a write would fault); nx_io_own() gives the
 * socket a private one before the first write, nx_io_trim() returns it
 * once every buffer is gone. Sizes are 32-bit: messages are bounded by
 * max_payload and output by max_backpressure (both capped at 1 GiB in
 * ngws_server_create). */
typedef struct {
    unsigned char *rbuf;                       /* HTTP header / native partial frame */
    unsigned char *msg;                        /* fragmented message / split control frame */
    char *obuf;                                /* backlog the kernel did not take */
    uint64_t skip;                             /* closing: payload bytes still to discard */
    struct ngws_http_later *later;             /* ST_HTTP_WAIT: the pending reply */
    uint32_t rlen, rcap, mlen, mcap, olen, ooff, ocap;
} nx_io_t;
extern const nx_io_t nx_io_empty;

typedef struct sockx {
    uint32_t dpos, bpos, ppos;        /* set positions + 1: dirty, blog, paused */
    uint8_t state, msg_op, ping_sent, shutdown_after_flush, in_data, in_frame, frame_op, drain;
    uint8_t opened;                   /* on_open ran: on_close is owed */
    /* the uSockets socket is just before this struct (S(x)); the loop is in
     * the socket context's extension (LOOP(x)) */
    uint32_t qhead, qtail;                     /* this iteration's iovec queue (node idx+1) */
    uint32_t qbytes;
    nx_io_t *io;                               /* buffers; &nx_io_empty while it has none */
    struct nx_tls *tls;                        /* TLS state (ngws_tls.c); NULL: plain TCP */
} sockx_t;
typedef struct nx_tls nx_tls_t;

#define USER_OFF ((sizeof(sockx_t) + 7) & ~(size_t) 7)

typedef struct pool_item { struct pool_item *next; } pool_item_t;
typedef struct arena_chunk { struct arena_chunk *next; size_t cap, used; unsigned char data[]; } arena_chunk_t;
typedef struct { const void *p; size_t len; uint32_t next; } ionode_t;
typedef struct { void (*fn)(void *); void *arg; } defer_t;

struct ngws_loop {
    int idx;
    ngws_server_t *srv;
    struct us_loop_t *loop;
    struct us_socket_context_t *ctx;
    struct us_listen_socket_t **ls;     /* this loop's listening sockets (n_ls) */
    int n_ls;
    bool ctx_closed;                    /* loop_stop_listening ran */
    struct us_timer_t *grace;           /* stop: closes the sockets that did not answer our Close */
    pthread_t th;
    pthread_mutex_t mu;
    ngws_task_t *head, *tail;
    ng_atomic_bool wake_pending;
    xset_t dirty;                       /* sockets with output to flush this iteration */
    xset_t blog;                        /* sockets with a backlog buffer (obuf) */
    xset_t paused;                      /* read-paused sockets */
    arena_chunk_t *arena, *arena_cur;
    ionode_t *nodes; uint32_t n_nodes, cap_nodes;
    defer_t *defer; uint32_t n_defer, cap_defer;
    pool_item_t *msg_pool; int n_msg_pool;
    int64_t busy_ms;                    /* last iteration that queued output */
    unsigned char *tls_buf;             /* TLS: records sealed for one write (NX_TLS_SCRATCH) */
    void *user;
};

struct ngws_server {
    ngws_config_t cfg;
    int n_loops;
    ngws_loop_t loops[MAX_LOOPS];
    ng_atomic_bool stopping;
    ng_atomic_bool handover;             /* stopping for a restart: the listening sockets stay open */
    int exp_fd[MAX_LOOPS];               /* handover: kept copies of the listening sockets */
    ng_atomic_int n_exp;
    ng_atomic_size backlog_total;        /* sum of obuf capacities, all loops */
    ng_atomic_ullong closed_conn_limit, closed_total_limit;
    bool uncork;                        /* flush a socket at the end of its on_data */
    bool trim;                          /* idle loops may call malloc_trim (glibc malloc in use) */
    pthread_mutex_t tls_mu;             /* guards tls (swapped by ngws_server_set_tls) */
    ngws_tls_creds_t *tls;              /* credentials for new handshakes; NULL: no TLS */
    ng_atomic_bool tls_on;              /* tls != NULL, read without the lock */
};

/* us_socket_ext(0, s) is s + 1 (non-TLS); the context extension holds the loop. */
static inline sockx_t *X(struct us_socket_t *s) { return (sockx_t *) (void *) (s + 1); }
static inline struct us_socket_t *S(const sockx_t *x) { return (struct us_socket_t *) (void *) x - 1; }
static inline ngws_loop_t *LOOP(const sockx_t *x) { return *(ngws_loop_t **) (void *) (S(x)->context + 1); }
/* The casts above and USER_OFF are only right while these hold. */
NG_STATIC_ASSERT(sizeof(struct us_socket_t) % __alignof__(sockx_t) == 0, sockx_follows_socket_aligned);
NG_STATIC_ASSERT(sizeof(struct us_socket_context_t) % __alignof__(ngws_loop_t *) == 0, ctx_ext_aligned);
NG_STATIC_ASSERT(USER_OFF >= sizeof(sockx_t) && USER_OFF % 8 == 0 && USER_OFF - sizeof(sockx_t) < 8, user_off_is_next_8);
static inline ngws_server_t *SRV(sockx_t *x) { return LOOP(x)->srv; }
static inline bool nx_io_private(const sockx_t *x) { return x->io != &nx_io_empty; }
bool nx_io_own(sockx_t *x);                        /* false: out of memory */
void nx_io_trim(sockx_t *x);                       /* back to nx_io_empty when no buffer is left */

/* ngws_send.c */
void nx_dirty_add(sockx_t *x);
bool nx_set_add(xset_t *s, sockx_t *x, uint32_t *pos);
void nx_set_del(xset_t *s, sockx_t *x, size_t pos_off);
#define NX_SET_DEL(set, x, field) nx_set_del((set), (x), offsetof(sockx_t, field))
void nx_dirty_del(sockx_t *x);
void nx_arena_reset(ngws_loop_t *l);
void nx_loop_trim(ngws_loop_t *l, bool busy);      /* idle: release scratch arrays */
char *nx_out_reserve(sockx_t *x, size_t n);        /* NULL: limit/OOM, socket terminated */
void nx_out_release(sockx_t *x);
bool nx_flush(sockx_t *x);                         /* true: everything written */
int nx_queue_frame(sockx_t *x, int op, const void *data, size_t len);
void nx_close_after_flush(sockx_t *x);
void nx_ws_fail(sockx_t *x, int code);             /* close frame + wait for the peer */

/* ngws_handshake.c: header bytes consumed, 0 incomplete, -1 answered/failed */
long nx_handle_http(sockx_t *x, const char *b, size_t n);

/* ngws_frame.c */
void nx_ws_feed(sockx_t *x, unsigned char *data, size_t len);
void nx_free_inputs(sockx_t *x);
void nx_drain_input(sockx_t *x, unsigned char *d, size_t n);

/* ngws_handshake.c: a socket in ST_HTTP_WAIT closed (its reply is dropped) */
void nx_http_later_detach(sockx_t *x);

/* ngws.c: the loop's list of open WebSockets */
void nx_read_off(sockx_t *x);
/* ngws.c: bytes of the HTTP / WebSocket stream (plain TCP, or opened TLS records) */
void nx_plain_input(sockx_t *x, unsigned char *data, size_t length);
/* ngws_send.c: FIN after the output (close_notify first on TLS) */
void nx_shutdown(sockx_t *x);

#define NX_TLS_SCRATCH (4 * (NX_TLS_MAX_PLAIN + NX_TLS_MAX_OVER))

#endif /* NGWS_INTERNAL_H_ */
