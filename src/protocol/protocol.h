#ifndef PROTOCOL_H_
#define PROTOCOL_H_

#include <stdbool.h>
#include <stddef.h>
#include "relay/config.h"
#include "nostrogotho.h"
#include "json_util.h"

/* ============================================================================
 * PROTOCOL.H - Nostr Protocol Parsing and Serialization
 * 
 * Separates wire JSON from internal protocol objects.
 * Provides strict boundary between transport and protocol logic.
 * 
 * OWNERSHIP MODEL:
 * - protocol_message_t owns all heap allocations in its payload
 * - protocol_parse_client_message() transfers ownership to caller
 * - protocol_message_free() is the SOLE destructor for successful messages
 * - It also frees rejected_subscription_id on failed REQ/COUNT parses
 * - On REQ success, subscription_manager takes ownership of filters (caller must NULL them)
 * - On COUNT/failed REQ, protocol_message retains ownership of filters
 * ============================================================================ */

typedef enum {
    PROTOCOL_CMD_UNKNOWN = 0,
    PROTOCOL_CMD_EVENT,
    PROTOCOL_CMD_REQ,
    PROTOCOL_CMD_CLOSE,
    PROTOCOL_CMD_AUTH,
    PROTOCOL_CMD_COUNT,
    PROTOCOL_CMD_WAIT_FOR_SEQ
} protocol_command_t;

typedef struct {
    protocol_command_t command;
    /* Set when the frame was an EVENT the relay refused: the event id, but
     * only when the payload carried a well-formed one. NIP-01 requires an OK
     * for every EVENT, so the relay answers ["OK", id, false, ...] instead of
     * leaving the publisher waiting for an OK that never comes. */
    char rejected_event_id[MAX_ID_SIZE + 1];
    bool has_rejected_event_id;
    /* A structurally recognized REQ/COUNT with unusable filters still has a
     * query id, so the caller can answer with CLOSED as required by NIP-01/45. */
    char *rejected_subscription_id;
    union {
        struct {
            event_t event;  /* OWNED by protocol_message_t */
        } event;
        struct {
            char *subscription_id;      /* OWNED by protocol_message_t */
            filter_t *filters;          /* OWNED by protocol_message_t (until REQ success transfer) */
            size_t filters_count;
        } req;
        struct {
            char *subscription_id;      /* OWNED by protocol_message_t */
        } close;
        struct {
            char *challenge;            /* OWNED by protocol_message_t */
            bool has_event;
            event_t event;              /* OWNED by protocol_message_t */
        } auth;
        struct {
            char *subscription_id;      /* OWNED by protocol_message_t */
            filter_t *filters;          /* OWNED by protocol_message_t (never transferred) */
            size_t filters_count;
        } count;
        struct {
            bool has_seq;               /* Explicit ["WAIT_FOR_SEQ", N] vs bare barrier */
            uint64_t seq;               /* Target persisted sequence (tip at arm time when bare) */
        } wait_for_seq;
    } payload;
} protocol_message_t;

/* Free a protocol message and all owned resources.
 * Also frees rejected_subscription_id on failed REQ/COUNT parses, where command
 * remains PROTOCOL_CMD_UNKNOWN. After call, msg is zeroed. */
void protocol_message_free(protocol_message_t *msg);

/* Reference ceiling for filters per REQ/COUNT: a chunked follow-list feed
 * needs ceil(N/255) filters, so 64 covers every realistic client. The limit
 * actually enforced is config limits.max_filters_per_subscription (16 by
 * default, configurable up to 1000) -- parser.c passes that value in, so an
 * operator may go above this number. */
#define PROTOCOL_MAX_FILTERS 64

/* Collect REQ/COUNT filters from parsed wire values (flat or single nested
 * array form). Invalid filters are skipped. Returns false when no usable
 * filter remains; caller owns *out via filter_release + free. */
bool protocol_collect_filters(json_value_t *values, size_t count,
                              filter_t **out, size_t *out_count,
                              size_t max_filters);

/* Serialize an OK response - caller owns returned string, must call protocol_free_string() */
char *protocol_serialize_ok(const char *event_id, bool accepted, const char *reason);

/* Serialize an EVENT response for a subscription - caller owns returned string */
char *protocol_serialize_event(const char *subscription_id, const event_t *event);

/* Serialize an EOSE response - caller owns returned string */
char *protocol_serialize_eose(const char *subscription_id, bool has_more, bool auth_hint);

/* Serialize a COUNT response - caller owns returned string */
char *protocol_serialize_count(const char *subscription_id, unsigned long count);

/* Serialize a CLOSED response - caller owns returned string */
char *protocol_serialize_closed(const char *subscription_id, const char *reason);

/* Serialize a NOTICE response - caller owns returned string */
char *protocol_serialize_notice(const char *message);

/* Serialize an AUTH response - caller owns returned string */
char *protocol_serialize_auth(const char *challenge);

/* Serialize a SEQ_SYNCED response (wait_for_seq barrier reached) -
 * caller owns returned string, must call protocol_free_string() */
char *protocol_serialize_seq_synced(uint64_t seq);

/* Free a serialized response string from protocol_serialize_*() */
void protocol_free_string(char *str);

/* Parse a client message with relay config limits (higher-level than protocol_parse_message)
 * OUT: protocol_message_t owns all allocated fields on success
 * CALLER: Must call protocol_message_free() exactly once on success */
bool protocol_parse_client_message(const char *data, size_t length,
                                   const relay_config_t *config,
                                   protocol_message_t *out,
                                   char *reject_reason, size_t reason_size);

#endif /* PROTOCOL_H_ */
