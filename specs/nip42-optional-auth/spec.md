# NIP-42 Optional Authentication

## Problem

The relay currently requires authentication for generic `EVENT` writes and some
queries, and sends NIP-42 challenges on connection capability and protected
query paths. There is no `nip42` configuration switch. Authentication state
also needs to remain an accurate representation of all authenticated pubkeys
for a connection: an outstanding challenge must not make an already
authenticated connection appear merely challenged, and failed pubkey insertion
must not be reported as successful authentication.

This change adds an opt-out for general authentication requirements while
preserving secure handling of NIP-70 protected events and private kind-4
messages. The existing stable-outstanding-challenge behavior is user-owned
work and must not regress.

## Scope

- Add a public `nip42.enabled` boolean configuration option.
- Make general authentication requirements and proactive challenges conditional
  on that option.
- Keep voluntary NIP-42 authentication usable and accurately tracked when
  general authentication is disabled.
- Keep protected-event and private-message checks fail-closed in either mode.
- Keep existing NIP-42 challenge reuse behavior.

## Non-scope

- Changing NIP-42 event validation, cryptography, challenge format, relay URL
  matching, or authentication protocol framing.
- Changing policies unrelated to NIP-42.
- Disabling NIP-70 protected-event policy or kind-4 privacy checks.
- Removing support for multiple authenticated pubkeys on one connection.
- Refactoring configuration parsing or connection-session storage.

## Public configuration contract

Configuration accepts the following nested object:

```json
{
  "nip42": {
    "enabled": false
  }
}
```

- `nip42.enabled` is a boolean. A non-boolean value is a configuration error.
- If `nip42` or `enabled` is absent, the effective value is `false`. This
  makes authentication optional by default for ordinary access.
- Authentication is optional by default and may be enabled for production by
  setting `nip42.enabled` to `true`.
- Explicit `true` enables the existing general authentication requirements
  and proactive challenges, preserving the previous behavior for deployments
  that opt in.
- Explicit `false` disables general authentication requirements and proactive
  challenges as defined below. It does not disable voluntary AUTH processing
  or authentication required by protected/private-data policies.
- Unknown-key reporting must recognize `nip42.enabled`.
- `service_url` is optional in either mode. When configured, AUTH relay tags are
  checked against it; when absent, the relay still requires a non-empty relay
  tag but does not compare its URL value.

## Public protocol and state contract

### Enabled mode (`nip42.enabled: true`)

- Existing behavior requiring authentication for generic `EVENT` writes and
  ordinary `REQ`/`COUNT` access remains unchanged.
- Existing proactive connection challenge behavior remains unchanged.
- An operation rejected because it requires authentication may send AUTH using
  the connection's existing outstanding challenge. If none exists, create one.
- Re-requesting AUTH while a challenge remains outstanding reuses that exact
  challenge. Do not replace it merely because another protected operation
  requests authentication.
- Whenever a NIP-70 protected write/delivery or kind-4 DM operation is denied
  or withheld because required participant authentication is absent, the relay
  MUST send AUTH. It MUST reuse the connection's outstanding challenge if one
  exists; otherwise it MUST create a challenge. This is required even if a
  different existing auth-gated operation's challenge behavior is unchanged.

### Disabled mode (default)

- Do not proactively send AUTH on connection open.
- Generic event publication and ordinary (non-kind-4, non-protected) `REQ` and
  `COUNT` access do not require authentication and do not send an AUTH
  challenge solely to request general authentication.
- Clients may still send AUTH voluntarily. A valid AUTH is processed and its
  pubkey is recorded just as in enabled mode.
- NIP-70 protected-event write/delivery policy and kind-4 DM privacy policy
  remain enforced. When those policies require an authenticated participant,
  reject or withhold the protected data unless authentication succeeds; an
  AUTH MUST be sent whenever missing authentication is the reason for
  rejection or withholding, reusing the connection's outstanding challenge if
  one exists or creating one if none exists. Disabling general authentication
  must never broaden protected/private data access.
- If an operation is both ordinary and protected, protected policy takes
  precedence.

This specification adopts the narrow meaning of “authentication disabled”:
general access is open, but policy-specific authentication and voluntary AUTH
remain available. If the intended product meaning is to disable every AUTH
challenge, including those needed by protected/private-data policies, that
would conflict with the fail-closed privacy invariant and must be resolved
before implementation rather than silently weakening those checks.

### Authentication tracking

- A connection is `AUTHENTICATED` if and only if it has at least one
  successfully authenticated pubkey.
- A connection with no authenticated pubkeys is `CHALLENGED` only while it has
  an outstanding challenge; otherwise it is `NONE`.
- Creating or retaining an outstanding challenge must not demote a connection
  with authenticated pubkeys from `AUTHENTICATED`.
