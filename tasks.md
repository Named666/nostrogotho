# Nostrogotho Relay - Tasks

## Completed Tasks
- ✅ Created test suite: tests/test_nips_10_12_18_20_25.js with 28 test cases
- ✅ Documented NIP-10, NIP-12, NIP-17, NIP-18, NIP-20, NIP-25 specifications in tests
- ✅ Created INDEX.md project index with NIPs overview
- ✅ Created learnings.md bug/quirk tracking
- ✅ Verified all 28 test cases pass for NIPs 10/12/17/18/20/25
- ✅ Implemented NIP-10 kind handler in src/nips/nip10.c
  - handles_kind: returns true for kind == 1
  - process_event: validates no markup in content, accepts/store/broadcast policy
  - Publication policy, delivery policy, metadata, query policy, protocol response capabilities
  - Lifecycle, connection, message intercept hooks
- ✅ Implemented NIP-17 kind handler in src/nips/nip17.c
  - handles_kind: returns true for kind == 14 or kind == 15
  - process_event: validates kind:14 chat messages (plain text, p tags for receivers)
    and kind:15 file messages (URL content, p tags for receivers)
  - Validates content: kind:14 MUST be plain text; kind:15 content should be URL
  - Validates p tags identify receivers (required per NIP-17)
  - Validates subject tag for conversation topic (optional)
  - Publication policy, delivery policy, metadata, query policy, protocol response capabilities
  - Lifecycle, connection, message intercept hooks
- ✅ Implemented NIP-05 kind handler in src/nips/nip05.c
  - handles_kind: returns true for kind == 0
  - process_event: validates kind:0 events with nip05 field in content
  - Validates nip05 field format: local-part@domain with local-part using a-z0-9-_. only
  - Publication policy, delivery policy, metadata, query policy, protocol response capabilities
  - Lifecycle, connection, message intercept hooks
- ✅ Implemented NIP-70 Protected Events in src/nips/nip70.c
  - Publication policy: rejects events with "-" tag unless published by authenticated author via NIP-42
  - Delivery policy: filters protected events without NIP-42 AUTH
  - Kind handler: accepts all kinds but publication policy handles "-" tag validation
  - Full capability table: kind handler, publication policy, delivery policy, metadata, query, protocol
- ✅ Implemented NIP-32: Labeling in src/nips/nip32.c
  - New kind 1985 events with L (label namespace) and l (label value) tags
  - Validates L tag presence for kind 1985 events
  - Publication policy, delivery policy, kind handler, metadata, query, protocol capabilities
- ✅ Implemented NIP-38: User Statuses in src/nips/nip38.c
  - New kind 30315 events with `d` tag for status type
  - Content can include emoji or text; empty content clears status
  - Optional `expiration`, `r`, `p`, `e`, `a` tags
  - Publication policy, delivery policy, kind handler, metadata, query, protocol capabilities
- ✅ Implemented NIP-51: Lists in src/nips/nip51.c
  - Kinds 30000-39092 for user-created lists and sets
  - `d` tag (list identifier) required for list kinds
  - Standard lists use replaceable events (single list per kind)
  - Sets use different `d` identifiers for multiple lists of same kind
  - Public items in event tags, private items in NIP-44 encrypted content
  - Publication policy, delivery policy, kind handler, metadata, query, protocol capabilities
- ✅ Implemented NIP-88: Polls in src/nips/nip88.c
  - New kind 1068 poll events with content, option, relay, polltype, endsAt tags
  - Supports singlechoice and multiplechoice poll types
  - Response events are kind 1018 with e tag and response tags
  - Publication policy, delivery policy, kind handler, metadata, query, protocol capabilities

- ✅ Active task NIP-70 complete (Sensitive Content/Protected Events) — see learnings archive / git history; refs: @thirdparty/nips/70.md, @thirdparty/nips/36.md

