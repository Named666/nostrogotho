#ifndef _GNU_SOURCE
#define _GNU_SOURCE                     /* memmem */
#endif
#include "https_get.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "acquire_tls.h"

#define HEAD_MAX 8192

bool https_addr_is_local(const unsigned char *a, int il) {
    static const unsigned char v4m[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    if (il == 16 && !memcmp(a, v4m, 12)) { a += 12; il = 4; }
    if (il == 16) {
        static const unsigned char z[15] = { 0 };
        return !memcmp(a, z, 15) || (a[0] & 0xfe) == 0xfc || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) || a[0] == 0xff;
    }
    if (il != 4) return true;
    return a[0] == 0 || a[0] == 10 || a[0] == 127 || (a[0] == 169 && a[1] == 254) || (a[0] == 172 && (a[1] & 0xf0) == 16) ||
           (a[0] == 192 && a[1] == 168) || (a[0] == 100 && (a[1] & 0xc0) == 64) || a[0] >= 224;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void fail(char *err, size_t n, const char *what) {
    if (err && n) snprintf(err, n, "%s", what);
}

/* Wait for the socket (events) until the deadline: true when ready. */
static bool wait_fd(int fd, short events, long long deadline) {
    long long left = deadline - now_ms();
    if (left <= 0) return false;
    struct pollfd p = { fd, events, 0 };
    int r = poll(&p, 1, left > 1000000 ? 1000000 : (int) left);
    return r > 0;
}

/* Split "host:port" (the last colon; "[v6]:port" keeps its brackets off). */
static bool split_hostport(const char *s, char *host, size_t hs, char *port, size_t ps) {
    const char *c = strrchr(s, ':');
    if (!c || c == s || !c[1] || strlen(c + 1) >= ps) return false;
    size_t hl = (size_t) (c - s);
    if (s[0] == '[' && hl >= 2 && s[hl - 1] == ']') { s++; hl -= 2; }
    if (hl == 0 || hl >= hs) return false;
    memcpy(host, s, hl); host[hl] = '\0';
    snprintf(port, ps, "%s", c + 1);
    return true;
}

static int dial(const char *host, const char *port, bool allow_private, long long deadline, char *err, size_t en) {
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &ai) != 0 || !ai) { fail(err, en, "name does not resolve"); return -1; }
    if (!allow_private) {
        const unsigned char *a = ai->ai_family == AF_INET ? (const unsigned char *) &((struct sockaddr_in *) (void *) ai->ai_addr)->sin_addr
                                                          : (const unsigned char *) &((struct sockaddr_in6 *) (void *) ai->ai_addr)->sin6_addr;
        if (https_addr_is_local(a, ai->ai_family == AF_INET ? 4 : 16)) {
            freeaddrinfo(ai); fail(err, en, "resolves to a local or private address"); return -1;
        }
    }
    int fd = socket(ai->ai_family, ai->ai_socktype, 0);
    if (fd < 0) { freeaddrinfo(ai); fail(err, en, "socket failed"); return -1; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
    freeaddrinfo(ai);
    if (r < 0 && errno != EINPROGRESS) { close(fd); fail(err, en, "connect failed"); return -1; }
    if (r < 0) {
        int so = 0; socklen_t sl = sizeof so;
        if (!wait_fd(fd, POLLOUT, deadline) || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &sl) < 0 || so) {
            close(fd); fail(err, en, "connect failed or timed out"); return -1;
        }
    }
    return fd;
}

typedef struct { char *buf; size_t len, cap; } bytes_t;

static bool bytes_add(bytes_t *b, const void *p, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n + 1) cap *= 2;
        char *nb = (char *) realloc(b->buf, cap);
        if (!nb) return false;
        b->buf = nb; b->cap = cap;
    }
    memcpy(b->buf + b->len, p, n);
    b->len += n;
    b->buf[b->len] = '\0';
    return true;
}

/* Parse the status line and Content-Length from buf[0..head_end). */
static bool parse_head(const char *buf, size_t head_end, int *status, long long *clen) {
    if (head_end < 12 || strncmp(buf, "HTTP/1.", 7) != 0) return false;
    *status = atoi(buf + 9);
    if (*status < 100 || *status > 599) return false;
    *clen = -1;
    for (const char *p = memchr(buf, '\n', head_end); p && p + 1 < buf + head_end;) {
        p++;
        if (strncasecmp(p, "content-length:", 15) == 0) {
            char *e;
            long long v = strtoll(p + 15, &e, 10);
            if (e == p + 15 || v < 0) return false;
            *clen = v;
        }
        p = memchr(p, '\n', (size_t) (buf + head_end - p));
    }
    return true;
}

