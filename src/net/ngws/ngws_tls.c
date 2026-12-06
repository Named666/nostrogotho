/* ngws_tls - server-side TLS 1.2 on the vendored BearSSL (see ngws_tls.h,
 * docs/TLS.md). MIT, in-tree. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ngws_internal.h"
#include "ngws_tls.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "bearssl.h"

/* ------------------------------------------------------- credentials --- */
struct ngws_tls_creds {
    ng_atomic_int refs;
    br_x509_certificate *chain; size_t n_chain;
    int key_type;                       /* BR_KEYTYPE_RSA / BR_KEYTYPE_EC */
    br_rsa_private_key rsa;
    br_ec_private_key ec;
    unsigned char *kbuf;                /* the key's bytes (rsa.* / ec.x point here) */
    size_t kbuf_len;
    char desc[128];
};

typedef struct { unsigned char *p; size_t n, cap; bool oom; } vbuf_t;
static void vb_push(void *ctx, const void *d, size_t n) {
    vbuf_t *v = (vbuf_t *) ctx;
    if (v->oom) return;
    if (v->n + n > v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 4096;
        while (nc < v->n + n) nc *= 2;
        unsigned char *np = (unsigned char *) realloc(v->p, nc);
        if (!np) { v->oom = true; return; }
        v->p = np; v->cap = nc;
    }
    memcpy(v->p + v->n, d, n); v->n += n;
}

static bool read_file(const char *path, vbuf_t *out, char *err, size_t errlen) {
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno)); return false; }
    unsigned char b[8192]; size_t k;
    while ((k = fread(b, 1, sizeof b, f)) > 0) vb_push(out, b, k);
    bool bad = ferror(f) || out->oom;
    fclose(f);
    if (bad) { snprintf(err, errlen, "cannot read %s", path); return false; }
    return true;
}

/* Each PEM object of the file: cb(name, der, len). False: not PEM / error. */
typedef bool (*pem_cb)(void *ctx, const char *name, const unsigned char *der, size_t len);
static bool pem_each(const vbuf_t *file, pem_cb cb, void *ctx, int *n_obj) {
    br_pem_decoder_context pc;
    br_pem_decoder_init(&pc);
    const unsigned char *p = file->p; size_t left = file->n;
    vbuf_t der = {0};
    char name[128] = "";
    bool in_obj = false, ok = true;
    *n_obj = 0;
    while (left > 0 && ok) {
        size_t used = br_pem_decoder_push(&pc, p, left);
        p += used; left -= used;
        switch (br_pem_decoder_event(&pc)) {
        case BR_PEM_BEGIN_OBJ:
            snprintf(name, sizeof name, "%s", br_pem_decoder_name(&pc));
            der.n = 0; der.oom = false; in_obj = true;
            br_pem_decoder_setdest(&pc, vb_push, &der);
            break;
        case BR_PEM_END_OBJ:
            if (in_obj) {
                if (der.oom) ok = false;
                else { ++*n_obj; ok = cb(ctx, name, der.p, der.n); }
            }
            in_obj = false;
            break;
        case BR_PEM_ERROR:
            ok = false;
            break;
        default: break;
        }
    }
    if (in_obj) ok = false;                 /* truncated object */
    free(der.p);
    return ok;
}

typedef struct { ngws_tls_creds_t *c; } chain_ctx_t;
static bool chain_cb(void *ctx, const char *name, const unsigned char *der, size_t len) {
    ngws_tls_creds_t *c = ((chain_ctx_t *) ctx)->c;
    if (strcmp(name, "CERTIFICATE") != 0 && strcmp(name, "X509 CERTIFICATE") != 0) return true;   /* skip others */
    br_x509_certificate *nc = (br_x509_certificate *) realloc(c->chain, (c->n_chain + 1) * sizeof *nc);
    if (!nc) return false;
    c->chain = nc;
    unsigned char *d = (unsigned char *) malloc(len ? len : 1);
    if (!d) return false;
    memcpy(d, der, len);
    c->chain[c->n_chain].data = d; c->chain[c->n_chain].data_len = len;
    c->n_chain++;
    return true;
}

