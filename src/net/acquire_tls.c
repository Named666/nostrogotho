/* acquire_tls - see acquire_tls.h. */
#include "acquire_tls.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bearssl.h"

/* Insecure mode (tests only): br_x509_minimal still parses the chain and
 * hands out the server key, but an unknown issuer is accepted and no name
 * is checked (start_chain gets NULL). br_x509_minimal returns the key for
 * BR_ERR_X509_NOT_TRUSTED, so mapping that result to success is enough. */
typedef struct {
    const br_x509_class *vtable;
    br_x509_minimal_context *inner;
} x509_insecure_t;

/* The X.509 engine is only needed during the handshake: it is a separate
 * allocation, freed when the handshake completes (renegotiation is
 * disabled, so the engine never asks for it again). */
typedef struct {
    br_x509_minimal_context xc;
    x509_insecure_t xi;
} aq_x509_t;

struct aq_tls {
    br_ssl_client_context cc;
    aq_x509_t *xv;                               /* NULL once the handshake is done */
    aq_tls_backlog_t back;
    unsigned char iobuf[BR_SSL_BUFSIZE_MONO];    /* one buffer for both directions */
};

static br_x509_trust_anchor *tas;
static size_t n_tas, cap_tas;
static bool insecure;
static int refs;                                 /* aq_tls_init calls not yet matched by an aq_tls_cleanup */

/* ------------------------------------------------------- insecure X.509 -- */
static void xi_start_chain(const br_x509_class **ctx, const char *server_name) {
    (void) server_name;
    br_x509_minimal_context *in = ((x509_insecure_t *) (void *) ctx)->inner;
    in->vtable->start_chain(&in->vtable, NULL);
}
static void xi_start_cert(const br_x509_class **ctx, uint32_t length) {
    br_x509_minimal_context *in = ((x509_insecure_t *) (void *) ctx)->inner;
    in->vtable->start_cert(&in->vtable, length);
}
static void xi_append(const br_x509_class **ctx, const unsigned char *buf, size_t len) {
    br_x509_minimal_context *in = ((x509_insecure_t *) (void *) ctx)->inner;
    in->vtable->append(&in->vtable, buf, len);
}
static void xi_end_cert(const br_x509_class **ctx) {
    br_x509_minimal_context *in = ((x509_insecure_t *) (void *) ctx)->inner;
    in->vtable->end_cert(&in->vtable);
}
static unsigned xi_end_chain(const br_x509_class **ctx) {
    br_x509_minimal_context *in = ((x509_insecure_t *) (void *) ctx)->inner;
    unsigned r = in->vtable->end_chain(&in->vtable);
    return r == BR_ERR_X509_NOT_TRUSTED ? 0 : r;
}
static const br_x509_pkey *xi_get_pkey(const br_x509_class *const *ctx, unsigned *usages) {
    br_x509_minimal_context *in = ((const x509_insecure_t *) (const void *) ctx)->inner;
    return in->vtable->get_pkey(&in->vtable, usages);
}
static const br_x509_class xi_vtable = {
    sizeof(x509_insecure_t), xi_start_chain, xi_start_cert, xi_append, xi_end_cert, xi_end_chain, xi_get_pkey
};

/* --------------------------------------------------------- trust anchors -- */
typedef struct { unsigned char *buf; size_t len, cap; bool oom; } vbuf_t;

static void vb_push(void *ctx, const void *d, size_t n) {
    vbuf_t *v = (vbuf_t *) ctx;
    if (v->oom) return;
    if (v->len + n > v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 1024;
        while (nc < v->len + n) nc *= 2;
        unsigned char *nb = (unsigned char *) realloc(v->buf, nc);
        if (!nb) { v->oom = true; return; }
        v->buf = nb; v->cap = nc;
    }
    memcpy(v->buf + v->len, d, n);
    v->len += n;
}

static unsigned char *dup_bytes(const unsigned char *p, size_t n) {
    unsigned char *d = (unsigned char *) malloc(n ? n : 1);
    if (d && n) memcpy(d, p, n);
    return d;
}

