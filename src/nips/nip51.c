/* ============================================================================
 * NIP-51: Lists
 *
 * Single-file NIP: user-created lists/curators using event kinds 30000-39092.
 * Standard lists use replaceable events (single list per kind).
 * Sets use different "d" identifiers for multiple lists of the same kind.
 * Public items in event tags, private items in NIP-44 encrypted .content.
 * Compiling this file enables the NIP; deleting it removes it.
 * ============================================================================ */

#include "nip_capability.h"
#include "nips/nip_env.h"    /* send/session/validate: same call in all builds */
#include "protocol/event_tags.h"
#include "protocol/tag_iter.h"
#include "protocol/protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Per-NIP state
 * ============================================================================ */

typedef struct {
    char service_url[256];          /* captured from relay_config_t in init() */
} nip51_ctx_t;

static nip51_ctx_t nip51_ctx;

/* Send a JSON frame without touching transport types. */
static void nip51_send_json(connection_id_t id, const char *json) {
    nip_env_send_json(id, json);
}

/* ============================================================================
 * Capability hooks — implement only what your NIP needs, delete the rest.
 * ============================================================================ */

/* Called once per process (monolithic) or per module generation (-hr init /
 * post_reload) before any traffic. */
static void nip51_lifecycle_init(const relay_config_t *config, void *ctx) {
    nip51_ctx_t *c = (nip51_ctx_t *)ctx;
    if (c && config)
        snprintf(c->service_url, sizeof(c->service_url), "%s", config->service_url);
}

static void nip51_lifecycle_shutdown(void *ctx) {
    (void)ctx;
}

static void nip51_on_connect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

static void nip51_on_disconnect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

static bool nip51_on_message(connection_id_t id, const protocol_message_t *msg, void *ctx) {
    (void)id; (void)msg; (void)ctx;
    return false;
}

/* Publication policy: return false + fill `reason` to reject an EVENT
 * before kind dispatch. ALL policies must permit for the event to proceed. */
static bool nip51_accept_publish(connection_id_t id, const event_t *event,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)ctx;

    /* NIP-51: List events validation.
     * - Kind 30000-39092 are list kinds
     * - Must have `d` tag (list identifier) - the distinguishing factor
     * - Public items in event `tags` array
     * - Private items in encrypted .content (NIP-44)
     * - Replaceable events: only one list per kind per pubkey */

    /* Check for `d` tag (list identifier) - required for all list kinds */
    if (event && event->tags_json && event->tags_json_len > 0) {
        size_t tag_count = 0;
        char ***all_tags = event_tag_get_all(event, "d", &tag_count);

        if (event->kind >= 30000 && event->kind <= 39092) {
            if (!all_tags || tag_count == 0) {
                snprintf(reason, reason_size,
                         "NIP-51: List kinds (30000-39092) must have a `d` (list identifier) tag");
                if (all_tags) {
                    event_tag_free_all(all_tags, tag_count);
                }
                return false;
            }
        }
        if (all_tags) {
            event_tag_free_all(all_tags, tag_count);
        }
    }

    /* Kind-specific validation */
    if (event && event->kind >= 30000 && event->kind <= 39092) {
        /* Validate that this is a replaceable event pattern.
         * Per NIP-51: standard lists use replaceable events,
         * meaning users may only have a single list of each kind. */

        /* The relay enforces replaceability through its storage layer.
         * Here we just accept the event and let the core handle deduplication. */
    }

    /* Event passes publication policy */
    return true;
}

/* Kind handler: claim list kinds 30000-39092 (NIP-51). */
static bool nip51_handles_kind(int kind, void *ctx) {
    (void)ctx;
    return kind >= 30000 && kind <= 39092;  /* Handle all list kinds */
}

static nip01_process_result_t nip51_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    (void)id; (void)relay_url; (void)ctx;
    nip01_process_result_t r = {0};

    /* NIP-51: Process list events - validate and accept */
    r.accepted = true;
    r.should_store = true;
    r.should_broadcast = true;
    r.response_msg[0] = '\0';
    return r;
}

/* Delivery policy: return false to suppress an event for this connection on
 * BOTH stored queries and live broadcasts. ANY veto wins. */
static bool nip51_can_deliver(const event_t *event, connection_id_t id, void *ctx) {
    (void)event; (void)id; (void)ctx;
    return true;
}

 /* Periodic maintenance, driven by the smallest registered interval_ms
  * (e.g. expired-event GC). Every registered timer runs each tick. */
static void nip51_timer(storage_context_t *storage, void *ctx) {
    (void)storage; (void)ctx;
}

 /* NIP-11 relay information document fragment (HTTP). First non-NULL wins. */
static const char *nip51_info_document(void *ctx) {
    (void)ctx;
    /* NIP-51 doesn't define a separate relay info document fragment. */
    return NULL;
}

 /* Query policy: authorize REQ queries. */
static bool nip51_authorize_query(connection_id_t id, filter_t *filters, size_t count,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)filters; (void)count; (void)reason; (void)reason_size; (void)ctx;
    return true;
}

 /* Protocol response: custom EOSE/COUNT (optional). First non-NULL wins. */
static char *nip51_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    (void)sub; (void)has_more; (void)auth_hint; (void)ctx;
    return NULL;
}

static char *nip51_build_count(const char *sub, unsigned long count, void *ctx) {
    (void)sub; (void)count; (void)ctx;
    return NULL;
}

/* ============================================================================
 * Capability descriptors — one per capability type you implement.
 * ============================================================================ */

static nip_capability_t nip51_caps[] = {
    {
        .name = "nip51-lists",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = &nip51_ctx,
        .caps.kind_handler = {
            .handles_kind = nip51_handles_kind,
            .process_event = nip51_process_event,
        },
    },
    {
        .name = "nip51-publication",
        .type = NIP_CAP_PUBLICATION_POLICY,
        .ctx = &nip51_ctx,
        .caps.publication_policy = { .accept_publish = nip51_accept_publish },
    },
    {
        .name = "nip51-delivery",
        .type = NIP_CAP_DELIVERY_POLICY,
        .ctx = &nip51_ctx,
        .caps.delivery_policy = { .can_deliver = nip51_can_deliver },
    },
    {
        .name = "nip51-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = &nip51_ctx,
        .caps.metadata = { .info_document = nip51_info_document },
    },
    {
        .name = "nip51-query",
        .type = NIP_CAP_QUERY_POLICY,
        .ctx = &nip51_ctx,
        .caps.query_policy = { .authorize_query = nip51_authorize_query },
    },
    {
        .name = "nip51-protocol",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = &nip51_ctx,
        .caps.protocol_response = { .build_eose = nip51_build_eose, .build_count = nip51_build_count },
    },
};

/* NIP-51 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip51, nip51_caps)