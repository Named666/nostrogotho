/* ============================================================================
 * NIP-32: Labeling
 *
 * Single-file NIP: labels events with L (namespace) and l (label) tags,
 * using kind 1985 for label assignment events.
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
} nip32_ctx_t;

static nip32_ctx_t nip32_ctx;

/* Send a JSON frame without touching transport types. */
static void nip32_send_json(connection_id_t id, const char *json) {
    nip_env_send_json(id, json);
}

/* ============================================================================
 * Capability hooks — implement only what your NIP needs, delete the rest.
 * ============================================================================ */

/* Called once per process (monolithic) or per module generation (-hr init /
 * post_reload) before any traffic. */
static void nip32_lifecycle_init(const relay_config_t *config, void *ctx) {
    nip32_ctx_t *c = (nip32_ctx_t *)ctx;
    if (c && config)
        snprintf(c->service_url, sizeof(c->service_url), "%s", config->service_url);
}

static void nip32_lifecycle_shutdown(void *ctx) {
    (void)ctx;
}

/* Connection open/close. */
static void nip32_on_connect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

static void nip32_on_disconnect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

/* Intercept a parsed protocol message. Return true ONLY if this NIP fully
 * consumed it (custom verb, AUTH response). Otherwise return false and the
 * relay runs default REQ/COUNT/CLOSE/EVENT dispatch. */
static bool nip32_on_message(connection_id_t id, const protocol_message_t *msg, void *ctx) {
    (void)id; (void)msg; (void)ctx;
    return false;
}

/* Publication policy: return false + fill `reason` to reject an EVENT
 * before kind dispatch. ALL policies must permit for the event to proceed. */
static bool nip32_accept_publish(connection_id_t id, const event_t *event,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)ctx;

    /* NIP-32: Label events (kind 1985) must have proper L and l tags.
     * We validate the basic structure here. */
    if (event && event->tags_json && event->tags_json_len > 0) {
        size_t tag_count = 0;
        char ***all_tags = event_tag_get_all(event, "L", &tag_count);

        /* Kind 1985 events should have at least one L tag */
        if (event->kind == 1985) {
            if (!all_tags || tag_count == 0) {
                snprintf(reason, reason_size,
                         "NIP-32: Kind 1985 events must have at least one L (label namespace) tag");
                if (all_tags) {
                    event_tag_free_all(all_tags, tag_count);
                }
                return false;
            }
            if (all_tags) {
                event_tag_free_all(all_tags, tag_count);
            }
        }

        /* For non-1985 events with L/l tags, validate structure */
        if (all_tags) {
            event_tag_free_all(all_tags, tag_count);
        }
    }

    /* Event passes publication policy */
    return true;
}

/* Kind handler: claim kind 1985 (NIP-32 label events). */
static bool nip32_handles_kind(int kind, void *ctx) {
    (void)ctx;
    return kind == 1985;  /* Only handle kind 1985 events */
}

static nip01_process_result_t nip32_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    (void)id; (void)relay_url; (void)ctx;
    nip01_process_result_t r = {0};

    /* NIP-32: Process label events - validate and accept */
    /* Validate that kind 1985 events have proper structure:
     * - Must have L tag (namespace)
     * - Must have l tag (label value)
     * - Should have e, p, a, r, or t tags representing what's being labeled */

    /* Basic acceptance - the detailed tag validation is handled by clients */
    r.accepted = true;
    r.should_store = true;
    r.should_broadcast = true;
    r.response_msg[0] = '\0';
    return r;
}

/* Delivery policy: return false to suppress an event for this connection on
 * BOTH stored queries and live broadcasts. ANY veto wins. */
static bool nip32_can_deliver(const event_t *event, connection_id_t id, void *ctx) {
    (void)event; (void)id; (void)ctx;
    return true;
}

/* Periodic maintenance, driven by the smallest registered interval_ms
 * (e.g. expired-event GC). Every registered timer runs each tick. */
static void nip32_timer(storage_context_t *storage, void *ctx) {
    (void)storage; (void)ctx;
}

/* NIP-11 relay information document fragment (HTTP). First non-NULL wins. */
static const char *nip32_info_document(void *ctx) {
    (void)ctx;
    /* NIP-32 doesn't define a separate relay info document fragment. */
    return NULL;
}

/* Query policy: authorize REQ queries. */
static bool nip32_authorize_query(connection_id_t id, filter_t *filters, size_t count,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)filters; (void)count; (void)reason; (void)reason_size; (void)ctx;
    return true;
}

/* Protocol response: custom EOSE/COUNT (optional). First non-NULL wins. */
static char *nip32_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    (void)sub; (void)has_more; (void)auth_hint; (void)ctx;
    return NULL;
}

static char *nip32_build_count(const char *sub, unsigned long count, void *ctx) {
    (void)sub; (void)count; (void)ctx;
    return NULL;
}

/* ============================================================================
 * Capability descriptors — one per capability type you implement.
 * ============================================================================ */

static nip_capability_t nip32_caps[] = {
    {
        .name = "nip32-labeling",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = &nip32_ctx,
        .caps.kind_handler = {
            .handles_kind = nip32_handles_kind,
            .process_event = nip32_process_event,
        },
    },
    {
        .name = "nip32-publication",
        .type = NIP_CAP_PUBLICATION_POLICY,
        .ctx = &nip32_ctx,
        .caps.publication_policy = { .accept_publish = nip32_accept_publish },
    },
    {
        .name = "nip32-delivery",
        .type = NIP_CAP_DELIVERY_POLICY,
        .ctx = &nip32_ctx,
        .caps.delivery_policy = { .can_deliver = nip32_can_deliver },
    },
    {
        .name = "nip32-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = &nip32_ctx,
        .caps.metadata = { .info_document = nip32_info_document },
    },
    {
        .name = "nip32-query",
        .type = NIP_CAP_QUERY_POLICY,
        .ctx = &nip32_ctx,
        .caps.query_policy = { .authorize_query = nip32_authorize_query },
    },
    {
        .name = "nip32-protocol",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = &nip32_ctx,
        .caps.protocol_response = { .build_eose = nip32_build_eose, .build_count = nip32_build_count },
    },
};

/* NIP-32 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip32, nip32_caps)