## Completed Task: NIP-28 Public Chat Channels (relay-side)
- **Objective**: Add `src/nips/nip28.c` kind-handler module claiming kinds 40-44 with tag-shape validation + C and JS test gates
- **Status**: Completed 2026-10-19 — S-1..S-18 done. Program-green gates: `.\build\test_nip28.exe` 218 passed/0 failed exit 0; `node tests/test_nip28.js` 6/6 PASS exit 0; `.\nob.exe` exit 0. Docs updated (README.md, docs/INDEX.md, docs/NOSTR.md); AC-17 wording erratum v4 applied to the spec.
- **Spec**: specs/nip28-public-chats/spec.md (v3, critic ACCEPT 2026-10-18)
- **Reference**: @thirdparty/nips/28.md
- **User-pinned policies**:
  - e-tag validation is marker-agnostic for kinds 41/42
  - kind 40 content MUST parse as JSON object (empty string rejected)
  - `nob -test-only` convenience flag deferred (track as separate DX idea later, not part of this task)
  - Done carry-over: S-3's whitespace-fixture extension integrated in S-4 (test_nip28.c:205-222).
  - S-13+ standing note: JS tests reuse tests/relay.js helpers; exemplar/fixture cleanup rules for C tests (frees) no longer apply; use withRelay/withAuthConn; full-suite gates stay refactor-owned — only targeted single-file runs gate JS slices.
  - Delivered: S-8 hygiene frees (test_nip28.c:448,597); leniency pinned by strict-root mutant proof.
  - S-10+ note (quality S-8): whitespace-only e-value (" ") is present→accepted per spec's Value-present predicate — unpinned by tests, spec-consistent; candidate future pin, no action now.
  - Implemented (S-11): islands 41/42/43/44 folded into static const nip28_tag_rules{kind,tag,reject_msg} + single walk (nip28.c:178-187,234-252); kind-40 content island standalone. Behavior-neutral (byte-identical 210-CHECK pair). Design fact recorded for docs pass at close.
  - S-future seam (quality S-11): a per-kind CONTENT rule (spec Open question 3) won't fit the tag-rule table — would need a predicate layer; kind-40/41 content variants keep islands.
  - AC-17 wording defect found in S-17: "live before EOSE" is impossible when the subscriber is established before publish; implementation awaits EOSE then publishes (matches AC-15). Wording-only erratum at close; no acceptance change, no behavior change.

## Paused Program: Production Readiness Audit — Phase 1 (correctness + gate integrity)
- **Objective**: Execute `specs/production-readiness-audit/spec.md` (approved 2026-10-19), 47 serial one-behavior slices.
- **Status**: In progress — S-1a..S-1b done; next S-1c (skip reporting). 2026-10-25: user approved folding the overlapping correctness slices into the src/ consolidation program; per-slice supersession is recorded when specs/src-consolidation/spec.md is approved. S-1c remains next until then. Paused 2026-10-25 — its src-level correctness slices are superseded by specs/src-consolidation/spec.md (approved 2026-10-25); remaining slices resume after that program closes.
- **Spec**: specs/production-readiness-audit/spec.md
- **Policy**: Phase 1 closes release blockers; the complete audit closes only after `specs/production-readiness-cleanup/spec.md` executes. Scribe owns tasks.md/learnings.md/INDEX.md updates; implementers do not edit trinity files.

