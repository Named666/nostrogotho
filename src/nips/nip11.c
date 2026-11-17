/* ============================================================================
 * NIP-11: Relay Information Document
 *
 * Single-file NIP: document rendering + lifecycle/metadata capabilities +
 * self-registration. Compiling this file enables the NIP; deleting it
 * removes it. No header, no registration list, no build edits.
 *
 * The supported_nips list is derived from the NIPs actually registered in
 * the capability registry (auto-generated). The limitation block comes from
 * the real runtime constants passed in via lifecycle init. Keeping protocol
 * claims next to their implementation prevents the document from drifting
 * out of sync with the code.
 * ============================================================================ */

#include "nip_capability.h"
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

static char information_document[4096];

/* Registry pointer captured at lifecycle init (module generation).
 * Used by metadata capability to generate dynamic supported_nips list. */
static nip_registry_t *nip11_registry = NULL;

/* NIP-11 wire-key names for the limitation block; filled from the canonical
 * relay_config_t in lifecycle init (no legacy config aliases). */
static struct {
    int max_message_length;
    int max_subscriptions;
    int max_filters;
    int max_subid_length;
    int max_event_tags;
    int max_content_length;
    int min_pow_difficulty;
    int max_limit;
    long long created_at_lower_limit;
    long long created_at_upper_limit;
    bool auth_required;
} nip11_config;

static const char *nip11_information_document(void) {
    size_t offset = 0;
    size_t capacity = sizeof(information_document);
    int written;

    /* Get dynamic supported NIPs from registry */
    size_t supported_nips_count = 0;
    int *supported_nips = NULL;
    if (nip11_registry) {
        supported_nips = nip_registry_get_supported_nips(nip11_registry, &supported_nips_count);
    }

    written = snprintf(information_document, capacity,
                       "{\"name\":\"nostrogotho\",\"supported_nips\":[");
    if (written < 0 || (size_t) written >= capacity) return "{}";
    offset = (size_t) written;

    for (size_t i = 0; i < supported_nips_count; i++) {
        written = snprintf(information_document + offset, capacity - offset,
                           "%s%d", i ? "," : "", supported_nips[i]);
        if (written < 0 || offset + (size_t) written >= capacity) {
            free(supported_nips);
            return "{}";
        }
        offset += (size_t) written;
    }

    free(supported_nips);

    written = snprintf(information_document + offset, capacity - offset,
                       "],\"limitation\":{");
    if (written < 0 || offset + (size_t) written >= capacity) return "{}";
    offset += (size_t) written;

    bool first = true;
    struct { const char *key; int value; bool enabled; } int_fields[] = {
        {"max_message_length", nip11_config.max_message_length, nip11_config.max_message_length > 0},
        {"max_subscriptions", nip11_config.max_subscriptions, nip11_config.max_subscriptions > 0},
        {"max_subid_length", nip11_config.max_subid_length, nip11_config.max_subid_length > 0},
        {"max_event_tags", nip11_config.max_event_tags, nip11_config.max_event_tags > 0},
        {"max_content_length", nip11_config.max_content_length, nip11_config.max_content_length > 0},
        {"min_pow_difficulty", nip11_config.min_pow_difficulty, nip11_config.min_pow_difficulty > 0},
        {"max_limit", nip11_config.max_limit, nip11_config.max_limit > 0},
    };
    for (size_t i = 0; i < sizeof(int_fields) / sizeof(int_fields[0]); i++) {
        if (!int_fields[i].enabled) continue;
        written = snprintf(information_document + offset, capacity - offset,
                           "%s\"%s\":%d", first ? "" : ",", int_fields[i].key,
                           int_fields[i].value);
        if (written < 0 || offset + (size_t) written >= capacity) return "{}";
        offset += (size_t) written;
        first = false;
    }
    if (nip11_config.created_at_lower_limit > 0) {
        written = snprintf(information_document + offset, capacity - offset,
                           "%s\"created_at_lower_limit\":%lld", first ? "" : ",",
                           nip11_config.created_at_lower_limit);
        if (written < 0 || offset + (size_t) written >= capacity) return "{}";
        offset += (size_t) written;
        first = false;
    }
    if (nip11_config.created_at_upper_limit > 0) {
        written = snprintf(information_document + offset, capacity - offset,
                           "%s\"created_at_upper_limit\":%lld", first ? "" : ",",
                           nip11_config.created_at_upper_limit);
        if (written < 0 || offset + (size_t) written >= capacity) return "{}";
        offset += (size_t) written;
        first = false;
    }
    /* Report the configured general write-auth policy. */
    written = snprintf(information_document + offset, capacity - offset,
                       "%s\"auth_required\":%s,\"restricted_writes\":%s}",
                       first ? "" : ",",
                       nip11_config.auth_required ? "true" : "false",
                       nip11_config.auth_required ? "true" : "false");
    if (written < 0 || offset + (size_t) written >= capacity) return "{}";
    offset += (size_t) written;

    if (offset + 2 <= capacity) {
        information_document[offset++] = '}';
        information_document[offset] = '\0';
    }
    return information_document;
}

/* ============================================================================
 * Capabilities: lifecycle captures runtime limits + registry; metadata serves.
 * ============================================================================ */

static void nip11_lifecycle_init(const relay_config_t *config, void *ctx) {
    (void)ctx;
    /* Capture registry pointer from context (passed by host during registration) */
    if (ctx) {
        nip11_registry = (nip_registry_t *)ctx;
    }
    if (!config) return;
    nip11_config.max_message_length = config->max_ws_message_length;
    nip11_config.max_subscriptions = config->max_subscriptions_per_connection;
    nip11_config.max_filters = config->max_filters_per_subscription;
    nip11_config.max_subid_length = config->max_subscription_id_length;
    nip11_config.max_event_tags = config->max_event_tags;
    nip11_config.max_content_length = config->max_event_content_length;
    nip11_config.min_pow_difficulty = config->min_pow_difficulty;
    nip11_config.max_limit = config->max_query_limit;
    nip11_config.created_at_lower_limit = (long long)config->created_at_lower_limit;
    nip11_config.created_at_upper_limit = (long long)config->created_at_upper_limit;
    nip11_config.auth_required = config->nip42_enabled;
}

static void nip11_lifecycle_shutdown(void *ctx) {
    (void)ctx;
    nip11_registry = NULL;
}

static const char *nip11_metadata_info_document(void *ctx) {
    (void)ctx;
    return nip11_information_document();
}

static nip_capability_t nip11_caps[] = {
    {
        .name = "nip11-lifecycle",
        .type = NIP_CAP_LIFECYCLE,
        .ctx = NULL,  /* ctx will be set by host during nip_registry_register_providers */
        .caps.lifecycle = { .init = nip11_lifecycle_init,
                            .shutdown = nip11_lifecycle_shutdown },
        .next = NULL,
    },
    {
        .name = "nip11-metadata",
        .type = NIP_CAP_METADATA,
        .ctx = NULL,
        .caps.metadata = { .info_document = nip11_metadata_info_document },
        .next = NULL,
    },
};

/* ============================================================================
 * Registration (using macro to eliminate boilerplate)
 * ============================================================================ */

NIP_REGISTER(nip11, nip11_caps)