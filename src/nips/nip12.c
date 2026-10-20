/* ============================================================================
 * NIP-12: Hashtags
 *
 * Single-file NIP: hashtag support + capability + self-registration.
 * Compiling this file enables the NIP; deleting it removes it.
 * Note: hashtag indexing already works via event_tag_get_all("t"),
 * this file merely registers the NIP number in the supported_nips list.
 * ============================================================================ */

#include "nip_capability.h"

/* Single capability table. Hooks ignore ctx, so .ctx is NULL (no
 * allocation, nothing to leak across reloads). */
static nip_capability_t nip12_caps[] = {
    {
        .name = "nip12-hashtags",
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = NULL,
        .caps.kind_handler = {
            .handles_kind = NULL,
            .process_event = NULL,
        },
        .next = NULL,
    },
};

/* NIP-12 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip12, nip12_caps)
