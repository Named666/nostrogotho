# Relay-side NIP-28: Public Chat Channels (Kinds 40-44)

slug: nip28-public-chats
status: draft

## Problem

NIP-28 (thirdparty/nips/28.md) reserves five event kinds for public chat channels: 40 (channel
create), 41 (channel metadata), 42 (channel message), 43 (hide message), 44 (mute user). The
relay does not validate them today: nip70.c (Protected Events) matches every kind via
`handles_kind` (src/nips/nip70.c:105-112) but its `process_event` is an accept-all vote with no
NIP-28-specific checks (src/nips/nip70.c:114-127), so every kind 40-44 EVENT travels the
delegated regular-kind branch — "regular kind via handler: delegated store through default
path" (src/relay/relay.c:1667-1669) — into the default store/broadcast path (dedup against the
event cache, write-behind append, broadcast; relay.c:1670-1718) with **zero tag-shape
validation, and the NIP-11 `supported_nips` list cannot advertise 28**.

Why this matters now:

1. **Malformed channel graph pollutes queries.** The NIP-28 data model is built on tags: a kind
   41 or 42 points at its channel via an `e` tag, a kind 43 at the hidden message via `e`, a
   kind 44 at the muted user via `p`. With no module validating tag shape (today only nip70
   matches kinds 40-44, and only to vote accept-all), a kind 42 carrying *no* `e` tag at all is
   accepted, stored, and broadcast — it belongs to no channel and is unreachable by
   channel-scoped queries (`kinds:[42]` + `#e:<channel-id>`), but it still counts against query
   limits and shows up in unscoped reads. A kind 40 whose `content` is not a channel-metadata
   JSON object (the NIP says clients SHOULD emit `{name, about, picture, relays}`) is stored as
   bytes no client can render. The pollution compounds as fast as the corpus grows, so the cost
   of retrofitting validation later is a store full of already-accepted garbage.
2. **The social-experience goal.** Public chat is a flagship experience for the relay, and
   users have asked to bring it forward.
3. **The module contract makes this a contained, additive change** (one new single-file NIP
    module + additive wiring in three places — the npm `test:nip28`/`test:all` chain, the nob
    `scripts[]` list, and one C `tests[]` build row), which is exactly the shape the codebase
    is built for
   (src/nips/nip_template.c describes this as the only registration call a NIP needs).
   Doing it now also gets the NIP-11 listing correct at the same time.

Context note (discovery resolution): thirdparty/nips/26.md is **delegation only** and unrelated
to channels. Its reference value for this work is the *precedent of a policy-hook NIP module*
(src/nips/nip26.c: a single .c file, one capability table, `NIP_REGISTER` self-registration, no
transport coupling). NIP-28 will follow the same file shape. Note that nip26.c is backed by a
shared header (src/nips/nip26.h) only because it exports helpers used by crypto.c and the
module storage adapter; NIP-28 exports nothing, so **no nip28.h is created**.

Status context: 28.md is `draft` / `unrecommended` / `optional` and points at NIP-29 as the
relay-alternative. Relay-side support here is additive and does not change that status; NIP-29
stays on the roadmap (see Out of scope).

## In scope

- **New module src/nips/nip28.c** (single file, mirroring src/nips/nip01.c and nip_template.c):
  exactly one capability entry `{ .name = "nip28-kind-handler", .type = NIP_CAP_KIND_HANDLER }`
  registered via `NIP_REGISTER(nip28, nip28_caps)` (src/nips/nip_capability.h:312-320). No
  publication/delivery/query/lifecycle/timer/metadata capabilities are populated.
- **Claim set:** `handles_kind` returns true exactly for kinds 40, 41, 42, 43, 44. All five are
  REGULAR kinds (< 20000): NIP-16 replaceability (kinds 0/3/10000-19999) and NIP-33 addressable
  (30000-39999) machinery does not apply, and `relay_kind_needs_sync` is not touched
  (src/relay/relay.c:1203-1209) — accepted events flow through the default write-behind append
  path (relay.c:1658-1672; `process_event` must therefore *vote only* and never write storage
  itself, or events end up "validated, OK'd, broadcast — and silently invisible").
- **Validation policy** (precise, minimal; one rule per kind; see Public contracts for the exact
  decision matrix and reject strings):
  - kind 40: `content` must parse as exactly one JSON object (empty content is a reject).
  - kind 41: at least one `e` tag with a non-empty value.
  - kind 42: at least one `e` tag with a non-empty value (marker-agnostic; `p` tags optional).
  - kind 43: at least one `e` tag with a non-empty value; **no referent lookup** — the relay
    cannot know whether the referenced id is a kind 42 event, and the policy does not try.
  - kind 44: at least one `p` tag with a non-empty value.
- **C unit/composition test** tests/test_nip28.c (patterned on tests/test_nip_composition.c:
  `CHECK` labels, exit code = failure count), built as the dedicated `build/test_nip28(.exe)`
  binary via one additive deps array + one additive row in the `tests[]` table
  (src_build/nob_common.h).
- **JS integration suite** tests/test_nip28.js using only the existing tests/relay.js helpers
  (`withRelay`, `withAuthConn`, `relay.connect`, `signEvent`, `authEvent`, `assert`), wired
  additively into tests/package.json in two spots — a `test:nip28` script line *and* an
  appended position on the existing `test:all` chain (tests/package.json:8-9) — plus the nob
  `scripts[]` list (src_build/nob_common.h:616-625).