## Phase 1 Slices (serial)
| Slice | Behavior | Status |
|-------|----------|--------|
| S-1a | Add `-test-only` and the JS suite registry | done (RED→GREEN: C and JS suite resolution, exit codes 0/1/2, test_build_gate PASS; spec-review PASS; quality CLEAR) |
| S-1b | Rebuild a stale host before JS suites | done (RED→GREEN: stale host rebuilt before JS suite, log assertion; spec-review PASS; quality CLEAR) |
| S-1c | Report suite exit 77 as a skip | pending |
| S-1d | Detect legacy `exit 0` + `SKIP:` | pending |
| S-1e | Wire the orphan NIP suite | pending |
| S-1f | Make npm read the same registry | pending |
| S-1g | Add the test host and test-only seams | pending |
| S-2 | Correct the CLOSED wire contract | pending |
| S-2b | Pin the over-limit REQ NOTICE | pending |
| S-3a | Apply `since` to live delivery | superseded by src-consolidation S-27 |
| S-3b | Match NIP-50 extensions against tag values | superseded by src-consolidation S-23, S-24, S-25, S-26 |
| S-4 | Make generated config complete | pending |
| S-5a | Reject duplicate filter keys | superseded by src-consolidation S-34, S-35 |
| S-5b | Preserve filter limits in the parser | superseded by src-consolidation S-36 |
| S-5c | Guard REQ-time clamp against configured max | pending |
| S-6a | Free the match-collect builder | superseded by src-consolidation S-21 |
| S-6b | Free the NIP-32 `L` list once | superseded by src-consolidation S-13 |
| S-6c | Release NIP-50 empty tag lists | superseded by src-consolidation S-22 |
| S-6d | Release the search LIKE term | superseded by src-consolidation S-20 |
| S-7a | Fix transaction commit ownership | superseded by src-consolidation S-41 |
| S-7b | Roll back a failed upsert | superseded by src-consolidation S-42 |
| S-8a | Handle NULL scope in find | pending |
| S-8b | Enforce find_ids bounds | superseded by src-consolidation S-17, S-18 |
| S-9a | Bind 64-bit timestamps | superseded by src-consolidation S-19 |
| S-9b | Delete newest N without DELETE LIMIT | superseded by src-consolidation S-14 |
| S-9c | Reject DELETE offset without limit | superseded by src-consolidation S-15 |
| S-9d | Delete after offset then limit | superseded by src-consolidation S-16 |
| S-10 | Count without the client limit | superseded by src-consolidation S-28 |
| S-11a | Reject valueless protected tags | superseded by src-consolidation S-29, S-30 |
| S-11b | Advertise max_filters in NIP-11 | superseded by src-consolidation S-32 |
| S-12 | Serialize NIP-40 GC with the writer | pending |
| S-13 | Fix SIGINT shutdown | pending |
| S-14a | Correct the auth claim | pending |
| S-14b | Correct the NIP inventory | pending |
| S-14c | Correct the CLOSED and over-limit docs | pending |
| S-14d | Correct config docs | pending |
| S-14e | Correct API reference limits | pending |
| S-14f | Correct the API reference CLOSED signature | pending |
| S-14g | Correct storage DELETE docs | pending |
| S-14h | Correct storage commit ownership docs | pending |
| S-14i | Correct storage tag semantics and bounds docs | pending |
| S-14j | Correct architecture ownership | pending |
| S-14k | Correct build prerequisites | pending |
| S-14l | Correct test inventory | pending |
| S-14m | Correct Node version | pending |
| S-14n | Correct status claims | pending |
| S-14o | Correct workflow guidance | pending |

## Completed Slices — NIP-28 (serial)
- Source of truth for slice details (files, commands, test names, done_when): specs/nip28-public-chats/spec.md v3.
- Execution is serial; each slice depends on the previous one.