typedef struct { br_skey_decoder_context dc; int found; int err; } key_ctx_t;
static bool key_cb(void *ctx, const char *name, const unsigned char *der, size_t len) {
    key_ctx_t *k = (key_ctx_t *) ctx;
    if (strcmp(name, "RSA PRIVATE KEY") != 0 && strcmp(name, "EC PRIVATE KEY") != 0 && strcmp(name, "PRIVATE KEY") != 0)
        return true;                        /* e.g. "EC PARAMETERS" before the key */
    if (k->found) return true;              /* the first key wins */
    br_skey_decoder_init(&k->dc);
    br_skey_decoder_push(&k->dc, der, len);
    k->err = br_skey_decoder_last_error(&k->dc);
    k->found = 1;
    return true;
}

static void creds_free(ngws_tls_creds_t *c) {
    if (!c) return;
    for (size_t i = 0; i < c->n_chain; i++) free(c->chain[i].data);
    free(c->chain);
    if (c->kbuf) { memset(c->kbuf, 0, c->kbuf_len); free(c->kbuf); }
    memset(c, 0, sizeof *c);
    free(c);
}

void ngws_tls_creds_release(ngws_tls_creds_t *c) {
    if (c && ng_atomic_fetch_sub(&c->refs, 1) == 1) creds_free(c);
}
static ngws_tls_creds_t *creds_ref(ngws_tls_creds_t *c) { if (c) ng_atomic_fetch_add(&c->refs, 1); return c; }

const char *ngws_tls_creds_describe(const ngws_tls_creds_t *c) { return c ? c->desc : ""; }

static size_t strip0(const unsigned char **p, size_t n) { while (n > 1 && **p == 0) { (*p)++; n--; } return n; }