- **NIP-11 listing acceptance:** after startup the relay information document's
  `supported_nips` contains 28 — this falls out of the capability-name parse rule
  (src/nips/nip_capability.c:337-346 requires names shaped `nip<1-99>-...`, hence
  `nip28-kind-handler`) and src/nips/nip11.c:48-69. The test pins it.
- **Regression guard:** the always-on NIP-42 write gate rejecting an unauthenticated kind-42
  publish (`auth-required: ...`, src/nips/nip42.c:547-553, src/relay/config.h:28-30) is hooked
  by one JS test so claiming kinds 40-44 cannot silently weaken it.

## Out of scope

- **Kind-41 latest-per-channel replaceability** — explicit non-goal. 28.md allows but does not
  require it ("Only the most recent kind 41 per `e` tag value MAY be available") and the same
  spec says clients SHOULD ignore kind 41s from other pubkeys, so a relay that stores all kind
  41s is compliant. Warehousing them needs a storage engine keyed by `(kind, e-tag root)` — no
  such engine exists (src/storage.c has only `storage_upsert_replaceable` keyed
  `(pubkey, kind)` at :1317-1401 and `storage_upsert_addressable` keyed `(pubkey, kind, d)` at
  :1403+). Roadmap: a NIP-16/33-style "addressable by e-root" listener module, its own spec,
  its own schema decision. Nothing here touches `relay_kind_needs_sync` or the storage schema.
- **NIP-29 relay-restricted chats.** 28.md itself warns `unrecommended: try NIP-29 instead`;
  NIP-29 is the roadmap item for that model, not this spec.
- **NIP-42 semantics.** The always-on auth gate, challenge flow and messages are untouched; the
  only NIP-42-related work here is the one regression-guard test.
- **nip70 protected events.** The `"-"`-tag event is rejected at the publication-policy stage
  before kind dispatch (unconditional reject — see Edge case 7); no new code or tests —
  inherited behavior only.
- **Hex-shape strictness of `e`/`p` tag values, marker/relay-url position strictness,
  `t`-category tracking, `p`-tag requirements on replies, duplicate-root detection.** The policy
  is tag-presence only; anything finer is client-side or a later decision. (Values that are not
  64-hex are already skipped by the tag index — `event_tags_is_hex64` at
  src/protocol/event_tags.c:271-281, applied in the collect path at :316-346 — and can never
  match a parsed `#e`/`#p` filter, so loosening here does not poison queries.)
- **Kind-41 `content` JSON check.** Only kind 40 gets the content-object rule this round.
- **Storage schema, config surface, CLI.** No `config.json` keys (`known_keys` gets nothing —
  no `nip42.*`/`nip70.*` knobs exist and none are invented), no CLI flags, no `storage.sql`
  schema change, no `relay.c`/`protocol/` edits. The NIP-11 change is implicit via registration.
- **Full-suite green gates.** `nob -test` overall exit-0 and the whole `npm test` chain remain
  owned by specs/test-suite-refactor/spec.md (S16/S17 end-state re-runs). This spec's
  acceptance runs are targeted only (see Task slices preamble).
- **Client-side NIP-28 behavior** (markers ordering, hiding/muting application, latest-41
  selection) — out of a relay's control, listed here so no AC drifts toward it.

## Acceptance criteria

### AC-1 kind-handler claim set is exactly {40,41,42,43,44}
- Test: `test_nip28_c_handles_only_kinds_40_to_44`
- Given a registry created from the provider list of a test image that links only
  `src/nips/nip28.c` and `src/nips/nip_capability.c` and is filled via
  `nip_registry_register_providers()`
- When `handles_kind` (obtained via `nip_registry_get_by_type(..., NIP_CAP_KIND_HANDLER)`) is
  called for each of 40, 41, 42, 43, 44 and for the foreign set {1, 5, 7, 62, 45, 1301, 20001,
  22242, 30000}, and `nip_composition_process_kind` is run for kind 1 and kind 22242
- Then `handles_kind` is true for every kind in {40,41,42,43,44} and false for every kind in the
  foreign set, and the composition result has `any_handler_matched == false` for both foreign
  kinds (nip28 neither votes nor stores on kinds it does not claim)

### AC-2 valid kind 40 is accepted with the full accept vector
- Test: `test_nip28_c_create_channel_accepts_valid_kind40`
- Given a synthetic kind 40 event with a signed shape (id/pubkey hex strings set via
  `memset`-zeroed `event_t`, as `dummy_event()` does in tests/test_nip_composition.c:162-171)
  and `content = {"name":"Demo Channel","about":"A test channel.","picture":"https://placekitten.com/200/200","relays":[]}`
- When `nip_composition_process_kind` processes it (NULL storage is permitted — the handler is
  vote-only)
- Then the composed result is `accepted == true`, `should_store == true`,
  `should_broadcast == true`, `response_msg` empty

### AC-3 kind 40 content that is not exactly one JSON object is rejected
- Test: `test_nip28_c_create_channel_rejects_non_object_content`
- Given synthetic kind 40 events whose content is each of: `""` (empty), `not json`, `42`,
  `[]`, `{x}` (amputated object), `{} extra` (trailing garbage), and
  `{"name":1},{"name":2}` (two objects)
- When each is processed by the kind handler
- Then every one is rejected with `accepted == false`, `should_store == false`,
  `should_broadcast == false`, and `response_msg == "error: NIP-28 kind 40 content must be a JSON object"`