- Each valid AUTH adds its pubkey at most once. Multiple distinct pubkeys may
  be authenticated on one connection; the count and indexed accessors expose
  the actual unique set.
- Invalid AUTH, duplicate AUTH, or failed allocation must not create a
  phantom pubkey, increment the count, or claim authentication success.
- Connection teardown clears all per-connection authenticated pubkeys and
  challenge state.

## Acceptance criteria

Each criterion is independently testable. The names below are proposed future
test names and map directly to the behavior they verify.

| ID | Given / When / Then acceptance criterion | Future test |
|---|---|---|
| C1 | **Given** a legacy config with no `nip42` object, **when** it loads, **then** general authentication is disabled by default and ordinary access is open, while protected/private-data policy checks remain enforced. | `test_config_nip42_disabled_by_default` |
| C2 | **Given** `nip42.enabled: true`, **when** config loads and the relay handles clients, **then** existing general authentication requirements and proactive challenges are enabled. | `test_config_nip42_explicit_true` |
| C3 | **Given** `nip42.enabled: false`, **when** config loads, **then** the effective behavior is disabled without a parse/validation error. | `test_config_nip42_explicit_false` |
| C4 | **Given** `nip42.enabled` with a string, number, null, or other non-boolean value, **when** config loads, **then** loading fails with an error identifying the field. | `test_config_nip42_enabled_rejects_non_boolean` |
| C5 | **Given** either NIP-42 mode and a config without `service_url`, **when** it loads and validates, **then** it is accepted; **given** a URL is configured, **then** it remains available for AUTH relay-tag validation and NIP-62 matching. | `test_config_nip42_modes_do_not_require_service_url` |
| C6 | **Given** an enabled relay and a new connection, **when** it opens, **then** it receives the existing proactive AUTH challenge. | `test_nip42_enabled_sends_challenge_on_connect` |
| C7 | **Given** a disabled relay and a new connection, **when** it opens, **then** no AUTH frame is sent proactively. | `test_nip42_disabled_sends_no_challenge_on_connect` |
| C8 | **Given** a disabled relay and a client that has not authenticated, **when** it publishes a valid ordinary event and performs ordinary non-DM `REQ` and `COUNT`, **then** each operation proceeds without an AUTH challenge or auth-required rejection. | `test_nip42_disabled_allows_ordinary_publish_req_count` |
| C9 | **Given** an enabled relay and an unauthenticated client, **when** it attempts a generally auth-gated operation, **then** existing rejection and challenge behavior remains unchanged. | `test_nip42_enabled_preserves_general_auth_gating` |
| C10 | **Given** a disabled relay and an unauthenticated client, **when** it attempts a NIP-70 protected write or protected-event delivery and missing authentication is the reason for rejection or withholding, **then** the relevant policy denies access, sends AUTH using the outstanding challenge or creates one if none exists, and grants access only after required authentication succeeds. | `test_nip42_disabled_keeps_nip70_protected_policy_fail_closed` |
| C11 | **Given** a disabled relay and an unauthenticated client, **when** it requests kind-4 private messages and missing participant authentication is the reason access is denied, **then** private-message access is not granted, and AUTH is sent using the outstanding challenge or a newly created one. | `test_nip42_disabled_keeps_kind4_dm_gating` |
| C12 | **Given** a connection with an outstanding challenge in either mode, **when** another protected operation requests AUTH, **then** the emitted challenge equals the outstanding challenge. | `test_nip42_reuses_outstanding_challenge` |
| C13 | **Given** a connection with one authenticated pubkey, **when** another challenge is stored or requested, **then** its reported state remains `AUTHENTICATED`. | `test_connection_session_challenge_does_not_demote_authenticated_state` |
| C14 | **Given** successful AUTH events for two distinct pubkeys on one connection, **when** session state is queried, **then** both unique pubkeys are present, the count is two, and state is `AUTHENTICATED`. | `test_connection_session_tracks_multiple_authenticated_pubkeys` |
| C15 | **Given** a duplicate valid AUTH for an already recorded pubkey, **when** it is processed, **then** the pubkey count does not increase. | `test_connection_session_deduplicates_authenticated_pubkeys` |
| C16 | **Given** invalid AUTH or insertion failure at either the pubkey-copy allocation or list-array allocation, **when** processing finishes, **then** the authenticated set and count are unchanged and the result does not report successful authentication. | `test_connection_session_failed_auth_does_not_claim_success` and `test_connection_session_add_auth_pubkey_allocation_failure` |
| C17 | **Given** a connection with an authenticated pubkey and/or outstanding challenge, **when** the connection is destroyed, **then** its session state and pubkey list are cleared. | `test_connection_session_clears_auth_on_disconnect` |
| C18 | **Given** a relay configured with either enabled value, **when** an AUTH-validating protected flow is exercised, **then** the AUTH mechanism still validates the configured relay URL and does not bypass existing NIP-42 validation. | `test_nip42_modes_preserve_auth_event_validation` |
| C19 | **Given** an enabled relay and an unauthenticated client with no outstanding challenge, **when** a NIP-70 protected or kind-4 DM operation is denied or withheld because required participant authentication is absent, **then** the relay sends AUTH with a newly created challenge. | `test_nip42_enabled_creates_challenge_for_protected_operation` |
| C20 | **Given** an enabled relay and an unauthenticated client with an outstanding challenge, **when** a NIP-70 protected or kind-4 DM operation is denied or withheld because required participant authentication is absent, **then** the relay sends AUTH using that exact outstanding challenge. | `test_nip42_enabled_reuses_challenge_for_protected_operation` |