ngws_tls_creds_t *ngws_tls_creds_load(const char *cert_file, const char *key_file, char *err, size_t errlen) {
    vbuf_t cf = {0}, kf = {0};
    ngws_tls_creds_t *c = (ngws_tls_creds_t *) calloc(1, sizeof *c);
    key_ctx_t *kc = (key_ctx_t *) calloc(1, sizeof *kc);
    br_x509_decoder_context *xd = (br_x509_decoder_context *) calloc(1, sizeof *xd);
    bool ok = false;
    int n_obj = 0;
    if (!c || !kc || !xd) { snprintf(err, errlen, "out of memory"); goto done; }
    ng_atomic_store(&c->refs, 1);
    if (!cert_file || !*cert_file || !key_file || !*key_file) { snprintf(err, errlen, "tls_cert_file and tls_key_file must both be set"); goto done; }
    if (!read_file(cert_file, &cf, err, errlen) || !read_file(key_file, &kf, err, errlen)) goto done;
    chain_ctx_t cc = { c };
    if (!pem_each(&cf, chain_cb, &cc, &n_obj)) { snprintf(err, errlen, "%s: not valid PEM", cert_file); goto done; }
    if (!c->n_chain) { snprintf(err, errlen, "%s: no CERTIFICATE in it", cert_file); goto done; }
    if (!pem_each(&kf, key_cb, kc, &n_obj)) { snprintf(err, errlen, "%s: not valid PEM", key_file); goto done; }
    if (!kc->found) { snprintf(err, errlen, "%s: no private key in it (PEM \"PRIVATE KEY\", \"RSA PRIVATE KEY\" or \"EC PRIVATE KEY\"; encrypted keys are not supported)", key_file); goto done; }
    if (kc->err) { snprintf(err, errlen, "%s: cannot decode the private key (BearSSL error %d)", key_file, kc->err); goto done; }

    /* the leaf certificate's public key must be the private key's */
    br_x509_decoder_init(xd, NULL, NULL);
    br_x509_decoder_push(xd, c->chain[0].data, c->chain[0].data_len);
    const br_x509_pkey *pk = br_x509_decoder_get_pkey(xd);
    if (!pk) { snprintf(err, errlen, "%s: cannot decode the first certificate (BearSSL error %d)", cert_file, br_x509_decoder_last_error(xd)); goto done; }
    c->key_type = br_skey_decoder_key_type(&kc->dc);
    if (c->key_type == BR_KEYTYPE_RSA) {
        const br_rsa_private_key *sk = br_skey_decoder_get_rsa(&kc->dc);
        if (pk->key_type != BR_KEYTYPE_RSA) { snprintf(err, errlen, "the key in %s is RSA, the certificate's is not", key_file); goto done; }
        size_t nlen = br_rsa_compute_modulus_get_default()(NULL, sk);
        unsigned char *n = nlen ? (unsigned char *) malloc(nlen) : NULL;
        if (!n) { snprintf(err, errlen, "%s: bad RSA key", key_file); goto done; }
        br_rsa_compute_modulus_get_default()(n, sk);
        uint32_t e = br_rsa_compute_pubexp_get_default()(sk);
        const unsigned char *a = n, *b = pk->key.rsa.n, *ce = pk->key.rsa.e;
        size_t al = strip0(&a, nlen), bl = strip0(&b, pk->key.rsa.nlen), el = strip0(&ce, pk->key.rsa.elen);
        uint32_t cert_e = 0;
        for (size_t i = 0; i < el && i < 4; i++) cert_e = cert_e << 8 | ce[i];
        /* the modulus decides; e is recomputed only for p, q = 3 mod 4 (else 0) */
        bool same = al == bl && memcmp(a, b, al) == 0 && (e == 0 || (el <= 4 && cert_e == e));
        free(n);
        if (!same) { snprintf(err, errlen, "the private key in %s does not match the certificate in %s", key_file, cert_file); goto done; }
        c->kbuf_len = sk->plen + sk->qlen + sk->dplen + sk->dqlen + sk->iqlen;
        c->kbuf = (unsigned char *) malloc(c->kbuf_len);
        if (!c->kbuf) { snprintf(err, errlen, "out of memory"); goto done; }
        unsigned char *q = c->kbuf;
        c->rsa = *sk;
        memcpy(q, sk->p, sk->plen); c->rsa.p = q; q += sk->plen;
        memcpy(q, sk->q, sk->qlen); c->rsa.q = q; q += sk->qlen;
        memcpy(q, sk->dp, sk->dplen); c->rsa.dp = q; q += sk->dplen;
        memcpy(q, sk->dq, sk->dqlen); c->rsa.dq = q; q += sk->dqlen;
        memcpy(q, sk->iq, sk->iqlen); c->rsa.iq = q;
        snprintf(c->desc, sizeof c->desc, "RSA %u-bit", (unsigned) sk->n_bitlen);
    } else if (c->key_type == BR_KEYTYPE_EC) {
        const br_ec_private_key *sk = br_skey_decoder_get_ec(&kc->dc);
        if (pk->key_type != BR_KEYTYPE_EC) { snprintf(err, errlen, "the key in %s is EC, the certificate's is not", key_file); goto done; }
        unsigned char qb[BR_EC_KBUF_PUB_MAX_SIZE];
        br_ec_public_key pub;
        if (!br_ec_compute_pub(br_ec_get_default(), &pub, qb, sk)) { snprintf(err, errlen, "%s: unsupported EC curve", key_file); goto done; }
        if (pub.curve != pk->key.ec.curve || pub.qlen != pk->key.ec.qlen || memcmp(pub.q, pk->key.ec.q, pub.qlen) != 0) {
            snprintf(err, errlen, "the private key in %s does not match the certificate in %s", key_file, cert_file); goto done;
        }
        c->kbuf_len = sk->xlen;
        c->kbuf = (unsigned char *) malloc(c->kbuf_len);
        if (!c->kbuf) { snprintf(err, errlen, "out of memory"); goto done; }
        memcpy(c->kbuf, sk->x, sk->xlen);
        c->ec = *sk; c->ec.x = c->kbuf;
        snprintf(c->desc, sizeof c->desc, "EC curve %d", sk->curve);
        if (sk->curve == BR_EC_secp256r1) snprintf(c->desc, sizeof c->desc, "EC P-256");
        else if (sk->curve == BR_EC_secp384r1) snprintf(c->desc, sizeof c->desc, "EC P-384");
        else if (sk->curve == BR_EC_secp521r1) snprintf(c->desc, sizeof c->desc, "EC P-521");
    } else { snprintf(err, errlen, "%s: unsupported key type", key_file); goto done; }
    { size_t dl = strlen(c->desc); snprintf(c->desc + dl, sizeof c->desc - dl, ", chain of %zu certificate%s", c->n_chain, c->n_chain == 1 ? "" : "s"); }
    ok = true;
done:
    if (kc) { memset(kc, 0, sizeof *kc); free(kc); }
    free(xd);
    if (kf.p) { memset(kf.p, 0, kf.cap); free(kf.p); }
    free(cf.p);
    if (!ok) { creds_free(c); return NULL; }
    return c;
}

