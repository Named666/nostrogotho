/* ngws - small multithreaded WebSocket server in pure C (MIT, in-tree).
 *
 * Transport: uSockets (Apache-2.0, epoll, no TLS).
 * Framing:   in-tree zero-copy codec (ws_proto.c). wslay (MIT) was benchmarked
 *            as an alternative and lost on CPU per byte, see BENCHMARKS.md.
 * Handshake: in-tree SHA-1/base64 (ws_proto.c).
 *
 * Threading model: N event loops (one thread each), all listening on the same
 * port with SO_REUSEPORT. Every ngws_socket_t belongs to exactly one loop and
 * may only be touched on that loop's thread. Other threads talk to a loop with
 * ngws_loop_post(), which is thread-safe, allocation-free (intrusive task) and
 * coalesces wakeups.
 *
 * Writes are corked: ngws_send() appends to the socket's output buffer and the
 * buffer is flushed with one write() at the end of the current loop iteration,
 * so many messages to the same socket in one iteration cost one syscall.
 *
 * Ownership: data passed to callbacks (message, request) is borrowed until
 * the callback returns; ngws_send copies. Per-socket user data
 * (cfg.user_size bytes, ngws_user) and per-loop user pointers belong to the
 * application. Posted tasks are intrusive: the poster owns the memory until
 * the task runs.
 * Errors: ngws_server_create returns NULL; ngws_server_run false if listen
 * failed; ngws_send reports NGWS_SEND_*; protocol violations close the
 * socket with the RFC 6455 status code (1002/1007/1009). */
#ifndef NGWS_H_
#define NGWS_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ngws_server ngws_server_t;
typedef struct ngws_loop ngws_loop_t;
typedef struct ngws_socket ngws_socket_t;

enum { NGWS_OP_CONT = 0, NGWS_OP_TEXT = 1, NGWS_OP_BINARY = 2,
       NGWS_OP_CLOSE = 8, NGWS_OP_PING = 9, NGWS_OP_PONG = 10 };

/* Result of ngws_send(). */
enum { NGWS_SEND_OK = 0,        /* written to the kernel or corked */
       NGWS_SEND_BACKPRESSURE,  /* buffered: above drain watermark */
       NGWS_SEND_DROPPED };     /* socket closing/closed or limit exceeded */

typedef struct {
    const char *method; size_t method_len;
    const char *path;   size_t path_len;
    const char *headers; size_t headers_len;   /* raw header block */
    const char *body;   size_t body_len;       /* Content-Length bytes (max_http_body), else NULL / 0 */
} ngws_http_req_t;

/* The live-restart handover format (docs/TLS.md, "Live handover"): this
 * build writes NGWS_HANDOVER_VERSION and reads NGWS_HANDOVER_READS_MIN
 * through NGWS_HANDOVER_VERSION. The version covers the whole blob,
 * including the application's per-connection state (relay_core, the NIP
 * plugins): bump it when any of those encodings changes, keep a reader
 * for the old one and lower READS_MIN, or leave READS_MIN at the new
 * version (the preflight then refuses to restart into an older binary and
 * keeps serving). */
#define NGWS_HANDOVER_VERSION   1u
#define NGWS_HANDOVER_READS_MIN 1u

