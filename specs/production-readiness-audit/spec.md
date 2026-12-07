# Production Readiness Audit — Phase 1 Correctness and Gate Integrity
slug: production-readiness-audit
status: draft

## Problem

The repository currently reports a green full test run (`nob -test`, 2026-10-19), but that signal cannot be trusted as a release gate. The test driver reuses an existing `build/main` binary instead of rebuilding it (`src_build/nob_common.h:634-641`), collapses every nonzero suite exit to `-1` (`nob.h:1844,1850`) so it cannot distinguish a skip, counts a suite that exits `0` after printing a skip as a pass (`src_build/nob_common.h:561-569`), and does not run every checked-in suite (`tests/test_nips_10_12_18_20_25.js` is orphaned). A green run therefore proves less than the documentation claims.

Independent code review found release-blocking correctness defects behind that green run. The relay emits a four-element `CLOSED` frame (`src/protocol/protocol.c:233-240`) although NIP-01 defines three. Live subscription matching never applies `since` (`src/subscriptions/subscription_manager.c:737-772`). First-run config generation writes truncated JSON because the format string ends at `"threads": {` (`src/relay/config_file.c:464-503`), so the next start rejects the file as “not a JSON object”. A failed transaction commit frees the transaction object and the event cache then calls rollback on the freed pointer (`src/storage.c:1099-1105`, `src/event_cache.c:732-735`). NIP-32 frees the same `L`-tag list twice (`src/nips/nip32.c:88-96`), and NIP-70 cannot see a valueless `["-"]` tag (`src/nips/nip70.c:83-93`). NIP-40 garbage collection deletes through the write connection without taking `storage_write_lock`, while the writer thread holds that lock (`src/nips/nip40.c:62-98`, `src/runtime/writer.c:114-117`).

Several P1 defects affect clients and operators even when the process does not crash. `created_at` bounds are cast to `int` before being bound to SQLite (`src/storage.c:247-274`), so timestamps after 2038 are truncated. `storage_delete_events` and `storage_delete_events_tx` append `LIMIT`/`OFFSET` to a `DELETE` statement although the amalgamation is not compiled with `SQLITE_ENABLE_UPDATE_DELETE_LIMIT` (`src/storage.c:1025-1041,1234-1248`). `COUNT` materializes rows through `storage_find_events` with the client filter’s `limit` (`src/subscriptions/subscription_manager.c:153-233`) even though `storage_count_events` already exists. A search query allocates a `LIKE` pattern and never frees it (`src/storage.c:373-381`). The filter parser silently caps every `limit` at 500 (`src/json_util.c:1074,1119`) while configuration permits 100000 and NIP-11 advertises `max_limit`.

The public documentation contradicts the code on security-sensitive and operationally important claims. README says NIP-42 challenges are single-use and replays fail (`README.md:204`), while the code keeps a challenge valid for the connection and accepts a 600-second event window (`src/nips/nip42.c:313,356-360`). README says the relay implements 12 NIPs (`README.md:154`) while 23 are registered. QUICKSTART documents first-run config generation that is currently broken (`docs/QUICKSTART.md:69-70`) and shows defaults that differ from the code (`docs/QUICKSTART.md:80,84`). NOSTR documents a three-element `CLOSED` but says an over-limit `REQ` receives `CLOSED`, while the code sends `NOTICE` (`docs/NOSTR.md:129,251`, `README.md:159`). The storage specification promises DELETE limit/offset and an AND rule that the implementation does not honor (`docs/NOSTR_EVENT_STORAGE_SPEC.md:295,823-824,834`). These are not cosmetic: clients and operators are being told a contract the relay does not implement.

This spec is the Phase 1 response. It fixes P0/P1 correctness, makes the local test gate honest, and corrects documentation tied to the changed contracts. Phase 2 is a separate spec for dead-code removal, duplication, performance work, ABI changes, and product-policy NIP behavior. Every Phase 1 correctness fix is red-test-first: the named test must fail before the fix, and if it does not fail, the finding is recorded as unreproduced and the fix is dropped rather than forced. Guard tests that pin behavior already present have a mutant-based red proof (Appendix B).

## In scope

- P0 release-blocking correctness: build/test gate integrity, `CLOSED` wire shape, subscription `since` matching, first-run config generation, duplicate filter keys, transaction commit ownership, NIP-70 valueless protected tag, NIP-32 double free.
- P1 high-severity correctness: NIP-50 extension matching and empty-tag release, filter `limit` preservation, builder and `LIKE` leaks, upsert rollback on commit failure, `NULL` scope handling, `find_ids_by_tags` bounds, `time_t` truncation, DELETE limit/offset in `storage_delete_events` and `storage_delete_events_tx`, COUNT semantics, NIP-11 `max_filters`, NIP-40 GC locking, SIGINT shutdown.
- Build/test gate: add `-test-only <suite>`, rebuild a stale host before JS suites, report skip exit code 77 distinctly, detect legacy `exit 0` + `SKIP:` as a skip, wire the orphan NIP suite, and make `npm test` read the same JS suite registry as `nob -test`.
- Test-only build host and seams: `build/main_test(.exe)` built with `-DNOSTRO_TEST`, `tests/test_seams.h`/`.c`, and production builds that contain none of them.
- Documentation corrections tied to changed public contracts and release-blocking truth corrections: auth claims, NIP inventory, `CLOSED`/`NOTICE`, config defaults and first-run promise, API limits and signatures, storage transaction/delete/tag semantics, architecture ownership, build prerequisites, test inventory, Node version, status claims, and workflow consistency.
- The Audit Register appendix records every discovery finding, including deferred and policy-gated items.

## Out of scope

- Phase 2 cleanup: dead-code removal beyond the unreachable arm named in S-2, duplication consolidation, performance work, ABI removals, module/build restructuring, ASan/release-build automation.
- Changing NIP-42 challenge behavior. D1 is corrected in documentation only; a single-use challenge design, if wanted, needs its own auth spec.
- Changing the generated or compiled `service_url` default away from the placeholder. Phase 1 keeps the placeholder and narrows the first-run promise to “file created; set `service_url` before the relay will start”.
- NIP-26 crypto-service wiring (N3), NIP-05 kind-0 policy (N4), NIP-10/17 content-markup policy (N5), required-tag enforcement (N6), and NIP-62 tombstones (N7). These are policy decisions or need a storage migration; see Open questions and Phase 2 follow-up.
- Deterministic NIP source ordering (B4). The mechanism is filesystem-dependent, but no current two-provider divergence was reproduced.
- CI provider setup and release scripts. Phase 1 makes the local gate honest; CI is Phase 2.
- Database schema migrations. Phase 1 changes no schema.
- Changing `tests/package-lock.json` or the Node dependency set.
- Changes under `thirdparty/`.
- Editing generated build output or checked-in SQLite databases.
- Implementer or doc-writer edits to `tasks.md`, `tests/tasks.md`, `learnings.md`, or root `INDEX.md`; those are scribe-close files (`## Scribe close`). `.context/trinity-summary.md` is evidence only and is not edited by any slice.

## Acceptance criteria

### AC-1 Named-suite test runner
- Test: `build_gate:test_only_runs_named_suite`
- Slice: S-1a
- Given a tree with the new `-test-only` flag and the `tests/suites.txt` registry
- When `.\nob.exe -test-only test_auth` runs, then `.\nob.exe -test-only` runs with no argument, and then `.\nob.exe -test-only no_such_suite` runs
- Then only `tests/test_auth.js` is invoked, no other JS suite is invoked, and the process exits `0`; the missing-argument run exits `2`; the unknown-suite run exits `1`.

### AC-2 Stale host rebuild
- Test: `build_gate:test_rebuilds_stale_host`
- Slice: S-1b
- Given `build/main.exe` exists and a relay source file is newer than it
- When `.\nob.exe -test-only test_integration` runs
- Then the host is rebuilt before the JS suite and the suite runs against the rebuilt binary.

### AC-3 Skip reporting
- Test: `build_gate:skip_exit_code_is_reported`
- Slice: S-1c
- Given a suite exits `77` and prints `SKIP: <reason>`
- When the test runner runs
- Then it prints `SKIP <suite>: <reason>`, the final summary counts the suite as skipped, and the output does not claim that all suites passed.

### AC-4 Orphan NIP suite wired
- Test: `build_gate:orphan_nip_suite_is_wired`
- Slice: S-1e
- Given the checked-in JS suites and the shared `tests/suites.txt` registry
- When `nob -test` runs
- Then it invokes `tests/test_nips_10_12_18_20_25.js` exactly once.

### AC-5 npm parity
- Test: `build_gate:npm_test_matches_nob_js_suites`
- Slice: S-1f
- Given `tests/package.json` and `tests/suites.txt`
- When `npm test` runs from `tests/`
- Then it invokes the same JS suite files in the same order as `nob -test` and exits nonzero if any suite fails.

### AC-6 CLOSED frame shape
- Test: `closed_frame_has_three_elements`
- Slice: S-2
- Given a subscription closed for an authorization rejection with reason `auth-required: authentication required`
- When the relay closes the subscription
- Then the frame is exactly `["CLOSED", <subscription_id>, <reason>]`: three elements, the reason at index 2, and no boolean anywhere in the frame.

### AC-8 since on live delivery
- Test: `since_filter_excludes_backdated_live_event`
- Slice: S-3a
- Given a subscription with `since` equal to the current time
- When an event with `created_at` before `since` is published live
- Then it is not delivered, while an event at or after `since` is delivered.

### AC-9 NIP-50 extension matching
- Test: `nip50_extension_matches_tag_value`
- Slice: S-3b
- Given `search: "nsfw:true"`, `domain:example.com`, or `language:en`
- When an event has the matching tag value
- Then the event matches, and an event with a different value does not.

### AC-10 NIP-50 empty tag list release
- Test: `nip50_empty_tag_list_is_freed`
- Slice: S-6c
- Given an event with a single-element tag such as `["nsfw"]` and a NIP-50 `nsfw:false` filter
- When `subscription_manager_match_collect` evaluates the filter repeatedly
- Then the tracked live allocation count returns to the value sampled before the loop.

### AC-11 Config roundtrip and validation
- Test: `config_write_defaults_roundtrips_and_validates`
- Slice: S-4
- Given a path with no config file
- When `relay_config_write_defaults` writes it, `relay_config_load` reads it, and `relay_config_validate` validates the loaded struct
- Then load succeeds, the file is a JSON object, every value equals the `relay_config_init` default (including 16 filters, 5000 event tags, and the cache/threads sections), and validate returns false with exactly `service_url: must be set to this relay's public URL (still the placeholder)`.

### AC-12 Duplicate filter keys
- Test: `filter_duplicate_keys_rejected`
- Slice: S-5a
- Given filter JSON containing duplicate `ids` or duplicate `authors` keys
- When `nostro_test_allocs_reset()` is called and `json_parse_filter` parses it
- Then parsing returns false and the tracked live allocation count returns to the baseline sampled immediately before the call.

### AC-13 Filter limit preservation
- Test: `filter_limit_preserved_by_parser`
- Slice: S-5b
- Given the JSON filter `{"limit":5000}` and a `tests/test_json_util.c` binary that links `json_util.c` but not `relay/config.c`
- When `json_parse_filter` parses it
- Then `filter->limit` is 5000 and the parser does not clamp at 500.

### AC-14 Builder leak
- Test: `match_collect_no_builder_leak`
- Slice: S-6a
- Given a subscription manager and repeated `subscription_manager_match_collect` calls over one event
- When the tracked live allocation count is sampled after `nostro_test_allocs_reset` and again after all deliveries are freed
- Then the count returns to the baseline and does not grow with the number of calls.

### AC-15 NIP-32 single free
- Test: `nip32_frees_l_tag_once`
- Slice: S-6b
- Given a `test_memory` binary whose only linked NIP provider is NIP-32, a registry created with `nip_registry_create()` and filled by `nip_registry_register_providers()`, and a kind-1985 event with `["L","namespace"]`
- When `nostro_test_tag_frees_reset()` is called and `nip_composition_check_publication(registry, 0, event, reason, sizeof reason)` evaluates the registered NIP-32 publication policy
- Then the composition returns true, `nostro_test_tag_frees()` returns exactly 1, and `nip_registry_destroy(registry)` completes without a double-free.