void ngws_server_set_tls(ngws_server_t *srv, ngws_tls_creds_t *c) {
    pthread_mutex_lock(&srv->tls_mu);
    ngws_tls_creds_t *old = srv->tls;
    srv->tls = c;
    ng_atomic_store(&srv->tls_on, c != NULL);
    pthread_mutex_unlock(&srv->tls_mu);
    ngws_tls_creds_release(old);
}

/* ------------------------------------------------- primitive choices --- */
static const br_block_ctr_class *g_ctr;
static br_ghash g_ghash;
static br_chacha20_run g_chacha;
static br_poly1305_run g_poly;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void pick_impls(void) {
    g_ctr = br_aes_x86ni_ctr_get_vtable();
    if (!g_ctr) g_ctr = br_aes_pwr8_ctr_get_vtable();
    if (!g_ctr) g_ctr = &br_aes_ct64_ctr_vtable;
    g_ghash = br_ghash_pclmul_get();
    if (!g_ghash) g_ghash = br_ghash_pwr8_get();
    if (!g_ghash) g_ghash = &br_ghash_ctmul64;
    g_chacha = br_chacha20_sse2_get();
    if (!g_chacha) g_chacha = &br_chacha20_ct_run;
    g_poly = br_poly1305_ctmulq_get();
    if (!g_poly) g_poly = &br_poly1305_ctmul_run;
}

/* ------------------------------------------------------ connection --- */
typedef struct {
    br_ssl_server_context sc;
    unsigned char buf[BR_SSL_BUFSIZE_BIDI];
} nx_hs_t;

typedef struct {                        /* nx_tls_dir_t + what is rebuilt from it */
    nx_tls_dir_t d;
    br_aes_gen_ctr_keys bc;             /* GCM: AES key schedule */
    unsigned char h[16];                /* GCM: hash key */
} nx_dir_t;

struct nx_tls {
    nx_hs_t *hs;                        /* handshake engine; NULL in the record phase */
    ngws_tls_creds_t *creds;            /* held during the handshake */
    nx_dir_t in, out;
    unsigned char *ibuf;                /* handshake: unread input; records: one partial record */
    uint32_t ilen, icap;
    uint8_t notify_sent;
};

bool nx_tls_handshaking(const sockx_t *x) { return x->tls && x->tls->hs; }

static void dir_init(nx_dir_t *d) {
    if (d->d.aead == NX_AEAD_GCM) {
        unsigned char z[12] = {0};
        g_ctr->init(&d->bc.vtable, d->d.key, d->d.key_len);
        memset(d->h, 0, sizeof d->h);
        g_ctr->run(&d->bc.vtable, z, 0, d->h, sizeof d->h);
    }
}

static void put64(unsigned char *b, uint64_t v) { for (int i = 7; i >= 0; i--) { b[i] = (unsigned char) v; v >>= 8; } }
static void put16(unsigned char *b, size_t v) { b[0] = (unsigned char) (v >> 8); b[1] = (unsigned char) v; }

static void gcm_tag(nx_dir_t *d, uint64_t seq, int type, const unsigned char *data, size_t len, unsigned char tag[16]) {
    unsigned char hdr[13], foot[16];
    put64(hdr, seq); hdr[8] = (unsigned char) type; put16(hdr + 9, 0x0303); put16(hdr + 11, len);
    put64(foot, (uint64_t) sizeof hdr << 3); put64(foot + 8, (uint64_t) len << 3);
    memset(tag, 0, 16);
    g_ghash(tag, d->h, hdr, sizeof hdr);
    g_ghash(tag, d->h, data, len);
    g_ghash(tag, d->h, foot, sizeof foot);
}
static void gcm_ctr(nx_dir_t *d, const unsigned char nonce[8], unsigned char *data, size_t len, unsigned char *xortag) {
    unsigned char iv[12];
    memcpy(iv, d->d.iv, 4); memcpy(iv + 4, nonce, 8);
    g_ctr->run(&d->bc.vtable, iv, 2, data, len);
    g_ctr->run(&d->bc.vtable, iv, 1, xortag, 16);
}
static void chapol(nx_dir_t *d, uint64_t seq, int type, unsigned char *data, size_t len, unsigned char *tag, int enc) {
    unsigned char hdr[13], nonce[12];
    put64(hdr, seq); hdr[8] = (unsigned char) type; put16(hdr + 9, 0x0303); put16(hdr + 11, len);
    memcpy(nonce, d->d.iv, 12);
    for (int u = 0; u < 8; u++) nonce[11 - u] ^= (unsigned char) (seq >> (8 * u));
    g_poly(d->d.key, nonce, data, len, hdr, sizeof hdr, tag, g_chacha, enc);
}

