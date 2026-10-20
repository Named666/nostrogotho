/* ============================================================================
 * NIP-38: User Statuses
 *
 * Single-file NIP: users can publish status events (kind 30315) with
 * a `d` tag for status type, optional `r`, `p`, `e`, `a` tags, and
 * optional `expiration` tag. Content can include emoji or NIP-30 emoji.
 * Empty content clears the status.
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
} nip38_ctx_t;

static nip38_ctx_t nip38_ctx;

/* Send a JSON frame without touching transport types. */
static void nip38_send_json(connection_id_t id, const char *json) {
    nip_env_send_json(id, json);
}

/* ============================================================================
 * Capability hooks — implement only what your NIP needs, delete the rest.
 * ============================================================================ */

/* Called once per process (monolithic) or per module generation (-hr init /
 * post_reload) before any traffic. */
static void nip38_lifecycle_init(const relay_config_t *config, void *ctx) {
    nip38_ctx_t *c = (nip38_ctx_t *)ctx;
    if (c && config)
        snprintf(c->service_url, sizeof(c->service_url), "%s", config->service_url);
}

static void nip38_lifecycle_shutdown(void *ctx) {
    (void)ctx;
}

 /* Connection open/close. */
static void nip38_on_connect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

static void nip38_on_disconnect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

 /* Intercept a parsed protocol message. Return true ONLY if this NIP fully
  * consumed it (custom verb, AUTH response). Otherwise return false and the
  * relay runs default REQ/COUNT/CLOSE/EVENT dispatch. */
static bool nip38_on_message(connection_id_t id, const protocol_message_t *msg, void *ctx) {
    (void)id; (void)msg; (void)ctx;
    return false;
}

/* Publication policy: return false + fill `reason` to reject an EVENT
 * before kind dispatch. ALL policies must permit for the event to proceed. */
static bool nip38_accept_publish(connection_id_t id, const event_t *event,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)ctx;

    /* NIP-38: User status events (kind 30315) validation.
     * - Must have a `d` tag for status type
     * - Content can be empty (to clear status), emoji, or text
     * - Optional `expiration` tag for expiry
     * - Optional `r`, `p`, `e`, `a` tags for links */

    /* Check for `d` tag (status type) - required for kind 30315 */
    if (event && event->tags_json && event->tags_json_len > 0) {
        size_t tag_count = 0;
        char ***all_tags = event_tag_get_all(event, "d", &tag_count);

        if (event->kind == 30315) {
            if (!all_tags || tag_count == 0) {
                snprintf(reason, reason_size,
                         "NIP-38: Kind 30315 events must have a `d` (status type) tag");
                if (all_tags) {
                    event_tag_free_all(all_tags, tag_count);
                }
                return false;
            }
            if (all_tags) {
                event_tag_free_all(all_tags, tag_count);
            }
        } else {
            /* For non-30315 events with `d` tags, that's OK per NIP-38 self-reporting */
            if (all_tags) {
                event_tag_free_all(all_tags, tag_count);
            }
        }
    }

    /* Validate event kind 30315 structure */
    if (event && event->kind == 30315) {
        /* Content validation: empty content clears status, otherwise emoji or text is OK */
        if (event->content_len > 0) {
            /* Content exists - could be emoji (starting with :) or regular text */
            /* NIP-38 allows emoji or text content */
        }
        /* Empty content is valid - clears the status */
    }

    /* Event passes publication policy */
    return true;
}

/* Kind handler: claim kind 30315 (NIP-32 user status events). */
static bool nip38_handles_kind(int kind, void *ctx) {
    (void)ctx;
    return kind == 30315;  /* Only handle kind 30315 events */
}

static nip01_process_result_t nip38_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    (void)id; (void)relay_url; (void)ctx;
    nip01_process_result_t r = {0};

    /* NIP-38: Process user status events - validate and accept */
    r.accepted = true;
    r.should_store = true;
    r.should_broadcast = true;
    r.response_msg[0] = '\0';
    return r;
}

/* Delivery policy: return false to suppress an event for this connection on
 * BOTH stored queries and live broadcasts. ANY veto wins. */
static bool nip38_can_deliver(const event_t *event, connection_id_t id, void *ctx) {
    (void)event; (void)id; (void)ctx;
    return true;
}

/* Periodic maintenance, driven by the smallest registered interval_ms
 * (e.g. expired-event GC). Every registered timer runs each tick. */
static void nip38_timer(storage_context_t *storage, void *ctx) {
    (void)storage; (void)ctx;
}

/* NIP-11 relay information document fragment (HTTP). First non-NULL wins. */
static const char *nip38_info_document(void *ctx) {
    (void)ctx;
    /* NIP-38 doesn't define a separate relay info document fragment. */
    return NULL;
}

/* Query policy: authorize REQ queries. */
static bool nip38_authorize_query(connection_id_t id, filter_t *filters, size_t count,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)filters; (void)count; (void)reason; (void)reason_size; (void)ctx;
    return true;
}

/* Protocol response: custom EOSE/COUNT (optional). First non-NULL wins. */
static char *nip38_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    (void)sub; (void)has_more; (void)auth_hint; (void)ctx;
    return NULL;
}

static char *nip38_build_count(const char *sub, unsigned long count, void *ctx) {
    (void)sub; (void)count; (void)ctx;
    return NULL;
}

/* ============================================================================
 * Capability descriptors — one per capability type you implement.
 * ============================================================================ */

static nip_capability_t nip38_caps[] = {
    {
        .name = "nip38-status",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = &nip38_ctx,
        .caps.kind_handler = {
            .handles_kind = nip38_handles_kind,
            .process_event = nip38_process_event,
        },
    },
    {
        .name = "nip38-publication",
        .type = NIP_CAP_PUBLICATION_POLICY,
        .ctx = &nip38_ctx,
        .caps.publication_policy = { .accept_publish = nip38_accept_publish },
    },
    {
        .name = "nip38-delivery",
        .type = NIP_CAP_DELIVERY_POLICY,
        .ctx = &nip38_ctx,
        .caps.delivery_policy = { .can_deliver = nip38_can_deliver },
    },
    {
        .name = "nip38-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = &nip38_ctx,
        .caps.metadata = { .info_document = nip38_info_document },
    },
    {
        .name = "nip38-query",
        .type = NIP_CAP_QUERY_POLICY,
        .ctx = &nip38_ctx,
        .caps.query_policy = { .authorize_query = nip38_authorize_query },
    },
    {
        .name = "nip38-protocol",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = &nip38_ctx,
        .caps.protocol_response = { .build_eose = nip38_build_eose, .build_count = nip38_build_count },
    },
};

/* NIP-38 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip38, nip38_caps)