### AC-16 Commit failure ownership
- Test: `commit_failure_leaves_transaction_usable`
- Slice: S-7a
- Given a transaction armed with `nostro_test_fail_next_commit()`
- When `storage_transaction_commit` returns false, `nostro_test_rollbacks_reset()` is called, and `storage_transaction_rollback` runs on the same pointer
- Then it does not free the transaction, the rollback is safe, `nostro_test_rollbacks()` returns exactly 1, and the database is unchanged.

### AC-17 Upsert rollback
- Test: `upsert_commit_failure_rolls_back`
- Slice: S-7b
- Given a replaceable upsert and an addressable upsert, each with its transaction commit armed by `nostro_test_fail_next_commit()` and `nostro_test_rollbacks_reset()` called immediately before each call
- When `storage_upsert_replaceable` and `storage_upsert_addressable` each return an error
- Then each call increases `nostro_test_rollbacks()` by exactly 1, leaves no event visible to a fresh read, and a subsequent insert succeeds.

### AC-18 LIKE term release
- Test: `search_query_frees_like_term`
- Slice: S-6d
- Given a storage search query against `build/test_storage_tmp.sqlite`
- When `storage_find_events` returns and the returned events are freed
- Then the tracked live allocation count returns to the value sampled before the call.

### AC-19 NULL scope
- Test: `null_scope_find_returns_all_events`
- Slice: S-8a
- Given `storage_find_events(NULL, ...)`
- When it is called against a populated database
- Then it returns exactly the inserted events with a count equal to the inserted count.

### AC-20 find_ids bounds
- Test: `find_ids_by_tags_enforces_bounds`
- Slice: S-8b
- Given `storage_find_ids_by_tags` with parallel name/value arrays and fixture events tagged `t=v1` and `t=v2`
- When called with (a) 64 distinct names and 3 values each (192 pairs: 64 name binds + 192 value binds = 256 binds), (b) 65 distinct names and 1 value each, (c) 1 name with 256 values (257 binds), (d) two pair entries with the same name and different values (`t=v1`, `t=v2`), and (e) the identical pair (`t=v1`) twice
- Then (a) returns true; (b) and (c) return false with `*ids_out == NULL` and `*count_out == 0`; (d) returns both matching event IDs (OR within the name); (e) returns the same result set as one `t=v1` pair with no duplicate IDs (dedupe).

### AC-21 Post-2038 timestamps
- Test: `created_at_filter_above_2038`
- Slice: S-9a
- Given an event with `created_at` greater than `INT32_MAX`
- When it is queried with a `created_at` bound greater than `INT32_MAX`
- Then it is returned and the bound is not truncated to a negative integer.

### AC-22 DELETE limit order
- Test: `delete_limit_deletes_newest_n`
- Slice: S-9b
- Given a fresh three-event fixture for each call and a delete scope with `limit = 2`
- When `storage_delete_events` runs and `storage_delete_events_tx` runs inside an open transaction that the test then commits
- Then for each function the two newest events (ordered `created_at DESC, id DESC`) are deleted, the oldest remains, and the deleted count is 2.

### AC-22a DELETE offset validation
- Test: `delete_offset_without_limit_rejected`
- Slice: S-9c
- Given a fresh populated fixture for each call and a delete scope with `offset > 0` and `limit = 0`
- When `storage_delete_events` runs and `storage_delete_events_tx` runs inside an open transaction that the test then commits
- Then each function returns false, deletes nothing, and sets `*out_deleted = 0`.

### AC-22b DELETE offset then limit
- Test: `delete_offset_skips_newest_before_limit`
- Slice: S-9d
- Given a fresh three-event fixture for each call and a delete scope with `offset = 1` and `limit = 1`
- When `storage_delete_events` runs and `storage_delete_events_tx` runs inside an open transaction that the test then commits
- Then for each function only the second-newest event is deleted, the newest and oldest remain, and the deleted count is 1.

### AC-23 COUNT ignores client limit
- Test: `count_ignores_client_limit`
- Slice: S-10
- Given 600 matching stored events and a filter with `limit = 1`
- When a NIP-45 `COUNT` is issued
- Then the response count is 600.

### AC-24 Valueless protected tag
- Test: `nip70_rejects_valueless_protected_tag`
- Slice: S-11a
- Given an unauthenticated event containing `["-"]`
- When it is published
- Then the relay rejects it with a NIP-70 reason and does not store or broadcast it.

### AC-25 NIP-11 max_filters
- Test: `nip11_advertises_max_filters`
- Slice: S-11b
- Given a configured `max_filters_per_subscription`
- When the relay information document is requested
- Then `limitation.max_filters` equals that configured value.

### AC-26 NIP-40 GC lock
- Test: `nip40_gc_waits_for_write_lock`
- Slice: S-12
- Given another thread holds `storage_write_lock`
- When the NIP-40 maintenance timer runs
- Then GC blocks until the lock is released and issues no delete concurrently with the writer.

### AC-27 SIGINT shutdown
- Test: `sigint_stops_server_loop`
- Slice: S-13
- Given a running `build/main_test` relay armed with `NOSTRO_TEST_SIGINT_AFTER_MS=200` and with cache writes pending
- When the self-raise fires
- Then the server loop stops, the process exits `0` within five seconds, and the test host prints `NOSTRO_TEST shutdown_flushed=1` after the flush path completes.

### AC-28 Auth documentation
- Test: `docs:auth_claim_matches_code`
- Slice: S-14a
- Given README
- When its claims about NIP-42 challenge lifetime and replay are compared with `src/nips/nip42.c`
- Then README states the implemented behavior: the challenge is connection-scoped and refreshed per connection, and AUTH events are accepted within a 600-second window; no single-use claim remains.

### AC-29 NIP inventory documentation
- Test: `docs:nip_inventory_matches_registry`
- Slice: S-14b
- Given README and `docs/INDEX.md`
- When the advertised NIP count, tables, and labels are compared with the 23 `NIP_REGISTER` sites and `nip_registry_get_supported_nips()`
- Then both NIP tables have one row per registered NIP (23 rows), README’s count line reads 23, the NIP-11 `supported_nips` list is the registered set, and NIP-70 is listed as Protected Events rather than Sensitive Content/NSFW.

### AC-30 CLOSED and over-limit documentation
- Test: `docs:closed_error_contract_matches_code`
- Slice: S-14c
- Given `docs/NOSTR.md` and README
- When the documented `CLOSED` shape and over-limit `REQ` response are compared with `src/relay/relay.c` and `src/protocol/parser.c`
- Then both docs show the three-element `CLOSED` frame, both docs say an over-limit `REQ` is answered with `NOTICE` whose message is `error: invalid filter`, neither doc says an over-limit `REQ` receives `CLOSED`, and no doc claims a client `CLOSE` receives `CLOSED`.

### AC-31 Config documentation
- Test: `docs:config_defaults_match_code`
- Slice: S-14d
- Given `docs/QUICKSTART.md` and `config.json`
- When the shown limits and sections are compared with `src/relay/config.c` and `src/relay/config_file.c`
- Then the sample uses 16 filters and 5000 event tags, includes the `cache` and `threads` sections, the first-run text says the file is created complete and the relay refuses to start until `service_url` is replaced, and `config.json` contains no `nip42` block.

### AC-32 API reference limits
- Test: `docs:api_reference_limits_match_code`
- Slice: S-14e
- Given `docs/API_REFERENCE.md`
- When its constants and defaults are compared with `src/nostrogotho.h`, `src/relay/config.c`, and `src/protocol/protocol.h`
- Then `MAX_TAGS_SIZE` is 1 MiB (`1024 * 1024`), `max_event_tags` is 5000, `max_filters_per_subscription` is 16, and `PROTOCOL_MAX_FILTERS` is 64.

### AC-33 Storage DELETE documentation
- Test: `docs:storage_spec_matches_delete_semantics`
- Slice: S-14g
- Given `docs/NOSTR_EVENT_STORAGE_SPEC.md`
- When its DELETE limit/offset contract is compared with `src/storage.c` and `src/storage.h`
- Then it states newest-first order (`created_at DESC, id DESC`), `limit > 0` deletes at most `limit` rows after `offset`, and `offset > 0` with `limit == 0` is rejected with `false` and deletes nothing, for both `storage_delete_events` and `storage_delete_events_tx`.

### AC-34 Architecture ownership
- Test: `docs:architecture_ownership_matches_code`
- Slice: S-14j
- Given README and `docs/INDEX.md`
- When their claims about dispatch, subscription lifecycle, and kind-handler composition are compared with `src/relay/relay.c`, `src/transport/server.c`, and `src/nips/nip_capability.c`
- Then README assigns the Mongoose event loop and WebSocket framing to `server.c` and dispatch/subscription lifecycle/policy to `relay.c`, and `docs/INDEX.md` documents kind-handler composition as AND across matching handlers (not first-accept).

### AC-35 Build prerequisites
- Test: `docs:build_prerequisites_match_link_line`
- Slice: S-14k
- Given README and `docs/QUICKSTART.md`
- When their dependency claims are compared with `src_build/nob_common.h`
- Then README no longer requires OpenSSL, and README and QUICKSTART agree on the bundled dependencies and link line.

### AC-36 Test inventory
- Test: `docs:test_inventory_matches_repo`
- Slice: S-14l
- Given README, `tests/README.md`, `tests/package.json`, and `tests/suites.txt`
- When the documented suite list and commands are compared with the files and the gate runner
- Then no deleted suite such as `test_relay.c` is listed, every suite invoked by `nob -test` or `npm test` is listed exactly once, and the documented `npm test` command matches the `package.json` script.

### AC-37 Node version
- Test: `docs:node_version_matches_lockfile`
- Slice: S-14m
- Given README, `docs/QUICKSTART.md`, and `tests/package-lock.json`
- When the documented Node requirement is compared with the lockfile
- Then both docs require Node `>=20.19`, and no document advertises Node 18+.

### AC-38 Status claims
- Test: `docs:status_claims_match_evidence`
- Slice: S-14n
- Given `tasks.md` and `tests/tasks.md` after the scribe close step
- When status, active-task, and NIP-70 claims are compared with the repository evidence
- Then `tasks.md` no longer contains `Sensitive Content`, the NIP-70 line is a completed task rather than an active task, and `tests/tasks.md` no longer claims an in-progress P0 with slice S3 next.

### AC-39 Workflow consistency
- Test: `docs:workflow_guidance_is_consistent`
- Slice: S-14o
- Given `docs/nip_development_workflow.md` and README
- When the no-direct-response rule, its examples, duplicate headings, and documentation links are checked
- Then the workflow’s JSON-send examples are explicitly marked relay-core-only and consistent with the no-direct-response rule, README has no duplicate `## Capabilities` heading, and every relative Markdown link in README points at an existing file.

### AC-40 Test host marker is test-only
- Test: `build_gate:test_host_seams_are_test_only`
- Slice: S-1g
- Given `build/main` and `build/main_test` and, for each process, a complete temporary config JSON with all required sections and a concrete `service_url` (`ws://127.0.0.1:<port>`), plus explicit `-port` and `-database` CLI arguments, so startup validation passes
- When each binary is started with `NOSTRO_TEST_SIGINT_AFTER_MS=200`
- Then `build/main_test` prints `NOSTRO_TEST host=test` within one second, `build/main` prints no line containing that marker, and `build/main` is still running after one second, proving production ignores the test-only variable; the test then terminates both processes. AC-27/S-13 owns the SIGINT exit.

### AC-41 REQ-time limit clamp
- Test: `req_limit_clamped_to_max_query_limit`
- Slice: S-5c
- Given a relay started with a config whose `limits.max_query_limit` is 10 and 30 stored events matching a filter
- When a `REQ` sends `{"limit":100}`
- Then exactly 10 `EVENT` frames precede `EOSE`.

