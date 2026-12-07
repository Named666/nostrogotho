#include "protocol/parser.h"
#include "protocol/protocol.h"
#include "json_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool protocol_parse_client_message(const char *data, size_t length,
                                   const relay_config_t *config,
                                   protocol_message_t *out,
                                   char *reject_reason, size_t reason_size) {
    if (!data || !out || !config) return false;

    /* Zero the envelope up front: callers read has_rejected_event_id even on
     * the failure paths below, and those return before the frame is parsed. */
    memset(out, 0, sizeof(*out));

    if (length > (size_t)config->max_ws_message_length) {
        if (reject_reason && reason_size) {
            snprintf(reject_reason, reason_size, "error: message too large");
        }
        return false;
    }

    json_value_t values[MAX_JSON_ARRAY_ELEMENTS] = {{0}};
    char *payload = malloc(length + 1);
    if (!payload) return false;
    memcpy(payload, data, length);
    payload[length] = '\0';

    size_t count = json_array_parse(payload, values, MAX_JSON_ARRAY_ELEMENTS);
    const char *method = json_array_get_string(values, count, 0);

    bool result = false;
    if (!method || count < 1) {
        if (reject_reason && reason_size) {
            snprintf(reject_reason, reason_size, "error: invalid request");
        }
        goto cleanup;
    }

    if (strcmp(method, "REQ") == 0) {
        const char *sub = json_array_get_string(values, count, 1);
        filter_t *filters = NULL;
        size_t filter_count = 0;

        if (!sub || strlen(sub) > (size_t)config->max_subscription_id_length || count < 3) {
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "error: invalid filter");
            }
            goto cleanup;
        }
        if (!protocol_collect_filters(values, count, &filters, &filter_count,
                                      (size_t)config->max_filters_per_subscription)) {
            out->rejected_subscription_id = strdup(sub);
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "error: invalid filter");
            }
            goto cleanup;
        }

        out->command = PROTOCOL_CMD_REQ;
        out->payload.req.subscription_id = strdup(sub);
        out->payload.req.filters = filters;
        out->payload.req.filters_count = filter_count;
        result = true;

    } else if (strcmp(method, "COUNT") == 0) {
        const char *sub = json_array_get_string(values, count, 1);
        filter_t *filters = NULL;
        size_t filter_count = 0;

        if (!sub || strlen(sub) > (size_t)config->max_subscription_id_length || count < 3) {
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "error: invalid filter");
            }
            goto cleanup;
        }
        if (!protocol_collect_filters(values, count, &filters, &filter_count,
                                      (size_t)config->max_filters_per_subscription)) {
            out->rejected_subscription_id = strdup(sub);
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "error: invalid filter");
            }
            goto cleanup;
        }

        out->command = PROTOCOL_CMD_COUNT;
        out->payload.count.subscription_id = strdup(sub);
        out->payload.count.filters = filters;
        out->payload.count.filters_count = filter_count;
        result = true;

    } else if (strcmp(method, "CLOSE") == 0) {
        const char *sub = json_array_get_string(values, count, 1);
        if (!sub) {
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "error: invalid close");
            }
            goto cleanup;
        }
        out->command = PROTOCOL_CMD_CLOSE;
        out->payload.close.subscription_id = strdup(sub);
        result = true;

    } else if (strcmp(method, "EVENT") == 0) {
        event_t event;
        char parse_reason[128] = {0};
        if (count != 2 || values[1].type != JSON_TYPE_OBJECT ||
            !json_parse_event(values[1].value.string_val, &event,
                              parse_reason, sizeof(parse_reason))) {
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "%s",
                         parse_reason[0] ? parse_reason : "error: invalid event");
            }
            /* The event is refused, but the publisher is still owed an OK.
             * Remember the id (when the payload carried a well-formed one)
             * so the caller can reject with ["OK", id, false, ...]. */
            if (count == 2 && values[1].type == JSON_TYPE_OBJECT) {
                out->has_rejected_event_id =
                    json_extract_event_id(values[1].value.string_val,
                                          out->rejected_event_id,
                                          sizeof(out->rejected_event_id));
            }
            goto cleanup;
        }
        out->command = PROTOCOL_CMD_EVENT;
        out->payload.event.event = event;
        result = true;

    } else if (strcmp(method, "WAIT_FOR_SEQ") == 0) {
        /* Test barrier: ["WAIT_FOR_SEQ"] syncs to the current tip,
         * ["WAIT_FOR_SEQ", N] waits for persisted_seq >= N. */
        if (count == 1) {
            out->command = PROTOCOL_CMD_WAIT_FOR_SEQ;
            out->payload.wait_for_seq.has_seq = false;
            out->payload.wait_for_seq.seq = 0;
            result = true;
        } else if (count == 2 && values[1].type == JSON_TYPE_NUMBER) {
            long long n = 0;
            if (!json_array_get_number(values, count, 1, &n) || n < 0) {
                if (reject_reason && reason_size) {
                    snprintf(reject_reason, reason_size, "error: invalid wait_for_seq");
                }
                goto cleanup;
            }
            out->command = PROTOCOL_CMD_WAIT_FOR_SEQ;
            out->payload.wait_for_seq.has_seq = true;
            out->payload.wait_for_seq.seq = (uint64_t)n;
            result = true;
        } else {
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "error: invalid wait_for_seq");
            }
            goto cleanup;
        }
    } else if (strcmp(method, "AUTH") == 0) {        if (count != 2) {
            if (reject_reason && reason_size) {
                snprintf(reject_reason, reason_size, "error: invalid auth");
            }
            goto cleanup;
        }
        if (values[1].type == JSON_TYPE_OBJECT) {
            char parse_reason[128] = {0};
            if (!json_parse_event(values[1].value.string_val, &out->payload.auth.event,
                                  parse_reason, sizeof(parse_reason))) {
                if (reject_reason && reason_size) {
                    snprintf(reject_reason, reason_size, "%s",
                             parse_reason[0] ? parse_reason : "error: invalid auth event");
                }
                /* NIP-42 answers an AUTH with an OK; a refused AUTH event
                 * still gets one, as long as its id can be trusted. */
                out->has_rejected_event_id =
                    json_extract_event_id(values[1].value.string_val,
                                          out->rejected_event_id,
                                          sizeof(out->rejected_event_id));
                goto cleanup;
            }
            out->payload.auth.has_event = true;
        } else {
            const char *challenge = json_array_get_string(values, count, 1);
            if (!challenge) {
                if (reject_reason && reason_size) {
                    snprintf(reject_reason, reason_size, "error: invalid auth");
                }
                goto cleanup;
            }
            out->payload.auth.challenge = strdup(challenge);
        }
        out->command = PROTOCOL_CMD_AUTH;
        result = true;
    } else {
        if (reject_reason && reason_size) {
            snprintf(reject_reason, reason_size, "error: invalid request");
        }
    }

