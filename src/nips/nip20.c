/* ============================================================================
 * NIP-20: Command Results
 *
 * Single-file NIP: command results + error/warning/notice codes + capability + self-registration.
 * Compiling this file enables the NIP; deleting it removes it.
 * Note: protocol_serialize_ok already supports error/warning/notice,
 * this file merely registers the NIP number in the supported_nips list.
 * ============================================================================ */

#include "nip_capability.h"

/* Single capability table. Hooks ignore ctx, so .ctx is NULL (no
 * allocation, nothing to leak across reloads). */
static nip_capability_t nip20_caps[] = {
    {
        .name = "nip20-command-results",
        .type = NIP_CAP_PROTOCOL_RESPONSE,
        .ctx = NULL,
        .caps.protocol_response = {
            .build_eose = NULL,
            .build_count = NULL,
            .needs_auth_hint = NULL,
            .send_auth_challenge = NULL,
        },
        .next = NULL,
    },
};

/* NIP-20 provider registration (via NIP_REGISTER macro) */
NIP_REGISTER(nip20, nip20_caps)
