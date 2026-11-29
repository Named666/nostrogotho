#ifndef NIP11_H_
#define NIP11_H_

/*
 * NIP-11 Relay Information Document
 *
 * Built from the running config (ng_cfg()) and the NIPs compiled in, so the
 * advertised capabilities are always honest and a config reload shows on
 * the next request. Transport code owns HTTP negotiation and serves this
 * payload only after Accept matching.
 */

/* nip11_render - The document as JSON (malloc'd, the caller frees), or
 * NULL on OOM. */
char *nip11_render(void);

#endif /* NIP11_H_ */