bool https_get(const char *host, const char *connect_to, const char *path, int timeout_ms,
               size_t max_body, bool allow_private, const char *user_agent,
               https_resp_t *out, char *err, size_t err_size) {
    memset(out, 0, sizeof *out);
    long long deadline = now_ms() + timeout_ms;
    char chost[256], cport[16];
    if (connect_to && *connect_to) {
        if (!split_hostport(connect_to, chost, sizeof chost, cport, sizeof cport)) { fail(err, err_size, "bad connect_to"); return false; }
    } else {
        if (strlen(host) >= sizeof chost) { fail(err, err_size, "host too long"); return false; }
        snprintf(chost, sizeof chost, "%s", host);
        snprintf(cport, sizeof cport, "443");
    }
    int fd = dial(chost, cport, allow_private, deadline, err, err_size);
    if (fd < 0) return false;
    aq_tls_t *t = aq_tls_new(host, false);
    if (!t) { close(fd); fail(err, err_size, "out of memory"); return false; }

    char req[1024];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\nAccept: application/json\r\nUser-Agent: %s\r\nConnection: close\r\n\r\n",
                      path, host, user_agent);
    size_t req_off = 0;
    bytes_t in = { 0 };
    bool got_head = false, done = false, ok = false;
    size_t head_end = 0;
    int status = 0;
    long long clen = -1;
    const char *why = "timed out";
    if (rl <= 0 || (size_t) rl >= sizeof req) { why = "request too long"; done = true; }
    while (!done) {
        unsigned st = aq_tls_state(t);
        size_t n;
        unsigned char *b;
        if (st & AQ_TLS_CLOSED) {
            int e = aq_tls_error(t);
            if (e != 0) why = aq_tls_error_str(e);
            else if (got_head) ok = true;               /* clean close_notify: the body is complete */
            else why = "closed before a response";
            break;
        }
        if (st & AQ_TLS_SENDREC) {
            b = aq_tls_sendrec_buf(t, &n);
            ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
            if (w > 0) { aq_tls_sendrec_ack(t, (size_t) w); continue; }
            if (w < 0 && errno != EAGAIN && errno != EINTR) { why = "send failed"; break; }
            if (!wait_fd(fd, POLLOUT, deadline)) break;
            continue;
        }
        if (st & AQ_TLS_RECVAPP) {
            b = aq_tls_recvapp_buf(t, &n);
            if (in.len + n > HEAD_MAX + max_body) { why = "response too large"; break; }
            if (!bytes_add(&in, b, n)) { why = "out of memory"; break; }
            aq_tls_recvapp_ack(t, n);
            if (!got_head) {
                char *he = (char *) memmem(in.buf, in.len, "\r\n\r\n", 4);
                if (he) {
                    head_end = (size_t) (he - in.buf) + 4;
                    if (!parse_head(in.buf, head_end, &status, &clen)) { why = "malformed response"; break; }
                    if (clen > (long long) max_body) { why = "response too large"; break; }
                    got_head = true;
                } else if (in.len > HEAD_MAX) { why = "response headers too large"; break; }
            }
            if (got_head && clen >= 0 && in.len - head_end >= (size_t) clen) { ok = true; break; }
            continue;
        }
        if ((st & AQ_TLS_SENDAPP) && req_off < (size_t) rl) {
            b = aq_tls_sendapp_buf(t, &n);
            size_t m = n < (size_t) rl - req_off ? n : (size_t) rl - req_off;
            memcpy(b, req + req_off, m);
            aq_tls_sendapp_ack(t, m);
            req_off += m;
            if (req_off == (size_t) rl) aq_tls_flush(t);
            continue;
        }
        if (st & AQ_TLS_RECVREC) {
            if (!wait_fd(fd, POLLIN, deadline)) break;
            b = aq_tls_recvrec_buf(t, &n);
            ssize_t r = recv(fd, b, n, 0);
            if (r > 0) { aq_tls_recvrec_ack(t, (size_t) r); continue; }
            if (r < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            /* EOF without close_notify: the usual end of an HTTP/1.0 body */
            if (got_head && clen < 0) ok = true;
            else why = got_head ? "truncated response" : "closed before a response";
            break;
        }
        why = "TLS engine stalled";
        break;
    }
    aq_tls_free(t);
    close(fd);
    if (ok && got_head && clen >= 0 && in.len - head_end < (size_t) clen) { ok = false; why = "truncated response"; }
    if (!ok) { free(in.buf); fail(err, err_size, why); return false; }
    out->status = status;
    out->len = in.len - head_end;
    if (clen >= 0 && out->len > (size_t) clen) out->len = (size_t) clen;
    if (out->len > max_body) { free(in.buf); fail(err, err_size, "response too large"); return false; }
    memmove(in.buf, in.buf + head_end, out->len);
    in.buf[out->len] = '\0';
    out->body = in.buf;
    return true;
}