### AC-4 kind 41 without an e tag is rejected
- Test: `test_nip28_c_metadata_requires_e_tag`
- Given synthetic kind 41 events with tags `[]`, `[["t","pets"]]`, `[["e",""]]` (an `e` tag with
  an empty value counts as absent), and `[["e"]]` (a name-only tag — no value element — also
  counts as absent; the value array is NULL and must be NULL-checked, see Public contracts)
- When processed
- Then each is rejected with `accepted == false` and
  `response_msg == "error: NIP-28 kind 41 requires an e tag identifying the channel"`

### AC-5 kind 41 with a channel e tag is accepted
- Test: `test_nip28_c_metadata_with_e_tag_accepts`
- Given a synthetic kind 41 event with tags `[["e",<64-char-hex-id>,"wss://relay.example","root"],["t","pets"]]`
  and content `{"name":"Updated Demo Channel"}`
- When processed
- Then the result is accepted with `accepted == true`, `should_store == true`,
  `should_broadcast == true`, `response_msg` empty (marker/relay-url fields and `t` tags are not
  validated)

### AC-6 kind 42 without an e tag is rejected
- Test: `test_nip28_c_message_requires_e_tag`
- Given a synthetic kind 42 event with tags `[]`, tags `[["p",<64-char-hex>]]`, tags `[["e"]]`
  (name-only tag — counts as absent; NULL-check required), and tags `[["e",""]]` (empty e value
  counts as absent)
- When processed
- Then each is rejected with `accepted == false` and
  `response_msg == "error: NIP-28 kind 42 requires an e tag identifying the channel"`

### AC-7 kind 42 with a marked root e tag is accepted
- Test: `test_nip28_c_message_with_root_e_tag_accepts`
- Given a synthetic kind 42 event with tags `[["e",<64-char-hex channel id>,"wss://relay.example","root"]]`
- When processed
- Then the result is accepted (`accepted == true`, `should_store == true`,
  `should_broadcast == true`, `response_msg` empty)

### AC-8 kind 42 marker leniency: reply-marker-only e tag is accepted
- Test: `test_nip28_c_message_reply_marker_accepts`
- Given a synthetic kind 42 event whose only `e` tag is
  `[["e",<64-char-hex channel id>,"wss://relay.example","reply"]]` (no "root" marker), and a
  second event whose only `e` tag is unmarked `[["e",<64-char-hex>]]`
- When processed
- Then both are accepted — marker names and positions are not validated, only value presence

### AC-9 kind 43 without an e tag is rejected
- Test: `test_nip28_c_hide_requires_e_tag`
- Given a synthetic kind 43 event with tags `[]` and content `{"reason":"Dick pic"}`
- When processed
- Then it is rejected with `accepted == false` and
  `response_msg == "error: NIP-28 kind 43 requires an e tag with the hidden message id"`

### AC-10 kind 43 is tag-shape-only: an unknown referent is accepted
- Test: `test_nip28_c_hide_accepts_unknown_referent`
- Given a synthetic kind 43 event with tags
  `[["e",<64-char-hex id that exists nowhere in any store>]]`
- When processed with a NULL storage context
- Then it is accepted (`accepted == true`, `should_store == true`, `should_broadcast == true`) —
  the relay does not verify that the referenced id is a kind 42 event; without referent lookup
  only tag shape is testable, and this criterion pins exactly that

### AC-11 kind 44 without a p tag is rejected
- Test: `test_nip28_c_mute_requires_p_tag`
- Given a synthetic kind 44 event with tags `[]`, tags `[["e",<64-char-hex>]]`, tags
  `[["p",""]]` (empty p value counts as absent), and tags `[["p"]]` (name-only tag — values
  array is NULL, counts as absent, must be NULL-checked)
- When processed
- Then each is rejected with `accepted == false` and
  `response_msg == "error: NIP-28 kind 44 requires a p tag with the muted user pubkey"`

### AC-12 kind 44 with a p tag is accepted
- Test: `test_nip28_c_mute_with_p_tag_accepts`
- Given a synthetic kind 44 event with tags `[["p",<64-char-hex pubkey>]]` and content
  `{"reason":"Posting dick pics"}`
- When processed
- Then the result is accepted (`accepted == true`, `should_store == true`,
  `should_broadcast == true`)

### AC-13 NIP-11 supported_nips advertises 28 after startup
- Test: `test_nip28_js_nip11_lists_28`
- Given the built relay (`build/main.exe`) running via `withRelay` with the nip28 module linked
- When the test performs `GET http://127.0.0.1:<PORT>/` with header
  `Accept: application/nostr+json` (the relay serves the NIP-11 information document: HTTP 200,
  `Content-Type: application/nostr+json`, src/relay/relay.c:1024-1047)
- Then the parsed document's `supported_nips` array contains the integer 28

### AC-14 unauthenticated kind-42 publish is rejected by the always-on NIP-42 gate
- Test: `test_nip28_js_unauthenticated_write_rejected` (regression guard; existing behavior)
- Given a relay connection that has received the NIP-42 challenge but never authenticated
  (`relay.connect()` from tests/relay.js; first inbound frame is `["AUTH", ...]` and is consumed)
- When the test sends `["EVENT", <valid signed kind 42 event with a root e tag>]` on that
  connection
- Then the relay answers `["OK", <id>, false, <msg>]` where `msg` starts with
  `auth-required:` (src/nips/nip42.c:547-553) — this rejection is the named behavior. A
  consequence assertion inside the same test completes the proof without being a second
  behavior: the follow-up `["REQ", "sub", {"ids":[<id>],"kinds":[42]}]` yields only `EOSE`
  because a rejected event is never stored (composition gates store/broadcast on `accepted`,
  src/relay/relay.c:1650-1666 and :1794)

