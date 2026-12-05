/* ngws_handshake - HTTP and the WebSocket upgrade (see ngws_internal.h). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ngws_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ws_proto.h"

void ngws_http_respond(ngws_socket_t *ws, const char *status, const char *extra,
                       const char *ctype, const void *body, size_t len) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    sockx_t *x = X(s);
    if (x->state != ST_HTTP || us_socket_is_closed(0, s)) return;
    char head[1024];
    int hl = snprintf(head, sizeof(head),
        "HTTP/1.1 %s\r\n%sContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        status, extra ? extra : "", ctype ? ctype : "text/plain", len);
    if (hl < 0 || (size_t) hl >= sizeof(head)) hl = 0;
    char *p = nx_out_reserve(x, (size_t) hl + len);
    if (!p) return;
    memcpy(p, head, (size_t) hl);
    if (len) memcpy(p + hl, body, len);
    nx_close_after_flush(x);
}

static bool header_value(const char *h, size_t n, const char *name, const char **v, size_t *vl) {
    size_t nl = strlen(name);
    const char *p = h, *end = h + n;
    while (p < end) {
        const char *eol = (const char *) memchr(p, '\n', (size_t) (end - p));
        if (!eol) eol = end;
        if ((size_t) (eol - p) > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *a = p + nl + 1, *b = eol;
            while (a < b && (*a == ' ' || *a == '\t')) a++;
            while (b > a && (b[-1] == '\r' || b[-1] == ' ' || b[-1] == '\t')) b--;
            *v = a; *vl = (size_t) (b - a);
            return true;
        }
        p = eol + 1;
    }
    return false;
}
static bool contains_ci(const char *v, size_t vl, const char *needle) {
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= vl; i++) if (strncasecmp(v + i, needle, n) == 0) return true;
    return false;
}

/* Returns header bytes consumed, 0 if incomplete, -1 if the request was answered/failed. */
long nx_handle_http(sockx_t *x, const char *b, size_t n) {
    ngws_server_t *srv = SRV(x);
    const char *endh = NULL;
    for (size_t i = 3; i < n; i++)
        if (b[i] == '\n' && b[i-1] == '\r' && b[i-2] == '\n' && b[i-3] == '\r') { endh = b + i + 1; break; }
    if (!endh) {
        if (n > MAX_HTTP_HEADER) { ngws_http_respond((ngws_socket_t *) S(x), "431 Request Header Fields Too Large", NULL, NULL, "", 0); return -1; }
        return 0;
    }
    size_t hn = (size_t) (endh - b);
    ngws_http_req_t req = {0};
    const char *sp = (const char *) memchr(b, ' ', hn);
    if (!sp) { ngws_http_respond((ngws_socket_t *) S(x), "400 Bad Request", NULL, NULL, "", 0); return -1; }
    req.method = b; req.method_len = (size_t) (sp - b);
    req.path = sp + 1;
    const char *sp2 = (const char *) memchr(req.path, ' ', (size_t) (endh - req.path));
    req.path_len = sp2 ? (size_t) (sp2 - req.path) : 0;
    const char *eol = (const char *) memchr(b, '\n', hn);
    req.headers = eol ? eol + 1 : endh; req.headers_len = (size_t) (endh - req.headers);

    const char *v; size_t vl;
    bool upgrade = req.method_len == 3 && memcmp(b, "GET", 3) == 0 &&
                   header_value(req.headers, req.headers_len, "Upgrade", &v, &vl) && contains_ci(v, vl, "websocket");
    if (!upgrade) {
        /* A body comes only with Content-Length (bounded by max_http_body);
         * wait until all of it is buffered. */
        if (header_value(req.headers, req.headers_len, "Transfer-Encoding", &v, &vl)) {
            ngws_http_respond((ngws_socket_t *) S(x), "411 Length Required", NULL, NULL, "", 0); return -1;
        }
        if (header_value(req.headers, req.headers_len, "Content-Length", &v, &vl)) {
            size_t clen = 0;
            if (vl == 0 || vl > 12) { ngws_http_respond((ngws_socket_t *) S(x), "400 Bad Request", NULL, NULL, "", 0); return -1; }
            for (size_t i = 0; i < vl; i++) {
                if (v[i] < '0' || v[i] > '9') { ngws_http_respond((ngws_socket_t *) S(x), "400 Bad Request", NULL, NULL, "", 0); return -1; }
                clen = clen * 10 + (size_t) (v[i] - '0');
            }
            if (clen > srv->cfg.max_http_body) {
                ngws_http_respond((ngws_socket_t *) S(x), "413 Payload Too Large", NULL, NULL, "", 0); return -1;
            }
            if (n < hn + clen) return 0;
            if (clen) { req.body = endh; req.body_len = clen; }
        }
        if (srv->cfg.on_http) srv->cfg.on_http((ngws_socket_t *) S(x), &req);
        if (x->state == ST_HTTP && !us_socket_is_closed(0, S(x)))
            ngws_http_respond((ngws_socket_t *) S(x), "426 Upgrade Required", "Upgrade: websocket\r\n", NULL, "", 0);
        return -1;
    }
    if (!header_value(req.headers, req.headers_len, "Sec-WebSocket-Key", &v, &vl) || vl == 0 || vl > 64) {
        ngws_http_respond((ngws_socket_t *) S(x), "400 Bad Request", NULL, NULL, "", 0); return -1;
    }
    char accept[29];
    ws_accept_key(v, vl, accept);
    static const char r1[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ";
    char *p = nx_out_reserve(x, sizeof(r1) - 1 + 28 + 4);
    if (!p) return -1;
    memcpy(p, r1, sizeof(r1) - 1); p += sizeof(r1) - 1;
    memcpy(p, accept, 28); p += 28;
    memcpy(p, "\r\n\r\n", 4);
    x->state = ST_WS;
    x->opened = 1;                              /* on_close is owed from here on */
    us_socket_timeout(0, S(x), srv->cfg.idle_timeout);
    if (srv->cfg.on_open) srv->cfg.on_open((ngws_socket_t *) S(x), &req);
    if (us_socket_is_closed(0, S(x))) return -1;
    return (long) hn;
}

/* ---- deferred replies ------------------------------------------------------
 * The pending reply and its socket point at each other while the socket
 * waits (x->io->later, h->s); both links are only touched on the loop
 * thread: on close (nx_http_later_detach) or when the posted reply runs. */
struct ngws_http_later {
    ngws_task_t task;                   /* first: the posted reply */
    ngws_loop_t *loop;
    struct us_socket_t *s;              /* NULL once the socket closed */
    char *status, *extra, *ctype, *body;
    size_t len;
};

ngws_http_later_t *ngws_http_later(ngws_socket_t *ws) {
    struct us_socket_t *s = (struct us_socket_t *) ws;
    sockx_t *x = X(s);
    if (x->state != ST_HTTP || us_socket_is_closed(0, s) || !nx_io_own(x)) return NULL;
    ngws_http_later_t *h = (ngws_http_later_t *) calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->loop = LOOP(x);
    h->s = s;
    x->io->later = h;
    x->state = ST_HTTP_WAIT;
    return h;
}

void nx_http_later_detach(sockx_t *x) {
    if (nx_io_private(x) && x->io->later) { x->io->later->s = NULL; x->io->later = NULL; }
}

static void later_free(ngws_http_later_t *h) {
    free(h->status); free(h->extra); free(h->ctype); free(h->body); free(h);
}

static void later_run(ngws_task_t *t, ngws_loop_t *l) {
    (void) l;
    ngws_http_later_t *h = (ngws_http_later_t *) (void *) t;
    if (h->s && !us_socket_is_closed(0, h->s) && X(h->s)->state == ST_HTTP_WAIT) {
        sockx_t *x = X(h->s);
        x->io->later = NULL;
        x->state = ST_HTTP;
        if (h->status) ngws_http_respond((ngws_socket_t *) h->s, h->status, h->extra, h->ctype, h->body ? h->body : "", h->len);
        else ngws_http_respond((ngws_socket_t *) h->s, "500 Internal Server Error", NULL, NULL, "", 0);
    }
    later_free(h);
}

static char *dup_or_null(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = (char *) malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

void ngws_http_later_respond(ngws_http_later_t *h, const char *status, const char *extra,
                             const char *ctype, const void *body, size_t len) {
    if (!h) return;
    h->status = dup_or_null(status); h->extra = dup_or_null(extra); h->ctype = dup_or_null(ctype);
    h->body = len ? (char *) malloc(len) : NULL;
    if (h->body) { memcpy(h->body, body, len); h->len = len; }
    if (!h->status || (status && extra && !h->extra) || (ctype && !h->ctype) || (len && !h->body)) {
        free(h->status); free(h->extra); free(h->ctype); free(h->body);   /* out of memory: a bare 500 */
        h->status = h->extra = h->ctype = h->body = NULL; h->len = 0;
    }
    h->task.run = later_run;
    ngws_loop_post(h->loop, &h->task);
}
