/* ============================================================================
 * NIP-05: DNS Mapping
 *
 * Single-file NIP: DNS-based identifier mapping + capability + self-registration.
 * Compiling this file enables the NIP; deleting it removes it.
 * NIP-05 allows mapping DNS names (e.g., username@domain) to Nostr public keys
 * via kind:0 events with a "nip05" field in content.
 * ============================================================================ */

#include "nip_capability.h"
#include "nips/nip_env.h"    /* send/session/validate: same call in all builds */
#include "protocol/tag_iter.h"
#include "protocol/protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ============================================================================
 * Per-NIP state
 * ============================================================================ */

typedef struct {
    char service_url[256];          /* captured from relay_config_t in init() */
} nip05_ctx_t;

static nip05_ctx_t nip05_ctx;

/* Send a JSON frame without touching transport types. */
static void nip05_send_json(connection_id_t id, const char *json) {
    nip_env_send_json(id, json);
}

/* ============================================================================
 * Capability hooks — implement only what your NIP needs, delete the rest.
 * ============================================================================ */

/* Called once per process (monolithic) or per module generation (-hr init /
 * post_reload) before any traffic. */
static void nip05_lifecycle_init(const relay_config_t *config, void *ctx) {
    nip05_ctx_t *c = (nip05_ctx_t *)ctx;
    if (c && config)
        snprintf(c->service_url, sizeof(c->service_url), "%s", config->service_url);
}

static void nip05_lifecycle_shutdown(void *ctx) {
    (void)ctx;
}

/* Connection open/close (e.g. NIP-42 sends its AUTH challenge here). */
static void nip05_on_connect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

/* Connection open/close (e.g. NIP-42 sends its AUTH challenge here). */
static void nip05_on_disconnect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

/* Intercept a parsed protocol message. Return true ONLY if this NIP fully
 * consumed it (custom verb, AUTH response). Otherwise return false and the
 * relay runs default REQ/COUNT/CLOSE/EVENT dispatch. */
static bool nip05_on_message(connection_id_t id, const protocol_message_t *msg, void *ctx) {
    (void)id; (void)msg; (void)ctx;
    return false;
}

/* Publication policy: return false + fill `reason` to reject an EVENT
 * before kind dispatch (e.g. expiry, auth-required). ALL policies must
 * permit for the event to proceed, so this policy may only veto events
 * NIP-05 owns: kind:0. Unrelated kinds pass through untouched and stay
 * in the hands of their own NIPs. */
static bool nip05_accept_publish(connection_id_t id, const event_t *event,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)ctx;

    /* NIP-05: Check if this is a kind:0 event with nip05 field in content.
     * The content should be a JSON object like: {"name": "bob", "nip05": "bob@example.com"}
     * The relay simply stores and forwards these events; the actual DNS resolution
     * happens on the client side.
     */

    int kind = event ? event->kind : 0;

    /* Only handle kind:0 events (user metadata) */
    if (kind != 0) return true; /* Not a NIP-05 kind: never veto other NIPs. */

    /* Check if event has content */
    if (event->content_len <= 0 || event->content == NULL) {
        snprintf(reason, reason_size, "NIP-05: kind:0 event must have content field");
        return false;
    }

    /* Check if content contains nip05 field */
    const char *content = event->content;
    const char *nip05_pos = strstr(content, "\"nip05\"");

    if (nip05_pos == NULL) {
        snprintf(reason, reason_size,
                 "NIP-05: kind:0 event content must contain 'nip05' field");
        return false;
    }

    /* Basic validation: nip05 field should be in format "local-part@domain"
     * per RFC 5322 simplified - local-part should only use a-z09-_. */
    /* Find the value of nip05 field */
    const char *value_start = strchr(nip05_pos, ':');
    if (value_start == NULL) {
        snprintf(reason, reason_size, "NIP-05: Invalid nip05 field format");
        return false;
    }
    value_start++; /* skip the colon */

    /* Skip whitespace */
    while (*value_start && (*value_start == ' ' || *value_start == '\t')) {
        value_start++;
    }

    /* Check for opening quote */
    if (*value_start != '\"') {
        snprintf(reason, reason_size, "NIP-05: nip05 value should be a quoted string");
        return false;
    }
    value_start++; /* skip the opening quote */

    /* Find closing quote */
    const char *value_end = strchr(value_start, '\"');
    if (value_end == NULL) {
        snprintf(reason, reason_size, "NIP-05: Invalid nip05 field format - missing closing quote");
        return false;
    }

    /* Extract the nip05 value and validate format: local-part@domain */
    size_t value_len = value_end - value_start;
    if (value_len == 0) {
        snprintf(reason, reason_size, "NIP-05: nip05 value cannot be empty");
        return false;
    }

    /* Check for @ symbol */
    const char *at_pos = memchr(value_start, '@', value_len);
    if (at_pos == NULL) {
        snprintf(reason, reason_size,
                 "NIP-05: nip05 value must contain '@' separating local-part and domain");
        return false;
    }

    /* Validate local-part uses only a-z0-9-_. */
    for (size_t i = 0; i < value_len; i++) {
        char c = value_start[i];
        if (i == (size_t)(at_pos - value_start)) {
            continue; /* skip the @ symbol */
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '.' || c == '_')) {
            snprintf(reason, reason_size,
                     "NIP-05: nip05 local-part must only use characters a-z0-9-_. ");
            return false;
        }
    }

    /* If we got here, the event passes NIP-05 publication policy */
    return true;
}