### AC-15 valid kind 40 round-trip: accept OK and live delivery to a kind-40 subscriber
- Test: `test_nip28_js_create_channel_roundtrip`
- Given an authenticated publisher (`withAuthConn`) and, on a second connection, a REQ
  subscription with filter `{"kinds":[40]}`
- When the publisher sends `["EVENT", <kind 40 with a channel-metadata JSON object>]`
- Then the publisher receives `["OK", <id>, true]` (message may include a `duplicate:` note only
  on replay), the subscriber receives `["EVENT", "sub", <the kind 40 event>]` live, and the
  event's `content` round-trips byte-identical

### AC-16 kind 42 without an e tag is rejected on the wire
- Test: `test_nip28_js_message_requires_e_tag`
- Given an authenticated connection
- When the test sends `["EVENT", <signed kind 42 with tags []>]`
- Then the relay answers `["OK", <id>, false, <msg>]` with `msg` starting with `error: NIP-28`
  — this rejection is the named behavior. A consequence assertion inside the same test
  completes the proof without being a second behavior: the follow-up
  `["REQ", "sub", {"ids":[<id>],"kinds":[42]}]` yields only `EOSE` — the event was never stored
  and never broadcast (same composition gate as AC-14)

### AC-17 kind 42 is broadcast live to a subscriber filtering kinds [42]
- Test: `test_nip28_js_message_broadcast_to_kind42_subscriber`
- Given an authenticated publisher and a second connection subscribed with
  `{"kinds":[42]}` (existing subscription kind filtering: src/subscriptions/subscription_manager.c:32-91,
  matches_filter at :107-110)
- When the publisher sends `["EVENT", <signed kind 42 with tags
  [["e",<channel id>,"wss://relay.example","root"]]>]`
- Then the publisher receives OK accepted and the subscriber receives the EVENT as a live
  broadcast after its subscription's EOSE — not as a stored-query replay

### AC-18 accepted channel events are stored and queryable via REQ kind filters
- Test: `test_nip28_js_channel_events_stored_and_queryable`
- Given an authenticated connection
- When the test publishes one valid event of each kind — 40 (content object), 41 (with channel
  `e` tag), 43 (with message `e` tag), 44 (with `p` tag) — and then issues
  `["REQ", "sub", {"kinds":[40,41,43,44]}]`
- Then the relay returns STREAMs (EVENT frames) for all four published events before EOSE, and
  each returned event's kind, id and tags match what was published (note: existing write-behind
  storage path — relay.c:1700-1724 appended-to-cache events are visible to the unified query
  path, subscription_manager.c:114-133)

## Public contracts

### New module steady state

- **Registration:** `NIP_REGISTER(nip28, nip28_caps)` in src/nips/nip28.c (macro at
  src/nips/nip_capability.h:312-320 — registers the table and installs a constructor that
  self-registers into the provider list). The resulting provider name is `nip28`.
- **Capability vector:** exactly one entry —
  `{ .name = "nip28-kind-handler", .type = NIP_CAP_KIND_HANDLER, .ctx = NULL,
     .caps.kind_handler = { .handles_kind = nip28_handles_kind, .process_event = nip28_process_event } }`.
  No other capability type is registered. `ctx = NULL` follows nip01.c:33-44 (no per-NIP state).
- **Capability name parse rule (unchanged, quoted):** names must be shaped `"nip" <n 1-99> '-' ...`
  (src/nips/nip_capability.c:337-346) — `nip28-kind-handler` parses to 28 and therefore makes
  NIP-11's `supported_nips` include 28 (src/nips/nip11.c:48-69). A bare `nip28` name would
  parse to 0 and is forbidden.
- **No new headers.** nip28.c exposes no shared API (contrast src/nips/nip26.h, which exists
  only because nip26 shares helpers with crypto.c and the module storage adapter).

### Kind-handler result type (current, quoted — consumed by nip28, not modified)

```c
/* src/nips/nip_capability.h:31-36 */
typedef struct {
    bool accepted;              /* true if event accepted, false if rejected */
    bool should_broadcast;      /* true if event should be sent to subscribers */
    bool should_store;          /* true if event should be stored */
    char response_msg[256];     /* Human-readable reason (OK or rejection message) */
} nip01_process_result_t;

/* src/nips/nip_capability.h:106-111 */
bool    (*handles_kind) (int kind, void *ctx);
nip01_process_result_t (*process_event) (uintptr_t connection_id, const event_t *event,
                                          storage_context_t *storage, const char *relay_url,
                                          void *ctx);
```

Composition semantics are already in the core and are relied on unchanged (src/nips/nip_capability.c:131-176):
`accepted` is AND across matched handlers, a rejection's message wins, and
store/broadcast are OR-composed **only from accepted handlers**.

### process_result decision matrix for kinds 40-44

| kind | reject condition | decision on reject | decision on pass |
|---|---|---|---|
| 40 | `content` does not parse as exactly one JSON object | `accepted=false, should_store=false, should_broadcast=false, response_msg="error: NIP-28 kind 40 content must be a JSON object"` | `accepted=true, should_store=true, should_broadcast=true, response_msg=""` |
| 41 | no `e` tag with non-empty value | `... response_msg="error: NIP-28 kind 41 requires an e tag identifying the channel"` | accepted vector as above |
| 42 | no `e` tag with non-empty value | `... response_msg="error: NIP-28 kind 42 requires an e tag identifying the channel"` | accepted vector as above |
| 43 | no `e` tag with non-empty value | `... response_msg="error: NIP-28 kind 43 requires an e tag with the hidden message id"` | accepted vector as above |
| 44 | no `p` tag with non-empty value | `... response_msg="error: NIP-28 kind 44 requires a p tag with the muted user pubkey"` | accepted vector as above |

