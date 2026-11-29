#include "nip17.h"
#include "nip_event.h"
#include "nip_plugin.h"
#include "nip42.h"
#include <stdio.h>
#include <string.h>

/* Restricted-read kinds: NIP-04 DMs (4) and NIP-59 gift wraps (1059,
 * 21059), as strfry's default restrictedReadKinds "4,1059" and
 * nostr-rs-relay's nip42_dms. */
bool nip17_restricted_kind(int kind) { return kind == 4 || kind == 1059 || kind == 21059; }

/* Delivered only to an authenticated involved pubkey: a "p" recipient or
 * the author (strfry restrictReadToInvolvedPubkey, nostr-rs-relay). */
bool nip17_can_deliver(const event_t *event, const char *authenticated_pubkey) {
    return !nip17_restricted_kind(event->kind) ||
           (authenticated_pubkey && (strcmp(event->pubkey, authenticated_pubkey) == 0 ||
                                     nip_event_has_tag(event, "p", authenticated_pubkey)));
}

/* ============================================================================
 * NIP-17: Private Direct Messages (plugin registration)
 *
 * Gift-wrapped events (kinds 1059 / 21059) are only delivered to the "p"-tag
 * recipient after NIP-42 authentication. Unauthenticated subscribers querying
 * gift-wrap kinds additionally get a fresh NIP-42 AUTH challenge plus the
 * NIP-67 "auth" completeness hint on EOSE.
 * ============================================================================ */

static bool nip17_plugin_can_deliver(const event_t *event, relay_conn_t *connection,
                                     void *ctx) {
    (void) ctx;
    return nip17_can_deliver(event, nip42_authenticated_pubkey(connection));
}

static bool nip17_filter_targets_gift_wraps(const filter_t *filter) {
    for (size_t i = 0; i < filter->kinds_count; i++) {
        if (nip17_restricted_kind(filter->kinds[i])) return true;
    }
    return false;
}

/* The filter's "authors" are exactly [pubkey]. */
static bool nip17_filter_only_author(const filter_t *filter, const char *pubkey) {
    return filter->authors_count == 1 && strcmp(filter->authors[0], pubkey) == 0;
}

/* The filter's "#p" values are exactly [pubkey]. */
static bool nip17_filter_only_p(const filter_t *filter, const char *pubkey) {
    bool found = false;
    for (size_t t = 0; t < filter->tags_count; t++) {
        const tag_t *tag = &filter->tags[t];
        if (strcmp(tag->elements[0], "p") != 0) continue;
        if (tag->count != 2 || strcmp(tag->elements[1], pubkey) != 0) return false;
        found = true;
    }
    return found;
}

/* COUNT is gated like REQ delivery (NIP-45 "Relay refuses to count"):
 * gift wraps are counted only for their authenticated recipient, and a
 * filter without kinds does not count anyone's gift wraps. */
static bool nip17_plugin_accept_query(relay_conn_t *connection, filter_t *filters, size_t count,
                                      bool is_count, char *reason, size_t reason_size, void *ctx) {
    (void) ctx;
    const char *me = nip42_authenticated_pubkey(connection);
    if (!is_count) {
        /* NIP-42 flow: a subscription to gift wraps before AUTH is closed
         * with "auth-required:" and a fresh challenge; after AUTH only the
         * recipient's own wraps are delivered (can_deliver). */
        for (size_t i = 0; i < count && !me; i++) {
            if (!nip17_filter_targets_gift_wraps(&filters[i])) continue;
            nip42_send_challenge(connection);
            snprintf(reason, reason_size, "%s: we can't serve DMs to unauthenticated users", nip42_deny_prefix());
            return false;
        }
        return true;
    }
    for (size_t i = 0; i < count; i++) {
        filter_t *f = &filters[i];
        if (!nip17_filter_targets_gift_wraps(f)) {
            if (f->kinds_count == 0) f->hide_gift_wraps = true;
            continue;
        }
        if (!me) {
            nip42_send_challenge(connection);
            snprintf(reason, reason_size, "%s: cannot count other people's DMs", nip42_deny_prefix());
            return false;
        }
        if (!nip17_filter_only_p(f, me) && !nip17_filter_only_author(f, me)) {
            snprintf(reason, reason_size, "restricted: DMs and gift wraps can only be counted with \"#p\" or \"authors\": [<your pubkey>]");
            return false;
        }
    }
    return true;
}

/* Before EOSE (NIP-67 "auth" hint), called only when rows were withheld:
 * explicit restricted kinds were already refused by accept_query, so this
 * is a kind-less filter from an unauthenticated client. The challenge is
 * sent here, before the EOSE (strfry issue 287, option 1). */
static bool nip17_plugin_eose_auth_hint(relay_conn_t *connection,
                                        const filter_t *filters, size_t count,
                                        void *ctx) {
    (void) ctx;
    if (!nip42_enabled() || nip42_authenticated_pubkey(connection)) return false;
    for (size_t i = 0; i < count; i++) {
        if (filters[i].kinds_count == 0) { nip42_send_challenge(connection); return true; }
    }
    return false;
}

/* NIP-42 off (nip42 = 0): nobody can authenticate, so no gift wrap could
 * ever be served (NIP-17/59: only to the authenticated "p" recipient).
 * Refuse to store them (NIP-59: relays may choose not to store gift wraps)
 * instead of keeping unreadable, unattributable bytes: the sender's client
 * sees OK false and uses the recipient's other kind-10050 relays. The same
 * policy applies to events the acquirer imports. */
static bool nip17_plugin_accept_publish(relay_conn_t *connection, const event_t *event,
                                        char *reason, size_t reason_size, void *ctx) {
    (void) connection; (void) ctx;
    if (nip42_enabled() || (event->kind != 1059 && event->kind != 21059)) return true;
    snprintf(reason, reason_size, "restricted: this relay does not accept gift wraps (no NIP-42 AUTH to protect them)");
    return false;
}

static bool nip17_plugin_cache_unsafe(const event_t *event, void *ctx) {
    (void) ctx;
    return nip17_restricted_kind(event->kind);       /* recipients only */
}

static nip_plugin_t nip17_plugin = {
    .name = "nip17",
    .cache_unsafe = nip17_plugin_cache_unsafe,
    .accept_publish = nip17_plugin_accept_publish,
    .can_deliver = nip17_plugin_can_deliver,
    .accept_query = nip17_plugin_accept_query,
    .eose_auth_hint = nip17_plugin_eose_auth_hint,
};

__attribute__((constructor)) static void nip17_register_at_startup(void) {
    nip_plugin_register(&nip17_plugin);
}