static void ta_free(br_x509_trust_anchor *ta) {
    free(ta->dn.data);
    if (ta->pkey.key_type == BR_KEYTYPE_RSA) { free(ta->pkey.key.rsa.n); free(ta->pkey.key.rsa.e); }
    else free(ta->pkey.key.ec.q);
}

/* One DER certificate -> one trust anchor (its subject DN and key). Keys
 * BearSSL cannot use (e.g. Ed25519) are skipped. */
static bool add_anchor(const unsigned char *der, size_t len) {
    br_x509_decoder_context dc;
    vbuf_t dn = {0};
    br_x509_decoder_init(&dc, vb_push, &dn);
    br_x509_decoder_push(&dc, der, len);
    const br_x509_pkey *pk = br_x509_decoder_get_pkey(&dc);
    if (!pk || dn.oom) { free(dn.buf); return !dn.oom; }
    br_x509_trust_anchor ta;
    memset(&ta, 0, sizeof ta);
    ta.dn.data = dn.buf; ta.dn.len = dn.len;
    ta.flags = br_x509_decoder_isCA(&dc) ? BR_X509_TA_CA : 0;
    ta.pkey.key_type = pk->key_type;
    bool ok;
    if (pk->key_type == BR_KEYTYPE_RSA) {
        ta.pkey.key.rsa.n = dup_bytes(pk->key.rsa.n, pk->key.rsa.nlen); ta.pkey.key.rsa.nlen = pk->key.rsa.nlen;
        ta.pkey.key.rsa.e = dup_bytes(pk->key.rsa.e, pk->key.rsa.elen); ta.pkey.key.rsa.elen = pk->key.rsa.elen;
        ok = ta.pkey.key.rsa.n && ta.pkey.key.rsa.e;
    } else if (pk->key_type == BR_KEYTYPE_EC) {
        ta.pkey.key.ec.curve = pk->key.ec.curve;
        ta.pkey.key.ec.q = dup_bytes(pk->key.ec.q, pk->key.ec.qlen); ta.pkey.key.ec.qlen = pk->key.ec.qlen;
        ok = ta.pkey.key.ec.q != NULL;
    } else {
        free(dn.buf);
        return true;
    }
    if (ok && n_tas == cap_tas) {
        size_t nc = cap_tas ? cap_tas * 2 : 64;
        br_x509_trust_anchor *nt = (br_x509_trust_anchor *) realloc(tas, nc * sizeof *nt);
        if (nt) { tas = nt; cap_tas = nc; } else ok = false;
    }
    if (!ok) { ta_free(&ta); return false; }
    tas[n_tas++] = ta;
    return true;
}

/* Every CERTIFICATE object of a PEM file. */
static bool load_pem(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "acquire_tls_ca_file: cannot open %s\n", path); return false; }
    vbuf_t file = {0};
    unsigned char chunk[16384];
    size_t r;
    while ((r = fread(chunk, 1, sizeof chunk, f)) > 0) vb_push(&file, chunk, r);
    fclose(f);
    vb_push(&file, "\n", 1);                     /* the PEM decoder needs a final newline */
    if (file.oom) { free(file.buf); return false; }
    br_pem_decoder_context pc;
    br_pem_decoder_init(&pc);
    vbuf_t der = {0};
    bool in_cert = false, ok = true;
    const unsigned char *p = file.buf;
    size_t left = file.len;
    while (left > 0 && ok) {
        size_t used = br_pem_decoder_push(&pc, p, left);
        p += used; left -= used;
        switch (br_pem_decoder_event(&pc)) {
        case BR_PEM_BEGIN_OBJ:
            in_cert = strcmp(br_pem_decoder_name(&pc), "CERTIFICATE") == 0 ||
                      strcmp(br_pem_decoder_name(&pc), "X509 CERTIFICATE") == 0;
            der.len = 0;
            br_pem_decoder_setdest(&pc, in_cert ? vb_push : NULL, &der);
            break;
        case BR_PEM_END_OBJ:
            if (in_cert) ok = !der.oom && add_anchor(der.buf, der.len);
            in_cert = false;
            break;
        case BR_PEM_ERROR:
            fprintf(stderr, "acquire_tls_ca_file: %s is not valid PEM\n", path);
            ok = false;
            break;
        default: break;
        }
    }
    free(der.buf); free(file.buf);
    return ok;
}