### AC-42 Legacy skip detection
- Test: `build_gate:legacy_skip_is_counted_as_skipped`
- Slice: S-1d
- Given the checked-in fixture `tests/fixtures/legacy_skip.js`, which exits `0` after printing `SKIP: legacy reason`
- When the test runner runs that fixture
- Then it prints `SKIP <suite>: legacy reason`, the final summary counts the suite as skipped, and it neither counts it as passed nor prints `TESTS: all suites passed`.

### AC-43 API reference CLOSED signature
- Test: `docs:api_reference_closed_signature_matches_header`
- Slice: S-14f
- Given `docs/API_REFERENCE.md`
- When its `protocol_serialize_closed` declaration is compared with `src/protocol/protocol.h`
- Then the doc signature is exactly `char *protocol_serialize_closed(const char *subscription_id, const char *reason);` with no `bool ok` parameter.

### AC-44 Storage commit ownership documentation
- Test: `docs:storage_spec_commit_ownership_matches_code`
- Slice: S-14h
- Given `docs/NOSTR_EVENT_STORAGE_SPEC.md`
- When its transaction contract is compared with `src/storage.c` and `src/storage.h`
- Then it states that `storage_transaction_commit` frees `tx` on success, and on failure returns false with `tx` still open and owned by the caller, who must call `storage_transaction_rollback(tx)`.

### AC-45 Storage tag semantics and bounds documentation
- Test: `docs:storage_spec_tag_bounds_match_code`
- Slice: S-14i
- Given `docs/NOSTR_EVENT_STORAGE_SPEC.md` and `docs/API_REFERENCE.md`
- When their compound-tag contract is compared with `src/storage.c` and `src/storage.h`
- Then both state OR (IN) within values of the same tag name and AND across distinct names, duplicate name/value pairs are deduplicated, and `storage_find_ids_by_tags` accepts at most 64 distinct names and 256 total binds and returns false beyond either bound.

### AC-46 Over-limit REQ sends invalid-filter NOTICE
- Test: `req_over_limit_sends_invalid_filter_notice`
- Slice: S-2b
- Given a running relay with `max_filters_per_subscription = 16`
- When a `REQ` carries 17 filters
- Then the connection receives a `NOTICE` whose message is exactly `error: invalid filter`, receives no `CLOSED` frame for that REQ, and no subscription is created.

## Public contracts

### Wire protocol

Current signature:

`char *protocol_serialize_closed(const char *subscription_id, bool ok, const char *reason);`

New signature:

`char *protocol_serialize_closed(const char *subscription_id, const char *reason);`

`CLOSED` becomes `["CLOSED", <subscription_id>, <reason>]`. The `ok` boolean is removed. All six callers in `src/relay/relay.c` are updated. `protocol_serialize_closed` still returns `NULL` on allocation failure.

`CLOSED` is used only for post-parse subscription closures: auth-required, restricted, too many subscriptions, and subscription creation/query failure. Parse-level rejections do not produce `CLOSED`:

- Over-limit filter count: parser rejects, relay sends `["NOTICE","error: invalid filter"]`.
- Missing/empty/too-long subscription id or zero valid filters: parser rejects, relay sends `["NOTICE","error: invalid filter"]`.
- The `filter_count == 0` arm inside `handle_req` (`src/relay/relay.c:1349-1359`) is unreachable because `protocol_parse_client_message` rejects those frames first; S-2 removes that arm without changing wire behavior.

### REQ filters

- Duplicate `ids` or `authors` keys are rejected as an invalid filter. They are not merged. (Fixed contract; Q7 is closed.)
- `filter->limit` is preserved by the parser for every explicit nonnegative value that fits `int`. The parser no longer clamps at 500. Absent `limit` keeps the existing parser default of 500.
- The relay clamps at REQ time: `limit <= 0` or `limit > max_query_limit` becomes `max_query_limit` (`src/relay/relay.c:1361-1369`). `PROTOCOL_MAX_FILTERS` remains 64.

### Build and test commands

- New flag: `.\nob.exe -test-only <suite>`.
- `<suite>` is a C suite name (`test_storage`, `test_runtime`, `test_config`, `test_memory`, `test_nip40_gc`, ...) or a JS suite name (`test_auth`, `test_integration`, `test_sigint`, `test_nips_10_12_18_20_25`, ...). JS names are the basename of a registry line without `.js`.
- Exit codes: `0` pass; `1` test failure, unknown suite, or command failure; `2` usage error (missing `-test-only` argument).
- `tests/suites.txt` is the single JS suite registry, one repo-relative path per line (`tests/test_auth.js`). `nob -test`, `-test-only`, and `npm test` all read it. A later slice that adds a JS suite appends one line to `tests/suites.txt`.
- `tests/package.json` `"test"` runs `node run_suites.js`; `run_suites.js` reads `tests/suites.txt`, prints one `PASS`/`FAIL`/`SKIP` line per suite, and exits `1` if any suite fails. Skips do not fail the run.
- `tests/test_build_gate.js` and `tests/test_docs_contracts.js` are not entries in `tests/suites.txt`; they are invoked directly and accept an optional exact test-name argument, exiting `2` on an unknown name.
- A suite may exit `77` with a line beginning `SKIP: ` to request a skip. The runner captures each suite's stdout/stderr, echoes it, prints `SKIP <suite>: <reason>`, and counts it as skipped. A skip is never counted as a pass.
- The runner also treats a suite that exits `0` and printed a line beginning `SKIP: ` as skipped (legacy suites), with the same summary behavior.
- `nob -test` rebuilds a stale `build/main` and `build/main_test` before any JS suite, and runs the same registry as `npm test`.

### Test-only seams (not part of production ABI)

`tests/test_seams.h` declares the following only when `NOSTRO_TEST` is defined; `tests/test_seams.c` implements them and is linked only into test artifacts.

```c
void   nostro_test_allocs_reset(void);
size_t nostro_test_allocs_live(void);

void   nostro_test_fail_next_commit(void);
bool   nostro_test_commit_should_fail(void);
void   nostro_test_rollbacks_reset(void);
size_t nostro_test_rollbacks(void);

void   nostro_test_tag_frees_reset(void);
size_t nostro_test_tag_frees(void);

void   nostro_test_sigint_arm_ms(unsigned ms);
```

- **Allocation/live count:** test builds compile every translation unit with `-include tests/test_seams.h`; under `NOSTRO_TEST` that header maps `malloc`, `calloc`, `realloc`, `free`, and `strdup` to tracking wrappers. `nostro_test_allocs_reset()` sets the live count to zero; `nostro_test_allocs_live()` returns the number of tracked blocks still allocated. Allocations made before the reset are not counted again on free, so tests reset immediately before the operation under test and free their results before sampling.
- **Commit failure injection:** `nostro_test_fail_next_commit()` arms a one-shot. `storage_transaction_commit` calls `nostro_test_commit_should_fail()` under `#ifdef NOSTRO_TEST`; when it returns true the function returns false without freeing `tx`, leaving the rollback path to the caller. `nostro_test_rollbacks()` counts `storage_transaction_rollback` calls under `NOSTRO_TEST`.
- **Tag-free counting:** `event_tag_free` increments the counter read by `nostro_test_tag_frees()` once per call. `event_tag_free_all` does not increment it directly, so a list freed through `event_tag_free_all` is counted once at its leaf `event_tag_free` call and a double free of that list is visible as a second increment. `nostro_test_tag_frees_reset()` sets the counter to zero.
- **SIGINT self-raise:** `tests/test_seams.c` implements `nostro_test_sigint_arm_ms(ms)` as a detached thread that sleeps `ms` milliseconds and calls `raise(SIGINT)` in-process, so no console event or second process is needed on Windows. S-1g ships the seam and the test-host build but does not read `NOSTRO_TEST_SIGINT_AFTER_MS` or wire shutdown. S-13 adds the `build/main_test`-only `#ifdef NOSTRO_TEST` startup read that calls `nostro_test_sigint_arm_ms(ms)` and, after the shutdown flush completes, writes `NOSTRO_TEST shutdown_flushed=1` to stdout.
- **Test-host marker:** `build/main_test` only, under `#ifdef NOSTRO_TEST`, prints `NOSTRO_TEST host=test` to stdout once after the configuration validation gate and before `server_run_impl`. `build/main` never emits this line. The marker is compile-gated, not environment-gated, so it identifies the binary rather than a runtime variable.

**Test host:** `nob_build_test_host()` produces `build/main_test(.exe)` from the same host sources and NIP glob as `build/main`, plus `-DNOSTRO_TEST`, `-include tests/test_seams.h`, and `tests/test_seams.c`. `nob_build_host()` never adds any of the three. Every C test binary is built with `-DNOSTRO_TEST`, `-include tests/test_seams.h`, and `tests/test_seams.c`. No production target reads a `NOSTRO_TEST*` variable.

**Relay selection:** `tests/relay.js` resolves the binary from `NOSTRO_TEST_RELAY` (repo-relative or absolute) and defaults to `build/main` (`build/main.exe` on Windows). Only `tests/test_sigint.js` sets it to `build/main_test`; `tests/test_build_gate.js` launches both binaries for AC-40.

### NIP capability composition

- Tests exercise NIP policy hooks through the public registry API: `nip_registry_create()`, `nip_registry_register_providers(registry)`, and `nip_composition_check_publication(registry, connection_id, event, reason, reason_size)`.
- Exact composition signature:
  `bool nip_composition_check_publication(nip_registry_t *registry, uintptr_t connection_id, const event_t *event, char *reason, size_t reason_size);`
- `nip_composition_check_publication` evaluates every registered `NIP_CAP_PUBLICATION_POLICY` with AND semantics and returns false on the first veto.
- A test must not call a NIP’s static `accept_publish` function directly and must not `#include` a `.c` file to reach it. The test binary links `src/nips/nip_capability.c` and the NIP module so the provider constructor fills the registry.

### Configuration

- `relay_config_write_defaults(path)` still refuses to overwrite an existing file and returns false on I/O failure. Its output is complete, parseable JSON containing `limits`, `cache`, `threads`, and `hot_reload`.
- The generated `service_url` stays `wss://relay.example.com`. `relay_config_load` accepts the generated file (it is a JSON object). `relay_config_validate` then rejects it with exactly `service_url: must be set to this relay's public URL (still the placeholder)` (`src/relay/config.c:157-159`).
- First-run behavior: a missing config is generated complete, but the relay does not start until `service_url` is replaced. On the first start the in-memory compiled default is validated before the new file is ever loaded (`src/main.c:196-203,287`), so the process exits `1` with the placeholder error; on the next start the generated file loads and is rejected for the same reason until it is edited. QUICKSTART documents this exact sequence.
- `config.json` no longer carries the unsupported `nip42` block. Unknown keys remain warned, not fatal.

### Storage C API

Current signatures whose behavior changes:

- `bool storage_transaction_commit(storage_transaction_t *tx);`
- `bool storage_delete_events(const storage_event_scope_t *scope, size_t *out_deleted);`
- `bool storage_delete_events_tx(const storage_event_scope_t *scope, storage_transaction_t *tx, size_t *out_deleted);`
- `bool storage_find_ids_by_tags(const char *const *tag_names, const char *const *tag_values, size_t tag_count, char ***ids_out, size_t *count_out);`
- `bool storage_find_events(const storage_event_scope_t *scope, event_t ***out_events, size_t *out_count);`