typedef struct {
    /* WebSocket callbacks (loop thread). */
    void (*on_open)(ngws_socket_t *ws, const ngws_http_req_t *req);
    void (*on_message)(ngws_socket_t *ws, char *data, size_t len, int opcode);
    void (*on_close)(ngws_socket_t *ws, int code);
    void (*on_drain)(ngws_socket_t *ws);
    /* Plain HTTP request (non-upgrade). Must call ngws_http_respond() or
     * ngws_http_later(). NULL: reply 426 Upgrade Required. */
    void (*on_http)(ngws_socket_t *s, const ngws_http_req_t *req);
    /* Per-loop init/teardown on the loop thread (optional). */
    void (*on_loop_start)(ngws_loop_t *loop);
    void (*on_loop_stop)(ngws_loop_t *loop);

    /* Called once on the calling thread when every loop listens, with the
     * bound port (the kernel's pick when port is 0), before serving (optional). */
    void (*on_listen)(int port);

    int port;                    /* 0 = any free port (reported to on_listen) */
    const char *host;            /* NULL = any */
    int loops;                   /* event-loop threads (default 1) */
    size_t max_payload;          /* max message size, close 1009 (default 16 MiB) */
    size_t max_backpressure;     /* per-socket buffered-bytes cutoff, close socket (default 16 MiB) */
    size_t max_total_backlog;    /* process-wide user-space backlog budget (bytes, 0 = none).
                                  * Over it, any socket that must grow a backlog beyond the
                                  * drain watermark (64 KiB), i.e. a slow reader, is closed. */
    int listen_backlog;          /* listen(2) backlog; 0 = net.core.somaxconn (fallback 4096).
                                  * The kernel silently caps it at somaxconn. */
    unsigned idle_timeout;       /* seconds; 0 = off. A ping is sent at timeout,
                                  * the socket is closed if nothing arrives by the
                                  * next one. Must be a multiple of 4. */
    unsigned handshake_timeout;  /* seconds (default 12); also bounds a deferred HTTP reply */
    size_t max_http_body;        /* bytes of a plain-HTTP request body (Content-Length only;
                                  * chunked is refused 411). 0 = no body accepted (413). */
    size_t user_size;            /* bytes of per-socket user data */
    void *user;                  /* opaque, owned by the caller */
    /* Zero-downtime restart: listening sockets of the previous process
     * (n_inherit <= 64 fds). They are adopted instead of binding, spread over
     * the loops; the port is theirs unless a different nonzero port is
     * configured (then they are closed and the port is bound). */
    const int *inherit_fds; int n_inherit;
    /* Plain (non-TLS) policy: called on the loop thread with the TCP peer
     * ("a.b.c.d:port" / "[v6]:port") when a plain connection sends its
     * first bytes. false: it is answered "426 Upgrade Required" (use
     * wss:// or https://) and closed, whatever it sent. NULL: accept. */
    bool (*plain_ok)(const char *peer);
    /* Live restart, in the new image: called once, on the last loop to
     * finish, after every saved socket was adopted (n of them). */
    void (*on_restored)(unsigned n);
    unsigned stop_grace_ms;      /* stop: wait this long (default 1000) for clients to answer our Close(1001) */
    int skip_utf8_check;        /* 1: don't validate TEXT payloads as UTF-8 (RFC 6455 8.1 requires it) */

    /* Live restart (ngws_server_freeze below). on_save: append the
     * application's state for this WebSocket to *buf (length *len,
     * capacity *cap, realloc'd); false: the socket is closed instead of
     * handed over. on_restore, in the next image: the socket is open again
     * with that state, instead of on_open (no HTTP request); false: it is
     * closed (no on_close). restore / restore_len: the bytes from
     * ngws_server_handover_data of the previous image (NULL: none). */
    bool (*on_save)(ngws_socket_t *ws, unsigned char **buf, size_t *len, size_t *cap);
    bool (*on_restore)(ngws_socket_t *ws, const void *data, size_t len);
    const void *restore; size_t restore_len;
} ngws_config_t;

ngws_server_t *ngws_server_create(const ngws_config_t *cfg);

/* --- TLS (ngws_tls.c, vendored BearSSL; docs/TLS.md) ----------------------
 * With credentials installed, a connection whose first byte is a TLS
 * handshake record (0x16) is served over TLS 1.2 (wss:// / https://);
 * any other first byte is plain HTTP / ws:// on the same port. */
typedef struct ngws_tls_creds ngws_tls_creds_t;
/* Load a PEM certificate chain (leaf first, then intermediates) and a PEM
 * private key (RSA or EC: "PRIVATE KEY", "RSA PRIVATE KEY", "EC PRIVATE
 * KEY"; not encrypted). Checks that the key is the leaf's. NULL on error,
 * with a message in err. The result holds one reference. */