const char *aq_tls_default_ca(void) {
    static const char *const paths[] = {
        "/etc/ssl/certs/ca-certificates.crt",    /* Debian, Ubuntu, Arch, Gentoo */
        "/etc/pki/tls/certs/ca-bundle.crt",      /* Fedora, RHEL */
        "/etc/ssl/ca-bundle.pem",                /* openSUSE */
        "/etc/ssl/cert.pem",                     /* Alpine, macOS, BSDs */
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        FILE *f = fopen(paths[i], "rb");
        if (f) { fclose(f); return paths[i]; }
    }
    return NULL;
}

bool aq_tls_init(const char *ca_file, bool insec) {
    if (refs > 0) {                              /* a second user (acquire, NIP-05): one trust store, loaded once */
        if (insec != insecure) {
            fprintf(stderr, "tls: another module already set up TLS %s verification; not mixing it\n", insecure ? "without" : "with");
            return false;
        }
        refs++;
        return true;
    }
    insecure = insec;
    if (insecure) {
        fprintf(stderr, "acquire: WARNING acquire_tls_insecure = 1: upstream certificates and names are NOT "
                        "verified (tests only)\n");
        refs = 1;
        return true;
    }
    const char *path = ca_file && *ca_file ? ca_file : aq_tls_default_ca();
    if (!path) {
        fprintf(stderr, "acquire: no system CA bundle found for wss:// upstreams; set acquire_tls_ca_file\n");
        return false;
    }
    if (!load_pem(path)) { aq_tls_cleanup(); return false; }
    if (n_tas == 0) {
        fprintf(stderr, "acquire_tls_ca_file: no usable certificate in %s\n", path);
        return false;
    }
    fprintf(stderr, "acquire: %zu trust anchors from %s\n", n_tas, path);
    refs = 1;
    return true;
}

bool aq_tls_is_insecure(void) { return refs > 0 && insecure; }

void aq_tls_cleanup(void) {
    if (refs > 1) { refs--; return; }
    refs = 0;
    for (size_t i = 0; i < n_tas; i++) ta_free(&tas[i]);
    free(tas); tas = NULL; n_tas = cap_tas = 0;
}

size_t aq_tls_conn_bytes(void) { return sizeof(aq_tls_t); }
size_t aq_tls_handshake_bytes(void) { return sizeof(aq_x509_t); }

/* ------------------------------------------------------------- engine ---- */
aq_tls_t *aq_tls_new(const char *host, bool ip_literal) {
    aq_tls_t *t = (aq_tls_t *) malloc(sizeof *t);
    if (!t) return NULL;
    t->xv = (aq_x509_t *) malloc(sizeof *t->xv);
    if (!t->xv) { free(t); return NULL; }
    br_ssl_client_init_full(&t->cc, &t->xv->xc, tas, n_tas);
    if (insecure) {
        t->xv->xi.vtable = &xi_vtable;
        t->xv->xi.inner = &t->xv->xc;
        br_ssl_engine_set_x509(&t->cc.eng, &t->xv->xi.vtable);
    }
    /* A HelloRequest is refused (no_renegotiation alert), so the X.509
     * engine is not needed after the first handshake (see aq_tls_state). */
    br_ssl_engine_add_flags(&t->cc.eng, BR_OPT_NO_RENEGOTIATION);
    br_ssl_engine_set_buffer(&t->cc.eng, t->iobuf, sizeof t->iobuf, 0);
    memset(&t->back, 0, sizeof t->back);
    /* No SNI for an IP literal (RFC 6066 3); BearSSL then checks no name
     * either, which is why a wss:// IP literal needs insecure mode. */
    if (!br_ssl_client_reset(&t->cc, ip_literal ? NULL : host, 0)) { free(t->xv); free(t); return NULL; }
    return t;
}