- Reject strings carry the `error: ` prefix used by the tree's rejects (src/nips/nip01.c:74,
  src/nips/nip42.c:469). They are passed verbatim into the OK frame by
  `protocol_serialize_ok(event_id, accepted, reason)` (src/protocol/protocol.h:84,
  src/protocol/protocol.c:153-162 — no relay-side prefixing).
- "Value present" means: iterating tags by name with `event_tag_get_all(event, name, &count)`
  (src/protocol/event_tags.h:42-45) finds at least one value array whose first element —
  `values[0]`, which corresponds to `tag[1]` — is a non-NULL pointer to a non-empty string.
  Two tag shapes are defined behavior and must not crash: a name-only tag like `[["e"]]` (no
  value element) produces no value array at all (`build_values_array`,
  src/protocol/event_tags.c:20-48, returns NULL when the tag has no value elements, and
  `event_tag_get_all` skips it at :134-145), so it counts as *absent* and any implementation
  must NULL-check `values[0]` before use; a tag with an empty value (`[["e",""]]` /
  `[["p",""]]`) yields `values[0] == ""`, which policy treats as absent. Both shapes take the
  same reject path as a missing tag. Freed with `event_tag_free_all` (:62). Presence is
  marker-agnostic.
- Vote-only rule: `process_event` never calls `storage->insert_record` and never mutates
  storage for kinds 40-44. The default store path does that work (src/relay/relay.c:1658-1718);
  a handler that stored itself would bypass the write-behind cache and lose query visibility.

### Unchanged contracts (asserted implicitly by ACs, not re-tested)

- Relay CLI flags and `config.json` keys: none added. `relay_config_t` fields read by nip28.c:
  none (the handler needs only the event).
- Storage schema and function surface: unchanged — `storage_upsert_replaceable`
  (src/storage.h:393) and `storage_upsert_addressable` (src/storage.h:399) keep their current
  signatures; no new storage symbol.
- HTTP surface: the NIP-11 path (relay.c:1024-1047) responds as before, with `supported_nips`
  gaining 28 through registration.
- tests wiring: `tests/package.json` gains two additive edits — a new script line
  `"test:nip28": "node test_nip28.js"` and `&& node test_nip28.js` appended to the existing
  `test:all` chain (tests/package.json:8-9; no existing suite is removed or reordered from the
  chain; the full `test:all` exit-0 gate remains owned by the test-suite-refactor spec, so
  nip28 sits on the chain for wiring completeness and post-refactor runs, not as its gate);
  the nob `scripts[]` list (src_build/nob_common.h:616-625) gains one
  `"tests/test_nip28.js"` element; the C `tests[]` table (src_build/nob_common.h:716-748)
  gains one row `{ "tests/test_nip28.c", NOB_TEST_EXE("test_nip28"), nip28_test_srcs,
  sizeof(...)/sizeof(...), false }` with
  `nip28_test_srcs = { tests/test_nip28.c, src/nips/nip28.c, src/nips/nip_capability.c,
  src/protocol/event_tags.c, src/protocol/tag_iter.c, src/json_util.c }` (adjustable if link
  resolution demands it, among exactly these degrees of freedom: every sibling image that links
  `json_util.c` also pairs `src/nostrogotho.c` and/or `src/log.c` — fuzz_srcs
  src_build/nob_common.h:663-667, storage_srcs :687-692 — so `src/nostrogotho.c` and
  `src/log.c` may be added to the array; `thirdparty/mongoose/mongoose.c` may be appended if
  the kind-40 content validator uses mongoose's JSON parser; `need_secp = false` — the unit
  tests construct `event_t` fields directly and never verify signatures).

## Edge cases

Marked in scope (covered by a named AC) or out of scope (with the reason):

1. **Empty tags array / no `e` (or `p`) tag** for kinds 41/42/43/44 → reject. In scope: AC-4,
   AC-6, AC-9, AC-11.
2. **`e` or `p` tag with an empty value, or a name-only tag with no value element**
   (`[["e",""]]`, `[["p",""]]`, `[["e"]]`, `[["p"]]`) → treated as absent for the presence
   count, same reject path as a missing tag; NULL-safety is defined behavior — a name-only tag
   yields no values array at all (`build_values_array`, event_tags.c:20-48, returns NULL;
   `event_tag_get_all` skips it at :134-145) and no implementation may dereference a NULL
   `values[0]`. In scope: both the empty-value and the name-only shape are named exemplars in
   each of AC-4, AC-6, and AC-11.
3. **Non-hex `e`/`p` values** → accepted, not shape-checked (marker-agnostic/presence-only
   policy). Out of scope by decision; the tag index already skips non-hex64 values for `e`/`p`
   so no query poisoning (skip test at src/protocol/event_tags.c:271-281, applied in the
   collect path at :316-346).
4. **Multiple `e` tags, duplicate root markers, reply-marker-only (no root)** → accepted when
   any tag carries a non-empty value. In scope (leniency): AC-8.
5. **Kind 43 referencing an id not present in the relay's store** → accepted (tag-shape-only;
   referent lookup in the hot path is an explicit non-goal — the NIP's moderation is
   client-side filtering). In scope: AC-10 pins the semantics.