/* Kind handler: claim kind 0 events that may have nip05 field.
 * Note: kind 0 is the "user metadata" kind handled by NIP-01 primarily,
 * but NIP-05 adds the nip05 field support.
 */
static bool nip05_handles_kind(int kind, void *ctx) {
    (void)ctx;
    return kind == 0;  /* Only handle kind 0 events */
}

static nip01_process_result_t nip05_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    (void)id; (void)relay_url; (void)ctx;
    nip01_process_result_t r = {0};

    /* NIP-05: kind 0 events with nip05 field in content.
     * The relay simply stores and forwards these events.
     * The actual DNS-to-pubkey resolution happens on the client side
     * by fetching .well-known/nostr.json.
     */

    /* Validate content is valid JSON with nip05 field - already done in accept_publish */

    /* If we got here, the event passes NIP-05 publication policy */
    r.accepted = true;
    r.should_store = true;
    r.should_broadcast = true;
    r.response_msg[0] = '\0';
    return r;
}

/* Delivery policy: return false to suppress an event for this connection on
 * BOTH stored queries and live broadcasts. */
static bool nip05_can_deliver(const event_t *event, connection_id_t id, void *ctx) {
    (void)event; (void)id; (void)ctx;
    return true;
}

/* Periodic maintenance, driven by the smallest registered interval_ms
 * (e.g. expired-event GC). Every registered timer runs each tick. */
static void nip05_timer(storage_context_t *storage, void *ctx) {
    (void)storage; (void)ctx;
}

/* NIP-11 relay information document fragment (HTTP). First non-NULL wins. */
static const char *nip05_info_document(void *ctx) {
    (void)ctx;
    /* NIP-05 doesn't define a relay info document fragment.
     * The default NIP-11 document from other NIPs will apply.
     */
    return NULL;
}

/* Query policy: authorize REQ queries. */
static bool nip05_authorize_query(connection_id_t id, filter_t *filters, size_t count,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)filters; (void)count; (void)reason; (void)reason_size; (void)ctx;
    return true;
}

/* Protocol response: custom EOSE/COUNT (optional). First non-NULL wins. */
static char *nip05_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    (void)sub; (void)has_more; (void)auth_hint; (void)ctx;
    return NULL;
}

static char *nip05_build_count(const char *sub, unsigned long count, void *ctx) {
    (void)sub; (void)count; (void)ctx;
    return NULL;
}

/* ============================================================================
 * Capability descriptors — one per capability type you implement.
 * ============================================================================ */

static nip_capability_t nip05_caps[] = {
    {
        .name = "nip05-dns-mapping",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = &nip05_ctx,
        .caps.kind_handler = {
            .handles_kind = nip05_handles_kind,
            .process_event = nip05_process_event,
        },
    },
    {
        .name = "nip05-publication",
        .type = NIP_CAP_PUBLICATION_POLICY,
        .ctx = &nip05_ctx,
        .caps.publication_policy = { .accept_publish = nip05_accept_publish },
    },
    {
        .name = "nip05-delivery",
        .type = NIP_CAP_DELIVERY_POLICY,
        .ctx = &nip05_ctx,
        .caps.delivery_policy = { .can_deliver = nip05_can_deliver },
    },
    {
        .name = "nip05-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = &nip05_ctx,
        .caps.metadata = { .info_document = nip05_info_document },
    },
    {
        .name = "nip05-query",
        .type = NIP_CAP_QUERY_POLICY,
        .ctx = &nip05_ctx,
        .caps.query_policy = { .authorize_query = nip05_authorize_query },
    },
    {
        .name = "nip05-protocol",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = &nip05_ctx,
        .caps.protocol_response = { .build_eose = nip05_build_eose, .build_count = nip05_build_count },
    },
};

/* NIP-05 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip05, nip05_caps)