| Slice | Behavior | Status |
|-------|----------|--------|
| S-1 | nip28 module skeleton, kind claim (exactly kinds 40-44), C test wiring → test_nip28_c_handles_only_kinds_40_to_44 | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-2 | kind 40: valid JSON-object content accepted | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-3 | kind 40: non-object content rejected | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-4 | kind 41: missing/empty e tag rejected | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-5 | kind 41: channel e tag accepted | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-6 | kind 42: missing/empty e tag rejected | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-7 | kind 42: marked root e tag accepted | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-8 | kind 42: marker leniency (reply-marked / unmarked e tag accepted) | done (pure test slice; spec-review PASS; quality CLEAR; gate exit 0; nip28.c untouched) |
| S-9 | kind 43: missing/empty e tag rejected | done (red→green; spec-review PASS; quality CLEAR; gate exit 0) |
| S-10 | kind 43: tag-shape-only semantics (unknown referent accepted) | done (pure test slice; spec-review PASS; quality CLEAR; gate exit 0; nip28.c untouched) |
| S-11 | kind 44: missing/empty p tag rejected | done (red→green; spec-review PASS; quality CLEAR; gate exit 0; tag-rules table fold, kind-40 standalone) |
| S-12 | kind 44: p tag accepted | done (pure test slice; spec-review PASS; quality CLEAR; gate exit 0; nip28.c untouched) |
| S-13 | JS suite skeleton, npm scripts[] + test:all chain + nob wiring, NIP-11 listing test | done (red→green via mutant; spec-review PASS; quality CLEAR; gates exit 0) |
| S-14 | JS: unauthenticated kind-42 write rejected (NIP-42 regression guard) | done (born-green + state-flip mutant; spec-review PASS; quality CLEAR; gates exit 0) |
| S-15 | JS: valid kind 40 round-trip to a kind-40 subscriber | done (born-green + filter-mutation red; spec-review PASS; quality CLEAR; node tests/test_nip28.js exit 0) |
| S-16 | JS: kind 42 without an e tag rejected on the wire | done (born-green + tag-mutation red; spec-review PASS; quality CLEAR; node tests/test_nip28.js exit 0) |
| S-17 | JS: kind 42 broadcast to a kinds-[42] subscriber | done (born-green + filter-mutation red; spec-review PASS; quality CLEAR; node tests/test_nip28.js exit 0) |
| S-18 | JS: channel events stored and queryable via REQ | done (born-green + REQ-kinds mutation red; quality F-1 EOSE-ordering fix; spec-review PASS; quality CLEAR; test-verifier GREEN: C 218/0, JS 6/6, build exit 0) |

## Pending Tasks

### NIP-05 DNS Mapping - Integration Testing
- **Objective**: Full integration testing of NIP-05 DNS resolution flow
- **Status**: Planned - verify kind:0 events with nip05 field are properly stored/forwarded
- **Reference**: @thirdparty/nips/05.md

### Test-Suite Refactor
- Test-suite refactor work is tracked in tests/tasks.md (active line) and specs/test-suite-refactor/spec.md.

## Build Status
- Project compiles with all NIPs including new NIP-70
- All NIP files use the NIP_REGISTER macro for auto-registration at startup
- All NIP files follow the established pattern from nip_template.c

## Summary of NIP Implementation Progress
| NIP | Kind | Title | Status | C Handler |
|-----|------|-------|--------|-----------|
| 05 | 0 | DNS Mapping | ✅ Complete | src/nips/nip05.c |
| 10 | 1 | Text Notes and Threads | ✅ Complete | src/nips/nip10.c |
| 12 | - | Generic Tag Queries | ✅ Documented (deprecated) | N/A |
| 17 | 14,15 | Private Direct Messages | ✅ Complete | src/nips/nip17.c |
| 18 | 6,16 | Reposts | ✅ Complete | src/nips/nip18.c |
| 20 | - | Command Results | ✅ Documented (deprecated) | N/A |
| 25 | 7 | Reactions | ✅ Complete | src/nips/nip25.c |
| 70 | - | Protected Events | ✅ Complete | src/nips/nip70.c |

## Active Task: src/ Consolidation (dedup, dead code, bug fixes)
- **Objective**: Consolidate duplicated logic, remove provably dead code, and fix defects across `src/` only; absorbs the overlapping correctness slices of the production-readiness audit.
- **Status**: BLOCKED — S-6 quality finding: canonical protocol_message_free omits release of rejected_subscription_id; approved S-6 forbids protocol.c/h edits. Await user decision on spec/scope revision before proceeding. S-1…S-5 remain done; S-6 implementation is not accepted as complete.
- **Scope decision (user, 2026-10-25)**: MERGE. The new spec takes the audit-owned overlapping bugs; the matching audit slices are marked superseded in the Phase 1 table. Remaining audit slices (S-1a..S-1g, S-2, S-2b, S-4, S-5c, S-12, S-13, S-14a..S-14o) continue unchanged.
- **Approval**: specs/src-consolidation/spec.md APPROVED 2026-10-25 (42 slices, 6 waves). Superseded audit slices are marked in the Phase 1 table above.
- **Next**: Execute the ledger top-to-bottom, one slice at a time; review the wave after its last slice returns.
- **Ledger**: the table below is the source of truth for slice status.

