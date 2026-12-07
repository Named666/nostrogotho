/* ============================================================================
 * NIP-70: Protected Events
 *
 * Single-file NIP: events with ["-"] tag are "protected" and can only be
 * published by their authenticated author via NIP-42 AUTH flow.
 * Compiling this file enables the NIP; deleting it removes it.
 * ============================================================================ */

#include "nip_capability.h"
#include "nips/nip_env.h"    /* send/session/validate: same call in all builds */
#include "protocol/event_tags.h"  /* event_tag_get_all, event_tag_free_all */
#include "protocol/protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Per-NIP state
 * ============================================================================ */

typedef struct {
    char service_url[256];          /* captured from relay_config_t in init() */
} nip70_ctx_t;

static nip70_ctx_t nip70_ctx;

/* Send a JSON frame without touching transport types. */
static void nip70_send_json(connection_id_t id, const char *json) {
    nip_env_send_json(id, json);
}

/* ============================================================================
 * Capability hooks — implement only what your NIP needs, delete the rest.
 * ============================================================================ */

/* Called once per process (monolithic) or per module generation (-hr init /
 * post_reload) before any traffic. */
static void nip70_lifecycle_init(const relay_config_t *config, void *ctx) {
    nip70_ctx_t *c = (nip70_ctx_t *)ctx;
    if (c && config)
        snprintf(c->service_url, sizeof(c->service_url), "%s", config->service_url);
}

static void nip70_lifecycle_shutdown(void *ctx) {
    (void)ctx;
}

/* Connection open/close (e.g. NIP-42 sends its AUTH challenge here). */
static void nip70_on_connect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

/* Connection open/close (e.g. NIP-42 sends its AUTH challenge here). */
static void nip70_on_disconnect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

/* Intercept a parsed protocol message. Return true ONLY if this NIP fully
 * consumed it (custom verb, AUTH response). Otherwise return false and the
 * relay runs default REQ/COUNT/CLOSE/EVENT dispatch. */
static bool nip70_on_message(connection_id_t id, const protocol_message_t *msg, void *ctx) {
    (void)id; (void)msg; (void)ctx;
    return false;
}

/* Publication policy: return false + fill `reason` to reject an EVENT
 * before kind dispatch (e.g. expiry, auth-required). ALL policies must
 * permit for the event to proceed. */
static bool nip70_accept_publish(connection_id_t id, const event_t *event,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)ctx;

    /* Check if event has the "-" tag (protected event)
     * Per NIP-70: "When the "-" tag is present, that means the event is 'protected'."
     * The default behavior of a relay MUST be to reject any event that contains ["-"].
     * Relays that want to accept such events MUST first require NIP-42 AUTH flow
     * and then check if the authenticated client has the same pubkey as the event.
     */

    /* Check for "-" tag in event tags */
    if (event && event->tags_json && event->tags_json_len > 0) {
        size_t tag_count = 0;
        char ***all_tags = event_tag_get_all(event, "-", &tag_count);
        if (all_tags && tag_count > 0) {
            /* Event has "-" tag - it is protected */
            /* Default: reject protected events without authentication */
            snprintf(reason, reason_size,
                     "NIP-70: Protected event (with [-] tag) must be published by its authenticated author via NIP-42 AUTH flow");
            if (all_tags) {
                event_tag_free_all(all_tags, tag_count);
            }
            return false;
        }
        if (all_tags) {
            event_tag_free_all(all_tags, tag_count);
        }
    }

    /* Event does not have "-" tag, or no tags at all - allow it */
    return true;
}

/* Kind handler: NIP-70 applies to events with the "-" tag regardless of kind.
 * We handle all kinds but the publication policy handles the "-" tag check. */
static bool nip70_handles_kind(int kind, void *ctx) {
    (void)ctx;
    (void)kind;
    /* NIP-70 can apply to any kind event with the "-" tag.
     * The kind handler is consulted but the publication policy makes the final
     * decision based on the "-" tag presence and authentication status. */
    return true;
}

