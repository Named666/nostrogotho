/* nip05 - NIP-05 verified users (see nip05.c). The pure parts are exported
 * for the unit tests; the rest is the plugin's. */
#ifndef NIP05_H_
#define NIP05_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NIP05_NAME_MAX   320            /* "local@domain": 64 + 1 + 253, plus the NUL */
#define NIP05_LOCAL_MAX  65
#define NIP05_DOMAIN_MAX 254

/* "local@domain" (a metadata event's nip05) -> its parts. local: lowercase letters,
 * digits, - _ . only, as 05.md requires (at most 64); domain: letters, digits, - . and at least one
 * dot, not an IP address, at most 253, lowercased. */
bool nip05_name_parse(const char *s, char *local, char *domain);

/* A domain may verify: when a whitelist (comma / space separated) is set it
 * must be on it; otherwise it must not be on the blacklist. */
bool nip05_domain_allowed(const char *domain, const char *whitelist, const char *blacklist);

/* body is a NIP-05 document ({"names": {local: pubkey}}) naming pubkey for local. */
bool nip05_body_has(const char *body, size_t len, const char *local, const char *pubkey);

typedef enum {
    NIP05_VERIFIED,                     /* the document names the pubkey */
    NIP05_DENIED,                       /* the domain lists forbid the lookup */
    NIP05_UNKNOWN,                      /* the lookup failed (network, status, size, malformed) */
    NIP05_UNVERIFIED                    /* a good answer that does not name the pubkey */
} nip05_result_t;

/* The lookup is https://<domain>/.well-known/nostr.json?name=<local>
 * through the host's HTTPS service (nip_plugin_https): anything but a 200
 * with a body within the cap is NIP05_UNKNOWN. */
/* The verifier's check of one name for one pubkey (domain lists, fetch, body). */
nip05_result_t nip05_check(const char *domain, const char *local, const char *pubkey);

/* ---- state, for tests and NIP-11 ---- */
/* verified_users_mode = enabled: only verified authors may publish. */
bool nip05_enforced(void);
/* One verifier step at time `now` (the thread calls it in a loop): at most
 * one queued candidate and one due re-verification, then their changes as
 * one durable job. true when it did any work. */
bool nip05_step(int64_t now);
/* The recorded name of pubkey (64 hex) into out[NIP05_NAME_MAX]: true when
 * a record exists (valid or not). */
bool nip05_record_name(const char *pubkey, char *out);
/* Forget everything, then load the stored records (mgmt table, list
 * "nip05") through st; the plugin's init, and the tests' reset. */
struct storage_context;
void nip05_load(struct storage_context *st);

#endif /* NIP05_H_ */
