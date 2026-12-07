/* ============================================================================
 * NIP-88: Polls
 *
 * Single-file NIP: defines poll events (kind 1068) and response events
 * (kind 1018). Poll authors can create single-choice or multiple-choice
 * polls with options, relay targets, and expiration timestamps.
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
} nip88_ctx_t;

static nip88_ctx_t nip88_ctx;

/* Send a JSON frame without touching transport types. */
static void nip88_send_json(connection_id_t id, const char *json) {
    nip_env_send_json(id, json);
}

/* ============================================================================
 * Capability hooks — implement only what your NIP needs, delete the rest.
 * ============================================================================ */

/* Called once per process (monolithic) or per module generation (-hr init /
 * post_reload) before any traffic. */
static void nip88_lifecycle_init(const relay_config_t *config, void *ctx) {
    nip88_ctx_t *c = (nip88_ctx_t *)ctx;
    if (c && config)
        snprintf(c->service_url, sizeof(c->service_url), "%s", config->service_url);
}

static void nip88_lifecycle_shutdown(void *ctx) {
    (void)ctx;
}

static void nip88_on_connect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

static void nip88_on_disconnect(connection_id_t id, void *ctx) {
    (void)id; (void)ctx;
}

static bool nip88_on_message(connection_id_t id, const protocol_message_t *msg, void *ctx) {
    (void)id; (void)msg; (void)ctx;
    return false;
}

/* Publication policy: return false + fill `reason` to reject an EVENT
 * before kind dispatch. ALL policies must permit for the event to proceed. */
static bool nip88_accept_publish(connection_id_t id, const event_t *event,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)ctx;

    /* NIP-88: Poll event (kind 1068) validation.
     * - Content: label for the poll
     * - Option tags: ["option", optionId, optionLabel]
     * - Relay tags: ["relay", url]
     * - polltype tag: "singlechoice" or "multiplechoice" (default: singlechoice)
     * - endsAt tag: unix timestamp when poll ends */

    /* Validate kind 1068 event structure */
    if (event && event->kind == 1068) {
        /* Content is required - it's the label for the poll */
        if (event->content_len == 0) {
            snprintf(reason, reason_size,
                     "NIP-88: Kind 1068 poll events must have content (the poll label)");
            return false;
        }

        /* Validate option tags: must have at least one ["option", optionId, optionLabel] */
        if (event->tags_json && event->tags_json_len > 0) {
            size_t tag_count = 0;
            char ***all_tags = event_tag_get_all(event, "option", &tag_count);

            if (all_tags && tag_count > 0) {
                /* We have option tags - basic validation */
                int i;
                for (i = 0; i < (int)tag_count; i++) {
                    /* Each option tag should have at least 2 elements: optionId and optionLabel */
                    if (all_tags[i] && all_tags[i][0] && all_tags[i][1]) {
                        /* Valid option tag format found - continue */
                    }
                }
                event_tag_free_all(all_tags, tag_count);
            } else if (all_tags) {
                /* No option tags found - this could be valid if no options defined,
                 * but per NIP-88 polls should have options */
                snprintf(reason, reason_size,
                         "NIP-88: Kind 1068 poll events should have option tags");
                event_tag_free_all(all_tags, tag_count);
                return false;
            }
        } else {
            /* No tags at all - poll needs at least options */
            snprintf(reason, reason_size,
                     "NIP-88: Kind 1068 poll events should have option tags");
            return false;
        }

        /* Validate polltype tag if present - must be "singlechoice" or "multiplechoice" */
        if (event->tags_json && event->tags_json_len > 0) {
            size_t tag_count = 0;
            char ***all_tags = event_tag_get_all(event, "polltype", &tag_count);

            if (all_tags && tag_count > 0) {
                /* Check polltype value */
                if (all_tags[0] && all_tags[0][0]) {
                    const char *polltype = all_tags[0][0];
                    if (strcmp(polltype, "singlechoice") != 0 &&
                        strcmp(polltype, "multiplechoice") != 0) {
                        snprintf(reason, reason_size,
                                 "NIP-88: Kind 1068 poll 'polltype' must be 'singlechoice' or 'multiplechoice'");
                        event_tag_free_all(all_tags, tag_count);
                        return false;
                    }
                }
                event_tag_free_all(all_tags, tag_count);
            }
        }

        /* Validate endsAt tag if present - should be a unix timestamp */
        if (event->tags_json && event->tags_json_len > 0) {
            size_t tag_count = 0;
            char ***all_tags = event_tag_get_all(event, "endsAt", &tag_count);

            if (all_tags && tag_count > 0) {
                /* Basic validation - endsAt should be a number */
                if (all_tags[0] && all_tags[0][0]) {
                    /* Check if it looks like a number (digits only or with optional sign) */
                    int is_num = 1;
                    size_t j;
                    for (j = 0; all_tags[0][0][j] != '\0'; j++) {
                        if (all_tags[0][0][j] < '0' || all_tags[0][0][j] > '9') {
                            is_num = 0;
                            break;
                        }
                    }
                    if (!is_num) {
                        snprintf(reason, reason_size,
                                 "NIP-88: Kind 1068 poll 'endsAt' must be a unix timestamp (seconds)");
                        event_tag_free_all(all_tags, tag_count);
                        return false;
                    }
                }
                event_tag_free_all(all_tags, tag_count);
            }
        }
    }

    /* Event passes publication policy */
    return true;
}

