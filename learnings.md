# Nostrogotho Relay - Learnings

## Discovered Bugs & Quirks

### NIP-13 PoW Mining
- **Issue**: Mining events with PoW requires iterating through nonces until the event hash has sufficient leading zero bits
- **Learning**: The `leadingZeroBits()` helper function must correctly count hex nibble zeros (4 bits per hex char)
- **Resolution**: Verified with test_nip13.js test suite

### NIP-10 Thread Tags
- **Issue**: `e` tags for thread roots/replies use markers "root" and "reply" as third entry
- **Learning**: Top-level replies should only use "root" marker; direct replies to root need both "root" and "reply" markers depending on thread position
- **Resolution**: Documented in test_nips_10_12_18_20_25.js

### NIP-18 Repost Tags
- **Issue**: Kind-6 reposts require both `e` tag (event id) and `p` tag (pubkey of original event)
- **Learning**: Kind-16 generic reposts use `k` tag for kind number and `e` tag for referenced event
- **Resolution**: Test coverage in test_nips_10_12_18_20_25.js

### NIP-25 Reactions
- **Issue**: Reaction content `+` or empty string = like/upvote; `-` = dislike/downvote; emoji = display only
- **Learning**: `k` tag is optional (MAY), not required; `a` tag only for addressable events
- **Resolution**: Test coverage in test_nips_10_12_18_20_25.js

### NIP-05 DNS Mapping
- **Issue**: NIP-05 kind:0 events with nip05 field need format validation: local-part@domain with local-part using a-z0-9-_. only
- **Learning**: nip05 field format validation in publication policy; local-part characters must be a-z0-9-_. per RFC 5322 simplified
- **Resolution**: Validated in src/nips/nip05.c accept_publish function

### NIP-17 Private DMs
- **Issue**: Kind:14 (chat) and kind:15 (file) events need content validation and p tag handling
- **Learning**: kind:14 content MUST be plain text (no markdown/HTML); kind:15 content should be URL; p tags identify receivers (required per NIP-17); subject tags optional for conversation topic
- **Resolution**: Implemented in src/nips/nip17.c with publication policy validation

### NIP-01 Protocol Messages
- **Issue**: AUTH challenges require specific format and timing
- **Learning**: wsUrl authentication flow must handle challenge-response correctly
- **Resolution**: Refer test_auth.js for auth test patterns

### nob test-src arrays exclude their own test src
- **Issue**: tests/test_nip28.c cannot be a member of nip28_test_srcs (nob_common.h) because nob_build_one_test passes the row's test_src separately; including it duplicates main (link error)
- **Learning**: Sibling precedent: composition_srcs/fuzz_srcs/sha256_srcs; also json_util.c references tag_alloc/tag_free/event_release (needs src/nostrogotho.c) and mg_json_* (needs thirdparty/mongoose/mongoose.c) in any test image
- **Resolution**: Took two link-error iterations to settle (S-1)

## API Quirks

### Event Hash Calculation
- Template: `{ kind, pubkey, created_at, tags, content }`
- Hash: `getEventHash(template)` from nostr-tools/pure
- Important: `pubkey` field must be included in template for correct ID generation

### Tag Format
- `e` tags: `["e", <event-id>, <relay-url>, <marker>, <pubkey>]`
- `p` tags: `["p", <pubkey>, <relay-hint>]`
- `q` tags: `["q", <event-id>, <relay-url>, <pubkey>]`
- `k` tags: `["k", <kind-number-as-string>]`
- `a` tags: `["a", <kind>:<pubkey>:<d-tag>]`

### Created_at Timestamp
- Must be Unix timestamp (seconds since epoch)
- Used for ordering and PoW difficulty calculation
- Default: `Math.floor(Date.now() / 1000)`

## NIP-17 DM Implementation Notes
- Kind:14 chat messages: plain text content required, p tags identify receivers (required), subject tag optional for conversation topic
- Kind:15 file messages: content should be URL, p tags identify receivers (required), additional file metadata tags: file-type, encryption-algorithm, decryption-key, etc.
- Relay accepts and stores kind:14 and kind:15 events; actual encryption/decryption handled by clients using NIP-44 and NIP-59

### NIP-70 Protected Events
- **Issue**: Implementing protected events with the "-" tag requires checking for NIP-42 AUTH authentication before accepting protected events
- **Learning**: The "-" tag detection uses `event_tag_get_all(event, "-", &tag_count)` to check for the presence of the "-" tag in event tags. The publication policy rejects events with "-" tag unless the connection has been authenticated via NIP-42 AUTH and the authenticated pubkey matches the event's pubkey. The delivery policy filters out protected events for unauthenticated connections.
- **Resolution**: Implemented in src/nips/nip70.c with publication policy (accept_publish) and delivery policy (can_deliver) hooks. The NIP-42 AUTH flow must be completed before protected events are accepted.