size_t nx_tls_overhead(const sockx_t *x) { return x->tls->out.d.aead == NX_AEAD_GCM ? 29 : 21; }
unsigned char *nx_tls_payload(const sockx_t *x, unsigned char *out) { return out + (x->tls->out.d.aead == NX_AEAD_GCM ? 13 : 5); }

static size_t seal_type(nx_tls_t *t, int type, unsigned char *out, size_t n) {
    nx_dir_t *d = &t->out;
    uint64_t seq = d->d.seq++;
    out[0] = (unsigned char) type; put16(out + 1, 0x0303);
    if (d->d.aead == NX_AEAD_GCM) {
        unsigned char *nonce = out + 5, *p = out + 13, tmp[16] = {0};
        put64(nonce, seq);
        gcm_ctr(d, nonce, p, n, tmp);
        gcm_tag(d, seq, type, p, n, p + n);
        for (size_t u = 0; u < 16; u++) p[n + u] ^= tmp[u];
        put16(out + 3, n + 24);
        return n + 29;
    }
    unsigned char *p = out + 5;
    chapol(d, seq, type, p, n, p + n, 1);
    put16(out + 3, n + 16);
    return n + 21;
}
size_t nx_tls_seal(sockx_t *x, unsigned char *out, size_t n) { return seal_type(x->tls, 23, out, n); }

/* Open one complete record in place. Returns the plaintext (and *len), or
 * NULL when it does not authenticate. */
static unsigned char *open_rec(nx_tls_t *t, int type, unsigned char *payload, size_t *len) {
    nx_dir_t *d = &t->in;
    size_t n = *len;
    uint64_t seq = d->d.seq;
    unsigned char tag[16]; uint32_t bad = 0;
    if (d->d.aead == NX_AEAD_GCM) {
        if (n < 24) return NULL;
        unsigned char *p = payload + 8;
        n -= 24;
        gcm_tag(d, seq, type, p, n, tag);
        gcm_ctr(d, payload, p, n, tag);
        for (size_t u = 0; u < 16; u++) bad |= tag[u] ^ p[n + u];
        if (bad) return NULL;
        d->d.seq++; *len = n;
        return p;
    }
    if (n < 16) return NULL;
    n -= 16;
    chapol(d, seq, type, payload, n, tag, 0);
    for (size_t u = 0; u < 16; u++) bad |= tag[u] ^ payload[n + u];
    if (bad) return NULL;
    d->d.seq++; *len = n;
    return payload;
}

static bool ibuf_put(nx_tls_t *t, const unsigned char *d, size_t n, size_t limit) {
    if (!n) return true;
    if (t->ilen + n > limit) return false;
    if (t->ilen + n > t->icap) {
        size_t nc = t->icap ? t->icap : 1024;
        while (nc < t->ilen + n) nc *= 2;
        if (nc > limit) nc = limit;
        unsigned char *nb = (unsigned char *) realloc(t->ibuf, nc);
        if (!nb) return false;
        t->ibuf = nb; t->icap = (uint32_t) nc;
    }
    memcpy(t->ibuf + t->ilen, d, n); t->ilen += (uint32_t) n;
    return true;
}
static void ibuf_drop(nx_tls_t *t, size_t n) {
    memmove(t->ibuf, t->ibuf + n, t->ilen - n); t->ilen -= (uint32_t) n;
    if (!t->ilen) { free(t->ibuf); t->ibuf = NULL; t->icap = 0; }
}

static void tls_fail(sockx_t *x) { if (!us_socket_is_closed(0, S(x))) us_socket_close(0, S(x), 0, NULL); }

/* Record phase: the keys of the finished handshake. Full handshake only
 * (no resumption), and the engine sent nothing after its Finished, read
 * nothing after the client's: both sequence numbers are 1. */