cleanup:
    json_array_free(values, count);
    free(payload);
    return result;
}

void protocol_free_message(protocol_message_t *msg) {
    if (!msg) return;

    free(msg->rejected_subscription_id);
    switch (msg->command) {
        case PROTOCOL_CMD_EVENT:
            event_release(&msg->payload.event.event);
            break;
        case PROTOCOL_CMD_REQ:
            free(msg->payload.req.subscription_id);
            for (size_t i = 0; i < msg->payload.req.filters_count; i++) {
                filter_release(&msg->payload.req.filters[i]);
            }
            free(msg->payload.req.filters);
            break;
        case PROTOCOL_CMD_CLOSE:
            free(msg->payload.close.subscription_id);
            break;
        case PROTOCOL_CMD_AUTH:
            free(msg->payload.auth.challenge);
            if (msg->payload.auth.has_event) {
                event_release(&msg->payload.auth.event);
            }
            break;
        case PROTOCOL_CMD_COUNT:
            free(msg->payload.count.subscription_id);
            for (size_t i = 0; i < msg->payload.count.filters_count; i++) {
                filter_release(&msg->payload.count.filters[i]);
            }
            free(msg->payload.count.filters);
            break;
        default:
            break;
    }
    memset(msg, 0, sizeof(*msg));
}