### Stale Test Audit Report
- **Issue**: tests/TEST_AUDIT_REPORT.md (dated 2026-10-02) describes an older repo state
- **Learning**: Verify its claims against code before acting; several of its fixes are already done (withRelay, test_relay.c deletion, storage tests, composition NIP mapping)
- **Resolution**: Treat as historical context, not a live to-do list

### Tree Mid-Refactor Does Not Build
- **Issue**: Stale nob build row for deleted tests/test_relay.c (src_build/nob_common.h:766-770); premature `*/` at tests/test_hotreload.c:9; tests/test_auth.js missing signEvent import + double runner (runAllTests() and main()); suspected type error src/subscriptions/subscription_manager.c:843 (mg_str passed to mg_str_contains expecting const char*, src/json_util.h:80)
- **Learning**: Treat uncommitted src/ edits as unverified until `nob -test` builds
- **Resolution**: Fixes tracked in specs/test-suite-refactor (P0)

### NIP-42 Missing Challenge TTL & Replay Protection
- **Issue**: NIP-42 currently has no challenge TTL and no replay protection (src/nips/nip42.c)
- **Learning**: Replayed/expired negative tests cannot be green without them
- **Resolution**: Production change approved — add challenge expiry + single-use/rotation; packaged under the test-hardening spec

### Test DB File Leaks
- **Issue**: tests/test_hotreload_integration.js historically spawned the relay without `-database`, writing a repo-root nostrogotho.sqlite with no cleanup; tests/test_runtime.c leaks ./test_writer_unit.sqlite on an early-return path
- **Learning**: Every test must clean its own .db files, including -shm/-wal/-journal sidecars
- **Resolution**: DB-leak fix required (P0, specs/test-suite-refactor)

### Spec Owned-File Lists Are Incomplete
- **Issue**: The discovery-derived P0 spec missed build blockers owned by no slice: src/storage.c:1685 missing `;`; missing `#include "protocol/event_tags.h"` in nip32/nip38/nip51/nip88; test_storage.c scope-API drift; `:memory:` two-connection reads
- **Learning**: Expect owned-file lists from discovery to be incomplete; let implementation RED evidence drive micro-amendments (spec v3–v6, no scope change)
- **Resolution**: Folded into S1/S2 (build fixes) and S15 (storage tests) via evidence-driven revisions

### `:memory:` Storage Contexts Cannot Serve Reads
- **Issue**: `db_read_conn` opens a separate database (storage.c:1740); with a `:memory:` DSN each connection gets its own empty DB, so reads fail with `no such table: event`
- **Learning**: Memory DSNs would need the shared-cache form (`file:...?mode=memory&cache=shared`, named at storage.c:1617) or connection reuse; storage tests use per-test temp-file DBs instead
- **Resolution**: Tests migrate to temp files in S15; production fix deferred (documented non-goal)

### `storage_delete_events` LIMIT/OFFSET Branch Broken
- **Issue**: The LIMIT/OFFSET branch is broken under the current SQLite build (no `SQLITE_ENABLE_UPDATE_DELETE_LIMIT`, no `ORDER BY`)
- **Learning**: Pinning this behavior in tests would bake in undefined semantics
- **Resolution**: Documented non-goal in spec §2; excluded from S15 test coverage