- `storage_transaction_commit(tx)` ownership changes. Current code frees `tx` on both success and failure (`src/storage.c:1099-1105`). New behavior: on success it frees `tx` and returns true; on failure it returns false, leaves `tx` active and owned by the caller, and the caller must call `storage_transaction_rollback(tx)`. `src/event_cache.c:732-735` is updated accordingly.
- `storage_upsert_replaceable(ev, ...)` and `storage_upsert_addressable(ev, ...)` keep their signatures but route their `BEGIN`/`COMMIT` through `storage_transaction_begin`/`storage_transaction_commit` and call `storage_transaction_rollback` when commit returns false. A failed commit therefore leaves no event and is counted by `nostro_test_rollbacks()`.
- `storage_delete_events(scope, out_deleted)` and `storage_delete_events_tx(scope, tx, out_deleted)` no longer emit `DELETE ... LIMIT/OFFSET`. When `scope->limit > 0`, each selects matching IDs ordered `created_at DESC, id DESC`, skips `scope->offset`, deletes the first `scope->limit`, and returns the number deleted. `_tx` executes inside the caller’s open transaction; `storage_delete_events` wraps the equivalent work on the write connection. `offset > 0` with `limit == 0` returns false without deleting and sets `*out_deleted = 0` for both functions. A scope with no conditions remains rejected for both.
- `storage_find_ids_by_tags` accepts at most 64 distinct tag names and at most 256 SQL bind parameters in total, where binds = one bind per distinct name plus one bind per name/value pair. Inputs beyond either bound return false with `*ids_out = NULL` and `*count_out = 0`; no truncation or overflow. Duplicate names are grouped: values for the same name are OR-ed (`tag_value IN (...)`), and distinct names are AND-ed. Duplicate name/value pairs are deduplicated by the `IN` list. The SQL text is built in a dynamically sized buffer so the 64-name accept boundary is not rejected by the old 4096-byte stack buffer.
- `storage_find_events(NULL, ...)` returns all events. `build_where_clause` initializes `conditions[0]` before its `NULL` early return.
- `param_t.value.number` for time bounds becomes a 64-bit signed integer and is bound with `sqlite3_bind_int64`. Kind values may remain 32-bit.

### NIP-11

- `limitation.max_filters` is added and reports `max_filters_per_subscription`.
- Existing fields (`max_limit`, `max_event_tags`, `max_content_length`, `created_at_*`) keep their meanings.

### NIP-70

- A tag with name `-` and no values (`["-"]`) is a protected tag. It is rejected for unauthenticated publishers exactly like `["-", ...]`.
- New name-only query, declared in `src/protocol/event_tags.h`:

  `bool event_tag_has_name(const event_t *event, const char *name);`

  It returns true when any tag’s element 0 equals `name`, including a tag with no values. `event_tag_has()` keeps its existing value-based semantics, and existing value-based `event_tag_*` functions are unchanged.

### SIGINT

- `SIGINT` requests shutdown through a signal-safe flag. The relay loop observes it, calls the existing shutdown/flush path, and exits `0`. The handler itself performs no allocation, logging, or storage calls.
- The SIGINT path is identical in production and in `build/main_test`; the only difference is that the test host can arm the in-process self-raise.

### Documentation target strings

These exact replacements are required where the owning slice names the file. Line numbers are from the 2026-10-19 tree; matching the current string is authoritative. For the NIP inventory tables, the target is the registry-derived row set: the docs contract computes the expected set from the 23 `NIP_REGISTER` sites and `nip_registry_get_supported_nips()`, then compares README and `docs/INDEX.md` row-for-row. No hard-coded 12-row or 23-row list is duplicated in the test.

| File | Current string | Target string |
|---|---|---|
| `README.md:204` | `single-use challenges` … `replays fail` | `a challenge per connection` … `the challenge stays valid for the connection and AUTH events are accepted within a 600-second window` |
| `README.md:154` | `The relay implements 12 NIPs via the capability interface. Status as of 2026-10-19:` | `The relay implements 23 NIPs via the capability interface. Status as of 2026-10-19:` |
| `README.md:156-169` | the 12-row NIP support table (01, 09, 11, 13, 17, 26, 28, 40, 42, 45, 62, 67) | the 23-row registry-derived table, one row per registered NIP in ascending order, including `\| 70 \| Protected Events \| kind_handler + publication_policy + delivery_policy (protected-event author check) \| ✅ Complete \|` and no NIP-70 row titled Sensitive Content/NSFW |
| `docs/INDEX.md:126-141` | `Implemented NIPs (as of 2026-10-19):` plus the same 12-row table | the same 23-row registry-derived table, compared row-for-row by the docs contract |
| `README.md:254` | `\| Medium \| NIP-66, NIP-70 \| Publish liveness/discovery metadata and enforce protected-event access rules. \|` | `\| Medium \| NIP-66 \| Publish liveness/discovery metadata. \|` |
| `README.md:212-213` | `Protocol policy is isolated under [src/nips](src/nips). \`server.c\` owns the Mongoose event loop, WebSocket framing, subscription lifecycle, and dispatch; NIP modules own protocol-specific decisions.` | `Protocol policy is isolated under [src/nips](src/nips). \`server.c\` owns the Mongoose event loop and WebSocket framing; \`relay.c\` owns dispatch, subscription lifecycle, and policy evaluation; NIP modules own protocol-specific decisions.` |
| `README.md:246` | `\`nob\` compiles the relay and SQLite amalgamation directly. It links the other bundled dependencies from \`thirdparty/\`, which must contain the configured headers and static libraries for mongoose, secp256k1, and OpenSSL. The output executable is \`build/main.exe\`.` | `\`nob\` compiles the relay and SQLite amalgamation directly. It links the other bundled dependencies from \`thirdparty/\`, which must contain the configured headers and static libraries for mongoose and secp256k1. The output executable is \`build/main.exe\`.` |
| `docs/INDEX.md:215` | `first-accept for kind handlers` | `AND across matching kind handlers` |
| `docs/NOSTR.md:251` | `\| REQ too many filters \| \`CLOSED\` "invalid: too many filters" \|` | `\| REQ too many filters \| \`NOTICE\` "error: invalid filter" \|` |
| `docs/NOSTR.md:45` | `- Relay responds with \`CLOSED\`` | `- Relay sends no acknowledgement; the subscription is removed silently.` |
| `docs/QUICKSTART.md:69-70` | `On first run the relay creates \`./config.json\` with defaults if it is missing.` | `On first run the relay creates \`./config.json\` with complete defaults if it is missing. The relay then refuses to start until \`service_url\` is replaced (validation error: "service_url: must be set to this relay's public URL (still the placeholder)").` |
| `docs/API_REFERENCE.md:299` | `char *protocol_serialize_closed(const char *subscription_id, bool ok, const char *reason);` | `char *protocol_serialize_closed(const char *subscription_id, const char *reason);` |
| `docs/API_REFERENCE.md:51` | `MAX_TAGS_SIZE 65536` | `MAX_TAGS_SIZE 1048576 (1 MiB)` |
| `docs/API_REFERENCE.md:119,121,278` | `max_event_tags … 100`, `max_filters_per_subscription … 10`, `PROTOCOL_MAX_FILTERS 10` | `5000`, `16`, `64` |
| `docs/NOSTR_EVENT_STORAGE_SPEC.md:295` | `\`limit\` controls maximum deleted rows (same symmetry as find)` | `\`limit\` > 0 deletes at most \`limit\` rows after \`offset\`, newest first (\`created_at DESC, id DESC\`), for both \`storage_delete_events\` and \`storage_delete_events_tx\`; \`limit\` 0 deletes all matching rows only when \`offset\` is 0` |
| `docs/NOSTR_EVENT_STORAGE_SPEC.md:296` | `\`offset\` skips first N matching events before deleting` | `\`offset\` skips the first N matching events in newest-first order before deleting for both delete functions; \`offset > 0\` with \`limit == 0\` returns false and deletes nothing` |
| `docs/NOSTR_EVENT_STORAGE_SPEC.md:304` | `bool storage_transaction_commit(storage_transaction_t *tx);` | same line plus `// true: frees tx. false: tx stays open; caller must roll back` |
| `docs/NOSTR_EVENT_STORAGE_SPEC.md:834` | `No — AND across all pairs. For OR, caller makes multiple calls.` | `Yes — OR (IN) within values of the same tag name, AND across distinct names. Duplicate pairs are deduplicated.` |
| `docs/NOSTR_EVENT_STORAGE_SPEC.md:854` | `- ❌ Add OR logic to compound tag filter (keep it AND only)` | `- ✅ OR (IN) within one tag name is required; AND across distinct names is preserved` |
| `docs/NOSTR_EVENT_STORAGE_SPEC.md:870` | `- ✅ Test compound tag AND semantics` | `- ✅ Test compound tag OR-within-name / AND-across-names semantics and the 64-name/256-bind bounds` |

## Edge cases

- **Empty input (in scope):** empty filter object, empty database, empty search string, `limit = 0`, no tags, and `storage_find_events(NULL)`. Empty filter returns defaults; empty DB returns zero rows; empty search does not allocate a pattern.
- **Boundary values (in scope):** `limit` 0, 1, 500, 100000, 100001; `find_ids_by_tags` 64 names / 256 binds accepted, 65 names rejected, 257 binds rejected; duplicate name/value pairs accepted and deduplicated; `created_at` at `INT32_MAX`, above it, and negative; 0 versus 1 events for DELETE limit; DELETE `offset = 1` with `limit = 1` deleting only the second-newest event; DELETE `offset > 0` with `limit = 0` rejected for both delete functions; exactly 16 filters versus 17; `max_query_limit` 10 versus requested 100.
- **Unauthorized (in scope):** NIP-70 valueless tag without AUTH is rejected. NIP-42 behavior itself is not changed; only its documentation is corrected.
- **Not found (in scope):** unknown `-test-only` suite exits 1 with a usage message; missing `-test-only` argument exits 2; missing config file is generated complete; missing docs file fails the docs contract test with the path named; deleting zero matching rows returns success with `out_deleted = 0` for both `storage_delete_events` and `storage_delete_events_tx`.
- **Concurrent (in scope):** writer thread versus NIP-40 GC; commit failure while a flush is in flight; SIGINT while cache writes are pending. The GC and shutdown paths must not deadlock.
- **Idempotent replay (in scope):** a second DELETE with the same scope deletes the next newest events rather than erroring; a rollback after a failed commit is safe exactly once; duplicate `CLOSED` sends the same three-element shape; duplicate JSON filter keys are rejected consistently.
- **Legacy skip (in scope):** a suite that exits `0` after printing `SKIP:` is counted as skipped; a suite that exits `0` with no `SKIP:` line is a pass.
- **Config first run (in scope):** generated file is complete JSON but not startable until `service_url` changes; an existing config file is never overwritten.
- **Out of scope:** schema migration, NIP-62 tombstone replay, cross-process SQLite locking, ASan-only double-free detection on Windows, module ABI compatibility, and filesystem-dependent NIP registration order.

## Task slices

All slices are serial in the listed order. Fields are exactly `id`, `depends_on`, `files`, `forbidden`, `test_name`, `command`, `done_when`. Each slice carries exactly one behavior and one AC.

### S-1a Add `-test-only` and the JS suite registry
- id: S-1a
- depends_on: none
- files: `nob.c`, `src_build/nob_common.h`, `src_build/nob_win.c`, `src_build/nob_linux.c`, `tests/suites.txt`, `tests/test_build_gate.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`, `README.md`, `config.json`
- test_name: `build_gate:test_only_runs_named_suite`
- command: `node tests/test_build_gate.js build_gate:test_only_runs_named_suite`
- done_when: `.\nob.exe -test-only test_auth` runs only `tests/test_auth.js` and exits 0; missing argument exits 2; unknown suite exits 1; `tests/suites.txt` lists the nine currently invoked JS suites, not the orphan.

### S-1b Rebuild a stale host before JS suites
- id: S-1b
- depends_on: S-1a
- files: `src_build/nob_common.h`, `tests/test_build_gate.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`, `README.md`, `config.json`
- test_name: `build_gate:test_rebuilds_stale_host`
- command: `node tests/test_build_gate.js build_gate:test_rebuilds_stale_host`
- done_when: a `build/main` older than a relay source is rebuilt before the named JS suite runs, and the output records the rebuild.

### S-1c Report suite exit 77 as a skip
- id: S-1c
- depends_on: S-1b
- files: `nob.h`, `src_build/nob_common.h`, `tests/test_build_gate.js`, `tests/test_hotreload_ws.js`, `tests/test_hotreload_integration.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`, `README.md`, `config.json`
- test_name: `build_gate:skip_exit_code_is_reported`
- command: `node tests/test_build_gate.js build_gate:skip_exit_code_is_reported`
- done_when: the runner sees raw exit 77 instead of `-1`; both hot-reload suites exit 77 on their skip paths; the runner prints `SKIP <suite>: <reason>` and the summary counts skipped separately from passed.