6. **Kind 41 authored by a pubkey other than the kind 40 author** → stored and delivered like
   any event; per 28.md clients SHOULD ignore such 41s (thirdparty/nips/28.md line 43).
   Out of scope (no relay-side author check).
7. **`"-"` protected marking on a kind 40-44 event** → rejected unconditionally at the
   publication-policy stage, before kind dispatch: `nip70_accept_publish` rejects *every*
   `["-"]`-tagged event and performs no authentication check of its own (src/nips/nip70.c:69-101,
   message `NIP-70: Protected event (with [-] tag) must be published by its authenticated author
   via NIP-42 AUTH flow` at :87-88). nip42's author gate (src/nips/nip42.c:555-566) runs as a
   *second* publication policy under AND composition (src/nips/nip_capability.h:219-221) and can
   never rescue a nip70 reject — not even for the event's own authenticated author. The OK
   message is the FIRST rejecting publication policy's text — the publication compositor
   short-circuits on the first reject (src/nips/nip_capability.c:105-108), so once nip70
   rejects, nip42's gate is not even consulted: for a `"-"`-tagged event the wire message is
   always nip70's NIP-70: message; nip42's `auth-required:`/`restricted:` message only ever
   appears for `"-"`-free unauthenticated publishes (AC-14). The verdict is always
   `accepted=false`. nip70's delivery veto also shields
   protected events for every connection (src/nips/nip70.c:134-158), but delivery is moot — a
   rejected publish never reaches storage or broadcast. Net: a `"-"`-marked kind 40-44 event is
   never published, and nip28's validation never sees one. Inherited behavior; no new test.
   Out of scope.
8. **Unauthenticated EVENT of kinds 40-44** → rejected before kind dispatch by the always-on
   NIP-42 write gate (config.h:28-30). In scope as the regression guard: AC-14.
9. **Duplicate event id / idempotent replay** of any channel event → default dedup: OK accepted
   with `duplicate: event already exists` (relay.c:1694-1698); duplicate-at-flush caught by the
   id UNIQUE constraint. Existing behavior; out of scope to re-test.
10. **Write-behind cache full** → accepted=false `rate-limited: cache full` (relay.c:1738-1742).
    Existing behavior; out of scope.
11. **Concurrent publication** → existing writer/cache consistency semantics unchanged; nip28
    adds event-order-independent validation only. Out of scope.
12. **Kind-41 latest-per-channel replaceability** → not implemented (see Out of scope). Listed
    here because testers may probe it: multiple kind 41s for one channel id remain all stored
    and all queryable. Out of scope.
13. **Kind 40-44 events with kind 22242-style abuse of the EVENT verb** → not a channel matter;
    nip42's kind-22242 rejection is separate (nip42.c:463-471). Out of scope.

## Task slices

**Verification mechanics (applies to every slice):**