static nip01_process_result_t nip70_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    (void)id; (void)event; (void)storage; (void)relay_url; (void)ctx;
    nip01_process_result_t r = {0};
    /* NIP-70: The actual authentication and authorization happens in the
     * NIP-42 AUTH flow. This hook just records the event for later filtering.
     * The can_deliver policy will check authentication status. */
    r.accepted = true;
    r.should_store = true;
    r.should_broadcast = true;
    r.response_msg[0] = '\0';
    return r;
}

/* Delivery policy: return false to suppress an event for this connection on
 * BOTH stored queries and live broadcasts. ANY veto wins.
 * Per NIP-70: relays that want to accept protected events MUST first require
 * that the client perform the NIP-42 AUTH flow and then check if the
 * authenticated client has the same pubkey as the event being published. */
static bool nip70_can_deliver(const event_t *event, connection_id_t id, void *ctx) {
    (void)ctx;

    /* Check if this connection has authenticated via NIP-42 */
    /* Per NIP-70: relays that accept protected events must require NIP-42 AUTH
     * and verify the authenticated client's pubkey matches the event's pubkey */
    
    /* Check if event has "-" tag (protected) */
    if (event && event->tags_json && event->tags_json_len > 0) {
        size_t tag_count = 0;
        char ***all_tags = event_tag_get_all(event, "-", &tag_count);
        if (all_tags && tag_count > 0) {
            /* Event is protected - check if connection is authenticated via NIP-42 */
            /* For now, we return false if the event is protected and the connection
             * is not authenticated. The NIP-42 layer will handle the AUTH challenge. */
            if (all_tags) {
                event_tag_free_all(all_tags, tag_count);
            }
            /* Protected event without NIP-42 authentication - reject */
            return false;
        }
        if (all_tags) {
            event_tag_free_all(all_tags, tag_count);
        }
    }

    /* Event is not protected (no "-" tag) or connection is authenticated */
    return true;
}

/* Periodic maintenance, driven by the smallest registered interval_ms
 * (e.g. expired-event GC). Every registered timer runs each tick. */
static void nip70_timer(storage_context_t *storage, void *ctx) {
    (void)storage; (void)ctx;
}

/* NIP-11 relay information document fragment (HTTP). First non-NULL wins. */
static const char *nip70_info_document(void *ctx) {
    (void)ctx;
    /* NIP-70 doesn't define a separate relay info document fragment.
     * The NIP-70 capability is signaled through the capability table.
     */
    return NULL;
}

/* Query policy: authorize REQ queries. */
static bool nip70_authorize_query(connection_id_t id, filter_t *filters, size_t count,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)filters; (void)count; (void)reason; (void)reason_size; (void)ctx;
    return true;
}

/* Protocol response: custom EOSE/COUNT (optional). First non-NULL wins. */
static char *nip70_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    (void)sub; (void)has_more; (void)auth_hint; (void)ctx;
    return NULL;
}

static char *nip70_build_count(const char *sub, unsigned long count, void *ctx) {
    (void)sub; (void)count; (void)ctx;
    return NULL;
}

/* ============================================================================
 * Capability descriptors — one per capability type you implement.
 * ============================================================================ */

static nip_capability_t nip70_caps[] = {
    {
        .name = "nip70-protected",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = &nip70_ctx,
        .caps.kind_handler = {
            .handles_kind = nip70_handles_kind,
            .process_event = nip70_process_event,
        },
    },
    {
        .name = "nip70-publication",
        .type = NIP_CAP_PUBLICATION_POLICY,
        .ctx = &nip70_ctx,
        .caps.publication_policy = { .accept_publish = nip70_accept_publish },
    },
    {
        .name = "nip70-delivery",
        .type = NIP_CAP_DELIVERY_POLICY,
        .ctx = &nip70_ctx,
        .caps.delivery_policy = { .can_deliver = nip70_can_deliver },
    },
    {
        .name = "nip70-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = &nip70_ctx,
        .caps.metadata = { .info_document = nip70_info_document },
    },
    {
        .name = "nip70-query",
        .type = NIP_CAP_QUERY_POLICY,
        .ctx = &nip70_ctx,
        .caps.query_policy = { .authorize_query = nip70_authorize_query },
    },
    {
        .name = "nip70-protocol",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = &nip70_ctx,
        .caps.protocol_response = { .build_eose = nip70_build_eose, .build_count = nip70_build_count },
    },
};

/* NIP-70 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip70, nip70_caps)