void aq_tls_free(aq_tls_t *t) {
    if (!t) return;
    free(t->back.buf);
    free(t->xv);
    free(t);
}

unsigned aq_tls_state(aq_tls_t *t) {
    unsigned s = br_ssl_engine_current_state(&t->cc.eng), r = 0;
    if (t->xv && (s & (BR_SSL_SENDAPP | BR_SSL_RECVAPP))) {      /* handshake done: drop the X.509 engine */
        br_ssl_engine_set_x509(&t->cc.eng, NULL);
        free(t->xv);
        t->xv = NULL;
    }
    if (s & BR_SSL_CLOSED) r |= AQ_TLS_CLOSED;
    if (s & BR_SSL_SENDREC) r |= AQ_TLS_SENDREC;
    if (s & BR_SSL_RECVREC) r |= AQ_TLS_RECVREC;
    if (s & BR_SSL_SENDAPP) r |= AQ_TLS_SENDAPP;
    if (s & BR_SSL_RECVAPP) r |= AQ_TLS_RECVAPP;
    return r;
}
unsigned char *aq_tls_sendrec_buf(aq_tls_t *t, size_t *len) { return br_ssl_engine_sendrec_buf(&t->cc.eng, len); }
void aq_tls_sendrec_ack(aq_tls_t *t, size_t n) { br_ssl_engine_sendrec_ack(&t->cc.eng, n); }
unsigned char *aq_tls_recvrec_buf(aq_tls_t *t, size_t *len) { return br_ssl_engine_recvrec_buf(&t->cc.eng, len); }
void aq_tls_recvrec_ack(aq_tls_t *t, size_t n) { br_ssl_engine_recvrec_ack(&t->cc.eng, n); }
unsigned char *aq_tls_sendapp_buf(aq_tls_t *t, size_t *len) { return br_ssl_engine_sendapp_buf(&t->cc.eng, len); }
void aq_tls_sendapp_ack(aq_tls_t *t, size_t n) { br_ssl_engine_sendapp_ack(&t->cc.eng, n); }
unsigned char *aq_tls_recvapp_buf(aq_tls_t *t, size_t *len) { return br_ssl_engine_recvapp_buf(&t->cc.eng, len); }
void aq_tls_recvapp_ack(aq_tls_t *t, size_t n) { br_ssl_engine_recvapp_ack(&t->cc.eng, n); }
void aq_tls_flush(aq_tls_t *t) { br_ssl_engine_flush(&t->cc.eng, 0); }
int aq_tls_error(aq_tls_t *t) { return br_ssl_engine_last_error(&t->cc.eng); }
aq_tls_backlog_t *aq_tls_backlog(aq_tls_t *t) { return &t->back; }

const char *aq_tls_error_str(int err) {
    switch (err) {
    case BR_ERR_OK: return "closed";
    case BR_ERR_X509_NOT_TRUSTED: return "certificate not trusted (unknown issuer)";
    case BR_ERR_X509_BAD_SERVER_NAME: return "certificate does not match the host name";
    case BR_ERR_X509_EXPIRED: return "certificate expired or not yet valid";
    case BR_ERR_X509_NOT_CA: return "issuer is not a CA";
    case BR_ERR_X509_FORBIDDEN_KEY_USAGE: return "certificate key usage forbids TLS";
    case BR_ERR_X509_WEAK_PUBLIC_KEY: return "certificate key too weak";
    case BR_ERR_BAD_VERSION: case BR_ERR_BAD_CIPHER_SUITE: return "no common TLS version / cipher suite";
    case BR_ERR_BAD_HANDSHAKE: return "bad TLS handshake";
    case BR_ERR_IO: return "I/O error";
    default:
        if (err >= BR_ERR_SEND_FATAL_ALERT) return "fatal alert sent";
        if (err >= BR_ERR_RECV_FATAL_ALERT) return "fatal alert from the server";
        return err >= 32 && err < 64 ? "certificate rejected" : "TLS error";
    }
}