ngws_tls_creds_t *ngws_tls_creds_load(const char *cert_file, const char *key_file, char *err, size_t errlen);
void ngws_tls_creds_release(ngws_tls_creds_t *c);
const char *ngws_tls_creds_describe(const ngws_tls_creds_t *c);   /* "EC P-256, chain of 2 certificates" */
/* Credentials for new handshakes from now on (any thread; takes over the
 * caller's reference; NULL: no TLS for new connections). Connections past
 * their handshake do not use them, so a swap affects only new handshakes. */
void ngws_server_set_tls(ngws_server_t *srv, ngws_tls_creds_t *c);
/* Runs all loops; blocks until ngws_server_stop(). Returns false if listen failed. */
bool ngws_server_run(ngws_server_t *srv);
void ngws_server_stop(ngws_server_t *srv);     /* thread-safe */
/* Like ngws_server_stop, for a restart: the listening sockets are not closed
 * for good, a copy of each (no close-on-exec) survives for
 * ngws_server_listeners, so the kernel keeps queuing connections until a
 * successor adopts them. False if the server was already stopping. */
bool ngws_server_stop_handover(ngws_server_t *srv);
/* Live restart: the process hands its open WebSockets (TLS state, partial
 * frames and queued output included) to its next image across execve; no
 * client sees a Close (docs/TLS.md, "Live handover").
 *   1. ngws_server_freeze: the loops stop accepting (a copy of each
 *      listening socket is kept, as ngws_server_stop_handover does) and
 *      stop reading the WebSockets (what arrives stays in the kernel or in
 *      their input buffers); the other sockets (HTTP, TLS handshakes,
 *      closing WebSockets) get stop_grace_ms to finish, then are closed.
 *      Output still flows. False if already stopping or freezing.
 *   2. ngws_server_frozen turns true once only WebSockets are left.
 *   3. The application stops producing output, then ngws_server_handover:
 *      each loop writes out what it can, saves every WebSocket (state,
 *      unsent output, cfg.on_save's bytes), keeps its fd open without
 *      close-on-exec, closes the uSockets objects without on_close, and
 *      exits: ngws_server_run returns.
 *   4. ngws_server_handover_data: those bytes (owned by srv), for the next
 *      image's cfg.restore. A version mismatch there closes the fds. */
bool ngws_server_freeze(ngws_server_t *srv);
/* Before ngws_server_freeze: stop accepting (the kernel queues connects)
 * but keep serving every established connection as usual, while the TLS
 * handshakes, HTTP requests awaiting a reply and closing sockets that are
 * in flight finish. ngws_server_quiet turns true when none is left (the
 * caller bounds the wait and freezes anyway); ngws_server_inflight is how
 * many were left at the last look. False if already stopping. */
bool ngws_server_quiesce(ngws_server_t *srv);
bool ngws_server_quiet(ngws_server_t *srv);
int ngws_server_inflight(ngws_server_t *srv);
bool ngws_server_frozen(ngws_server_t *srv);
void ngws_server_handover(ngws_server_t *srv);
const void *ngws_server_handover_data(ngws_server_t *srv, size_t *len);
/* After ngws_server_run returned from a handover stop: the kept listening
 * fds (at most max). */
int ngws_server_listeners(ngws_server_t *srv, int *fds, int max);
/* listen(2) backlog actually requested for cfg (see listen_backlog). */
int ngws_listen_backlog(const ngws_config_t *cfg);
/* Bytes currently held in socket backlogs (capacity of the private output
 * buffers, i.e. memory), all loops. Any thread, relaxed. */
size_t ngws_server_backlog_bytes(ngws_server_t *srv);
typedef struct {
    unsigned long long backlog_bytes;     /* as above */
    unsigned long long closed_conn_limit; /* sockets closed: per-socket max_backpressure */
    unsigned long long closed_total_limit;/* sockets closed: process-wide max_total_backlog */
} ngws_stats_t;
void ngws_server_stats(ngws_server_t *srv, ngws_stats_t *out);
ngws_loop_t *ngws_server_loop(ngws_server_t *srv, int idx);