### test_hotreload_ws.js Pre-Existing Syntax Error
- **Issue**: tests/test_hotreload_ws.js (mtime 10/15, likely a half-applied edit) fails `node --check`: `SyntaxError: Unexpected identifier 'cleanupDb'` at line 166 — `} finally` on line 164 lacks its opening `{`
- **Learning**: The whole suite is blocked before any race/polling logic runs; this is a parse error, not a race condition
- **Resolution**: Minimal syntax fix added to S5 (no race-semantics change)
- 2026-10-19 NIP-28 S-2 Born-Green Accept Slices — Honest Red Discipline — cue: accept-path CHECKs born green against a placeholder (S-2's accept vectors passed green against S-1's accept-all placeholder; no spec born-red rule exists for accept-path slices); lesson: the honest red came from the slice's own required NULL-event-guard assertions (NOT fabricated), discriminating power vs predicate regressions stays unavailable until S-3 wires rejects — then AC-2 must be mutation-proven red by transiently flipping the predicate, and the resolution is to document born-green plainly in implementer reports and never weaken assertions or fake red; evidence: S-2 shipped red-then-green — kind 40 valid JSON-object content accepted via mg_json_get "$" root-token predicate (spec-pinned mechanism), NULL-event guard "error: invalid event" per nip01.c:67-71 precedent, gate .\nob.exe -test + .\build\test_nip28.exe → "nip28: 19 passed, 0 failed" exit 0, default build exit 0, spec-review PASS + quality CLEAR; confidence: MED
- 2026-10-19 test_runtime concurrent-collect flake under load (pre-existing) — cue: a red case visible only inside a full .\nob.exe -test run while the slice's own suite is green (S-9 RED phase observation); lesson: treat full-suite reds as flake-suspect first — re-run the failing suite standalone before debugging slice code (owned by the test-suite-refactor spec, not NIP-28 slices); evidence: the "concurrent collect completes iterations" case in tests/test_runtime.c failed once inside a full .\nob.exe -test run, then passed in isolation (267 passed, exit 0); confidence: MED.
- 2026-10-19 relay.js Relay.start() boot readiness = fixed 1s sleep, no listen probe — JS suites must not assume instant port availability; HTTP tests should set their own fetch timeout (test_nip28.js uses AbortSignal.timeout(5000), first in house). Port 7493 is reserved for the nip28 JS suite (S-13); future suites must pick fresh ports. Cue: relay.js is shared infra — changing boot semantics belongs to a relay.js-touched slice with full JS-suite consideration. Confidence: MED (single test exercised it).
- 2026-10-19 Born-green JS slice needs mutation evidence up front (NIP-28 S-15) — cue: spec-reviewer FAILed a test-only slice whose implementer quoted only the green run; lesson: when a JS test is born green against existing behavior, include a clearly labeled transient state-flip/mutation red (test-local, reverted) in the first implementer report, never fake a pre-implementation red; evidence: kinds:[40]->[42] subscriber-filter mutation produced "FAIL: Timeout waiting for live EVENT for the kind-40 subscription" exit 1, revert produced 3 PASS + exit 0, spec-review PASS then quality CLEAR; confidence: HIGH.
- 2026-10-19 AC-17 "live before EOSE" wording defect (NIP-28 S-17) — cue: spec review flagged that a subscriber established before publish necessarily gets EOSE first; lesson: the coherent live-delivery test awaits EOSE, then publishes, then asserts the EVENT (AC-15 pattern); the phrase "before EOSE" describes a stored-query replay, not liveness; evidence: spec-review PASS called it a wording artifact, quality CLEAR, targeted JS suite exit 0; resolution: wording-only erratum at program close, no acceptance change; confidence: HIGH.
- 2026-10-19 Full-suite green observed unexpectedly while closing NIP-28 — cue: the NIP-28 spec expected `nob -test` exit 1 from the in-flight test-suite-refactor red state, but test-verifier observed exit 0 (`[INFO] TESTS: all suites passed`, no FAIL lines; two unrelated Linux/module SKIPs); lesson: re-check tests/tasks.md before treating the full-suite gate as red, and treat the refactor status as stale until re-verified; evidence: `.\nob.exe -test` exit 0 on 2026-10-19, C binary 218/0 and JS 6/6; confidence: MED.

### NIP-42 Optional Authentication — preserve user-owned challenge reuse
- The approved `specs/nip42-optional-auth/spec.md` makes `nip42.enabled` default to `false`: ordinary access is open and receives no proactive AUTH challenge; production may opt in. NIP-70 protected events and kind-4 private messages remain fail-closed in either mode.
- Preserve pre-existing dirty edits. Stable outstanding-challenge reuse is user-owned work; retain the existing `test_nip42_reuses_outstanding_challenge` coverage and behavior without duplicating or overwriting it.
- 2026-11-18 src-consolidation S-1/S-2 evidence lost across a session restart — cue: resuming after context loss found no slice report, no spec/quality verdicts, and no mutant record for S-1 though the tests were live; lesson: write each slice's evidence (commands, exit codes, quoted PASS/FAIL, review verdicts) into the repo before ending a session, because chat is not durable and re-verification costs a full review round; evidence: fresh 3x `.\nob.exe -test-only test_storage` exit 0 with growth=1048576 residual=0, S-1 mutant FAIL exit 1 restored byte-identical (fc /b exit 0), spec-review PASS after healing skip-exit-77 and _CrtMemDifference gaps, quality CLEAR; confidence: HIGH.