static bool to_records(sockx_t *x) {
    nx_tls_t *t = x->tls;
    br_ssl_engine_context *e = &t->hs->sc.eng;
    br_ssl_session_parameters sp;
    br_ssl_engine_get_session_parameters(e, &sp);
    int aead, prf384 = 0; size_t kl, ivl;
    switch (sp.cipher_suite) {
    case BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256: case BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256: aead = NX_AEAD_GCM; kl = 16; ivl = 4; break;
    case BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384: case BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384: aead = NX_AEAD_GCM; kl = 32; ivl = 4; prf384 = 1; break;
    case BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256: case BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256: aead = NX_AEAD_CHAPOL; kl = 32; ivl = 12; break;
    default: return false;
    }
    if (sp.version != BR_TLS12) return false;
    unsigned char kb[2 * (32 + 12)] = { 0 };      /* filled by the PRF (cppcheck cannot see it) */
    br_tls_prf_seed_chunk seed[2] = { { e->server_random, 32 }, { e->client_random, 32 } };
    (prf384 ? br_tls12_sha384_prf : br_tls12_sha256_prf)(kb, 2 * (kl + ivl), sp.master_secret, sizeof sp.master_secret,
                                                        "key expansion", 2, seed);
    memset(&sp, 0, sizeof sp);
    memset(&t->in, 0, sizeof t->in); memset(&t->out, 0, sizeof t->out);
    t->in.d.aead = t->out.d.aead = (uint8_t) aead;
    t->in.d.key_len = t->out.d.key_len = (uint8_t) kl;
    memcpy(t->in.d.key, kb, kl);                         /* client_write_key */
    memcpy(t->out.d.key, kb + kl, kl);                   /* server_write_key */
    memcpy(t->in.d.iv, kb + 2 * kl, ivl);                /* client_write_IV */
    memcpy(t->out.d.iv, kb + 2 * kl + ivl, ivl);         /* server_write_IV */
    memset(kb, 0, sizeof kb);
    t->in.d.seq = 1; t->out.d.seq = 1;
    dir_init(&t->in); dir_init(&t->out);
    memset(t->hs, 0, sizeof *t->hs);
    free(t->hs); t->hs = NULL;
    ngws_tls_creds_release(t->creds); t->creds = NULL;
    return true;
}

static void hs_pump(sockx_t *x) {
    nx_tls_t *t = x->tls;
    br_ssl_engine_context *e = &t->hs->sc.eng;
    struct us_socket_t *s = S(x);
    for (;;) {
        if (us_socket_is_closed(0, s)) return;
        unsigned st = br_ssl_engine_current_state(e);
        if (st & BR_SSL_CLOSED) { tls_fail(x); return; }
        if (st & BR_SSL_SENDREC) {
            size_t len; unsigned char *b = br_ssl_engine_sendrec_buf(e, &len);
            int w = us_socket_write(0, s, (const char *) b, (int) len, 0);
            if (w > 0) br_ssl_engine_sendrec_ack(e, (size_t) w);
            if (w < (int) len) return;                  /* the writable event resumes */
            continue;
        }
        if (st & BR_SSL_RECVAPP) { tls_fail(x); return; }   /* never fed past the handshake */
        if (st & BR_SSL_SENDAPP) { if (!to_records(x)) tls_fail(x); return; }
        if ((st & BR_SSL_RECVREC) && t->ilen) {
            size_t want; unsigned char *b = br_ssl_engine_recvrec_buf(e, &want);
            size_t k = want < t->ilen ? want : t->ilen;
            memcpy(b, t->ibuf, k);
            ibuf_drop(t, k);
            br_ssl_engine_recvrec_ack(e, k);
            continue;
        }
        return;                                          /* needs more input */
    }
}

