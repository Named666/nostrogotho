/* https_get - one blocking HTTPS GET with hard limits, on the vendored
 * BearSSL client (acquire_tls.h; the trust anchors come from aq_tls_init).
 * For a dedicated worker thread (the NIP-05 verifier), never an I/O loop.
 *
 * What it does and refuses:
 *   - one deadline covers resolve-free connect, TLS handshake, request and
 *     response (timeout_ms); name resolution (getaddrinfo) is not covered
 *     by it, which is why this belongs on a thread of its own;
 *   - the certificate chain and host name are verified (SNI sent);
 *   - HTTP/1.0 with "Connection: close": the body is whatever follows the
 *     headers until the server closes, never chunked;
 *   - no redirect is followed: a 3xx is returned as the status it is;
 *   - the response is capped (max_body bytes, headers 8 KiB): a larger
 *     Content-Length, or more bytes than that, is an error;
 *   - unless allow_private, a host that resolves to a loopback, private,
 *     link-local, CGNAT, unspecified or multicast address is refused (a
 *     name chosen by a stranger must not reach an internal service).
 * Only the first address of the host is tried. */
#ifndef HTTPS_GET_H_
#define HTTPS_GET_H_

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    int status;                 /* HTTP status code of the response */
    char *body;                 /* malloc'd, NUL-terminated (caller frees) */
    size_t len;                 /* bytes in body */
} https_resp_t;

/* GET https://host<path>. connect_to ("host:port" or "ip:port", may be NULL
 * or "") replaces where the TCP connection goes; the Host header, SNI and
 * certificate name stay host. Returns true when a complete response was
 * read (any status); false otherwise, with a short reason in err. */
bool https_get(const char *host, const char *connect_to, const char *path, int timeout_ms,
               size_t max_body, bool allow_private, const char *user_agent,
               https_resp_t *out, char *err, size_t err_size);

/* Loopback, private, link-local, CGNAT, unspecified or multicast: an IPv4
 * (len 4) or IPv6 (len 16, v4-mapped included) address, or any other length. */
bool https_addr_is_local(const unsigned char *addr, int len);

#endif /* HTTPS_GET_H_ */