### S-1d Detect legacy `exit 0` + `SKIP:`
- id: S-1d
- depends_on: S-1c
- files: `src_build/nob_common.h`, `nob.h`, `tests/test_build_gate.js`, `tests/fixtures/legacy_skip.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`, `README.md`, `config.json`
- test_name: `build_gate:legacy_skip_is_counted_as_skipped`
- command: `node tests/test_build_gate.js build_gate:legacy_skip_is_counted_as_skipped`
- done_when: `tests/fixtures/legacy_skip.js` exits 0 after printing `SKIP: legacy reason`; the runner invokes that fixture, prints `SKIP <suite>: legacy reason`, counts it skipped, and never contributes it to an unqualified all-passed line.

### S-1e Wire the orphan NIP suite
- id: S-1e
- depends_on: S-1d
- files: `tests/suites.txt`, `tests/test_build_gate.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`, `README.md`, `config.json`, `tests/package.json`
- test_name: `build_gate:orphan_nip_suite_is_wired`
- command: `node tests/test_build_gate.js build_gate:orphan_nip_suite_is_wired`
- done_when: `tests/test_nips_10_12_18_20_25.js` appears exactly once in the registry and is invoked exactly once by `nob -test`.

### S-1f Make npm read the same registry
- id: S-1f
- depends_on: S-1e
- files: `tests/package.json`, `tests/run_suites.js`, `src_build/nob_common.h`, `tests/test_build_gate.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`, `README.md`, `config.json`
- test_name: `build_gate:npm_test_matches_nob_js_suites`
- command: `node tests/test_build_gate.js build_gate:npm_test_matches_nob_js_suites`
- done_when: `npm test` invokes the same ordered suite list as `nob -test`, prints one line per suite, and exits nonzero on failure.

### S-1g Add the test host and test-only seams
- id: S-1g
- depends_on: S-1f
- files: `nob.c`, `nob.h`, `src_build/nob_common.h`, `src_build/nob_win.c`, `src_build/nob_linux.c`, `src/main.c`, `src/storage.c`, `src/protocol/event_tags.c`, `tests/relay.js`, `tests/test_build_gate.js`, `tests/test_seams.h`, `tests/test_seams.c`
- forbidden: `src/relay/**`, `src/transport/**`, `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`, `README.md`, `config.json`
- test_name: `build_gate:test_host_seams_are_test_only`
- command: `node tests/test_build_gate.js build_gate:test_host_seams_are_test_only`
- done_when: `build/main_test` exists and prints `NOSTRO_TEST host=test`; `build/main` prints no such marker; no production compile line defines `NOSTRO_TEST` or links `tests/test_seams.c`; S-1g builds the host and seam objects only and does not read `NOSTRO_TEST_SIGINT_AFTER_MS` or wire SIGINT shutdown (S-13).

### S-2 Correct the CLOSED wire contract
- id: S-2
- depends_on: S-1g
- files: `src/protocol/protocol.c`, `src/protocol/protocol.h`, `src/relay/relay.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/subscriptions/**`, `thirdparty/**`, `docs/**`
- test_name: `closed_frame_has_three_elements`
- command: `.\nob.exe -test-only test_integration`
- done_when: every `CLOSED` frame has three elements with the reason at index 2; all six callers are updated; the unreachable `filter_count == 0` CLOSED arm is removed. Over-limit and malformed REQ stay `NOTICE "error: invalid filter"` and are pinned by S-2b.

### S-2b Pin the over-limit REQ NOTICE
- id: S-2b
- depends_on: S-2
- files: `tests/test_integration.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`
- test_name: `req_over_limit_sends_invalid_filter_notice`
- command: `.\nob.exe -test-only test_integration`
- done_when: a REQ with 17 filters against `max_filters_per_subscription = 16` receives exactly `["NOTICE","error: invalid filter"]`, no `CLOSED`, and creates no subscription; mutant proof recorded in Appendix B.

### S-3a Apply `since` to live delivery
- id: S-3a
- depends_on: S-2b
- files: `src/subscriptions/subscription_manager.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/json_util.c`, `thirdparty/**`, `docs/**`
- test_name: `since_filter_excludes_backdated_live_event`
- command: `.\nob.exe -test-only test_integration`
- done_when: a live event older than `since` is not delivered to the subscription, and an event at or after `since` is delivered.

### S-3b Match NIP-50 extensions against tag values
- id: S-3b
- depends_on: S-3a
- files: `src/subscriptions/subscription_manager.c`, `src/protocol/event_tags.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/json_util.c`, `thirdparty/**`, `docs/**`
- test_name: `nip50_extension_matches_tag_value`
- command: `.\nob.exe -test-only test_integration`
- done_when: `nsfw:true`, `domain:example.com`, and `language:en` match the tag value rather than the tag name; a different value does not match.

### S-4 Make generated config complete
- id: S-4
- depends_on: S-3b
- files: `src/relay/config_file.c`, `tests/test_config.c`, `src_build/nob_common.h`
- forbidden: `src/relay/config.c`, `src/relay/config.h`, `src/storage.c`, `thirdparty/**`, `docs/**`
- test_name: `config_write_defaults_roundtrips_and_validates`
- command: `.\nob.exe -test-only test_config`
- done_when: the generated file is a complete JSON object containing `limits`, `cache`, `threads`, and `hot_reload`; load equals `relay_config_init`; validate fails only with the exact placeholder error; an existing file is still never overwritten.

### S-5a Reject duplicate filter keys
- id: S-5a
- depends_on: S-4
- files: `src/json_util.c`, `tests/test_json_util.c`
- forbidden: `src/storage.c`, `src/subscriptions/**`, `thirdparty/**`, `docs/**`
- test_name: `filter_duplicate_keys_rejected`
- command: `.\nob.exe -test-only test_json_util`
- done_when: duplicate `ids` or `authors` keys return false and the tracked live allocation count returns to the pre-call baseline.

### S-5b Preserve filter limits in the parser
- id: S-5b
- depends_on: S-5a
- files: `src/json_util.c`, `tests/test_json_util.c`
- forbidden: `src/storage.c`, `src/subscriptions/**`, `src/relay/**`, `thirdparty/**`, `docs/**`
- test_name: `filter_limit_preserved_by_parser`
- command: `.\nob.exe -test-only test_json_util`
- done_when: `{"limit":5000}` parses to 5000 and no 500 cap remains in `json_parse_filter`; the test binary links no `relay/config.c`.

### S-5c Guard REQ-time clamp against configured max
- id: S-5c
- depends_on: S-5b
- files: `tests/test_integration.js`
- forbidden: `src/**`, `thirdparty/**`, `docs/**`
- test_name: `req_limit_clamped_to_max_query_limit`
- command: `.\nob.exe -test-only test_integration`
- done_when: with `limits.max_query_limit=10` and `{"limit":100}`, exactly 10 EVENT frames precede EOSE; the test is a guard for the existing `handle_req` clamp (mutant proof in Appendix B).

### S-6a Free the match-collect builder
- id: S-6a
- depends_on: S-5c
- files: `src/subscriptions/subscription_manager.c`, `tests/test_memory.c`, `src_build/nob_common.h`
- forbidden: `src/storage.c`, `src/json_util.c`, `thirdparty/**`, `docs/**`
- test_name: `match_collect_no_builder_leak`
- command: `.\nob.exe -test-only test_memory`
- done_when: `sub_collect_locked` frees its builder on every return path; repeated collect calls return the tracked live count to baseline.

### S-6b Free the NIP-32 `L` list once
- id: S-6b
- depends_on: S-6a
- files: `src/nips/nip32.c`, `src/nips/nip_capability.c`, `src/protocol/event_tags.c`, `tests/test_memory.c`, `src_build/nob_common.h`
- forbidden: `src/storage.c`, `src/json_util.c`, `thirdparty/**`, `docs/**`
- test_name: `nip32_frees_l_tag_once`
- command: `.\nob.exe -test-only test_memory`
- done_when: the `test_memory` link set includes `src/nips/nip_capability.c` and `src/protocol/event_tags.c` so the `test_memory` binary, whose only linked NIP provider is NIP-32, can create a registry, call `nip_registry_register_providers()`, and evaluate NIP-32 through `nip_composition_check_publication()`; a kind-1985 event with `L` frees the list exactly once; the test never calls the static `nip32_accept_publish` and never includes a `.c` file.

### S-6c Release NIP-50 empty tag lists
- id: S-6c
- depends_on: S-6b
- files: `src/subscriptions/subscription_manager.c`, `src/protocol/event_tags.c`, `tests/test_memory.c`
- forbidden: `src/storage.c`, `src/json_util.c`, `thirdparty/**`, `docs/**`
- test_name: `nip50_empty_tag_list_is_freed`
- command: `.\nob.exe -test-only test_memory`
- done_when: a `["nsfw"]` tag evaluated by a `nsfw:false` filter releases its allocation and the tracked live count returns to the pre-loop value.

### S-6d Release the search LIKE term
- id: S-6d
- depends_on: S-6c
- files: `src/storage.c`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `search_query_frees_like_term`
- command: `.\nob.exe -test-only test_storage`
- done_when: `storage_find_events` frees the LIKE pattern before returning and the tracked live count returns to the pre-call value.

### S-7a Fix transaction commit ownership
- id: S-7a
- depends_on: S-6d
- files: `src/storage.c`, `src/storage.h`, `src/event_cache.c`, `tests/test_runtime.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `commit_failure_leaves_transaction_usable`
- command: `.\nob.exe -test-only test_runtime`
- done_when: a failed commit returns false, leaves `tx` open, the subsequent rollback is safe and counted once, and the event cache no longer rolls back a freed pointer.

### S-7b Roll back a failed upsert
- id: S-7b
- depends_on: S-7a
- files: `src/storage.c`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `upsert_commit_failure_rolls_back`
- command: `.\nob.exe -test-only test_storage`
- done_when: a failed replaceable or addressable upsert issues exactly one ROLLBACK, leaves no event, and a subsequent insert succeeds.

### S-8a Handle NULL scope in find
- id: S-8a
- depends_on: S-7b
- files: `src/storage.c`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `null_scope_find_returns_all_events`
- command: `.\nob.exe -test-only test_storage`
- done_when: `storage_find_events(NULL, ...)` returns every inserted event with the correct count; the uninitialized-`conditions[0]` mechanism is recorded as code-review evidence in Appendix B.

### S-8b Enforce find_ids bounds
- id: S-8b
- depends_on: S-8a
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `find_ids_by_tags_enforces_bounds`
- command: `.\nob.exe -test-only test_storage`
- done_when: 64 names/256 binds return true, 65 names and 257 binds return false with empty outputs, two values for the same name return both matching IDs (OR), duplicate identical pairs return the same ID set with no duplicate IDs, and SQL text is dynamically sized so the accept boundary succeeds.

### S-9a Bind 64-bit timestamps
- id: S-9a
- depends_on: S-8b
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `created_at_filter_above_2038`
- command: `.\nob.exe -test-only test_storage`
- done_when: post-2038 bounds are bound with `sqlite3_bind_int64` and round-trip without truncation.

### S-9b Delete newest N without DELETE LIMIT
- id: S-9b
- depends_on: S-9a
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `delete_limit_deletes_newest_n`
- command: `.\nob.exe -test-only test_storage`
- done_when: a delete scope with `limit=2` deletes the two newest of three events in `created_at DESC, id DESC` order and returns 2 for both `storage_delete_events` and `storage_delete_events_tx`, and neither function prepares a `DELETE ... LIMIT/OFFSET` statement.

### S-9c Reject DELETE offset without limit
- id: S-9c
- depends_on: S-9b
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `delete_offset_without_limit_rejected`
- command: `.\nob.exe -test-only test_storage`
- done_when: `offset > 0` with `limit == 0` returns false, deletes nothing, and sets `out_deleted=0` for both `storage_delete_events` and `storage_delete_events_tx`; mutant proof recorded in Appendix B.

### S-9d Delete after offset then limit
- id: S-9d
- depends_on: S-9c
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `delete_offset_skips_newest_before_limit`
- command: `.\nob.exe -test-only test_storage`
- done_when: with three events and `offset=1, limit=1`, both `storage_delete_events` and `storage_delete_events_tx` delete only the second-newest event, keep the newest and oldest, and return 1.

### S-10 Count without the client limit
- id: S-10
- depends_on: S-9d
- files: `src/subscriptions/subscription_manager.c`, `src/storage.c`, `src/storage.h`, `tests/test_integration.js`
- forbidden: `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `count_ignores_client_limit`
- command: `.\nob.exe -test-only test_integration`
- done_when: COUNT returns 600 for 600 matching events with `limit=1` and uses the count path rather than materializing a limited result set.

