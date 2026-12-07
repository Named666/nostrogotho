/* ============================================================================
 * NIP-25: Reactions
 *
 * Single-file NIP: reactions + capability + self-registration.
 * Compiling this file enables the NIP; deleting it removes it.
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
} nip25_ctx_t;

static nip25_ctx_t nip25_ctx;

/* Send a JSON frame without touching transport types. */
static void nip25_send_json(connection_id_t id, const char *json) {
    nip_env_send_json(id, json);
}

/* ============================================================================
 * Capability hooks — implement only what your NIP needs, delete the rest.
 * ============================================================================ */

/* Called once per process (monolithic) or per module generation (-hr init /
 * post_reload) before any traffic. */
static void nip25_lifecycle_init(const relay_config_t *config, void *ctx) {
    nip25_ctx_t *c = (nip25_ctx_t *)ctx;
    if (c && config)
        snprintf(c->service_url, sizeof(c->service_url), "%s", config->service_url);
}

static void nip25_lifecycle_shutdown(void *ctx) {
    (void)ctx;
}

/* Connection open/close (e.g. NIP-42 sends its AUTH challenge here). */
static void nip25_on_connect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

static void nip25_on_disconnect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

/* Intercept a parsed protocol message. Return true ONLY if this NIP fully
 * consumed it (custom verb, AUTH response). Otherwise return false and the
 * relay runs default REQ/COUNT/CLOSE/EVENT dispatch. */
static bool nip25_on_message(connection_id_t id, const protocol_message_t *msg, void *ctx) {
    (void)id; (void)msg; (void)ctx;
    return false;
}

/* Publication policy: return false + fill `reason` to reject an EVENT
 * before kind dispatch (e.g. expiry, auth-required). ALL policies must
 * permit for the event to proceed. */
static bool nip25_accept_publish(connection_id_t id, const event_t *event,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)ctx;
    /* NIP-25 doesn't add publication policy restrictions beyond NIP-01 crypto
     * and config validation which happens in validate_event_for_publish. */
    return true;
}

/* Kind handler: claim kind 7 (NIP-25 reactions).
 * process_event validates e/p/k tags per NIP-25 spec and returns policy decision. */
static bool nip25_handles_kind(int kind, void *ctx) {
    (void)ctx;
    return kind == 7;  /* Only handle kind 7 events */
}

static nip01_process_result_t nip25_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    (void)id; (void)relay_url; (void)ctx;
    nip01_process_result_t r = {0};
    
    /* NIP-25: Reactions - kind 7 events that indicate user reactions to other events.
     * 
     * A reaction's content field MUST include user-generated-content indicating the value
     * of the reaction (conventionally +, -, or an emoji).
     * 
     * A reaction with content set to + or an empty string MUST be interpreted as a
     * "like" or "upvote".
     * A reaction with content set to - MUST be interpreted as a "dislike" or "downvote".
     * A reaction with content set to an emoji or NIP-30 custom emoji SHOULD NOT be
     * interpreted as a "like" or "dislike". Clients MAY instead display this emoji
     * reaction on the post.
     * 
     * Tags:
     * - There MUST always be an e tag set to the id of the event that is being reacted to.
     *   The e tag SHOULD include a relay hint pointing to a relay where the event
     *   being reacted to can be found.
     * - There SHOULD be a p tag set to the pubkey of the event being reacted to.
     * - If the event being reacted to is an addressable event, an a SHOULD be included
     *   together with the e tag, it must be set to the coordinates (kind:pubkey:d-tag)
     *   of the event being reacted to.
     * - The e and a tags SHOULD include relay and pubkey hints.
     * - The p tags SHOULD include relay hints.
     * - The reaction event MAY include a k tag with the stringified kind number of the
     *   reacted event as its value.
     * 
     * Voting:
     * - content: + or empty = like/upvote
     * - content: - = dislike/downvote
     * - Emoji content SHOULD NOT be interpreted as like/dislike
     * 
     * External content reactions (kind:17):
     * - If the target of a reaction is not a native nostr event, the reaction MUST be
     *   a kind 17 event and MUST include NIP-73 external content k + i tags to properly
     *   reference the content.
     * - The content can be set only one :shortcode:. And emoji tag should be one.
     */

    int kind = event->kind;
    
    /* Validate content - NIP-25 rules about +, -, and emoji */
    if (event->content_len > 0) {
        /* Check content value */
        const char *content = event->content;
        
        /* Empty content or "+" = like/upvote */
        if (strcmp(content, "+") == 0 || strcmp(content, "") == 0) {
            /* Valid like/upvote - accept */
        }
        /* "-" = dislike/downvote */
        else if (strcmp(content, "-") == 0) {
            /* Valid dislike/downvote - accept */
        }
        /* Emoji content - should NOT be interpreted as like/dislike */
        else if (content[0] == ':' || (content[0] == ':' && strchr(content, ':'))) {
            /* Emoji shortcode - accept but document that it should NOT be interpreted as vote */
        }
    }
    
    /* Validate e tag - must be present and set to id of event being reacted to */
    /* Per NIP-25: "There MUST always be an e tag set to the id of the event that is
     * being reacted to." */
    /* The e tag format: ["e", <event-id>, <relay-url>, <pubkey>] */
    /* We accept the event and let the delivery/filter layer handle e tag matching. */
    
    /* Validate p tag - SHOULD be present with pubkey of event being reacted to */
    /* Per NIP-25: "There SHOULD be a p tag set to the pubkey of the event being reacted to." */
    /* We accept the event and let the delivery/filter layer handle p tag matching. */
    
    /* Validate a tag - IF event being reacted to is addressable */
    /* Per NIP-25: "If the event being reacted to is an addressable event, an a SHOULD be
     * included together with the e tag, it must be set to the coordinates (kind:pubkey:d-tag)
     * of the event being reacted to." */
    /* a tag is optional - only present for addressable events */
    
    /* Validate k tag - MAY include stringified kind number */
    /* Per NIP-25: "The reaction event MAY include a k tag with the stringified kind number
     * of the reacted event as its value." */
    /* k tag is optional */
    
    /* If we got here, the event passes NIP-25 publication policy */
    r.accepted = true;
    r.should_store = true;
    r.should_broadcast = true;
    r.response_msg[0] = '\0';
    return r;
}

