/* acquire_tls - outbound TLS for the acquirer's wss:// upstreams, on the
 * vendored BearSSL (thirdparty/bearssl, MIT). Client side only: the relay
 * never terminates TLS itself (client-facing TLS is the reverse proxy's).
 *
 * Trust: X.509 chain validation (br_x509_minimal) against the trust anchors
 * of one PEM CA bundle, loaded once at startup; the server name is checked
 * against the certificate (DNS names) and sent as SNI. acquire_tls_insecure
 * (tests only) accepts any chain and any name; validity dates still apply.
 *
 * Memory per TLS connection: one aq_tls_t (engine + one BR_SSL_BUFSIZE_MONO
 * I/O buffer), allocated when the socket opens and freed when it closes;
 * during the handshake also the X.509 context (aq_tls_handshake_bytes),
 * freed when it completes (renegotiation disabled); plus a ciphertext
 * backlog that exists only while the socket cannot write a record the
 * engine has to send first.
 *
 * Threading: everything here runs on the acquisition thread, except
 * aq_tls_init (startup, before that thread starts) and aq_tls_cleanup
 * (after it stopped). The trust anchors are read-only in between. */
#ifndef ACQUIRE_TLS_H_
#define ACQUIRE_TLS_H_

#include <stdbool.h>
#include <stddef.h>

typedef struct aq_tls aq_tls_t;

/* Load the trust anchors: ca_file, or when empty the first system bundle
 * found (aq_tls_default_ca). insecure: no anchors needed. false (with a
 * message on stderr) when no usable certificate was found. */
bool aq_tls_init(const char *ca_file, bool insecure);
/* Calls nest: a second aq_tls_init (another module) shares the first one's
 * trust store, which must have the same insecure setting (else false); the
 * store is freed by the last aq_tls_cleanup. */
void aq_tls_cleanup(void);
/* TLS is set up without certificate verification (acquire_tls_insecure). */
bool aq_tls_is_insecure(void);
/* The system CA bundle aq_tls_init falls back to, or NULL. */
const char *aq_tls_default_ca(void);

/* A client engine for host (SNI + name check; an IP literal sends no SNI),
 * ready to emit its ClientHello. NULL on OOM. */
aq_tls_t *aq_tls_new(const char *host, bool ip_literal);
void aq_tls_free(aq_tls_t *t);
/* sizeof(aq_tls_t): the fixed bytes per open TLS connection; plus
 * aq_tls_handshake_bytes while its handshake runs. */
size_t aq_tls_conn_bytes(void);
size_t aq_tls_handshake_bytes(void);

/* Moving bytes through the engine (aq_tls_pump in acquire.c drives these). */
enum { AQ_TLS_SENDREC = 1, AQ_TLS_RECVREC = 2, AQ_TLS_SENDAPP = 4, AQ_TLS_RECVAPP = 8, AQ_TLS_CLOSED = 16 };
unsigned aq_tls_state(aq_tls_t *t);
unsigned char *aq_tls_sendrec_buf(aq_tls_t *t, size_t *len);
void aq_tls_sendrec_ack(aq_tls_t *t, size_t n);
unsigned char *aq_tls_recvrec_buf(aq_tls_t *t, size_t *len);
void aq_tls_recvrec_ack(aq_tls_t *t, size_t n);
unsigned char *aq_tls_sendapp_buf(aq_tls_t *t, size_t *len);
void aq_tls_sendapp_ack(aq_tls_t *t, size_t n);
unsigned char *aq_tls_recvapp_buf(aq_tls_t *t, size_t *len);
void aq_tls_recvapp_ack(aq_tls_t *t, size_t n);
void aq_tls_flush(aq_tls_t *t);
/* The engine's last error (0 = none / clean close) and a short text for it. */
int aq_tls_error(aq_tls_t *t);
const char *aq_tls_error_str(int err);

/* Ciphertext received while the engine could not take it. */
typedef struct { unsigned char *buf; size_t len, cap; } aq_tls_backlog_t;
aq_tls_backlog_t *aq_tls_backlog(aq_tls_t *t);

#endif