/* --- loop thread only ----------------------------------------------------- */
int  ngws_send(ngws_socket_t *ws, const void *data, size_t len, int opcode);
/* Append an already-framed message given as three consecutive pieces
 * (copied into one region; see ngws_frame_build). */
int  ngws_send_raw3(ngws_socket_t *ws, const void *a, size_t an, const void *b, size_t bn, const void *c, size_t cn);
/* Zero-copy: queue caller memory holding a complete frame. It must stay valid
 * until the end of the current loop iteration (see ngws_loop_alloc_frame/defer). */
int  ngws_send_shared(ngws_socket_t *ws, const void *frame, size_t len);
void ngws_close(ngws_socket_t *ws, int code, const char *reason);  /* graceful */
void ngws_terminate(ngws_socket_t *ws);                            /* abrupt */
size_t ngws_buffered(ngws_socket_t *ws);
void *ngws_user(ngws_socket_t *ws);
ngws_loop_t *ngws_socket_loop(ngws_socket_t *ws);
/* Peer address as text, e.g. "1.2.3.4:5678". Returns length. */
int  ngws_remote_address(ngws_socket_t *ws, char *buf, size_t cap);
/* Plain-HTTP reply; socket is closed after the body is flushed. */
void ngws_http_respond(ngws_socket_t *s, const char *status, const char *extra_headers,
                       const char *content_type, const void *body, size_t len);
/* Deferred plain-HTTP reply: call inside on_http instead of
 * ngws_http_respond(). The socket stays open (bounded by handshake_timeout)
 * until ngws_http_later_respond(), which must be called exactly once, from
 * any thread; it copies the reply and sends it on the socket's loop, or
 * drops it if the socket closed meanwhile. NULL on allocation failure. */
typedef struct ngws_http_later ngws_http_later_t;
ngws_http_later_t *ngws_http_later(ngws_socket_t *s);
void ngws_http_later_respond(ngws_http_later_t *h, const char *status, const char *extra_headers,
                             const char *content_type, const void *body, size_t len);
/* Flow control: stop parsing this socket's input and stop reading it from
 * the kernel (callable from on_message; frames already read are kept and
 * delivered after ngws_resume). A paused socket is not idle-timed out. */
void ngws_pause(ngws_socket_t *ws);
void ngws_resume(ngws_socket_t *ws);
bool ngws_paused(ngws_socket_t *ws);
/* Visit every read-paused socket on this loop; fn may resume or close it. */
/* Every open WebSocket of the loop (loop thread); fn may close it. */
void ngws_loop_foreach_ws(ngws_loop_t *loop, void (*fn)(ngws_socket_t *ws, void *arg), void *arg);
void ngws_loop_foreach_paused(ngws_loop_t *loop, void (*fn)(ngws_socket_t *ws, void *arg), void *arg);
/* Scratch memory valid until the end of the current loop iteration,
 * unaligned: frames allocated back to back this way and passed to
 * ngws_send_shared() in order coalesce into one iovec per socket. */
void *ngws_loop_alloc_frame(ngws_loop_t *loop, size_t n);
/* Run fn(arg) at the end of the current iteration, after output is flushed
 * (e.g. to drop a reference on a frame passed to ngws_send_shared). */
void ngws_loop_defer(ngws_loop_t *loop, void (*fn)(void *), void *arg);
int  ngws_loop_index(ngws_loop_t *loop);

/* --- any thread -------------------------------------------------------------- */
typedef struct ngws_task {
    struct ngws_task *next;
    void (*run)(struct ngws_task *t, ngws_loop_t *loop);
} ngws_task_t;
/* Queue t->run(t, loop) on the loop's thread. Thread-safe, no allocation. */
void ngws_loop_post(ngws_loop_t *loop, ngws_task_t *t);

/* Serialize a server->client frame into out (needs len + 10 bytes).
 * Returns total frame length. Thread-safe; use it to frame a broadcast once
 * and ngws_send_shared() the same bytes to many sockets. */
size_t ngws_frame_build(void *out, int opcode, const void *data, size_t len);
size_t ngws_frame_overhead(size_t len);

#endif