- C-phase gate: the dedicated binary `build/test_nip28(.exe)` must exit 0. Its exit code is the
  failure count, `CHECK` labels printed per assertion mirror the AC test names.
  Canonical command is `.\nob.exe -test; .\build\test_nip28.exe` (PowerShell; bash equivalent:
  `./nob -test; ./build/test_nip28` — the `;` runs the second command regardless so the gate is
  the *binary's* exit code). **`nob -test`'s own overall exit code is expected to be 1 today**
  (in-flight test-suite-refactor red state: `test_storage`, several JS suites per
  tests/tasks.md:12-15) and is *not* this spec's gate; the refactor keeps full-suite green at
  its own S16/S17. `nob -test` also runs the full C and JS suites each invocation; after the
  first build in a work session, re-running only `.\build\test_nip28.exe` is sufficient to
  re-gate a file-local iteration — the canonical command stays the source of truth for slice
  completion.
- JS-phase gate: `node tests/test_nip28.js` exits 0 and prints the per-test outcome lines named
  by each AC. JS slices rebuild the relay first (bare `.\nob.exe` target builds
  `build/main.exe`, src_build/nob_win.c:18). `node --check tests/test_nip28.js` is valid in this
  repo because tests/package.json declares `"type": "module"` (node parses `--check` input by
  package type; the known silent-pass bug nodejs/node#65202 applies only to ambiguous
  type-less `.js` files).
- Wiring discipline: wiring files (tests/package.json, src_build/nob_common.h) receive
  **additive entries only**; slices touching them state that in `done_when`.
- Implementers may batch same-file neighbor slices in one work session, but every slice's
  command must be run green at the end.

### S-1 nip28 module skeleton, kind claim, and C test wiring
- depends_on: none
- files: src/nips/nip28.c (new), tests/test_nip28.c (new), src_build/nob_common.h (additive:
  `nip28_test_srcs` deps array + one `tests[]` row for `NOB_TEST_EXE("test_nip28")`);
  forbidden: tests/package.json, tests/relay.js, src/relay/*, src/protocol/*, src/storage.c,
  src/storage.h, src/nips/ except nip28.c
- test_name: `test_nip28_c_handles_only_kinds_40_to_44`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: the new module compiles into the test image (claim set exactly {40,41,42,43,44};
  foreign kinds leave `any_handler_matched == false`), `build/test_nip28(.exe)` exists and exits
  0 with `PASS: test_nip28_c_handles_only_kinds_40_to_44` printed, and the wiring diff is
  additive-only in src_build/nob_common.h

### S-2 kind 40: valid JSON-object content accepted
- depends_on: S-1
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: src_build/nob_common.h, tests/package.json,
  tests/relay.js, src/relay/*, src/protocol/*, src/storage.c, src/storage.h, src/nips/ except nip28.c
- test_name: `test_nip28_c_create_channel_accepts_valid_kind40`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: the full accept-vector assertion passes in the binary (exit 0)

### S-3 kind 40: non-object content rejected
- depends_on: S-2
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_create_channel_rejects_non_object_content`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: each named reject exemplar (empty, `not json`, `42`, `[]`, `{x}`, `{} extra`,
  two concatenated objects) fails with the exact reject string; binary exits 0

### S-4 kind 41: missing/empty e tag rejected
- depends_on: S-3
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_metadata_requires_e_tag`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: every shape class (empty tags, t-only, empty e value, name-only `[["e"]]`) rejects
  with the exact string without crashing on the NULL values array; binary exits 0

### S-5 kind 41: channel e tag accepted
- depends_on: S-4
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_metadata_with_e_tag_accepts`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: marked-root + t-tag kind 41 is accepted with the full vector; binary exits 0

### S-6 kind 42: missing/empty e tag rejected
- depends_on: S-5
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_message_requires_e_tag`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: tagless kind 42, empty e value, name-only `[["e"]]`, and e-free p-only kind 42
  reject with the exact string; binary exits 0

### S-7 kind 42: marked root e tag accepted
- depends_on: S-6
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_message_with_root_e_tag_accepts`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: root-marked kind 42 is accepted with the full vector; binary exits 0

### S-8 kind 42: marker leniency (reply-marked / unmarked e tag accepted)
- depends_on: S-7
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_message_reply_marker_accepts`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: reply-marked-only and unmarked-only e-tag kind 42 events are accepted; binary
  exits 0

### S-9 kind 43: missing/empty e tag rejected
- depends_on: S-8
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_hide_requires_e_tag`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: tagless kind 43 rejects with the exact string; binary exits 0

### S-10 kind 43: tag-shape-only semantics (unknown referent accepted)
- depends_on: S-9
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_hide_accepts_unknown_referent`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: kind 43 with a 64-hex e tag value absent from any store is accepted (NULL
  storage context proves no lookup happens); binary exits 0

### S-11 kind 44: missing/empty p tag rejected
- depends_on: S-10
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_mute_requires_p_tag`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: tagless kind 44, e-only kind 44, empty-p-value kind 44, and name-only `[["p"]]`
  kind 44 reject with the exact string; binary exits 0

### S-12 kind 44: p tag accepted
- depends_on: S-11
- files: src/nips/nip28.c, tests/test_nip28.c; forbidden: as S-2
- test_name: `test_nip28_c_mute_with_p_tag_accepts`
- command: `.\nob.exe -test; .\build\test_nip28.exe`
- done_when: p-tagged kind 44 accepted with the full vector; binary exits 0

### S-13 JS suite skeleton, npm + nob wiring, NIP-11 listing test
- depends_on: S-12
- files: tests/test_nip28.js (new), tests/package.json (additive: the `test:nip28` script line
  `"test:nip28": "node test_nip28.js"` and `&& node test_nip28.js` appended to the existing
  `test:all` chain at tests/package.json:9 — no existing suite entry is removed or reordered),
  src_build/nob_common.h (additive `"tests/test_nip28.js"` element in `scripts[]` only — the
  C `tests[]` row is untouched here);
  forbidden: tests/relay.js, src/* (all production code), the C tests[] table, removal or
  reordering of any existing suite line
- test_name: `test_nip28_js_nip11_lists_28`
- command: `node --check tests/test_nip28.js; .\nob.exe; node tests/test_nip28.js`
- done_when: `node tests/test_nip28.js` exits 0 (relay starts on port 7493, the NIP-11 GET
  with `Accept: application/nostr+json` reports `supported_nips` containing 28); the wiring
  diff is additive-only — one new script line in tests/package.json, the `test:all` chain
  extended by the appended `&& node test_nip28.js` token with all eight existing entries
  intact, and one added element in `scripts[]` — with no deletions; `node --check` passes

### S-14 JS: unauthenticated kind-42 write rejected (NIP-42 regression guard)
- depends_on: S-13
- files: tests/test_nip28.js; forbidden: everything else (no more wiring edits)
- test_name: `test_nip28_js_unauthenticated_write_rejected`
- command: `.\nob.exe; node tests/test_nip28.js`
- done_when: the unauth flow yields OK(false, "auth-required: ...") and a follow-up REQ by id
  with kinds [42] ends in EOSE only; `node tests/test_nip28.js` exits 0 with all earlier tests
  still green

### S-15 JS: valid kind 40 round-trip to a kind-40 subscriber
- depends_on: S-14
- files: tests/test_nip28.js; forbidden: everything else
- test_name: `test_nip28_js_create_channel_roundtrip`
- command: `.\nob.exe; node tests/test_nip28.js`
- done_when: OK(true) from the publisher and a live EVENT for the kind 40 event at the filtered
  subscriber; suite exits 0

### S-16 JS: kind 42 without an e tag rejected on the wire
- depends_on: S-15
- files: tests/test_nip28.js; forbidden: everything else
- test_name: `test_nip28_js_message_requires_e_tag`
- command: `.\nob.exe; node tests/test_nip28.js`
- done_when: OK(false, "error: NIP-28 ...") and a REQ by id with kinds [42] yields EOSE only;
  suite exits 0

### S-17 JS: kind 42 broadcast to a kinds-[42] subscriber
- depends_on: S-16
- files: tests/test_nip28.js; forbidden: everything else
- test_name: `test_nip28_js_message_broadcast_to_kind42_subscriber`
- command: `.\nob.exe; node tests/test_nip28.js`
- done_when: subscriber receives the EVENT as a live broadcast after its subscription's EOSE
  (not a stored-query replay); suite exits 0

### S-18 JS: channel events stored and queryable via REQ
- depends_on: S-17
- files: tests/test_nip28.js; forbidden: everything else
- test_name: `test_nip28_js_channel_events_stored_and_queryable`
- command: `.\nob.exe; node tests/test_nip28.js`
- done_when: valid kind 40/41/43/44 events are all returned by one REQ with
  `kinds:[40,41,43,44]`, kinds and tags matching the publications; the whole JS suite exits 0,
  which is the program-green evidence for this spec (full-suite gates remain owned by the
  test-suite-refactor spec)

## Open questions

All three items below are user decisions for PlanApprove; they are pinned in the ACs as MINIMAL
defaults so nothing blocks S-1 to S-3, but S-4 onward (kinds 41/42) embeds the marker and
kind-41-content choices, so get answers before starting S-4.

1. **nob convenience flag.** Every C slice currently rebuilds the whole C suite during
   `nob -test` (canonical command). Worth adding a `nob -test-only <name>` dispatcher flag to
   src_build/ to make targeted verification cheap? Left out pending a user decision — not
   required for correctness, and adding build-tooling surface was not requested.
2. **Marker strictness.** This spec pins marker-agnostic acceptance (≥1 e tag with a non-empty
   value; "root"/"reply"/unmarked all fine) as the right balance of graph hygiene vs. lenient
   client support (NIP-28 says clients SHOULD use NIP-10 markers). If the user prefers strict
   NIP-10 marked-root-only acceptance for kinds 41/42, S-5/S-7/S-8 need re-writing before
   implementation.
3. **Content-JSON check for kind 41.** Only kind 40 gets the content-object rule now (including
   the empty-content reject). If garbled kind 41 content is considered graph pollution worth
   blocking too (it is rendered by clients but never breaks channel linkage), extend S-4/S-5
   accordingly — one line of policy and one test each.

## Revision notes

- v4 wording-only erratum after S-17 spec review: AC-17's Then and S-17's `done_when` said the
  subscriber receives the EVENT "live before EOSE". Because the subscriber is established before
  the publish, its EOSE necessarily precedes the later live broadcast, so "before EOSE"
  described a stored-query replay, not liveness. Both phrasings now say the EVENT is delivered
  as a live broadcast after the subscription's EOSE establishment, not as a stored-query
  replay. spec-reviewer and quality-reviewer adjudicated this as a spec wording defect; no
  acceptance criterion, behavior, test name, slice, file list, command, or policy changed —
  implementation and tests are unchanged (the test awaits EOSE, then publishes, then asserts the
  live EVENT, the same pattern as AC-15).
- v3 after spec-critic round 2 (verdict ACCEPT + 2 advisories): Edge case 7's OK-message
  mechanism corrected to the publication compositor's first-reject short-circuit
  (nip_capability.c:105-108); AC-6/S-6 gained the empty-value `[["e",""]]` reject exemplar and
  Edge case 2's affidavit now reads "both shapes exemplified in each of AC-4, AC-6, AC-11".
- v2 after spec-critic round 1 (verdict REVISE). Applied all 8 findings, in place:
  1. Edge case 7 rewritten: `nip70_accept_publish` unconditionally rejects every `["-"]`-tagged
     event (nip70.c:69-101, no auth check of its own); nip42's author gate (nip42.c:555-566) is
     a second AND-composed publication policy and cannot rescue it; nip70's delivery veto
     (nip70.c:134-158) is unconditional for all connections; nip42 author-allow claim dropped;
     OK message noted as rejection-determined (mechanism corrected in v3).
  2. Problem ¶1 premise corrected: nip70 matches every kind (handle-all, nip70.c:105-112) with
     an accept-all vote (nip70.c:114-127), so kinds 40-44 travel relay.c:1667-1669 (delegated
     regular-kind branch), not the no-handler branch; hygiene argument restated on tag-shape
     validation absence.
  3. C `tests[]` cite verified as nob_common.h:716-748 (no 754 occurs in this spec).
  4. Non-hex64 index-skip cites moved to event_tags.c:271-281 (`event_tags_is_hex64`) and
     :316-346 (collect application) — both occurrences fixed.
  5. Wiring symmetry: `test:nip28` also appended to the `tests/package.json:9` `test:all`
     chain (additive, no suite removed); public-contracts wiring bullet, In-scope bullet and
     S-13 files/done_when updated; full-chain gate remains refactor-owned.
  6. AC-14 restructured: rejection is the named behavior; the follow-up REQ/EOSE check is
     labeled a consequence assertion (same treatment applied to AC-16 for consistency; AC-16
     heading accordingly renamed to its single behavior).
  7. Name-only tag boundary pinned: `[["e"]]`/`[["p"]]` exemplars added to AC-4, AC-6, AC-11
     (absent-by-defined-behavior, NULL-safe); "Value present" predicate and Edge case 2 spell
     out build_values_array/get_all mechanics (event_tags.c:20-48, :134-145).
  8. `nip28_test_srcs` hedge extended: `src/nostrogotho.c` and `src/log.c` may be added
     alongside the pinned six (sibling precedent: fuzz_srcs:663-667, storage_srcs:687-692).