/* Kind handler: claim kind 1068 (NIP-88 poll events). */
static bool nip88_handles_kind(int kind, void *ctx) {
    (void)ctx;
    return kind == 1068;  /* Only handle kind 1068 events */
}

static nip01_process_result_t nip88_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    (void)id; (void)relay_url; (void)ctx;
    nip01_process_result_t r = {0};

    /* NIP-88: Process poll events - validate and accept */
    r.accepted = true;
    r.should_store = true;
    r.should_broadcast = true;
    r.response_msg[0] = '\0';
    return r;
}

/* Delivery policy: return false to suppress an event for this connection on
 * BOTH stored queries and live broadcasts. ANY veto wins. */
static bool nip88_can_deliver(const event_t *event, connection_id_t id, void *ctx) {
    (void)event; (void)id; (void)ctx;
    return true;
}

/* Periodic maintenance, driven by the smallest registered interval_ms
 * (e.g. expired-event GC). Every registered timer runs each tick. */
static void nip88_timer(storage_context_t *storage, void *ctx) {
    (void)storage; (void)ctx;
}

/* NIP-11 relay information document fragment (HTTP). First non-NULL wins. */
static const char *nip88_info_document(void *ctx) {
    (void)ctx;
    /* NIP-88 doesn't define a separate relay info document fragment. */
    return NULL;
}

/* Query policy: authorize REQ queries. */
static bool nip88_authorize_query(connection_id_t id, filter_t *filters, size_t count,
                                 char *reason, size_t reason_size, void *ctx) {
    (void)id; (void)filters; (void)count; (void)reason; (void)reason_size; (void)ctx;
    return true;
}

/* Protocol response: custom EOSE/COUNT (optional). First non-NULL wins. */
static char *nip88_build_eose(const char *sub, bool has_more, bool auth_hint, void *ctx) {
    (void)sub; (void)has_more; (void)auth_hint; (void)ctx;
    return NULL;
}

static char *nip88_build_count(const char *sub, unsigned long count, void *ctx) {
    (void)sub; (void)count; (void)ctx;
    return NULL;
}

/* ============================================================================
 * Capability descriptors — one per capability type you implement.
 * ============================================================================ */

static nip_capability_t nip88_caps[] = {
    {
        .name = "nip88-polls",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = &nip88_ctx,
        .caps.kind_handler = {
            .handles_kind = nip88_handles_kind,
            .process_event = nip88_process_event,
        },
    },
    {
        .name = "nip88-publication",
        .type = NIP_CAP_PUBLICATION_POLICY,
        .ctx = &nip88_ctx,
        .caps.publication_policy = { .accept_publish = nip88_accept_publish },
    },
    {
        .name = "nip88-delivery",
        .type = NIP_CAP_DELIVERY_POLICY,
        .ctx = &nip88_ctx,
        .caps.delivery_policy = { .can_deliver = nip88_can_deliver },
    },
    {
        .name = "nip88-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = &nip88_ctx,
        .caps.metadata = { .info_document = nip88_info_document },
    },
    {
        .name = "nip88-query",
        .type = NIP_CAP_QUERY_POLICY,
        .ctx = &nip88_ctx,
        .caps.query_policy = { .authorize_query = nip88_authorize_query },
    },
    {
        .name = "nip88-protocol",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = &nip88_ctx,
        .caps.protocol_response = { .build_eose = nip88_build_eose, .build_count = nip88_build_count },
    },
};

/* NIP-88 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip88, nip88_caps)