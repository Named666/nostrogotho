/* ngws_tls.h - server-side TLS 1.2 for ngws (vendored BearSSL). Internal to
 * the ngws modules; the public part (credentials, ngws_server_set_tls) is
 * in ngws.h. See docs/TLS.md.
 *
 * Two phases per connection:
 *   handshake  a BearSSL server engine (br_ssl_server_context + 33 KiB of
 *              buffers) runs the full handshake; its records are written
 *              with us_socket_write. It is fed one record at a time, so it
 *              never holds bytes past the record that finished the
 *              handshake.
 *   records    once the handshake is done, the engine is freed and the
 *              connection keeps only nx_tls_rec_t: the AEAD keys, static
 *              IVs and sequence numbers of both directions (derived with
 *              the TLS 1.2 PRF from the session's master secret), plus at
 *              most one partially received record. Records are opened and
 *              sealed here with BearSSL's AES-CTR/GHASH and ChaCha20/
 *              Poly1305 primitives. This state is plain data: it is what a
 *              restart hands to the next image.
 *
 * Only ECDHE + AEAD suites (AES-128/256-GCM, ChaCha20-Poly1305), TLS 1.2
 * only, no renegotiation, no session resumption. */
#ifndef NGWS_TLS_H_
#define NGWS_TLS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct sockx;

#define NX_TLS_MAX_PLAIN   16384                        /* plaintext per record */
#define NX_TLS_MAX_OVER    29                           /* 5 header + 8 nonce + 16 tag (GCM) */
#define NX_TLS_MAX_RECORD  (5 + NX_TLS_MAX_PLAIN + 256) /* largest record accepted */

enum { NX_AEAD_GCM = 1, NX_AEAD_CHAPOL = 2 };

/* One direction of the record layer: what survives a restart. */
typedef struct {
    uint64_t seq;
    uint8_t aead, key_len;          /* NX_AEAD_*, 16 or 32 */
    unsigned char key[32];
    unsigned char iv[12];           /* GCM: 4 bytes used (salt), ChaCha: 12 */
} nx_tls_dir_t;

/* A new connection whose first byte is a TLS handshake record (0x16):
 * start a server handshake with the current credentials. False: no
 * credentials or out of memory (the caller closes). */
bool nx_tls_start(struct sockx *x);
/* Ciphertext from the socket. Plaintext goes to nx_plain_input. */
void nx_tls_input(struct sockx *x, unsigned char *d, size_t n);
/* The socket became writable: continue a handshake's output. True: the
 * socket is in the record phase (the caller flushes as usual). */
bool nx_tls_writable(struct sockx *x);
/* Bytes of record overhead for one record (header, nonce, tag). */
size_t nx_tls_overhead(const struct sockx *x);
/* Seal n <= NX_TLS_MAX_PLAIN bytes of application data at
 * out + nx_tls_overhead() - 16 ... : the caller copies the plaintext to
 * nx_tls_payload(x, out) first; returns the record length. */
unsigned char *nx_tls_payload(const struct sockx *x, unsigned char *out);
size_t nx_tls_seal(struct sockx *x, unsigned char *out, size_t n);
/* Seal and write a close_notify alert (best effort, before our FIN). */
void nx_tls_close_notify(struct sockx *x);
/* Free the connection's TLS state (on close). */
void nx_tls_free(struct sockx *x);
/* Handshake still running (no application data yet). */
bool nx_tls_handshaking(const struct sockx *x);

#endif /* NGWS_TLS_H_ */