### S-11a Reject valueless protected tags
- id: S-11a
- depends_on: S-10
- files: `src/nips/nip70.c`, `src/protocol/event_tags.c`, `src/protocol/event_tags.h`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/nips/nip40.c`, `thirdparty/**`, `docs/**`
- test_name: `nip70_rejects_valueless_protected_tag`
- command: `.\nob.exe -test-only test_integration`
- done_when: `["-"]` without AUTH is rejected with the NIP-70 reason and is neither stored nor broadcast; `event_tag_has_name` is declared and implemented.

### S-11b Advertise max_filters in NIP-11
- id: S-11b
- depends_on: S-11a
- files: `src/nips/nip11.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/nips/nip40.c`, `thirdparty/**`, `docs/**`
- test_name: `nip11_advertises_max_filters`
- command: `.\nob.exe -test-only test_integration`
- done_when: `limitation.max_filters` equals the configured `max_filters_per_subscription`.

### S-12 Serialize NIP-40 GC with the writer
- id: S-12
- depends_on: S-11b
- files: `src/nips/nip40.c`, `tests/test_nip40_gc.c`, `src_build/nob_common.h`
- forbidden: `src/runtime/writer.c`, `src/subscriptions/**`, `thirdparty/**`, `docs/**`
- test_name: `nip40_gc_waits_for_write_lock`
- command: `.\nob.exe -test-only test_nip40_gc`
- done_when: the maintenance timer acquires `storage_write_lock` around its find/delete loop, blocks while another thread holds it, and deletes no event while the writer holds the lock.

### S-13 Fix SIGINT shutdown
- id: S-13
- depends_on: S-12
- files: `src/main.c`, `src/transport/server.c`, `src/transport/server.h`, `tests/test_sigint.js`, `tests/suites.txt`
- forbidden: `src/storage.c`, `src/nips/**`, `thirdparty/**`, `docs/**`
- test_name: `sigint_stops_server_loop`
- command: `.\nob.exe -test-only test_sigint`
- done_when: `build/main_test` reads `NOSTRO_TEST_SIGINT_AFTER_MS` and calls `nostro_test_sigint_arm_ms`; the handler sets a signal-safe flag, the loop observes it, the shutdown/flush path runs, `build/main_test` exits 0 within five seconds and prints `NOSTRO_TEST shutdown_flushed=1`.

### S-14a Correct the auth claim
- id: S-14a
- depends_on: S-13
- files: `README.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:auth_claim_matches_code`
- command: `node tests/test_docs_contracts.js docs:auth_claim_matches_code`
- done_when: README states connection-scoped challenge plus 600-second AUTH window and contains no single-use claim.

### S-14b Correct the NIP inventory
- id: S-14b
- depends_on: S-14a
- files: `README.md`, `docs/INDEX.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:nip_inventory_matches_registry`
- command: `node tests/test_docs_contracts.js docs:nip_inventory_matches_registry`
- done_when: README and `docs/INDEX.md` each carry the 23-row registry-derived NIP table, README’s count line reads 23, the supported_nips set matches, NIP-70 is titled Protected Events, and the stale NIP-66/NIP-70 TODO row is corrected.

### S-14c Correct the CLOSED and over-limit docs
- id: S-14c
- depends_on: S-14b
- files: `docs/NOSTR.md`, `README.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:closed_error_contract_matches_code`
- command: `node tests/test_docs_contracts.js docs:closed_error_contract_matches_code`
- done_when: NOSTR and README show the three-element CLOSED, over-limit REQ is NOTICE `error: invalid filter`, CLOSE is silent, and no doc claims over-limit REQ gets CLOSED.

### S-14d Correct config docs
- id: S-14d
- depends_on: S-14c
- files: `docs/QUICKSTART.md`, `config.json`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:config_defaults_match_code`
- command: `node tests/test_docs_contracts.js docs:config_defaults_match_code`
- done_when: sample shows 16 filters/5000 tags plus cache/threads, the first-run text matches the narrowed promise, and `config.json` has no `nip42` block.

### S-14e Correct API reference limits
- id: S-14e
- depends_on: S-14d
- files: `docs/API_REFERENCE.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:api_reference_limits_match_code`
- command: `node tests/test_docs_contracts.js docs:api_reference_limits_match_code`
- done_when: `MAX_TAGS_SIZE` is 1 MiB, `max_event_tags` 5000, `max_filters_per_subscription` 16, `PROTOCOL_MAX_FILTERS` 64.

### S-14f Correct the API reference CLOSED signature
- id: S-14f
- depends_on: S-14e
- files: `docs/API_REFERENCE.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:api_reference_closed_signature_matches_header`
- command: `node tests/test_docs_contracts.js docs:api_reference_closed_signature_matches_header`
- done_when: the doc signature has no `bool ok` and matches `protocol.h` exactly.

### S-14g Correct storage DELETE docs
- id: S-14g
- depends_on: S-14f
- files: `docs/NOSTR_EVENT_STORAGE_SPEC.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:storage_spec_matches_delete_semantics`
- command: `node tests/test_docs_contracts.js docs:storage_spec_matches_delete_semantics`
- done_when: the doc states newest-first delete, limit after offset, and the offset-without-limit rejection for both `storage_delete_events` and `storage_delete_events_tx`.

### S-14h Correct storage commit ownership docs
- id: S-14h
- depends_on: S-14g
- files: `docs/NOSTR_EVENT_STORAGE_SPEC.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:storage_spec_commit_ownership_matches_code`
- command: `node tests/test_docs_contracts.js docs:storage_spec_commit_ownership_matches_code`
- done_when: the doc states success frees `tx` and failure leaves `tx` open for caller rollback.

### S-14i Correct storage tag semantics and bounds docs
- id: S-14i
- depends_on: S-14h
- files: `docs/NOSTR_EVENT_STORAGE_SPEC.md`, `docs/API_REFERENCE.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:storage_spec_tag_bounds_match_code`
- command: `node tests/test_docs_contracts.js docs:storage_spec_tag_bounds_match_code`
- done_when: both docs state OR-within-name / AND-across-names, duplicate-pair dedupe, and the 64-name/256-bind bounds.

### S-14j Correct architecture ownership
- id: S-14j
- depends_on: S-14i
- files: `README.md`, `docs/INDEX.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:architecture_ownership_matches_code`
- command: `node tests/test_docs_contracts.js docs:architecture_ownership_matches_code`
- done_when: README assigns transport to `server.c` and dispatch/lifecycle/policy to `relay.c`; `docs/INDEX.md` says AND across matching kind handlers.

### S-14k Correct build prerequisites
- id: S-14k
- depends_on: S-14j
- files: `README.md`, `docs/QUICKSTART.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:build_prerequisites_match_link_line`
- command: `node tests/test_docs_contracts.js docs:build_prerequisites_match_link_line`
- done_when: README no longer requires OpenSSL and both docs agree with `NOB_OS_LIBS`.

### S-14l Correct test inventory
- id: S-14l
- depends_on: S-14k
- files: `README.md`, `tests/README.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:test_inventory_matches_repo`
- command: `node tests/test_docs_contracts.js docs:test_inventory_matches_repo`
- done_when: no deleted suite is listed, every registry and C suite is listed once, and the documented npm command matches `package.json`.

### S-14m Correct Node version
- id: S-14m
- depends_on: S-14l
- files: `README.md`, `docs/QUICKSTART.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:node_version_matches_lockfile`
- command: `node tests/test_docs_contracts.js docs:node_version_matches_lockfile`
- done_when: both docs require Node `>=20.19` and no Node 18+ claim remains.

### S-14n Correct status claims
- id: S-14n
- depends_on: S-14m
- files: `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec, `tasks.md`, `tests/tasks.md`, `learnings.md`, `INDEX.md`, `.context/**`
- test_name: `docs:status_claims_match_evidence`
- command: `node tests/test_docs_contracts.js docs:status_claims_match_evidence`
- done_when: the named test passes after the scribe close applies the exact `tasks.md`/`tests/tasks.md` target strings; the implementer edits no status file.

### S-14o Correct workflow guidance
- id: S-14o
- depends_on: S-14n
- files: `docs/nip_development_workflow.md`, `README.md`, `tests/test_docs_contracts.js`
- forbidden: `src/**`, `thirdparty/**`, `specs/**` except this spec
- test_name: `docs:workflow_guidance_is_consistent`
- command: `node tests/test_docs_contracts.js docs:workflow_guidance_is_consistent`
- done_when: the JSON-send examples are marked relay-core-only, README has no duplicate Capabilities heading, and every relative README link resolves.

## Open questions

1. **NIP-26 crypto services (N3).** Recommended default: wire `nip26_set_crypto_services` in `nhr_module_init` using host `crypto_sha256` and `crypto_signature_verify`; defer ABI-heavy module work to Phase 2. Phase 1 does not change delegation behavior.
2. **NIP-05 kind-0 policy (N4).** Recommended default: accept kind-0 events without a `nip05` field and validate the field only when present. Current rejection breaks ordinary profiles. Phase 2.
3. **NIP-10/17 content markup (N5).** Recommended default: stop rejecting content containing `<` or `[`; these are ordinary text characters. Phase 2.
4. **Required-tag enforcement (N6).** Recommended default: enforce the required `p`/`e` tags for NIP-17/18/25, or document non-enforcement explicitly. Phase 2.
5. **NIP-62 tombstone (N7).** Recommended default: add a Phase 2 tombstone design with a schema migration, backfill, and rollback plan. Phase 1 explicitly does not add one.
6. **Flush barrier (C7).** Recommended default: require a deterministic red reproducer for `relay_wait_flush` returning with pending cache events. If none is found, record it as unreproduced and defer to Phase 2. Do not fix it speculatively.
7. **Auth challenge behavior (D1).** Recommended default: correct the documentation only; do not change NIP-42 challenge lifetime in Phase 1. If single-use challenges are required, open a separate auth spec with its own tests and rollback.
8. **CI and release scripts (B5).** Recommended default: Phase 2. Phase 1 makes `nob -test` and `npm test` honest locally; CI provider wiring is not a Phase 1 deliverable.

Q6 (DELETE newest-first) and Q7 (reject duplicate filter keys) from the prior draft are closed as fixed contracts in AC-22 and AC-12 and are no longer open questions.

## Phase 2 follow-up

The required next spec is `specs/production-readiness-cleanup/spec.md`. Its backlog is this spec’s Audit Register rows with disposition `DEFER` or phase `P2`, plus the policy decisions in Open questions 1–5 and 8, C7, B4, and B6’s ASan/release-build portion. Phase 2 must carry the dead-code removal, duplication, performance, ABI, NIP-26/05/10/17/18/25/62 policy work, ASan/release-build automation, and CI wiring. This Phase 1 spec adds no Phase 2 slices. Phase 1 closes the release blockers; the complete-audit request closes only after `specs/production-readiness-cleanup/spec.md` executes and its Phase 2 rows are closed.

## Rollback

Phase 1 makes no schema change and no data migration. Code rollback is restoring the previous binary; docs rollback is reverting the documentation commit. S-14a changes no auth behavior and has no rollback beyond the docs commit. S-11a tightens NIP-70 authorization for valueless `-` tags; it adds no storage change, and rollback is binary-only (previously accepted events remain stored). A reviewer that finds an authorization change outside S-11a blocks the change.

Four slices touch data deletion: S-9b changes the bounded-delete limit semantics of `storage_delete_events` and `storage_delete_events_tx`, S-9c adds their offset-without-limit rejection, S-9d adds their offset-then-limit selection, and S-12 changes NIP-40 GC locking. All four are named slices; a reviewer that finds a data-deletion change outside them blocks the change.

**Test snapshots.** Before the first edit of any kind in S-9b, S-9c, S-9d, or S-12, snapshot the exact database the suite opens:

- `tests/test_storage.c` uses `build/test_storage_tmp.sqlite` (`tests/test_storage.c:29`); snapshot it to `build/snapshots/<UTC timestamp>/test_storage_tmp.sqlite`.
- `tests/test_nip40_gc.c` uses `build/test_nip40_gc_tmp.sqlite`; snapshot it to the same directory.
- Record both paths in the implementation notes. Restore by copying the snapshot back to its original path and removing the `-shm`, `-wal`, and `-journal` sidecars. Tests never point at the repository `nostrogotho.sqlite`.

**Production S-9b/S-9c/S-9d deploy gate.** Before deploying the binary that contains S-9b, S-9c, or S-9d, with the relay stopped:

1. Run `sqlite3 nostrogotho.sqlite ".backup 'backups/nostrogotho-pre-s9-<UTC>.sqlite'"` from the deployment root, or, when the SQLite CLI is unavailable, copy `nostrogotho.sqlite` to that exact path with the relay stopped.
2. Verify the backup exists and `PRAGMA integrity_check` returns `ok`.
3. Record the backup path in the release notes.

If the backup is missing or the integrity check does not return `ok`, the deploy is refused (exit 1) and the previous binary keeps running; a binary rollback alone does not restore rows deleted under the new newest-first rule. Restore is: stop the relay, copy the recorded backup over `nostrogotho.sqlite`, remove `-wal`, `-shm`, and `-journal` sidecars, then start the previous binary. S-12 changes no data shape, so binary rollback is sufficient.

S-7a changes transaction ownership and may change when a failed flush is rolled back. It has no schema impact; rollback is binary-only. S-4 only changes generated config output; existing config files are never overwritten, and rollback is binary-only plus deletion of any test-generated file.

No Phase 1 slice introduces a new automatic production deletion. The existing NIP-40 GC still deletes only events whose `expiration` tag says they are expired; S-12 changes its locking, not its selection. NIP-62 tombstones and any other destructive migration are explicitly Phase 2 and must not be added under this spec.

## Scribe close

After S-14m and before the S-14n gate, a scribe (not the implementer or doc-writer) applies these edits. `.context/trinity-summary.md` is evidence only and is not edited; `.context` is not trinity scope. No slice lists these files in `files`.

| File | Current string | Target string |
|---|---|---|
| `tasks.md:56` | `- ✅ Active task NIP-70 complete (Sensitive Content/Protected Events) — see learnings archive / git history; refs: @thirdparty/nips/70.md, @thirdparty/nips/36.md` | `- ✅ Completed NIP-70: Protected Events (kind-agnostic \`-\` tag) — see git history; refs: thirdparty/nips/70.md, thirdparty/nips/36.md` |
| `tests/tasks.md:3` | `## Active Task: P0 - Bring tree to green + DB hygiene + run-all scripts` | `## Closed Task: P0 - Bring tree to green + DB hygiene + run-all scripts` |
| `tests/tasks.md:5` | `### Status: In Progress — S1+S2 closed; next slice S3 (see Slice status)` | `### Status: Closed — completion recorded in specs/production-readiness-audit/spec.md` |
| `learnings.md:84` | `### NIP-42 Missing Challenge TTL & Replay Protection` | `### NIP-42 Challenge Lifetime (documentation corrected)` |
| `learnings.md:87` | `**Resolution**: Production change approved — add challenge expiry + single-use/rotation; packaged under the test-hardening spec` | `**Resolution**: Documentation corrected under specs/production-readiness-audit; challenge lifetime is unchanged in Phase 1.` |
| `INDEX.md:25` | `- \`CMakeLists.txt\` - Build configuration (SUPERSEDED — no CMakeLists.txt at repo root; build via nob, see Build & Test)` | removed |
| `INDEX.md:31` | `- Active spec: none (NIP-28 closed 2026-10-19; production-readiness audit discovery starting)` | `- Active spec: specs/production-readiness-audit/spec.md (Phase 1)` |

The scribe also replaces the root `INDEX.md` “NIPs Implemented” list with the 23-entry registered set from `docs/INDEX.md` (including NIP-05, 10, 12, 18, 20, 25, 32, 38, 51, 67, 70, 88) and removes the line claiming `test_nips_10_12_17_18_20_25.js` (the checked-in file is `test_nips_10_12_18_20_25.js`). The scribe does not invent a “Next Priority” claim: the current tree no longer contains one, and AC-38 only asserts claims that are present. The scribe close is reviewable as an ordinary documentation change, not a task slice, and it is not a place to widen Phase 1 scope.

## Appendix A — Audit Register

Dispositions: `CONFIRMED` = reproduced in code; `NEEDS-RED-TEST` = mechanism plausible but no failing test yet; `POLICY-DECISION` = requires PlanApprove; `DEFER` = recorded, not Phase 1. No `C8`, `S12`, or `N8` finding existed in the discovery handoff; they are not invented here.

| ID | Finding | Evidence | Disposition | Phase / slice |
|----|---------|----------|-------------|---------------|
| C1 | `CLOSED` emits four elements including a boolean | `src/protocol/protocol.c:233-240`; callers `src/relay/relay.c:1351,1385,1397,1409,1432,1447`; test assertion `tests/test_integration.js:654` | CONFIRMED | P1 / S-2 (AC-6) |
| C2 | Live matcher ignores `since`; `sub_can_match_event` has a bogus negative-`created_at` check | `src/subscriptions/subscription_manager.c:737-772,991` | CONFIRMED | P0 / S-3a |
| C3 | Default config writer truncates at `"threads": {` because only the first literal is the format string | `src/relay/config_file.c:464-503`; loader rejects `src/relay/config_file.c:330` | CONFIRMED | P0 / S-4 |
| C4 | `sub_collect_locked` starts a builder and never frees it, including early return paths | `src/subscriptions/subscription_manager.c:1028,1064,1091-1104,1121` | CONFIRMED | P1 / S-6a |
| C5 | NIP-50 compares the first tag value to tag names, so extensions match nothing; empty tag lists are leaked. A NULL-`[1]` crash was not reproduced | `src/subscriptions/subscription_manager.c:852-869,888-897,923-931`; `src/protocol/event_tags.c:17-48` | CONFIRMED (mismatch/leak) / NEEDS-RED-TEST (NULL deref) | P1 / S-3b, S-6c |
| C6 | Filter parser caps every limit at 500 while config/NIP-11 allow more | `src/json_util.c:1074,1119`; `src/relay/config.c:141`; `src/nips/nip11.c:84` | CONFIRMED | P1 / S-5b, S-5c |
| C7 | `relay_wait_flush` returns when no flush is in flight even with pending cache events | `src/relay/relay.c:809-813,1644` | NEEDS-RED-TEST | P2 / Open question 6 |
| S1 | Duplicate `ids`/`authors` keys reuse a count with a fresh array, risking heap overflow; NULL-deref portion not reproduced | `src/json_util.c` filter parser; mechanism confirmed | CONFIRMED (overflow) / NEEDS-RED-TEST (NULL deref) | P0 / S-5a |
| S2 | Commit failure frees transaction, then event cache calls rollback on freed pointer | `src/storage.c:1099-1105`; `src/event_cache.c:732-735` | CONFIRMED | P0 / S-7a |
| S3 | Search `LIKE` pattern is heap-allocated and never released | `src/storage.c:373-381`; comment at `:63-66` claims no owned path | CONFIRMED | P1 / S-6d |
| S4 | `DELETE ... LIMIT/OFFSET` emitted without `SQLITE_ENABLE_UPDATE_DELETE_LIMIT`, in both `storage_delete_events` and `storage_delete_events_tx` | `src/storage.c:1025-1041,1234-1248`; no define in repo | CONFIRMED | P1 / S-9b, S-9c, S-9d |
| S5 | `build_where_clause(NULL)` returns before initializing `conditions[0]` | `src/storage.c:142-144`; callers read `:902,1016` | CONFIRMED | P1 / S-8a |
| S6 | `created_at` cast to 32-bit `int` before `sqlite3_bind_int` | `src/storage.c:71-77,247-274,938,1052` | CONFIRMED | P1 / S-9a |
| S7 | NIP-40 GC deletes on the loop without `storage_write_lock`; writer holds it | `src/nips/nip40.c:62-98`; `src/runtime/writer.c:114-117` | CONFIRMED | P1 / S-12 |
| S8 | `find_ids_by_tags` uses fixed 64-name and 256-bind arrays without bounds checks | `src/storage.c:1525,1542-1575` | CONFIRMED | P1 / S-8b |
| S9 | COUNT materializes through `find_events` with the client limit; `storage_count_events` unused | `src/subscriptions/subscription_manager.c:153-233`; `src/storage.c:953` | CONFIRMED | P1 / S-10 |
| S10 | SIGINT handler is a no-op; `server_stop` is never called | `src/main.c:27-30`; `src/transport/server.c` | CONFIRMED | P1 / S-13 |
| S11 | Replaceable/addressable upsert commit failure returns without `ROLLBACK` | `src/storage.c:1413-1416,1500-1502` | CONFIRMED | P1 / S-7b |
| N1 | NIP-32 frees `all_tags` twice for kind 1985 with an `L` tag | `src/nips/nip32.c:88-96` | CONFIRMED | P1 / S-6b |
| N2 | NIP-70 cannot see valueless `["-"]` because tag lookup returns values only | `src/nips/nip70.c:83-93`; `src/protocol/event_tags.c:17-48,115-151` | CONFIRMED | P0 / S-11a |
| N3 | `nip26_set_crypto_services` has no caller; module build returns false for delegations | `src/nips/nip26.c:28,149-150`; no call site outside the definition | POLICY-DECISION | P2 / Open question 1 |
| N4 | NIP-05 rejects every kind-0 event lacking a `nip05` field | `src/nips/nip05.c:98-101` | POLICY-DECISION | P2 / Open question 2 |
| N5 | NIP-10/17 reject content containing `<` or `[` via a markup heuristic | `src/nips/nip10.c:104-121`; `src/nips/nip17.c:135-149` | POLICY-DECISION | P2 / Open question 3 |
| N6 | Required `p`/`e` tags are comments only in NIP-17/18/25 | `src/nips/nip17.c:152-155,186-188`; `src/nips/nip18.c:107-113`; `src/nips/nip25.c:147-149` | POLICY-DECISION | P2 / Open question 4 |
| N7 | NIP-62 documents that no tombstone is written; requires storage design | `src/nips/nip62.c:156-158` | POLICY-DECISION | P2 / Open question 5 |
| B1 | `nob -test` builds the host only when `build/main` is missing | `src_build/nob_common.h:634-641`; claim `tests/README.md:10-12` | CONFIRMED | P0 / S-1b |
| B2 | Suite exit `0` after a skip is counted as success; runner prints all-passed | `src_build/nob_common.h:561-569`; `tests/test_hotreload_ws.js:31-34,80-84`; `tests/test_hotreload_integration.js:110-118` | CONFIRMED | P0 / S-1c, S-1d |
| B3 | Lockfile requires Node `>=20.19`; README says Node 18+ | `tests/package-lock.json:21,36,48`; `README.md:79` | CONFIRMED | P1 / S-14m |
| B4 | NIP source order comes from `read_entire_dir`; registration prepends | `src_build/nob_common.h:20-35` | CONFIRMED mechanism; no observed divergence | DEFER / P2 |
| B5 | No `scripts/` or `.github/`; `npm test` runs one suite; orphan suite; duplicated lists | `tests/package.json:8-9`; `src_build/nob_common.h:616-626`; glob found no scripts/CI | CONFIRMED | P0/P2 / S-1a, S-1e, S-1f, S-14l; CI P2 |
| B6 | No `-test-only`, no ASan/release build; module links `sqlite3.c` | build files | CONFIRMED | P1/P2 / S-1a; ASan P2 |
| D1 | README claims single-use NIP-42 challenges and replay failure; code keeps a connection challenge and 600s window | `README.md:204`; `src/nips/nip42.c:313,356-360`; `learnings.md:84-87` | CONFIRMED | P1 / S-14a; learnings via scribe close |
| D2 | QUICKSTART first-run promise is broken; checked-in `config.json` has unsupported `nip42` keys | `docs/QUICKSTART.md:69-70`; `config.json:26-29`; `src/relay/config_file.c` | CONFIRMED | P0 / S-4, S-14d |
| D3 | README says 12 NIPs; registry has 23; table omits several | `README.md:154,156-169`; 23 `NIP_REGISTER` sites | CONFIRMED | P1 / S-14b |
| D4 | NOSTR says over-limit `REQ` gets `CLOSED`; code sends `NOTICE "error: invalid filter"`; README agrees with code | `docs/NOSTR.md:251`; `README.md:159`; `src/protocol/parser.c:48-53`; `src/relay/relay.c:1898-1905` | CONFIRMED | P1 / S-14c, S-2b |
| D5 | QUICKSTART sample shows 10 filters/100 tags; code defaults 16/5000; cache/threads fields omitted | `docs/QUICKSTART.md:80,84`; `src/relay/config.c:13,18` | CONFIRMED | P1 / S-14d |
| D6 | Test docs are stale: README omits suites; tests README lists deleted `test_relay.c`; `npm test` runs one suite | `README.md:96-102`; `tests/README.md:86`; `tests/package.json:8` | CONFIRMED | P1 / S-14l |
| D7 | API reference has wrong constants/defaults | `docs/API_REFERENCE.md:51,119,121,278`; `src/nostrogotho.h:34`; `src/relay/config.c:13,18`; `src/protocol/protocol.h:81` | CONFIRMED | P1 / S-14e, S-14f |
| D8 | Storage spec promises DELETE limit/offset and AND-across-all-pairs, contradicting code and its own resolution | `docs/NOSTR_EVENT_STORAGE_SPEC.md:295,823-824,834`; `src/storage.c:1025-1041,1234-1248,1522-1575` | CONFIRMED | P1 / S-14g, S-14h, S-14i |
| D9 | NIP-70 is labeled Sensitive Content/NSFW in tasks; INDEX claim not reproduced | `tasks.md:56`; `.context/trinity-summary.md:37-39` | CONFIRMED (tasks only); `.context` evidence only | P1 / S-14b (README); tasks.md via scribe close |
| D10 | INDEX says first-accept for kind handlers; code ANDs all matching handlers | `docs/INDEX.md:215`; `src/nips/nip_capability.c:149` | CONFIRMED | P1 / S-14j |
| D11 | README says `server.c` owns subscription lifecycle/dispatch, contradicting its own earlier statement | `README.md:161` versus `README.md:212-213` | CONFIRMED | P1 / S-14j |
| D12 | README requires OpenSSL; link line has no OpenSSL, and QUICKSTART correctly says no `libssl-dev` | `README.md:246`; `src_build/nob_common.h:100-111`; `docs/QUICKSTART.md:8` | CONFIRMED (README only) | P1 / S-14k |
| D13 | Status/task contradictions: stale NIP-70 label, non-present “Next Priority”, inconsistent active task | `tasks.md:56`; `tests/tasks.md:3`; `.context/trinity-summary.md:37-47` | CONFIRMED (tasks/tests); “Next Priority” not present; `.context` evidence only | P1 / S-14n; tasks via scribe close |
| D14 | Workflow forbids direct responses but shows direct-send examples; dead root links; duplicate README Capabilities headings | `docs/nip_development_workflow.md:159,248-273`; `README.md:157,184,177-180` | CONFIRMED | P1 / S-14o |

## Appendix B — Verification mechanics

**Baseline.** The handoff records `nob -test` green on 2026-10-19. That result is not evidence for Phase 1 because B1, B2, and B5 make the run unreliable. Re-run the full suite only after S-1a–S-1g and record the new result.

**Red-first rule.** For each correctness AC, run the named test before the fix and capture the failure. If the test is green before the fix, record `UNREPRODUCED` in the implementation notes and drop that fix; do not alter the test to force a failure. The register already marks C7 and the NULL-deref portions of C5 and S1 as needing a red test; the C5/S1 NULL-deref portions are not Phase 1 ACs unless a deterministic failure is reproduced.

**Guard ACs.** AC-22a, AC-41, AC-46, and AC-5 are guards for behavior that already passes or is introduced by the same rewrite. Their red proof is a state-flip mutant applied in the implementation and reverted: remove the explicit offset check (AC-22a), remove the `handle_req` clamp (AC-41), route the over-limit parse rejection to `CLOSED` instead of the `NOTICE` (AC-46), and point `npm test` at two different suite lists (AC-5 parity). Record the mutant, the failing output, and the restored green output. A guard with no mutant proof is recorded as unreproduced.

**UB evidence (code-review, not asserted).** AC-12’s duplicate-key path reuses a count with a freshly allocated array, and AC-19’s NULL-scope path skipped initialization of `conditions[0]`. Both are recorded as code-review findings against the cited lines. The tests assert only observable behavior: AC-12 asserts rejection plus the allocation baseline; AC-19 asserts the all-events result. No Phase 1 test claims “no out-of-bounds write” or “no uninitialized read”.

**Determinism.** Every Phase 1 AC is deterministic on Windows. The only platform-sensitive mechanisms are NIP-40 lock handoff (thread + mutex, no timing assertion), SIGINT (in-process `raise(SIGINT)` from the test host, not a console event), and the storage suites (file-backed `build/*_tmp.sqlite`, not `:memory:`). No AC is moved to Phase 2 for nondeterminism.

**Targeted gate.** Each slice gates on its `command`. The primary evidence is the named test; a slice is not done because the full suite happens to pass. C suites are built by `nob` with the same flags as the relay plus `-DNOSTRO_TEST`; JS suites spawn their own relay and must use isolated databases.

**Suite registry.** `tests/suites.txt` is authoritative for JS suites. `nob -test`, `-test-only`, and `npm test` read it. `test_build_gate.js` and `test_docs_contracts.js` are intentionally not registry entries because they invoke the gate or assert docs; both accept one exact test name as argv[2].

**Test seams.** The seam API is in `tests/test_seams.h`; the implementation is `tests/test_seams.c`. Test binaries are compiled with `-DNOSTRO_TEST -include tests/test_seams.h` and link the seam object. Production host/module/bench builds use none of the three. `build/main_test` prints the compile-gated `NOSTRO_TEST host=test` marker; `build/main` never does. The production host is additionally tested to ignore `NOSTRO_TEST_SIGINT_AFTER_MS` (AC-40); the test host’s SIGINT exit is AC-27. No production behavior depends on an environment variable that only tests set.

**Database isolation.** `tests/test_storage.c` uses `build/test_storage_tmp.sqlite`; `tests/test_nip40_gc.c` uses `build/test_nip40_gc_tmp.sqlite`; JS suites use `test_nostrogotho_<port>.sqlite` under the repo root and remove `-shm`, `-wal`, and `-journal`. Never point a test at `nostrogotho.sqlite`.

**Full gate before handoff.** Run `.\nob.exe -test`, then `npm --prefix tests test`, and confirm the ordered JS suite lists match `tests/suites.txt`. The full gate must print any skips and must not print `TESTS: all suites passed` when a skip occurred.

**Evidence.** Implementation notes record, per AC: command, red output before the fix (or mutant for a guard), green output after, and any `UNREPRODUCED` result. The docs contract test records the file and line it checked for each documentation claim. The scribe close records the exact before/after strings for every file in its table.

## Revision notes

- Added a concrete test-host design: `build/main_test(.exe)` built with `-DNOSTRO_TEST`, `tests/test_seams.h`/`.c`, exact seam names, `tests/relay.js` binary selection through `NOSTRO_TEST_RELAY`, and the suites that use it. AC-40 makes production exclusion testable.
- Narrowed the first-run config promise instead of changing the default URL. AC-11 now executes load and validate and asserts the exact placeholder rejection; S-4 does not touch `config.c`.
- Added the two known skip suites to the gate, changed their skip path to exit 77, added raw-exit-code reporting, and added AC-42 for legacy `exit 0` + `SKIP:` detection.
- Rewrote AC-20 with explicit accept/reject fixtures (64 names/256 binds accepted; 65 names and 257 binds rejected) and duplicate-name OR semantics.
- Split AC-13 into parser preservation (`test_json_util.c`, AC-13) and REQ-time clamp (`test_integration.js`, AC-41).
- Added AC-43/44/45 for API reference CLOSED signature, storage commit ownership, and storage tag semantics/bounds; declared `event_tag_has_name` in `src/protocol/event_tags.h` and added the header to S-11a.
- Routed `tasks.md`, `tests/tasks.md`, `learnings.md`, and root `INDEX.md` to the scribe close; removed them from slice file lists and added exact target strings. `.context/trinity-summary.md` is evidence only and is not edited.
- Made AC-30 unambiguous: over-limit and malformed `REQ` are NOTICE `error: invalid filter`; CLOSED is post-parse only; S-2 removes the unreachable `filter_count == 0` arm.
- Aligned rollback snapshots with `build/test_storage_tmp.sqlite`, added `build/test_nip40_gc_tmp.sqlite`, and pinned the production S-9b/S-9c backup path/command and the refuse-deploy behavior.
- Split S-1, S-2, S-3, S-6, S-7, S-8, S-9, S-11, and S-14 into one-behavior slices with stable `id` fields; removed the `also_tests` grouping exception; folded AC-7 into AC-6 so one test covers one frame-shape behavior.
- Closed Q6 (newest-first DELETE) and Q7 (reject duplicate keys) as fixed contracts and removed their open-question entries.
- Added `## Phase 2 follow-up` naming `specs/production-readiness-cleanup/spec.md` as the required next spec and the Audit Register as its backlog.
- Self-consistency pass: corrected the JS suite count to nine, added `tests/test_build_gate.js` to the S-1b–S-1f file lists, added `src_build/nob_common.h` to S-6b for the test_memory link set, aligned AC-17 with the replaceable/addressable upsert commit paths, and removed `test_docs_contracts` from the `-test-only` examples.
- Self-consistency pass: made AC-15/AC-16 reset their seam counters before sampling, removed the non-observable SQL assertion from AC-22, made AC-5 the sole npm parity AC (AC-4 covers `nob -test` only), and moved the scribe close before the S-14n gate so AC-38 can pass at that gate.
- Self-consistency pass: removed `tests/suites.txt` from S-14a (the docs contract runner is not a registry entry), fixed the AC-5 guard reference, aligned the DELETE documentation target with the offset-without-limit rejection, and added S-9c and S-11a to the rollback notes.
- Second-round critic fixes: AC-40 is now a compile-gated test-host marker test (valid temporary config, marker difference, production ignores the variable), and the SIGINT exit stays with AC-27/S-13; S-1g builds only the host and seams. AC-4/S-1e are narrowed to `nob -test`, with npm parity owned by AC-5/S-1f. AC-15/S-6b evaluate NIP-32 through `nip_registry_register_providers` and `nip_composition_check_publication`, with `nip_capability.c` and `event_tags.c` in the link set. AC-22/AC-22a/AC-33/S-9b/S-9c and the new AC-22b/S-9d cover both `storage_delete_events` and `storage_delete_events_tx`. AC-12/AC-19 drop unobservable UB predicates and record the mechanism as code-review evidence; AC-20 adds same-name OR and duplicate-pair dedupe fixtures; AC-42 uses the checked-in `tests/fixtures/legacy_skip.js`; AC-1 pins exits 2/1; AC-46/S-2b pins the over-limit NOTICE; README’s 12-vs-23 table and NIP-70 label have concrete registry-derived targets; the Phase 2 close condition now requires the cleanup spec.