bool nx_tls_start(sockx_t *x) {
    ngws_server_t *srv = SRV(x);
    pthread_once(&g_once, pick_impls);
    nx_tls_t *t = (nx_tls_t *) calloc(1, sizeof *t);
    nx_hs_t *h = (nx_hs_t *) malloc(sizeof *h);
    pthread_mutex_lock(&srv->tls_mu);
    ngws_tls_creds_t *c = creds_ref(srv->tls);
    pthread_mutex_unlock(&srv->tls_mu);
    if (!t || !h || !c) { free(t); free(h); ngws_tls_creds_release(c); return false; }
    t->hs = h; t->creds = c;
    br_ssl_server_context *sc = &h->sc;
    br_ssl_engine_context *e = &sc->eng;
    br_ssl_server_zero(sc);
    br_ssl_engine_set_versions(e, BR_TLS12, BR_TLS12);
    static const uint16_t suites_ec[] = {
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384 };
    static const uint16_t suites_rsa[] = {
        BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384 };
    if (c->key_type == BR_KEYTYPE_EC) br_ssl_engine_set_suites(e, suites_ec, 3);
    else br_ssl_engine_set_suites(e, suites_rsa, 3);
    br_ssl_engine_set_default_ec(e);
    br_ssl_engine_set_hash(e, br_sha1_ID, &br_sha1_vtable);
    br_ssl_engine_set_hash(e, br_sha224_ID, &br_sha224_vtable);
    br_ssl_engine_set_hash(e, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_hash(e, br_sha384_ID, &br_sha384_vtable);
    br_ssl_engine_set_hash(e, br_sha512_ID, &br_sha512_vtable);
    br_ssl_engine_set_prf_sha256(e, &br_tls12_sha256_prf);
    br_ssl_engine_set_prf_sha384(e, &br_tls12_sha384_prf);
    br_ssl_engine_set_default_aes_gcm(e);
    br_ssl_engine_set_default_chapol(e);
    if (c->key_type == BR_KEYTYPE_EC)
        br_ssl_server_set_single_ec(sc, c->chain, c->n_chain, &c->ec, BR_KEYTYPE_SIGN, BR_KEYTYPE_EC,
                                    br_ec_get_default(), br_ecdsa_sign_asn1_get_default());
    else
        br_ssl_server_set_single_rsa(sc, c->chain, c->n_chain, &c->rsa, BR_KEYTYPE_SIGN,
                                     br_rsa_private_get_default(), br_rsa_pkcs1_sign_get_default());
    static const char *alpn[] = { "http/1.1" };
    br_ssl_engine_set_protocol_names(e, alpn, 1);
    br_ssl_engine_add_flags(e, BR_OPT_NO_RENEGOTIATION);
    br_ssl_engine_set_buffer(e, h->buf, sizeof h->buf, 1);
    if (!br_ssl_server_reset(sc)) { free(h); free(t); ngws_tls_creds_release(c); return false; }
    x->tls = t;
    return true;
}

void nx_tls_free(sockx_t *x) {
    nx_tls_t *t = x->tls;
    if (!t) return;
    if (t->hs) { memset(t->hs, 0, sizeof *t->hs); free(t->hs); }
    ngws_tls_creds_release(t->creds);
    free(t->ibuf);
    memset(t, 0, sizeof *t);
    free(t);
    x->tls = NULL;
}

/* Live restart (ngws_handover.c): the record phase is plain data - per
 * direction the AEAD, key, IV and sequence number - plus at most one
 * partial input record. The key schedules are rebuilt from the keys. A
 * socket still in its handshake is never saved (the BearSSL engine holds
 * pointers and is not carried over: the freeze lets handshakes finish). */
static void dir_save(const nx_dir_t *d, nx_wbuf_t *w) {
    nx_put_u64(w, d->d.seq);
    unsigned char b[2] = { d->d.aead, d->d.key_len };
    nx_put(w, b, 2); nx_put(w, d->d.key, sizeof d->d.key); nx_put(w, d->d.iv, sizeof d->d.iv);
}
static bool dir_restore(nx_dir_t *d, nx_rbuf_t *r) {
    memset(d, 0, sizeof *d);
    d->d.seq = nx_get_u64(r);
    const unsigned char *b = nx_get(r, 2), *k = nx_get(r, sizeof d->d.key), *iv = nx_get(r, sizeof d->d.iv);
    if (r->bad) return false;
    d->d.aead = b[0]; d->d.key_len = b[1];
    if (!((d->d.aead == NX_AEAD_GCM && (d->d.key_len == 16 || d->d.key_len == 32)) ||
          (d->d.aead == NX_AEAD_CHAPOL && d->d.key_len == 32))) return false;
    memcpy(d->d.key, k, sizeof d->d.key); memcpy(d->d.iv, iv, sizeof d->d.iv);
    dir_init(d);
    return true;
}

bool nx_tls_save(sockx_t *x, nx_wbuf_t *w) {
    nx_tls_t *t = x->tls;
    if (!t || t->hs || t->notify_sent) return false;
    dir_save(&t->in, w); dir_save(&t->out, w);
    nx_put_u32(w, t->ilen); nx_put(w, t->ibuf, t->ilen);
    return !w->oom;
}

bool nx_tls_restore(sockx_t *x, nx_rbuf_t *r) {
    pthread_once(&g_once, pick_impls);
    nx_tls_t *t = (nx_tls_t *) calloc(1, sizeof *t);
    if (!t) return false;
    uint32_t il = 0;
    const unsigned char *ib = NULL;
    bool ok = dir_restore(&t->in, r) && dir_restore(&t->out, r);
    if (ok) { il = nx_get_u32(r); ib = nx_get(r, il); ok = !r->bad && il <= NX_TLS_MAX_RECORD; }
    if (ok && il) ok = ibuf_put(t, ib, il, NX_TLS_MAX_RECORD);
    if (!ok) { free(t->ibuf); memset(t, 0, sizeof *t); free(t); return false; }
    x->tls = t;
    return true;
}

/* Header check: type, version, length. 0 = bad. */
static size_t rec_len(const unsigned char *h) {
    if (h[0] < 20 || h[0] > 23 || h[1] != 3 || h[2] != 3) return 0;
    size_t n = (size_t) h[3] << 8 | h[4];
    if (n > NX_TLS_MAX_RECORD - 5) return 0;
    return 5 + n;
}

/* One complete record. False: the socket is closed or closing. */
static bool rec_one(sockx_t *x, unsigned char *r, size_t rl) {
    nx_tls_t *t = x->tls;
    int type = r[0];
    size_t n = rl - 5;
    unsigned char *p = open_rec(t, type, r + 5, &n);
    if (!p || n > NX_TLS_MAX_PLAIN) { tls_fail(x); return false; }
    if (type == 23) {
        if (n) nx_plain_input(x, p, n);
        return !us_socket_is_closed(0, S(x));
    }
    /* alert (close_notify or any other), post-handshake handshake
     * (renegotiation: refused), change_cipher_spec: end of the connection */
    tls_fail(x);
    return false;
}

static void records(sockx_t *x, unsigned char *d, size_t n) {
    nx_tls_t *t = x->tls;
    while (t->ilen) {                                   /* a buffered partial record first */
        if (t->ilen < 5) {
            size_t k = 5 - t->ilen < n ? 5 - t->ilen : n;
            if (!ibuf_put(t, d, k, NX_TLS_MAX_RECORD)) { tls_fail(x); return; }
            d += k; n -= k;
            if (t->ilen < 5) return;
        }
        size_t rl = rec_len(t->ibuf);
        if (!rl) { tls_fail(x); return; }
        if (t->ilen < rl) {
            size_t k = rl - t->ilen < n ? rl - t->ilen : n;
            if (!ibuf_put(t, d, k, NX_TLS_MAX_RECORD)) { tls_fail(x); return; }
            d += k; n -= k;
            if (t->ilen < rl) return;
        }
        if (!rec_one(x, t->ibuf, rl)) return;
        ibuf_drop(t, rl);
    }
    while (n >= 5) {                                    /* whole records in place */
        size_t rl = rec_len(d);
        if (!rl) { tls_fail(x); return; }
        if (n < rl) break;
        if (!rec_one(x, d, rl)) return;
        d += rl; n -= rl;
    }
    if (n && !ibuf_put(t, d, n, NX_TLS_MAX_RECORD)) tls_fail(x);
}

void nx_tls_input(sockx_t *x, unsigned char *d, size_t n) {
    nx_tls_t *t = x->tls;
    if (t->hs) {
        if (!ibuf_put(t, d, n, 2 * NX_TLS_MAX_RECORD)) { tls_fail(x); return; }
        hs_pump(x);
        if (us_socket_is_closed(0, S(x)) || t->hs) return;
        d = NULL; n = 0;                                 /* the rest of ibuf is records */
    }
    records(x, d, n);
}

bool nx_tls_writable(sockx_t *x) {
    nx_tls_t *t = x->tls;
    if (!t->hs) return true;
    hs_pump(x);
    if (us_socket_is_closed(0, S(x)) || t->hs) return false;
    records(x, NULL, 0);                                 /* input that waited behind our output */
    return !us_socket_is_closed(0, S(x));
}

void nx_tls_close_notify(sockx_t *x) {
    nx_tls_t *t = x->tls;
    if (!t || t->hs || t->notify_sent || us_socket_is_closed(0, S(x))) return;
    t->notify_sent = 1;
    unsigned char rec[2 + NX_TLS_MAX_OVER];
    unsigned char *p = rec + (t->out.d.aead == NX_AEAD_GCM ? 13 : 5);
    p[0] = 1; p[1] = 0;                                  /* warning, close_notify */
    size_t n = seal_type(t, 21, rec, 2);
    us_socket_write(0, S(x), (const char *) rec, (int) n, 0);
}