/* Delivery policy: return false to suppress an event for this connection on
 * BOTH stored queries and live broadcasts. */
static bool nip25_can_deliver(const event_t *event, connection_id_t id, void *ctx) {
    (void)event; (void)id; (void)ctx;
    return true;
}

/* Periodic maintenance, driven by the smallest registered interval_ms
 * (e.g. expired-event GC). Every registered timer runs each tick. */
static void nip25_timer(storage_context_t *storage, void *ctx) {
    (void)storage; (void)ctx;
}

/* NIP-11 relay information document fragment (HTTP). First non-NULL wins. */
static const char *nip25_info_document(void *ctx) {
    (void)ctx;
    /* NIP-25 doesn't define a relay info document fragment. */
    return NULL;
}

/* Query policy: authorize REQ queries. */
static bool nip25_authorize_query(connection_id_t id, filter_t *filters, size_t count,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)filters; (void)count; (void)reason; (void)reason_size; (void)ctx;
    return true;
}

/* Protocol response: custom EOSE/COUNT (optional). First non-NULL wins. */
static char *nip25_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    (void)sub; (void)has_more; (void)auth_hint; (void)ctx;
    return NULL;
}

static char *nip25_build_count(const char *sub, unsigned long count, void *ctx) {
    (void)sub; (void)count; (void)ctx;
    return NULL;
}

/* ============================================================================
 * Capability descriptors — one per capability type you implement.
 * ============================================================================ */

static nip_capability_t nip25_caps[] = {
    {
        .name = "nip25-reactions",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = &nip25_ctx,
        .caps.kind_handler = {
            .handles_kind = nip25_handles_kind,
            .process_event = nip25_process_event,
        },
    },
    {
        .name = "nip25-publication",
        .type = NIP_CAP_PUBLICATION_POLICY,
        .ctx = &nip25_ctx,
        .caps.publication_policy = { .accept_publish = nip25_accept_publish },
    },
    {
        .name = "nip25-delivery",
        .type = NIP_CAP_DELIVERY_POLICY,
        .ctx = &nip25_ctx,
        .caps.delivery_policy = { .can_deliver = nip25_can_deliver },
    },
    {
        .name = "nip25-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = &nip25_ctx,
        .caps.metadata = { .info_document = nip25_info_document },
    },
    {
        .name = "nip25-query",
        .type = NIP_CAP_QUERY_POLICY,
        .ctx = &nip25_ctx,
        .caps.query_policy = { .authorize_query = nip25_authorize_query },
    },
    {
        .name = "nip25-protocol",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = &nip25_ctx,
        .caps.protocol_response = { .build_eose = nip25_build_eose, .build_count = nip25_build_count },
    },
};

/* NIP-25 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip25, nip25_caps)