| Slice | Wave | Behavior (short) | Test | Status |
|-------|------|------------------|------|--------|
| S-1 | 0 | Test-owned heap sensor detects deliberate leak | `test_heapcheck_detects_deliberate_leak` | done (wave 0 closed 2026-11-18: 3x .\nob.exe -test-only test_storage exit 0; calibration growth=1048576 residual=0; S-1 mutant growth=0 -> FAIL exit 1, restored byte-identical fc /b exit 0; spec-review PASS; quality CLEAR) |
| S-2 | 0 | Heap sensor stable on balanced loop | `test_heapcheck_stable_on_balanced_loop` | done (wave 0 closed 2026-11-18: 3 consecutive runs identical pass/fail; balanced delta=0 vs bound=65536; forced unsupported branch -> suite exit 77; spec-review PASS; quality CLEAR) |
| S-3 | 1 | Remove ten unused NIP send wrappers | `dead_code:unused_nip_send_json_wrappers_removed` | done 2026-11-19 (wave 1 closed: RED→GREEN gate 10 matches -> 0; per-symbol sweep each 1; independent verifier GREEN — gate PASS exit 0, full build_gate 4/4 exit 0, nob -test exit 0, findstr zero; spec-review PASS; quality CLEAR, 3 advisories carried) |
| S-4 | 1 | Remove OK-batch subsystem | `dead_code:ok_batch_subsystem_removed` | done 2026-11-19 (wave 1 closed: RED→GREEN gate 37 raw/36 distinct matches -> 0; independent verifier GREEN — gate PASS exit 0, full build_gate 4/4 exit 0, nob -test exit 0, all 8 symbols zero in src/**; spec-review PASS; quality CLEAR, 3 advisories carried) |
| S-5 | 2 | Characterise protocol message free | `test_characterise_protocol_message_free` | done 2026-11-19 (RED→GREEN: memset mutant FAIL exit 1; dropped-frees mutant delta=534790 >65536 -> FAIL exit 1; green `nob -test-only test_runtime` exit 0, delta=0; spec-review PASS; quality CLEAR; independent verifier GREEN) |
| S-6 | 2 | Collapse duplicate protocol message free | `consolidation:protocol_message_free_single_implementation` | blocked 2026-11-19 (quality BLOCKING: canonical protocol_message_free omits owned rejected_subscription_id free present in removed protocol_free_message; spec forbids src/protocol/protocol.c/h; awaiting user decision on spec/scope revision) |
| S-7 | 2 | Characterise hex validators | `test_characterise_hex_validator_vectors` | pending |
| S-8 | 2 | Collapse hex validators | `consolidation:single_lowercase_hex_validator` | pending |
| S-9 | 2 | Characterise DELETE outcomes | `test_characterise_delete_scope_outcomes` | pending |
| S-10 | 2 | Collapse DELETE builder | `consolidation:single_delete_implementation` | pending |
| S-11 | 2 | Characterise upsert visibility | `test_characterise_upsert_visibility` | pending |
| S-12 | 2 | Collapse upsert sequences | `consolidation:single_upsert_implementation` | pending |
| S-13 | 3 | NIP-32 frees `L` list once | `test_nip32_frees_l_tag_once` | pending |
| S-14 | 3 | DELETE limit deletes newest N | `test_delete_limit_deletes_newest_n` | pending |
| S-15 | 3 | Reject DELETE offset without limit | `test_delete_offset_without_limit_rejected` | pending |
| S-16 | 3 | DELETE applies offset before limit | `test_delete_offset_skips_newest_before_limit` | pending |
| S-17 | 3 | find_ids bounds and dynamic SQL | `test_find_ids_by_tags_rejects_over_bounds` | pending |
| S-18 | 3 | Pin find_ids per-name OR handling | `test_find_ids_by_tags_matches_any_value_per_name` | pending |
| S-19 | 3 | Bind 64-bit timestamps | `test_created_at_filter_above_2038` | pending |
| S-20 | 3 | Release search LIKE pattern | `test_search_query_frees_like_term` | pending |
| S-21 | 3 | Release match-collect builder | `test_match_collect_no_builder_leak` | pending |
| S-22 | 3 | Release NIP-50 empty tag lists | `test_nip50_empty_tag_list_is_freed` | pending |
| S-23 | 3 | NIP-50 nsfw matches tag value | `testNip50NsfwExtensionMatchesTagValue` | pending |
| S-24 | 3 | NIP-50 domain matches tag value | `testNip50DomainExtensionMatchesTagValue` | pending |
| S-25 | 3 | NIP-50 language matches tag value | `testNip50LanguageExtensionMatchesTagValue` | pending |
| S-26 | 3 | NIP-50 sentiment matches tag value | `testNip50SentimentExtensionMatchesTagValue` | pending |
| S-27 | 4 | Apply `since` to live delivery | `testSinceFilterExcludesBackdatedLiveEvent` | pending |
| S-28 | 4 | Count without client limit | `testCountIgnoresClientLimit` | pending |
| S-29 | 4 | Detect valueless protected tag | `testNip70RejectsValuelessProtectedTag` | pending |
| S-30 | 4 | Accept authenticated author's protected event | `testNip70AcceptsAuthenticatedAuthorProtectedEvent` | pending |
| S-31 | 4 | Reject tagless list event | `testNip51RejectsTaglessListEvent` | pending |
| S-32 | 4 | Advertise max_filters | `testNip11AdvertisesMaxFilters` | pending |
| S-33 | 4 | NIP-09 miss keeps OK without duplicate | `testNip09TargetMissKeepsOkWithoutDuplicateMessage` | pending |
| S-34 | 4 | Reject duplicate `ids` key | `test_filter_duplicate_ids_key_rejected` | pending |
| S-35 | 4 | Reject duplicate `authors` key | `test_filter_duplicate_authors_key_rejected` | pending |
| S-36 | 4 | Preserve explicit limit | `test_filter_limit_preserved_by_parser` | pending |
| S-37 | 4 | Reject debug level trailing garbage | `cli:debug_level_rejects_trailing_garbage` | pending |
| S-38 | 4 | Accept valid debug level | `cli:debug_level_accepts_valid_level` | pending |
| S-39 | 4 | Shutdown hooks before module unload | `hot_reload:shutdown_hooks_run_before_module_unload` | pending |
| S-40 | 5 | Test-side failing-write VFS | `test_failvfs_fails_wal_commit_once` | pending |
| S-41 | 5 | Caller owns transaction on failed commit | `test_commit_failure_leaves_transaction_usable` | pending |
| S-42 | 5 | Roll back both upsert failure paths | `test_upsert_commit_failure_rolls_back` | pending |

- **Execution rule**: serial in slice order unless a wave says otherwise; snapshot every edited file to specs/src-consolidation/rollback/<SLICE-ID>/ before its first edit.
- **Quality S-3 advisories (carried, not fixed)**: the gate regex matches only single-line declarations, so an inline/macro-prefixed/line-split reintroduction could evade it; the nip_template.c skip is broader than AC-3 needs; the ten edited NIP files retain now-unused nip_env.h includes.
- **Quality S-4 advisories (carried, not fixed)**: src/relay/connection_session.c retains a now-dead json_util.h include; the S-4 gate scans only the three AC-4 files, so a copy of the subsystem elsewhere in src/** would not fail it; the pre-edit red yields 36 distinct gate matches (37 raw occurrences because one field name repeats).

## Active Task: NIP-42 Optional Authentication
- Approved spec: `specs/nip42-optional-auth/spec.md`; follow its ordered, tests-first implementation slices.
- Default `nip42.enabled` to `false`: ordinary event publication and non-protected `REQ`/`COUNT` are open, with no proactive AUTH challenge. Production deployments may set it to `true` to retain general authentication requirements and proactive challenges.
- Disabled general authentication does not disable voluntary AUTH or privacy policies: NIP-70 protected-event access and kind-4 private-message access remain fail-closed and may challenge when authentication is required.
- Preserve all pre-existing dirty edits. In particular, stable outstanding-challenge reuse is user-owned work and must be retained; keep the existing `test_nip42_reuses_outstanding_challenge` coverage without duplicating or overwriting it.