For C16's allocation-failure case, tests must use a deterministic allocator
failure seam (or an equivalent unit-test link seam) to independently fail both
the pubkey-copy allocation and list-array allocation. Verify each failure
leaves the authenticated set and count unchanged and does not report success.
If no seam exists, add only the smallest test-only seam needed to force both
allocation failures; do not make probabilistic memory pressure part of the
test.

## Edge cases and invariants

- Config absence is equivalent to `false`; ordinary access is open by default.
- A challenge and authenticated pubkeys can coexist. Authentication state
  reflects the authenticated pubkey set, not merely the most recent session
  operation.
- Repeated AUTH for one pubkey is idempotent; distinct pubkeys remain
  independently tracked.
- Failed allocation must leave both the set and its count unchanged.
- Disabled mode affects ordinary access only. It never skips NIP-70 or kind-4
  access checks, including on stored-event queries and live delivery.
- Existing behavior for stable challenge reuse must be preserved.
- `service_url` is optional. When unset, AUTH still requires a relay tag but
  cannot compare it with a configured relay URL.

## Explicit non-goals

- `enabled: false` is not an AUTH protocol kill switch.
- It does not permit unauthenticated access to another participant's kind-4
  messages or to NIP-70 protected events.
- It does not change which pubkeys an AUTH event can authenticate or how
  challenges are generated.
- Existing configurations that omit `nip42.enabled` now use the disabled
  default for general access; set it to `true` to retain the previous general
  authentication requirements and proactive challenges.

## Ordered implementation slices (tests before production edits)

Each slice changes one behavior. Add and run the named tests before editing
production code for that behavior; preserve existing dirty user changes.

1. **Specify and test config default** — add
   `test_config_nip42_disabled_by_default`; confirm missing config disables
   general authentication by default while protected/private-data policies
   remain enforced.
2. **Specify and test explicit config values** — add
   `test_config_nip42_explicit_true`,
   `test_config_nip42_explicit_false`, and
   `test_config_nip42_enabled_rejects_non_boolean`; then implement nested
   boolean parsing/default/unknown-key recognition.
3. **Test disabled-mode ordinary access** — add
   `test_nip42_disabled_allows_ordinary_publish_req_count` and
   `test_nip42_disabled_sends_no_challenge_on_connect`; then gate only
   general auth requirements and proactive challenges.
4. **Test protected-policy precedence** — add
   `test_nip42_disabled_keeps_nip70_protected_policy_fail_closed` and
   `test_nip42_disabled_keeps_kind4_dm_gating`; then verify protected paths
   remain enforced independently of the general toggle.
5. **Test auth tracking state** — add
   `test_connection_session_challenge_does_not_demote_authenticated_state`,
   `test_connection_session_tracks_multiple_authenticated_pubkeys`,
   `test_connection_session_deduplicates_authenticated_pubkeys`, and
   `test_connection_session_clears_auth_on_disconnect`; then correct state
   transitions and set semantics.
6. **Test insertion failure handling** — add
   `test_connection_session_failed_auth_does_not_claim_success` and
   `test_connection_session_add_auth_pubkey_allocation_failure`; then ensure
   failed insertion is propagated without changing tracking state.
7. **Protect challenge and protocol compatibility** — retain or extend the
   existing dirty integration coverage as
   `test_nip42_reuses_outstanding_challenge` (do not duplicate or overwrite
   that coverage), and add
   `test_nip42_enabled_sends_challenge_on_connect`,
   `test_nip42_enabled_preserves_general_auth_gating`, and
   `test_nip42_modes_preserve_auth_event_validation`; then verify the
   existing challenge-reuse behavior and explicit opt-in compatibility remain
   intact.
8. **Verify URL configuration contract** — prove both modes validate without
   `service_url`; when a URL is configured, keep relay-tag comparison intact.
