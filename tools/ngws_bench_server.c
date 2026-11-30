/* Reference server for benchmarking the ngws layer (it mirrored a uWS
 * reference server, tools/bench/uws_ref.cpp, now only in git history).
 *   ngws_bench_server <port> <loops> echo|broadcast
 * echo:      every message is echoed back.
 * broadcast: every message is published to all sockets on the same loop
 *            (framed once, same bytes appended to every socket).        */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ngws/ngws.h"
#include <signal.h>
#include <unistd.h>

/* PGO training build (-fprofile-generate defines __gcov_dump): write the
 * profile when the benchmark harness kills us. Weak + unconditional so the
 * gen and use builds have the same control flow. */
extern void __gcov_dump(void) __attribute__((weak));
static void on_term(int sig) { (void) sig; __gcov_dump(); _exit(0); }

static int mode_bcast;

/* Broadcast mode: this loop's open sockets (one loop per thread); each
 * socket's user data holds its index. */
static __thread ngws_socket_t **socks;
static __thread size_t nsocks, capsocks;

static void on_open(ngws_socket_t *ws, const ngws_http_req_t *req) {
    (void) req;
    if (nsocks == capsocks) {
        size_t nc = capsocks ? capsocks * 2 : 1024;
        ngws_socket_t **nv = realloc(socks, nc * sizeof *nv);
        if (!nv) { ngws_terminate(ws); return; }
        socks = nv; capsocks = nc;
    }
    *(size_t *) ngws_user(ws) = nsocks + 1;
    socks[nsocks++] = ws;
}

static void on_close(ngws_socket_t *ws, int code) {
    (void) code;
    size_t i = *(size_t *) ngws_user(ws);
    if (!i) return;
    socks[i - 1] = socks[--nsocks];
    *(size_t *) ngws_user(socks[i - 1]) = i;
}

static void on_message(ngws_socket_t *ws, char *d, size_t n, int op) {
    if (!mode_bcast) { ngws_send(ws, d, n, op); return; }
    char *fbuf = ngws_loop_alloc_frame(ngws_socket_loop(ws), ngws_frame_overhead(n) + n);   /* frame once, share */
    struct { const char *f; size_t n; } b = { fbuf, ngws_frame_build(fbuf, op, d, n) };
    for (size_t i = nsocks; i-- > 0;) if (i < nsocks) ngws_send_shared(socks[i], b.f, b.n);
}

static const char *mode_name = "echo";
static int n_loops;
static void on_listen(int port) {    /* port 0 = the kernel's pick, read by run_all_tests.sh */
    fprintf(stderr, "ngws bench server :%d loops=%d mode=%s\n", port, n_loops, mode_name);
}

int main(int argc, char **argv) {
    ngws_config_t c = {0};
    c.port = argc > 1 ? atoi(argv[1]) : 9001;
    c.loops = argc > 2 ? atoi(argv[2]) : 1;
    mode_bcast = argc > 3 && strcmp(argv[3], "broadcast") == 0;
    c.on_message = on_message;
    if (mode_bcast) { c.on_open = on_open; c.on_close = on_close; c.user_size = sizeof(size_t); }
    c.max_payload = 16u << 20;
    c.max_backpressure = 64u << 20;
    c.idle_timeout = 120;
    if (__gcov_dump) { signal(SIGTERM, on_term); signal(SIGINT, on_term); }
    c.on_listen = on_listen;
    n_loops = c.loops; mode_name = mode_bcast ? "broadcast" : "echo";
    ngws_server_t *s = ngws_server_create(&c);
    return ngws_server_run(s) ? 0 : 1;
}
