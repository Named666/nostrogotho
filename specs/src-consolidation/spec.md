# src/ consolidation, dead-code removal, and defect fixes
slug: src-consolidation
status: revised

## Problem

`src/` carries four kinds of debt that the production-readiness audit only partly covers:

1. **Provably dead code ships in every binary.** Ten file-static NIP response wrappers are defined and never called (`src/nips/nip05.c:30`, `nip10.c:28`, `nip17.c:31`, `nip18.c:29`, `nip25.c:28`, `nip32.c:29`, `nip38.c:31`, `nip51.c:31`, `nip70.c:28`, `nip88.c:30`). An entire OK-coalescing subsystem is unreachable: `connection_session_enqueue_ok` has no caller, so `ok_batch_count` never leaves 0, the 64-entry flush cannot trigger, and the drain call at `src/transport/server.c:70` scans every session on every 10 ms loop tick to do nothing (`src/relay/connection_session.c:288-349`).

2. **Duplicated logic drifts.** `protocol_free_message` (`src/protocol/parser.c:192-226`) is byte-identical to `protocol_message_free` (`src/protocol/protocol.c:11-45`) and `validation_pool.c` calls the copy. However, invalid-filter REQ/COUNT parsing can return false while retaining an allocated, message-owned `rejected_subscription_id`; the canonical destructor only switches on `command`, which remains `UNKNOWN`, so consolidation would remove the old destructor's general cleanup for this field. S-6 must preserve cleanup independently of command, including for failed REQ/COUNT parse outputs. Three lowercase-hex validators exist with different length handling (`src/json_util.c:901`, `src/json_util.c:917`, `src/protocol/event_tags.c:341`). `storage_delete_events` and `storage_delete_events_tx` are two independent transcriptions of the same DELETE builder (`src/storage.c:1152-1219`, `:1360-1404`), and `storage_upsert_replaceable` / `storage_upsert_addressable` are two transcriptions of the same begin-delete-insert-commit sequence (`:1486-1570`, `:1572-1657`). Each pair currently carries the same defect twice.

3. **Confirmed defects remain unfixed.** Both DELETE entry points emit `DELETE ... LIMIT/OFFSET`, which SQLite rejects without `SQLITE_ENABLE_UPDATE_DELETE_LIMIT` (not defined anywhere in the repo), so every limit/offset delete fails at prepare. `storage_find_ids_by_tags` silently truncates at 64 names and writes past `bind_names[256]`/`bind_values[256]` (`:1675-1726`) while its 4 KiB SQL buffer rejects the documented accept boundary. `created_at` bounds are bound with `sqlite3_bind_int`. The search `LIKE` pattern is never freed (`:451`). `sub_collect_locked` starts a JSON builder and never frees it (`src/subscriptions/subscription_manager.c:1093-1152`). The NIP-50 extension checks compare a tag *value* to a tag *name* (`subscription_manager.c:885`, `:921`, `:956`, `:987`), and the empty-tag branch leaks the outer result array (`:899-906`). `matches_filter` checks `until` but not `since` (`:767`), while `sub_can_match_event`'s only `since` check is the dead `created_at < 0` (`:1020`). NIP-70 cannot see a valueless `["-"]` tag at all — `event_tag_get_all` returns zero values for it — so the policy accepts every protected event (`src/nips/nip70.c:81-97`) and delivers it to every connection (`:134-162`). NIP-51 skips its `d`-tag requirement entirely when the event has no tags (`src/nips/nip51.c:78-95`). NIP-11 captures `max_filters` and never emits it (`src/nips/nip11.c:33,77-85,137`). NIP-09 overwrites a successful OK message with `duplicate: already have this event` when the deletion target is missing (`src/nips/nip09.c:283-286`). The filter parser loses `limit` values above 500 and allows duplicate `ids`/`authors` keys that overflow a 16-slot array (`src/json_util.c:1074,1119,1084-1086` + `parse_string_array`). `--debug=2abc` is accepted as level 2 through `atoi` (`src/main.c:77`). `relay_destroy` unloads the NIP module (`nhr_runtime_shutdown` → `nhr_library_close`, `src/nhr.c:599`) before running the registry's lifecycle shutdown hooks (`src/relay/relay.c:842-851`).

4. **Two commit-failure defects sit behind a seam the audit called unprovable.** `storage_transaction_commit` frees `tx` on the failure path as well as on the success path (`src/storage.c:1249-1256`), so `event_cache.c:682-686` calls `storage_transaction_rollback(tx)` on a pointer that was already freed (use-after-free followed by a double `free`). Both upsert sequences return straight out of a failed `COMMIT` without an explicit `ROLLBACK` (`src/storage.c:1563-1566`, `:1650-1653`). A second connection cannot make `COMMIT` fail (WAL takes the write lock at `BEGIN IMMEDIATE`), but a test-owned failing-write VFS can: slices S-40 … S-42.

This matters now because the audit's src-level Phase 1 slices are **not implemented** (CLOSED still has four elements, `since` is still ignored), and its proposed infrastructure (`tests/test_memory.c`, `tests/test_config.c`, `tests/test_nip40_gc.c`, `tests/test_seams.h/.c`, `build/main_test`, `-DNOSTRO_TEST`) does not exist and — for the seams — has been rejected: production code must carry no test hooks. This program therefore instruments **only from the test side**: a test-owned heap sensor (`tests/test_heapcheck.h`, `static` helpers) and a second SQLite connection opened by the test. That same decision also makes the two commit-failure defects fixable **without a production hook**: a test-owned SQLite VFS wrapper is registered as the *default* VFS before `storage_init`, so the production code opens the database through it unchanged, and a single `xWrite` to the `-wal` file returns `SQLITE_IOERR_WRITE` once the test arms it. `synchronous = NORMAL` (`src/storage.c:1867`) means no `xSync` happens on `COMMIT`, so the failure must be a write failure and is exactly one. That gives a deterministic failed `COMMIT` for `storage_transaction_commit` (`:1249-1256`) and for both upsert paths (`:1563-1566`, `:1650-1653`) — slices S-40 … S-42. The one finding that stays unprovable is the NULL-scope `WHERE` builder (`build_where_clause(NULL)`), whose red depends on stack contents.

## In scope

- Production edits **only** under `src/**`.
- `tests/**` edits **only** to add the case named by a slice, one test-owned heap-check header (`tests/test_heapcheck.h`), one test-owned failing-write SQLite VFS (`tests/test_failvfs.c` + `tests/test_failvfs.h`), one new C suite (`tests/test_nip_policies.c`), and the nine new `tests/test_build_gate.js` cases the slices name. An existing suite is edited only where a slice lists it: `tests/test_runtime.c` (S-5, S-6, S-7), `tests/test_storage.c` (S-40 … S-42), `tests/test_json_util.c` (S-34 … S-36), `tests/test_integration.js` (S-23 … S-33), `tests/test_build_gate.js` (every gate slice).
- Build wiring **only** where a new test cannot be built otherwise, in `src_build/nob_common.h`: one `nob_c_tests` entry with its source list for `test_nip_policies` (S-13), and one source-list entry adding `tests/test_failvfs.c` to the existing `nob_storage_test_srcs` (S-40). **No compile-flag change, no `-DNOSTRO_TEST`, no `-include`, no production `#ifdef`.** Flagged in Open question 4.
- Test instrumentation is test-side only: `tests/test_heapcheck.h` defines `static` helpers compiled into the suites that include it; `tests/test_failvfs.c/.h` is a VFS wrapper the test process registers with `sqlite3_vfs_register(&shim, 1)` and unregisters in its own teardown. No production translation unit sees either, `src/**` gains no hook, and no build flag is added.
- Behaviour-neutral removal and consolidation in waves 1 and 2, each consolidation preceded by a characterisation case that pins the current observable output.
- `rejected_subscription_id` is owned by `protocol_message_t`; canonical destruction frees it regardless of command, and callers may use the destructor to release a failed REQ/COUNT parse output when that field is populated. This does not expand cleanup to unrelated parser failure outputs.
- Behavior change only where a bug fix requires it, and only as stated in the acceptance criterion.
- Every defect fix carries a red test first: the named test must fail before the edit and pass after it. Guard cases (behaviour that already passes) carry a recorded mutant instead. If a defect cannot be made to fail deterministically, it is moved to "Out of scope — verified but not fixed" instead of being "fixed blind".
- Reliance on the audit program for anything that is not src/test: config-file writer, host binary and `main_test`, SIGINT harness, NIP-40 GC locking, docs contracts, `npm`/CI wiring.

## Out of scope

- `docs/**`, `README.md`, `config.json`, `tests/README.md`, `tasks.md`: a doc-writer run follows implementation. No documentation claim in this spec is edited here.
- `src/relay/config_file.c` and `src/relay/config.c` (audit S-4 owns the truncated default writer). S-32 only *writes a temp config file from the test*, it does not edit the loader.
- `src/main.c` shutdown/signal handling (audit S-13 owns `main_test` + SIGINT); this program only fixes `--debug` argument validation.
- `src/nips/nip40.c` GC locking (audit S-12; see the deferred table).
- `nob.c` / `-test-only` / suite registry / `npm test` / CI (audit S-1a–S-1f, S-1f is `tests/package.json`). `nob -test-only` selects a **whole suite**; no slice adds per-case selection.
- `docs/NOSTR_EVENT_STORAGE_SPEC.md`, `docs/API_REFERENCE.md`, `docs/NOSTR.md` doc contract tests (audit S-14*).
- CLOSED frame shape and `protocol_serialize_closed` (audit S-2 owns the frame contract; S-6's only `protocol.c`/`protocol.h` edits are to preserve protocol-message destruction ownership).
- Parser cleanup for failure outputs other than the message-owned `rejected_subscription_id`, and changes to the validation-pool failed-parse caller path (the latter's leak predates S-6; this amendment specifies destructor capability, not caller-flow repair).
- The over-limit REQ NOTICE contract (audit S-2b) and REQ-time limit clamp (audit S-5c).
- NIP-05 kind-0 policy, NIP-10/17 markup heuristic, required `p`/`e` tag enforcement, NIP-26 crypto-service wiring, NIP-62 tombstone (audit Phase 2 / Open questions 1–5 of the audit).
- Schema changes, migrations, backfills, or data deletion beyond the `storage_delete_events` semantics this spec changes (S-14–S-16).
- Any new third-party dependency.
- Any test hook in production code: `NOSTRO_TEST`, counters behind `#ifdef`, `-include` shims, a failure-injection knob or environment variable read inside `src/**`, or a test-only accessor added to `src/**`. The failing-write VFS of S-40 adds nothing to `src/**`: it is a test source file that the test process registers as the default VFS and unregisters again.

### Out of scope — verified but not fixed (no deterministic red test)

| Finding | Evidence | Why no slice | Owner |
|---|---|---|---|
| `build_where_clause(NULL)` leaves `conditions[0]` uninitialized, so `storage_find_events(NULL, …)` may build `WHERE <garbage>` | `src/storage.c:220` (early return) precedes `:222` (init) | The red depends on stack contents at the call site; a stack-poisoning prelude is exactly the stack-dependent red rejected for this class of finding. One-line fix stays open. | user decision at PlanApprove |
| `event_tag_get_all` leaves the slot after the last result un-zeroed after `realloc` | `src/protocol/event_tags.c:191-203` | Every caller iterates to `count`; no caller reads the array as NULL-terminated. Hygiene only. | none |
| `nip13_committed_target` / nip62 tag checks run before the `!event` guard | `src/nips/nip13.c:109-114`; `src/nips/nip62.c:122-136` | Composition never passes NULL; no reachable path. | none |
| NIP-62 page scan advances `offset += n` after deleting rows | `src/nips/nip62.c:54-70` | Needs a >512-event fixture to observe; not deterministic enough for one AC. | audit NIP-62 (Phase 2) |
| `relay_create` arms the flush timer before `mg_mgr_init` | `src/relay/relay.c:216`; `src/transport/server.c:45,66` | The manager is zeroed and re-armed; no observable duplicate or crash. | none |
| `sqlite3_open_v2` failure leaves the handle unclosed | `src/storage.c:1849-1857` | The next `storage_init` closes it; no observable failure. | none |
| `storage_find_ids_by_tag` (singular) appears only in comments | `src/storage.h:412`; `src/storage.c:1782` | Comment text, not a symbol. Left for the doc pass. | doc-writer run |
| `escape_like` is public but only exercised by tests | `src/storage.h:468`; `src/storage.c:556-578` | Documented public utility with test coverage; removing it is a contract break with no defect behind it. | doc-writer run |
| Over-long subscription id rejected inside the parser | `src/protocol/parser.c:47` | Already rejected before policy; the reported wrong message is unreachable. | none |
| `ok_batch_size` / `ok_batch_timeout_us` config keys | `src/event_cache.c:272-273`; `src/relay/relay.c:194-195` | Still read; only the hardcoded 64/1000 µs copy is dead (removed by S-4). | none |
| `relay_destroy` runs NIP lifecycle shutdown hooks **after** `nhr_runtime_shutdown` unloads the module they live in | `src/relay/relay.c:842-851`; `src/nhr.c:595-601` | **Absorbed**: the ordering is pinned by S-39 with a source-scan case (no module build needed). Behavioural proof needs a loaded NHR module and is audit hot-reload work. | S-39 (order) / audit hot-reload (behaviour) |

## Supersession

This program is the merged continuation of the src-level portion of `specs/production-readiness-audit/spec.md` (draft, infrastructure mostly unimplemented). On **approval of this spec**, the audit spec's matching slices are marked superseded in place: each gets `status: superseded-by specs/src-consolidation/spec.md` under its heading, and its AC row keeps its test name for traceability. Nothing in the audit spec is edited before approval.

| Audit slice | Audit AC / test name | Disposition | Owner |
|---|---|---|---|
| S-3a | `since_filter_excludes_backdated_live_event` | superseded | S-27 |
| S-3b | `nip50_extension_matches_tag_value` | superseded (split into four) | S-23, S-24, S-25, S-26 |
| S-5a | `filter_duplicate_keys_rejected` | superseded (split into two) | S-34, S-35 |
| S-5b | `filter_limit_preserved_by_parser` | superseded | S-36 |
| S-6a | `match_collect_no_builder_leak` | superseded | S-21 |
| S-6b | `nip32_frees_l_tag_once` | superseded | S-13 |
| S-6c | `nip50_empty_tag_list_is_freed` | superseded | S-22 |
| S-6d | `search_query_frees_like_term` | superseded | S-20 |
| S-7a | `commit_failure_leaves_transaction_usable` | superseded | S-41 |
| S-7b | `upsert_commit_failure_rolls_back` | superseded | S-42 |
| S-8a | `null_scope_find_returns_all_events` | **not taken** — verified, not fixed | user decision at PlanApprove |
| S-8b | `find_ids_by_tags_enforces_bounds` | superseded (split into two) | S-17, S-18 |
| S-9a | `created_at_filter_above_2038` | superseded | S-19 |
| S-9b | `delete_limit_deletes_newest_n` | superseded | S-14 |
| S-9c | `delete_offset_without_limit_rejected` | superseded | S-15 |
| S-9d | `delete_offset_skips_newest_before_limit` | superseded | S-16 |
| S-10 | `count_ignores_client_limit` | superseded | S-28 |
| S-11a | `nip70_rejects_valueless_protected_tag` | superseded | S-29 (and S-30) |
| S-11b | `nip11_advertises_max_filters` | superseded | S-32 |
| S-1a … S-1g | build gate, seams, test host | **stays with audit**, except the seam inventory: `-DNOSTRO_TEST` / `tests/test_seams.h` are rejected here (no production test hooks). The audit's global `malloc`-tracking seam idea is replaced by the test-side sensor of S-1/S-2 for the suites this program touches. | audit |
| S-2, S-2b | CLOSED frame, over-limit NOTICE | **stays with audit** | audit |
| S-4 | config defaults roundtrip | **stays with audit** | audit |
| S-5c | REQ-time limit clamp | **stays with audit** | audit |
| S-12 | NIP-40 GC lock | **stays with audit** (deferred table below) | audit |
| S-13 | SIGINT shutdown | **stays with audit** (deferred table below) | audit |
| S-14a … S-14o | documentation contracts | **stays with audit** (doc-writer run follows this program) | audit |

### Symptom → slice (replaces the handoff B-id crosswalk)

The previous draft carried a B-number crosswalk that contradicted the audit register. It is deleted. The merge decision named these findings by symptom; this is where each one lives now.

| Symptom named in the merge decision | Slice / disposition |
|---|---|
| NIP-32 double free of the `L` list | S-13 |
| NIP-70 protected events (valueless tag, authenticated author) | S-29, S-30 |
| `since` ignored on live delivery | S-27 |
| `sub_collect_locked` builder leak | S-21 |
| NIP-50 extension compares tag value to tag name | S-23 (nsfw), S-24 (domain), S-25 (language), S-26 (sentiment) |
| `--debug` `atoi` | S-37, S-38 |
| transaction freed on failed commit (`event_cache` use-after-free) | S-41 (ownership) and S-42 (upsert rollback), both driven by the test-side failing-write VFS of S-40 |
| DELETE limit / offset | S-14, S-15, S-16 |
| `storage_find_ids_by_tags` bounds | S-17, S-18 |
| NIP-11 `max_filters` (`nip11.c:33,77-85,137`) | **covered by S-32** (emits the configured value, non-default in the test) |
| NIP-40 GC lock (`nip40.c:88`) | **deferred back to audit S-12** — named in the merge decision, but its harness (`tests/test_nip40_gc.c`, concurrent writer) is audit S-1 infrastructure and it calls the DELETE API this program rewrites; running it after this program avoids a double rewrite. Owner: audit S-12. |
| SIGINT shutdown / `main_test` | **deferred back to audit S-13** — needs `build/main_test`, which this program explicitly does not build. Owner: audit S-13. |
| NIP lifecycle shutdown after module unload (`relay.c:842-851`) | S-39 (ordering pinned; behavioural proof deferred to the audit hot-reload work) |

### Deferred back to the audit (visible at PlanApprove)

| Item | Audit slice | Owner | Rationale |
|---|---|---|---|
| NIP-40 GC lock (B40, `nip40.c:88`) | S-12 | audit S-12 | Needs the unimplemented `tests/test_nip40_gc.c` + concurrent-writer harness; consumes the DELETE semantics changed here. |
| SIGINT shutdown exit path (B-adjacent, audit S-13) | S-13 | audit S-13 | Needs `build/main_test`; `-DNOSTRO_TEST` is banned here. |
| Config defaults roundtrip / truncated writer | S-4 | audit S-4 | `config_file.c` is not touched by any slice. |
| REQ-time limit clamp | S-5c | audit S-5c | Depends on the filter parser changes here; rebase after S-36. |
| CLOSED frame shape, over-limit NOTICE | S-2, S-2b | audit | `protocol.c`/`protocol.h` untouched. |
| Docs contracts | S-14a–S-14o | audit doc-writer run | Follows implementation. |
| `tests/test_nip09.c` orphan suite wiring | audit S-1e | audit S-1e | S-33 uses the JS suite; wiring is build-gate work. |

**File-overlap note for approval.** S-13 (audit) and S-37/S-38 (this spec) both edit `src/main.c` in disjoint regions (shutdown/signal vs `--debug` parsing). S-4 (audit) owns `config_file.c`; this spec never edits it. S-12 (audit) and S-14–S-16 (this spec) both concern `storage_delete_events`; this program's version must land first. Whichever program runs second must rebase on the other; the approved order is this program first, audit S-1a–S-1g and S-2/S-2b second.

## Acceptance criteria

**Test-name conventions (no case tables anywhere).**

- **C suites** (`test_storage`, `test_runtime`, `test_nip_policies`): the named case is a `static void <test_name>(void)` function that `main()` calls directly. It prints `PASS: <test_name>` or `FAIL: <test_name>`; the suite exits `1` when any case fails and prints its own summary (`Total: N passed, M failed` in `test_storage`, `<suite>: N passed, M failed` in `test_runtime`).
- **`test_json_util`**: the named case is a `static int <test_name>(void)` registered by `RUN(...)` in `main()` and returning non-zero on pass; it prints its own `PASS: <test_name>` / `FAIL: <test_name>` line. The suite prints `json_util: N passed, M failed` and exits `1` when any case fails.
- `nob -test-only <suite>` runs the **whole suite**; there is no per-case selection anywhere. Red evidence is the `FAIL:` line plus exit code 1.
- **JS suite** (`test_integration`): the named case is the JS function registered in the `TESTS` array. `nob -test-only test_integration` runs the **whole file**; `test_integration.js` only filters by `argv[2]` substring when it is invoked directly, and the slice never relies on that. A failing case prints `FAIL: <function name>: <message>` and the suite exits 1.
- **Gate cases** (`tests/test_build_gate.js`): `node tests/test_build_gate.js <case>` runs exactly that registered case; an unknown name exits 2.
- `new` cases do not exist before their slice; that is the point of the red run. No AC names a case that the slice does not add and no slice names a case an AC does not name.

Line numbers are pre-edit. NIP-50 cases (AC-23–AC-26) assert on **live** delivery: the stored query maps the whole `search` string to a content `LIKE` (`src/storage.c:445-460`), so an extension-only term such as `nsfw:true` cannot match a stored row.

### AC-1 The test-owned heap sensor detects a deliberate leak
- Test: `test_heapcheck_detects_deliberate_leak`
- Slice: S-1
- Given `tests/test_heapcheck.h` exposing `static long long heapcheck_live_bytes(void)` and `static bool heapcheck_verify(void)`. Live bytes are sampled by enumerating **every** heap returned by `GetProcessHeaps()` and summing the busy regions of each; the heap returned by `_get_heap_handle()` is added to the enumerated set when `GetProcessHeaps()` does not already include it. `_MSC_VER` keeps `_CrtMemCheckpoint`/`_CrtMemDifference`/`_CrtCheckMemory`. The glibc path is `mallinfo2().uordblks`, gated on glibc >= 2.33, with a suite skip and exit 77 below that. `HeapWalk(GetProcessHeap())` alone is forbidden: measured on the gate machine, the suite's `malloc` is served by msvcrt's own heap (process heap handle `0000025040c10000` versus `_get_heap_handle()` `0000025041070000`), so the process-heap-only reading reported growth 0 for a 1 MiB `malloc` leak
- Given the sensor is sampled while the test process is single-threaded; any case that starts threads before or during a sample must not use the sensor
- When the case samples the sensor, holds 16 unreachable-but-referenced 64 KiB blocks (1 MiB) without freeing them, samples again, then releases them and samples a third time
- Then the second sample exceeds the first by **at least 1048576 bytes** across all heaps (measured calibration: `growth=1048576`), the third sample is **at most 65536 bytes** above the first (measured calibration: `residual=4096`), and `heapcheck_verify()` is true, proving the sensor can see a leak of this exact size on the toolchain in use; the bounds are absolute bytes, not percentages
- Sensor edge case: the process-heap-only reading is the exact failure mode observed; any future port of the helper must re-run the calibration case before the sensor is trusted
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-2 The heap sensor is stable on a balanced loop
- Test: `test_heapcheck_stable_on_balanced_loop`
- Slice: S-2
- Given the all-heaps sensor from AC-1 and the same process
- Given the sensor is sampled while the test process is single-threaded; any case that starts threads before or during a sample must not use the sensor
- When the case runs 1000 `malloc(64)`/`free` pairs and samples before and after
- Then the absolute delta is at most 64 KiB and `heapcheck_verify()` is true, establishing the noise bound every later leak assertion uses
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-3 The ten unused NIP response wrappers are gone
- Test: `dead_code:unused_nip_send_json_wrappers_removed`
- Slice: S-3
- Given the ten `static void nip*_send_json(connection_id_t, const char *)` definitions listed in Problem 1
- When `tests/test_build_gate.js` scans `src/nips/*.c` for a definition whose name matches `nip[0-9]+_send_json` and is not `nip_template.c`'s placeholder
- Then zero definitions remain; the implementer's report records the pre-edit reference sweep (grep count per symbol, all 1) and `.\nob.exe -test` is green
- Command: `node tests/test_build_gate.js dead_code:unused_nip_send_json_wrappers_removed`

### AC-4 The OK-batch subsystem is gone
- Test: `dead_code:ok_batch_subsystem_removed`
- Slice: S-4
- Given `connection_session_enqueue_ok`, `connection_session_flush_ok_batch`, `connection_session_flush_expired_ok_batches`, the five session fields `ok_batch_ids`, `ok_batch_accepted`, `ok_batch_msgs`, `ok_batch_count`, `ok_batch_deadline_us`, and the drain call inside the `mg_mgr_poll` loop at `src/transport/server.c:70`
- When the gate scans `src/relay/connection_session.c`, `src/relay/connection_session.h`, `src/transport/server.c`
- Then none of the three function names, none of the five field names, and no call to `connection_session_flush_expired_ok_batches` remains (`cmp_ok`/`ok` frame emission is unchanged), and `.\nob.exe -test` is green
- Command: `node tests/test_build_gate.js dead_code:ok_batch_subsystem_removed`

### AC-5 The current protocol message free behaviour is pinned
- Test: `test_characterise_protocol_message_free`
- Slice: S-5
- Given `protocol_parse` produces a REQ message with two filters, a CLOSE message, and an AUTH message with a signed event
- When each is freed through `protocol_free_message` in `src/protocol/parser.c`, as in the historical S-5 pre-refactor run (after S-6 this same case calls `protocol_message_free`; fixtures, assertions, and the recorded baseline are unchanged)
- Then every payload field is released (the heap sensor returns to the pre-parse baseline within the AC-2 noise bound) and the whole `protocol_message_t` is zeroed (`command == 0`, all payload pointers NULL), recorded as the equivalence baseline for S-6
- Suite: `test_runtime` · Command: `.\nob.exe -test-only test_runtime`

### AC-6 One implementation of the protocol message free with preserved ownership
- Test: `test_protocol_message_free_preserves_owned_state`
- Slice: S-6
- Given the recorded AC-5 successful REQ (two filters), CLOSE, and AUTH (signed event) baseline and a single-threaded process with the AC-1/AC-2 heap sensor
- When `test_protocol_message_free_preserves_owned_state` frees those successful parse outputs through `protocol_message_free`, then parses and frees 4096 each of parser-valid invalid-filter REQ and COUNT frames (`["REQ","rejected-req-0001",{"limit":-1}]` and `["COUNT","rejected-count-0001",{"limit":-1}]`) through `protocol_message_free`
- Then the successful-message fields and struct-zeroing match the AC-5 baseline exactly, and each invalid parse returns false with its exact `rejected_subscription_id` populated and `command == PROTOCOL_CMD_UNKNOWN`; each free zeros the entire struct, and the live-byte sample after the loops is at most 65536 bytes above the pre-loop baseline. The case cleans up outstanding messages on failure. The red-first omission mutant removes the canonical rejected-ID free and must fail with live-byte growth greater than 65536 bytes; either parser fixture failing to produce its rejected ID fails the case. The case passes after `protocol_message_free` is the sole destructor implementation and frees the ID regardless of command.
- Suite: `test_runtime` · Command: `.\nob.exe -test-only test_runtime`
- **Characterisation first:** only AC-5's fixtures, assertions, and recorded baseline remain unchanged; its free call switches to `protocol_message_free` inside S-6. The case must be added and green before S-6 and remains the recorded successful-message equivalence baseline; this new runtime case independently reasserts that baseline while covering failed-parse ownership.

### AC-7 The current hex-validator accept/reject vectors are pinned
- Test: `test_characterise_hex_validator_vectors`
- Slice: S-7
- Given `json_parse_filter` for `ids`/`authors` values of lengths 63, 64, 65, 128, uppercase hex, and non-hex; and `event_tags_collect_indexed` over an event carrying `["e",<64 lowercase>]`, `["e",<64 uppercase>]`, `["e",<63 chars>]`, `["p",<64 lowercase>+"x"]`
- When each predicate runs
- Then the accepted/rejected sets are recorded exactly as today (filter: only 64-char lowercase accepted; index: only the 64-char lowercase `e` value indexed), giving S-8 an equivalence baseline for all three call sites
- Suite: `test_runtime` · Command: `.\nob.exe -test-only test_runtime`

### AC-8 One lowercase-hex validator
- Test: `consolidation:single_lowercase_hex_validator`
- Slice: S-8
- Given `is_hex_64`, `is_lower_hex` (`src/json_util.c`) and `event_tags_is_hex64` (`src/protocol/event_tags.c`)
- When the gate scans the sources for length-and-charset hex predicates
- Then `json_util_is_lower_hex` is the only hex predicate: declared once in `src/json_util.h`, defined once in `src/json_util.c`, `is_hex_64` and `event_tags_is_hex64` are gone, `event_tags.c` calls it with `strlen(value) == 64` and an explicit length, and `test_characterise_hex_validator_vectors` plus `test_json_util` pass with no change in accepted/rejected fixtures
- Command: `node tests/test_build_gate.js consolidation:single_lowercase_hex_validator`
- **Characterisation first:** AC-7's case must be added and green before this refactor starts.

### AC-9 The current DELETE outcomes are pinned
- Test: `test_characterise_delete_scope_outcomes`
- Slice: S-9
- Given a fresh temp DB with four events: kind-1 at `t=300` (id `A`), kind-1 at `t=200` (`B`), kind-1 at `t=100` (`C`), kind-2 at `t=400` (`D`), and these six scopes: (i) `kind=1` only, (ii) `kind=1, limit=1`, (iii) `kind=1, offset=1, limit=0`, (iv) `kind=1, offset=1, limit=1`, (v) `has_created_at_at_or_after=1, created_at_at_or_after=150, has_created_at_before=1, created_at_before=250`, (vi) empty scope
- When `storage_delete_events` and `storage_delete_events_tx` (inside a transaction the test commits) each run against a freshly rebuilt fixture
- Then the recorded outcome vector is exactly today's: (i) both true, 3 deleted; (ii) both false, 0 deleted (prepare fails on `LIMIT`); (iii) both false, 0; (iv) both false, 0; (v) both true, 1 deleted (`B`); (vi) both false, 0; with `PRAGMA integrity_check` = `ok` and the expected `SELECT COUNT(*) FROM event` after each call
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`
- **No stored data of value is touched:** the fixture lives in `build/test_storage_tmp.sqlite`, deleted and recreated at the start of every suite run.

### AC-10 One DELETE implementation
- Test: `consolidation:single_delete_implementation`
- Slice: S-10
- Given the duplicated terminal builder in `storage_delete_events` (`src/storage.c:1168`) and `storage_delete_events_tx` (`:1378`)
- When the gate scans `src/storage.c` for the literal builder text `DELETE FROM event WHERE %s`
- Then that literal appears exactly once, in one internal helper; both public entry points delegate to it (the `_tx` variant from inside the caller's transaction, the non-`_tx` variant with no `BEGIN`/`COMMIT` of its own); the four fixed-shape statements at `:507`, `:762` (id deletes), `:1418` (replaceable sweep) and `:1448` (addressable sweep) are untouched; and `test_characterise_delete_scope_outcomes` is still green
- Command: `node tests/test_build_gate.js consolidation:single_delete_implementation`
- **Characterisation first:** AC-9's case must be added and green before this refactor starts.

### AC-11 The current upsert visibility is pinned
- Test: `test_characterise_upsert_visibility`
- Slice: S-11
- Given a fresh temp DB and two replaceable events (same pubkey, kind 10000, `t=100` then `t=200`), two addressable events (kind 30000, `d=a`, `t=100` then `t=200`), one addressable event with `d=b`, and one exact re-insert of an existing id
- When `storage_upsert_replaceable` and `storage_upsert_addressable` run
- Then the visible rows are recorded exactly as today: replaceable keeps only `t=200`; `d=a` keeps only `t=200`; `d=b` coexists; the re-insert returns `STORAGE_DUPLICATE` and changes no row; `PRAGMA integrity_check` = `ok` and `SELECT COUNT(*) FROM event` matches
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-12 One upsert implementation
- Test: `consolidation:single_upsert_implementation`
- Slice: S-12
- Given the duplicated replaceable/addressable sequences (`src/storage.c:1486-1570`, `:1572-1657`)
- When the gate scans `src/storage.c` for the upsert `INSERT INTO event` bind sequence
- Then the literal `INSERT INTO event (id, pubkey, created_at, kind, tags, content, sig) VALUES (?, ?, ?, ?, ?, ?, ?)` appears exactly twice in `src/storage.c` (once in `storage_insert_event`, once in the new shared helper), down from three; the shared helper performs begin → delete-superseded → insert → index → commit; both public upserts delegate to it with a "previous event selector" (kind-only or kind+`d`); and `test_characterise_upsert_visibility` is still green
- Command: `node tests/test_build_gate.js consolidation:single_upsert_implementation`
- **Characterisation first:** AC-11's case must be added and green before this refactor starts.

### AC-13 NIP-32 frees the `L` list once
- Test: `test_nip32_frees_l_tag_once`
- Slice: S-13
- Given a registry from `nip_registry_create()` filled by `nip_registry_register_providers()` whose linked providers include NIP-32, a kind-1985 event with `["L","namespace"]`, and the heap sensor from `tests/test_heapcheck.h` included in this suite
- When `nip_composition_check_publication` evaluates the publication policies 1000 times (same event, no rebuild) and the sensor is sampled before and after
- Then every call returns true, the live-bytes delta is at most 64 KiB, the process does not abort, and `HeapValidate(GetProcessHeap(), 0, NULL)` returns non-zero (`TRUE`) both before the loop and after the last call
- Red evidence (the implementer quotes it verbatim): pre-fix the loop frees the `L` list twice per iteration (`src/nips/nip32.c:89` then `:95`) and must produce exactly one of (a) `HeapValidate(GetProcessHeap(), 0, NULL) returned 0 after iteration <k>` with the smallest failing `k <= 1000` recorded, or (b) an abnormal termination before iteration 1000 with its exit code recorded (`3221226356` = `0xC0000374` `STATUS_HEAP_CORRUPTION`, or the CRT `abort` exit `3`). `heapcheck_verify()` is **not** acceptable evidence here: on a non-`_MSC_VER` build it is a constant `true` (see the `tests/test_heapcheck.h` contract in Public contracts). If neither (a) nor (b) reproduces, stop, report the raw output and mark the slice `blocked`; do not raise the iteration count to force a crash and do not report the slice green.
- Scope: `HeapValidate` is a Win32 call, so Windows is the authoritative gate for this case; on a non-Windows host the case reports skip (exit 77), and per Verification a skip is not evidence of a fix. No ASan build is added by this program.
- Suite: `test_nip_policies` · Command: `.\nob.exe -test-only test_nip_policies`

### AC-14 DELETE limit deletes the newest N
- Test: `test_delete_limit_deletes_newest_n`
- Slice: S-14
- Given the AC-9 fixture and a scope with `kind=1, limit=2, offset=0` (a filter is mandatory: an empty scope is still rejected)
- When `storage_delete_events` runs, and separately `storage_delete_events_tx` runs inside a transaction the test commits
- Then each deletes `A` and `B`, keeps `C` and the kind-2 `D`, returns 2; `PRAGMA integrity_check` is `ok`; `SELECT COUNT(*) FROM event` is 2 after (4 before); and the committed `_tx` delete leaves no open transaction
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-15 DELETE offset without limit is rejected
- Test: `test_delete_offset_without_limit_rejected`
- Slice: S-15
- Given the AC-9 fixture and a scope with `kind=1, offset=2, limit=0`
- When each delete entry point runs (the `_tx` variant inside a transaction the test commits)
- Then each returns false, sets `*out_deleted = 0`, no row is removed (`COUNT(*)` is 4 before and after, `integrity_check` = `ok`); the explicit rejection is in the shared helper and precedes SQL construction (recorded by source read; no runtime symbol exists for it)
- Fixture arithmetic (stated so the mutant below has an exact expectation): kind-1 rows newest-first are `A(300)`, `B(200)`, `C(100)`; `offset=2` therefore skips `A` and `B` and leaves exactly one row, `C`, in scope. `D` (kind 2) is never in scope.
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`
- **Guard:** the behavioural half already passes because today's `OFFSET`-without-`LIMIT` statement fails at prepare. Mutant proof required: remove the explicit rejection **and** have the helper treat `limit == 0` as unlimited (`LIMIT -1 OFFSET <offset>`), re-run, record `FAIL: test_delete_offset_without_limit_rejected` with **1 row removed (`C`)** — `A`, `B` and `D` still present, `COUNT(*)` 4 → 3 — then restore. Removing the rejection alone is not a valid mutant: the offset-only statement would still fail at prepare.

### AC-16 DELETE applies offset before limit
- Test: `test_delete_offset_skips_newest_before_limit`
- Slice: S-16
- Given the AC-9 fixture and a scope with `kind=1, offset=1, limit=1`
- When each delete entry point runs
- Then each deletes only `B`, keeps `A` and `C` (and `D`), returns 1; `integrity_check` is `ok`; `COUNT(*)` is 3 after (4 before)
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-17 find_ids rejects anything past its bounds
- Test: `test_find_ids_by_tags_rejects_over_bounds`
- Slice: S-17
- Given fixture events tagged `t=v1`, `t=v2` with two known ids, then (a) 64 distinct names with 3 values each (64 name binds + 192 value binds = 256), (b) 65 distinct names, (c) one name with 256 values (1 name bind + 256 value binds = 257)
- When `storage_find_ids_by_tags` runs for each
- Then (a) returns true with the expected id set; (b) and (c) return false with `*ids_out == NULL` and `*count_out == 0` (no truncation, no partial results, no write past `bind_names`/`bind_values`)
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`
- **Guard in (b):** pre-fix the fixed 4 KiB SQL buffer already makes 65 names return false, so (b)'s meaningful proof is a post-rewrite mutant (drop the 64-name bound; (b) then returns true with 65-name results). The red evidence for S-17 comes from (a) — a 64-name scope the contract accepts is rejected by the 4 KiB buffer — and (c) — 257 binds overflow the 256-slot arrays.

### AC-18 find_ids matches any value within one name
- Test: `test_find_ids_by_tags_matches_any_value_per_name`
- Slice: S-18
- Given fixture events tagged `t=v1`, `t=v2`, `t=v3` with three known ids
- When called with names `{t,t,t}` and values `{v1,v2,v1}` (two pairs share a name, one pair is repeated verbatim)
- Then the result contains the ids for `v1` and `v2`, each once (OR within a name, duplicate pairs deduplicated), and no id repeats
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`
- **Pin:** this already passes; it is recorded as an equivalence baseline for S-17's rewrite with a mutant proof (change the per-name join from `IN` to `AND`, record the red, restore).

### AC-19 created_at bounds survive 2038
- Test: `test_created_at_filter_above_2038`
- Slice: S-19
- Given a fresh temp DB with a kind-1 event at `created_at = 100` and one at `created_at = INT32_MAX + 1`, and a scope `has_created_at_at_or_after=1, created_at_at_or_after=INT32_MAX + 1`
- When `storage_find_events` runs
- Then exactly one event is returned and it is the `INT32_MAX + 1` event, re-read by id it still carries `created_at = INT32_MAX + 1`; pre-fix the 32-bit bind wraps negative and both events come back
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-20 The search LIKE pattern is released
- Test: `test_search_query_frees_like_term`
- Slice: S-20
- Given a scope with `kind=1` and a 512-byte `search` term, and the heap sensor
- When `storage_find_events` runs 1000 times and each result set is freed
- Then every call returns true and the live-bytes delta is at most 64 KiB; pre-fix the `malloc` at `src/storage.c:451` leaks 1000 × 515 B ≈ 515 KiB. `sqlite3_memory_used()` is sampled as a secondary assertion but is not the sensor: the leaked buffer is plain `malloc`, invisible to SQLite's allocator
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-21 The match-collect builder is released
- Test: `test_match_collect_no_builder_leak`
- Slice: S-21
- Given one subscription in a manager and one matching event, and the heap sensor
- When `subscription_manager_match_collect` runs 1000 times and each delivery set is freed
- Then the live-bytes delta is at most 64 KiB; pre-fix the `json_builder_start` at `src/subscriptions/subscription_manager.c:1093` leaks `JSON_BUILDER_BUFFER_SIZE` (4096 B, `src/json_util.h:33`) per call ≈ 4 MiB
- Suite: `test_runtime` · Command: `.\nob.exe -test-only test_runtime`

### AC-22 NIP-50 empty tag lists are released
- Test: `test_nip50_empty_tag_list_is_freed`
- Slice: S-22
- Given an event with the valueless tag `["nsfw"]`, a `search: "nsfw:false"` filter, and the heap sensor
- When `event_matches_filter` evaluates it 5000 times
- Then the live-bytes delta is at most 64 KiB; pre-fix `event_tag_get_all` returns a non-NULL outer array with `tag_count == 0` and the `else` branch at `:899-906` never frees it
- Suite: `test_runtime` · Command: `.\nob.exe -test-only test_runtime`

### AC-23 NIP-50 nsfw matches the tag value
- Test: `testNip50NsfwExtensionMatchesTagValue`
- Slice: S-23
- Given relay port 7494, an open live subscription whose only filter is `{search: "nsfw:true"}`, and a publisher connection
- When an event carrying `["nsfw","true"]` is published and then an event carrying `["nsfw","false"]` is published
- Then the first is delivered on the live subscription and the second is not; assertion texts: `nsfw=true must deliver`, `nsfw=false must not deliver`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-24 NIP-50 domain matches the tag value
- Test: `testNip50DomainExtensionMatchesTagValue`
- Slice: S-24
- Given relay port 7495, an open live subscription whose only filter is `{search: "domain:example.com"}`, and a publisher connection
- When an event carrying `["domain","example.com"]` is published and then an event carrying `["domain","other.example"]` is published
- Then the first is delivered on the live subscription and the second is not; assertion texts: `domain match must deliver`, `domain mismatch must not deliver`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-25 NIP-50 language matches the tag value
- Test: `testNip50LanguageExtensionMatchesTagValue`
- Slice: S-25
- Given relay port 7496, an open live subscription whose only filter is `{search: "language:en"}`, and a publisher connection
- When an event carrying `["language","en"]` is published and then an event carrying `["language","fr"]` is published
- Then the first is delivered on the live subscription and the second is not; assertion texts: `language match must deliver`, `language mismatch must not deliver`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-26 NIP-50 sentiment matches the tag value
- Test: `testNip50SentimentExtensionMatchesTagValue`
- Slice: S-26
- Given relay port 7497, an open live subscription whose only filter is `{search: "sentiment:positive"}`, and a publisher connection
- When an event carrying `["sentiment","positive"]` is published and then an event carrying `["sentiment","negative"]` is published
- Then the first is delivered on the live subscription and the second is not; assertion texts: `sentiment match must deliver`, `sentiment mismatch must not deliver`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-27 since applies to live delivery
- Test: `testSinceFilterExcludesBackdatedLiveEvent`
- Slice: S-27
- Given relay port 7498 and a live subscription with `since = now - 100`
- When an event dated `now - 200` is published and then an event dated `now - 100` is published
- Then the first is not delivered and the second is; assertion texts: `backdated event must not be delivered`, `event at since must be delivered`; and `until` filtering is unchanged (the existing suite stays green)
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-28 COUNT ignores the client limit
- Test: `testCountIgnoresClientLimit`
- Slice: S-28
- Given relay port 7499 and five stored kind-1 events from one pubkey
- When a COUNT request is sent for `{kinds:[1], authors:[<pubkey>], limit:1}`
- Then the COUNT frame reports `count === 5` and no EVENT frame for that subscription precedes it; assertion text: `COUNT must ignore the client limit`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-29 An unauthenticated valueless protected tag is rejected
- Test: `testNip70RejectsValuelessProtectedTag`
- Slice: S-29
- Given relay port 7500 and an unauthenticated connection
- When it publishes a kind-1 event carrying `["-"]`
- Then the OK frame is `false` with the existing NIP-70 reason (`NIP-70: Protected event (with [-] tag) must be published by its authenticated author via NIP-42 AUTH flow`), the event is not stored (a follow-up REQ returns no EVENT), and it is not broadcast; assertion text: `valueless [-] tag must be rejected`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-30 An authenticated author may publish a protected event
- Test: `testNip70AcceptsAuthenticatedAuthorProtectedEvent`
- Slice: S-30
- Given relay port 7501, a connection authenticated as pubkey `P`, and a second connection authenticated as `Q`
- When `P` publishes a kind-1 event carrying `["-"]` and both connections hold a `{kinds:[1]}` subscription
- Then the OK frame is true, the event is stored (a follow-up `{ids:[<event id>]}` REQ from `P` returns it), `P`'s connection receives it live and `Q`'s does not; assertion texts: `author OK must be true`, `author must receive protected event`, `other pubkey must not receive protected event`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-31 A tagless list event is rejected
- Test: `testNip51RejectsTaglessListEvent`
- Slice: S-31
- Given relay port 7502
- When a kind-30000 event with `tags: []` is published, then a kind-30000 event carrying `["d","x"]`
- Then the first OK frame is false with the existing NIP-51 `d`-tag reason and the second is true; assertion texts: `tagless list event must be rejected`, `["d","x"] list event must be accepted`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-32 NIP-11 advertises the configured max_filters
- Test: `testNip11AdvertisesMaxFilters`
- Slice: S-32
- Given a generated temp config `build/test_nip11_max_filters.json` (full shape of `config.json`, `limits.max_filters_per_subscription` set to **7**, `service_url` set to `ws://127.0.0.1:7503`) and a relay started with `["--config", "build/test_nip11_max_filters.json"]` on port 7503 (the harness also passes `-service-url ws://127.0.0.1:7503`)
- When the information document is fetched from `http://127.0.0.1:7503/` with `Accept: application/nostr+json`
- Then `limitation.max_filters === 7`; the default is 16 (`src/relay/config.c:13,77`), so a hardcoded 16 fails; assertion text: `limitation.max_filters must be 7`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-33 A NIP-09 miss does not claim a duplicate
- Test: `testNip09TargetMissKeepsOkWithoutDuplicateMessage`
- Slice: S-33
- Given relay port 7504 and a kind-5 event whose `e` tag names an id that is not stored
- When it is published on a fresh connection and then republished
- Then the first OK is true with an empty message and the second is false with `duplicate: already have this event`; assertion texts: `miss must keep an empty OK message`, `republish must report duplicate`
- Suite: `test_integration` (whole file) · Command: `.\nob.exe -test-only test_integration`

### AC-34 A duplicate `ids` key is rejected
- Test: `test_filter_duplicate_ids_key_rejected`
- Slice: S-34
- Given `{"ids":["<64 hex>"],"ids":["<64 hex>"]}`
- When `json_parse_filter` parses it
- Then it returns false with `ids_count == 0`, while the same key once parses successfully with `ids_count == 1`
- Suite: `test_json_util` · Command: `.\nob.exe -test-only test_json_util`

### AC-35 A duplicate `authors` key is rejected
- Test: `test_filter_duplicate_authors_key_rejected`
- Slice: S-35
- Given `{"authors":["<64 hex>"],"authors":["<64 hex>"]}`
- When `json_parse_filter` parses it
- Then it returns false with `authors_count == 0`, while the same key once parses successfully with `authors_count == 1`
- Suite: `test_json_util` · Command: `.\nob.exe -test-only test_json_util`

### AC-36 An explicit limit is preserved
- Test: `test_filter_limit_preserved_by_parser`
- Slice: S-36
- Given `{"limit":5000}` and `{"kinds":[1]}`
- When `json_parse_filter` parses each
- Then the first yields `limit == 5000`, the second keeps the documented default of 500, and no 500 clamp applies to an explicit value
- Suite: `test_json_util` · Command: `.\nob.exe -test-only test_json_util`

### AC-37 A debug level with trailing garbage is rejected
- Test: `cli:debug_level_rejects_trailing_garbage`
- Slice: S-37
- Given `build\main.exe -database build\test_cli_debug.sqlite -port 7505 -service-url ws://127.0.0.1:7505 --debug=2abc` started from the repository root (the `-service-url` value overrides the `config.json:4` placeholder that `src/relay/config.c:157` rejects)
- When it starts
- Then it exits non-zero within 5 s, writes a log line containing `--debug: invalid level '2abc' (must be 0-3)`, and never binds port 7505; the case always terminates any process it spawned
- Command: `node tests/test_build_gate.js cli:debug_level_rejects_trailing_garbage`

### AC-38 A valid debug level still starts
- Test: `cli:debug_level_accepts_valid_level`
- Slice: S-38
- Given `build\main.exe -database build\test_cli_debug.sqlite -port 7506 -service-url ws://127.0.0.1:7506 --debug=2` started from the repository root
- When it starts
- Then it is still running after 1500 ms (it bound port 7506), and the case kills it and removes `build\test_cli_debug.sqlite*`
- Command: `node tests/test_build_gate.js cli:debug_level_accepts_valid_level`
- **Guard:** this already passes; mutant proof required (reject every value whose string is not exactly `"0"`–`"3"` including `"2"`, record the red, restore).

### AC-39 NIP lifecycle shutdown runs before the module is unloaded
- Test: `hot_reload:shutdown_hooks_run_before_module_unload`
- Slice: S-39
- Given `relay_destroy` in `src/relay/relay.c`
- When the gate extracts the body of `relay_destroy` and locates `nip_composition_run_shutdown` and `nhr_runtime_shutdown`
- Then both calls are present and `nip_composition_run_shutdown` precedes `nhr_runtime_shutdown`; pre-fix it is at `:850` after `:843`
- Command: `node tests/test_build_gate.js hot_reload:shutdown_hooks_run_before_module_unload`

### AC-40 The test-side failing-write VFS fails exactly one WAL write
- Test: `test_failvfs_fails_wal_commit_once`
- Slice: S-40
- Given `tests/test_failvfs.c/.h` wrapping the previously registered default `sqlite3_vfs` (`sqlite3_vfs_find(NULL)`) and registered with `sqlite3_vfs_register(&failvfs_vfs, 1)`, `failvfs_is_default()` true, and a test-owned database opened through it with `PRAGMA journal_mode = WAL` (the mode `storage_init` sets at `src/storage.c:1866`)
- When the case runs `BEGIN IMMEDIATE`, one write inside the transaction, `failvfs_arm()`, then `COMMIT`
- Then the `COMMIT` fails (`sqlite3_exec` returns non-`SQLITE_OK` and `sqlite3_errmsg` mentions `disk I/O error`), `failvfs_failed_writes()` is exactly 1, `failvfs_last_failed_name()` is the resolved database path with a `-wal` suffix, after `failvfs_disarm()` the pre-transaction row count is still visible, and a following `BEGIN`/write/`COMMIT` through the same connection succeeds while `failvfs_failed_writes()` stays at 1
- Note: `synchronous = NORMAL` (`src/storage.c:1867`) skips `xSync` on `COMMIT`, which is why the injection point is `xWrite` and not `xSync`.- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-41 A failed commit leaves the transaction owned by the caller
- Test: `test_commit_failure_leaves_transaction_usable`
- Slice: S-41
- Given the shim installed as the default VFS, `storage_init` run through it (`sqlite3_open_v2(..., NULL)` at `src/storage.c:1849-1852` therefore opens through the wrapper), `storage_transaction_begin()`, a write inside that transaction (`storage_save_max_seq_tx(tx, 1)`, the same call `event_cache.c:677` makes), and `failvfs_arm()` immediately before the commit
- When `storage_transaction_commit(tx)` returns false, the case calls `storage_transaction_rollback(tx)`, then `failvfs_disarm()` and `storage_transaction_begin()`
- Then the commit returns false, `failvfs_failed_writes()` is exactly 1, `HeapValidate(GetProcessHeap(), 0, NULL)` is `TRUE` immediately before and immediately after the rollback call, the process does not abort, and the following `storage_transaction_begin()` returns non-NULL with a committing `storage_transaction_commit()` that returns true
- Red evidence: pre-fix, `free(tx)` at `src/storage.c:1254` runs on the failure path and `storage_transaction_rollback(tx)` then reaches `free(tx)` at `:1264` — a double free of the same block. The implementer records the aborting exit code (`3221226356` / `0xC0000374`, or `3` from `abort`) if the process dies, or `HeapValidate(GetProcessHeap(), 0, NULL) returned 0` if it survives; at least one of the two must be recorded. A "the next `BEGIN` fails" red is **not** available on this engine: `sqlite3VdbeHalt` auto-rolls-back a failed `COMMIT` (`thirdparty/sqlite3.c:65573-65575` → `sqlite3RollbackAll`), so the connection is already back in autocommit before the rollback runs. If neither the abort nor a `HeapValidate` FALSE reproduces, stop and report the raw output and mark the slice `blocked`.
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

### AC-42 A failed upsert commit rolls back explicitly and leaves the connection usable
- Test: `test_upsert_commit_failure_rolls_back`
- Slice: S-42
- Given the shim installed as the default VFS, a `storage_init` connection through it, an existing replaceable event (kind 10000, `t=100`), an existing addressable event (kind 30000, `d=a`, `t=100`), and — for each of the two upserts in turn — a new superseding event with `failvfs_arm()` held across the call
- When `storage_upsert_replaceable` and `storage_upsert_addressable` each run to their `COMMIT`
- Then each returns `STORAGE_ERROR`, `failvfs_failed_writes()` is exactly 1 per call, a fresh read shows no row for the new event id **and** still shows the superseded row, and after `failvfs_disarm()` a `storage_transaction_begin()` returns non-NULL and commits successfully, after which a normal `storage_insert_event` succeeds and is visible
- Both entry points are asserted in this one case: they are two transcriptions of one behaviour, and S-12's shared helper is the single place that must carry the rollback.
- Red evidence: pre-fix the return is already `STORAGE_ERROR` (`result` is initialised at `:1578`/`:1600`) and SQLite auto-rolls-back the failed `COMMIT` (`thirdparty/sqlite3.c:65573-65575`), so the behavioural assertions above are **green pre-fix on this SQLite build**. The slice is therefore a **guard with mutant**, and the report must label it that way: delete the `ROLLBACK` from the failure path **and** treat a failed commit as success (skip the `STORAGE_ERROR` assignment), record `FAIL: test_upsert_commit_failure_rolls_back` on the `STORAGE_ERROR` assertion, then restore. The required code change (an explicit `ROLLBACK` on both failure paths, or one in the shared helper after S-12) is additionally checked by source read and recorded in the slice report.
- Suite: `test_storage` · Command: `.\nob.exe -test-only test_storage`

## Public contracts

Line references are pre-edit. "Removed" means the symbol must not exist after the slice.

### `src/storage.h`

| Symbol | Change |
|---|---|
| `bool storage_transaction_commit(storage_transaction_t *tx)` | **Contract change (S-41).** On success it frees `tx` and returns true (unchanged). On failure it returns false and **does not free `tx`**: the caller still owns it and must call `storage_transaction_rollback(tx)`, which frees it. Today it frees `tx` on both paths (`src/storage.c:1249-1256`), which is the use-after-free AC-41 pins. `event_cache.c:682-686` already calls rollback after a failed commit and is not edited. |
| `bool storage_delete_events(const storage_event_scope_t *scope, size_t *out_deleted)` | Signature unchanged. Contract: deletes newest-first by `created_at DESC, id DESC`; `limit > 0` deletes at most `limit` rows after skipping `offset`; `offset > 0` with `limit == 0` returns false and deletes nothing; empty scope still returns false (`conditions[0] == '\0'`). Applied with a `rowid IN (SELECT … LIMIT … OFFSET …)` subquery, not a `DELETE … LIMIT` clause. |
| `bool storage_delete_events_tx(const storage_event_scope_t *scope, storage_transaction_t *tx, size_t *out_deleted)` | Signature unchanged. Same semantics, executed inside `tx`; it issues no `BEGIN`/`COMMIT`. |
| `bool storage_find_ids_by_tags(const char *const *tag_names, const char *const *tag_values, size_t tag_count, char ***ids_out, size_t *count_out)` | Signature unchanged. Contract: accepts at most 64 distinct names and 256 total binds; beyond either bound returns false and sets `*ids_out = NULL`, `*count_out = 0` (no truncation, no partial results). SQL text is sized from the computed clause length. |
| `storage_insert_result_t storage_upsert_replaceable(...)` / `storage_upsert_addressable(...)` | Return values and visibility unchanged. **Failure-path change (S-42):** a failed `COMMIT` performs an explicit `ROLLBACK` before returning `STORAGE_ERROR` (both paths, or the one in S-12's shared helper), instead of returning with the transaction unclosed. S-12 collapses the two copies into one helper with identical behaviour. |
| `bool storage_count_events(...)` | Unchanged; still ignores `limit`/`offset`. |
| Removed / renamed | none. |

### `src/protocol/protocol.h`

S-6 updates ownership documentation in this header without changing the current signature `void protocol_message_free(protocol_message_t *msg);`. The destructor frees the message-owned `rejected_subscription_id` regardless of `msg->command`, including when it is `PROTOCOL_CMD_UNKNOWN`, then zeros the entire struct. Callers may safely call it to release failed REQ/COUNT parse outputs when `rejected_subscription_id` is present; successful parse behavior and ownership transfers remain unchanged. `protocol_serialize_closed` keeps its current signature and the four-element frame until audit S-2 lands; S-6 does not alter that contract.

### `src/protocol/parser.h`

- Removed: `void protocol_free_message(protocol_message_t *msg);` and its definition. Callers use `void protocol_message_free(protocol_message_t *msg);` from `protocol.h` — the three in `src/runtime/validation_pool.c` and the characterization/ownership cases in `tests/test_runtime.c` (switched/added inside S-6, no wrapper). Parse failure outputs other than a populated `rejected_subscription_id` are not newly promised to be destructible by this change.

### `src/protocol/event_tags.h`

- Added: `bool event_tag_has_name(const event_t *event, const char *name);` — true when at least one tag's element 0 equals `name`, regardless of whether the tag has values. `event_tag_has` (which requires a non-empty `tag[1]`, so it is false for `["-"]`) is unchanged.

### `src/relay/connection_session.h`

- Removed: `void connection_session_enqueue_ok(connection_session_t *session, const char *event_id, bool accepted, const char *message);`
- Removed: `void connection_session_flush_ok_batch(connection_session_t *session);`
- Removed: `void connection_session_flush_expired_ok_batches(void *arg);`
- No replacement. Per-connection OK frames are already emitted directly; the batch never had a producer.

### `src/relay/relay.c` (shutdown order)

- `relay_destroy` runs `nip_composition_run_shutdown(relay->nip_registry)` **before** `nhr_runtime_shutdown(relay->host_runtime)`, so module-backed lifecycle hooks execute while the module is still loaded. `nip_registry_destroy` stays after both.

### `src/nips/nip11.c` (wire)

- `limitation` gains `"max_filters": <limits.max_filters_per_subscription>` when the configured value is > 0.

### `src/nips/nip70.c` (wire)

- Reason string unchanged: `NIP-70: Protected event (with [-] tag) must be published by its authenticated author via NIP-42 AUTH flow`.
- Accept policy: reject only when the event carries a tag named `-` **and** `nip42_is_pubkey_authenticated(connection_id, event->pubkey)` is false.
- Delivery policy: suppress a protected event for a connection that is not authenticated as its author.

### `src/nips/nip51.c` (wire)

- Reason string unchanged: the existing message naming the missing `` `d` `` (list identifier) tag.
- The `d`-tag requirement now applies when the event has no tags at all.

### `src/nips/nip09.c` (wire)

- OK message for a successful kind-5 insert whose targets were not deleted: empty.
- OK message for a duplicate kind-5 insert: `duplicate: already have this event` (unchanged).

### `src/subscriptions/subscription_manager.c` (NIP-50 extension matching)

- Extension tokens match the event's tag **value** (`tag[1]`), not the tag name: `nsfw:true` matches `["nsfw","true"]` or `["nsfw","1"]`; `domain:D` matches `["domain","D"]`; `language:L` matches `["language","L"]`; `sentiment:S` matches `["sentiment","S"]`.
- A valueless tag (`["nsfw"]`) or a tag with no value at element 1 never matches an extension and never dereferences element 2.
- The outer array returned by `event_tag_get_all` is freed on every branch, including `tag_count == 0`.

### `src/json_util.h`

- No existing signature changes. Added: `bool json_util_is_lower_hex(const char *s, size_t len);` — true iff the first `len` bytes of `s` are all `0`–`9`/`a`–`f`; it does not require a NUL at `len` (callers check the exact length). This is the only lowercase-hex predicate after S-8.
- `filter_t.limit`: default 500 when the key is absent; an explicit non-negative value is stored verbatim (no 500 clamp). Negative or non-numeric values still fail the parse.
- `json_parse_filter` rejects a duplicate `ids` key and a duplicate `authors` key. Duplicate `kinds`, `since`, `until`, `limit`, `search`, and `#<name>` keys keep today's behaviour (append for the arrays, last value wins for the scalars) and are **out of scope** for this program (Open question 7).

### `src/main.c` (CLI)

- `--debug <0..3>` and `--debug=<0..3>` accept only a complete base-10 integer in `[0,3]`; `--debug` with no value still means level 3. Anything else exits nonzero before storage/socket setup and prints a log line containing `--debug: invalid level '<value>' (must be 0-3)` (the logger prefixes timestamp, level, component and operation).
- Other numeric flags keep their current `parse_int` behaviour.

### Test instrumentation (`tests/test_heapcheck.h`) — test-only, owned by this spec

| Helper | Contract |
|---|---|
| `static long long heapcheck_live_bytes(void)` | Live bytes currently allocated across **every** heap in the process: enumerate `GetProcessHeaps()` and sum the busy regions of each heap, adding the heap returned by `_get_heap_handle()` to the enumerated set when `GetProcessHeaps()` does not already include it. `_MSC_VER`: `_CrtMemState` + `_CrtMemCheckpoint`/`_CrtMemDifference`. Otherwise Windows: per-heap `HeapLock`/`HeapWalk`, summing `cbData` of `PROCESS_HEAP_ENTRY_BUSY` blocks. Otherwise glibc **2.33 or newer**: `mallinfo2().uordblks`, gated on `__GLIBC_PREREQ(2, 33)`. On older glibc (or any other libc) the helpers do not exist and every suite that needs them reports skip with exit 77 (`SKIP <suite>: heap sensor needs glibc >= 2.33`); a skip is not evidence of a fix. `HeapWalk(GetProcessHeap())` alone is not a valid sensor: it measured growth 0 for a 1 MiB msvcrt `malloc` leak on the gate machine. No compile flag; `src/**` never includes the header. |
| `static bool heapcheck_verify(void)` | `true` when the allocator reports no corruption. `_MSC_VER`: `_CrtCheckMemory()`. Otherwise a constant `true` (a corrupted heap manifests as a process abort, which the suite exits non-zero on) — so it is never used as red evidence; AC-13 uses `HeapValidate(GetProcessHeap(), 0, NULL)` instead. |

Rules: the header is included only by `tests/test_storage.c`, `tests/test_runtime.c`, `tests/test_nip_policies.c`; both helpers are `static` (no link symbol); no production translation unit includes it; no build flag, `-include`, or `#ifdef` is added to any compile line. `sqlite3_memory_used()` is used only as a secondary assertion where SQLite's allocator is the suspect (not for plain-`malloc` leaks).

### Test instrumentation (`tests/test_failvfs.c/.h`) — test-only, owned by this spec

A SQLite VFS wrapper used only by `test_storage`. It is the sanctioned way to make a `COMMIT` fail: nothing in `src/**` knows it exists.

| Helper | Contract |
|---|---|
| `bool failvfs_install(void)` | `memcpy`s the currently registered default VFS (`sqlite3_vfs_find(NULL)`), grows `szOsFile` by the wrapper's own file struct, sets `pNext` to that VFS, names itself, and registers with `sqlite3_vfs_register(&failvfs_vfs, 1)`. Returns false if no default VFS exists or registration fails. |
| `void failvfs_uninstall(void)` | `sqlite3_vfs_unregister(&failvfs_vfs)` and restores the previous default; called in every teardown path, armed or not. |
| `bool failvfs_is_default(void)` | `true` iff `sqlite3_vfs_find(NULL)` returns the wrapper — the assertion that production opens the DB through it. |
| `void failvfs_arm(void)` / `void failvfs_disarm(void)` | Arm/disarm the one-shot failure. Arming is never done before the code under test has issued `BEGIN IMMEDIATE` (the test calls `storage_transaction_begin()` or the upsert first), so the failed write is attributable to `COMMIT`. |
| `int failvfs_failed_writes(void)` | Number of injected failures so far (0 or 1). Every failure-path AC asserts it is exactly 1, so a case cannot pass because the write never reached the shim. |
| `const char *failvfs_last_failed_name(void)` | Resolved name recorded at `xOpen` for the file whose write was failed (`""` when none). AC-40 asserts it ends in `-wal`. |

Rules: `xOpen`/`xClose`/`xRead` delegate to the wrapped VFS; `xOpen` records, per open file, whether the resolved name ends in `-wal` (`xWrite` receives no filename, so the suffix test happens at open time); the wrapper overrides `xWrite` only to count and, when armed and the file is a `-wal` file, to return `SQLITE_IOERR_WRITE` once. `synchronous = NORMAL` (`src/storage.c:1867`) means `COMMIT` performs no `xSync`, so `xWrite` is the only injectable point. The shim must be installed before `storage_init`/`ctx->init(...)` (S-41, S-42) and uninstalled before the case returns; `tests/test_failvfs.h` must not be included by any `src/**` file and no compile flag is added.

## Edge cases

In scope: the cases below are covered by an AC.

- Empty `tags` array on a list-kind event (AC-31).
- Valueless tag `["-"]` versus valued `["-","x"]` (AC-29, AC-30).
- Missing deletion target versus duplicate deletion request (AC-33).
- Duplicate identical `(name,value)` pairs and same-name/multiple-value pairs in `storage_find_ids_by_tags` (AC-18); 64/65 names and 256/257 binds (AC-17).
- `offset > 0` with `limit == 0`; `offset > 0` with `limit > 0`; `limit` only; empty scope (AC-9, AC-14, AC-15, AC-16).
- Delete fixture row counts and `PRAGMA integrity_check` before/after every DELETE case (AC-9, AC-14, AC-15, AC-16).
- `created_at` exactly `INT32_MAX + 1` and a bound above it (AC-19).
- Explicit `limit` above 500, absent `limit`, negative `limit` (AC-36).
- Duplicate `ids` and duplicate `authors` keys (AC-34, AC-35).
- No NIP-42 authentication, authentication as the author, authentication as another pubkey (AC-29, AC-30).
- Empty tag list with a NIP-50 `nsfw:false` filter (AC-22).
- `--debug=2abc` (rejected) and `--debug=2` (accepted) (AC-37, AC-38).
- A `COMMIT` whose first `-wal` write fails, exactly once; a failed commit followed by a rollback and a fresh begin; a failed upsert commit followed by a normal insert on the same connection (AC-40, AC-41, AC-42).
- Invalid-filter REQ and COUNT outputs with populated `rejected_subscription_id`, command still `UNKNOWN`, and destructor cleanup/zeroing (AC-6); unrelated parser failure-output cleanup and validation-pool failed-parse caller repair are out of scope.

Out of scope (explicit non-goals):

- Concurrent DELETE against a live writer, and GC interleaving (audit S-12).
- Replay/idempotency of `DELETE ... limit`: deleting the newest N is not idempotent by design and stays that way.
- Retention policy, tombstones, or soft deletes (NIP-62 tombstone is audit Phase 2).
- Binary-compatible ABI for the three removed `connection_session_*` functions (Open question 3).
- Fuzz coverage for the new parser rejections; existing `test_json_fuzz` must keep passing but gains no new corpus.
- Empty search string: unchanged and not asserted; AC-20 measures only the non-empty 512-byte path.
- Failure injection inside `src/**` in any form: a knob, an environment variable, a counter behind `#ifdef`. The only injection in this program is the test-owned VFS that the test process registers and unregisters (S-40).
- Duplicate `kinds`, `since`, `until`, `limit`, `search` and `#<name>` keys: unchanged behaviour, Open question 7.
- Realloc failure inside match-collect: the `return` at `subscription_manager.c:1126-1133` also abandons `body`; not inducible without an allocation hook, so it stays a review note, not an AC.

## Task slices

Waves are dependency waves, not review waves. **Serial execution in listed order**; each slice edits only `files`, and `forbidden` is absolute. `command` is the slice gate; `done_when` is the observable that must be recorded. Snapshot every pre-existing file in `files` before editing (see Rollback). Where two slices share a file, the listed order is the only parallelism barrier.

The seven fields are: `id` (the `S-<n>` in the heading), `depends_on`, `files`, `forbidden`, `test_name`, `command`, `done_when`.

| Wave | Content | Slices |
|---|---|---|
| 0 | test-side heap sensor (test-only, no `src/`) | S-1, S-2 |
| 1 | provable dead-code removal | S-3, S-4 |
| 2 | characterisation then behaviour-neutral consolidation | S-5 … S-12 |
| 3 | memory safety and storage semantics | S-13 … S-26 |
| 4 | subscriptions, wire policy, parser, CLI, shutdown order | S-27 … S-39 |
| 5 | commit-failure defects at the storage seam (test-side failing-write VFS) | S-40, S-41, S-42 |

No slice in wave 3 or 4 is started before waves 0–2 are green: the heap sensor is the red test for S-13, S-20, S-21, S-22, and the deduplicated DELETE/upsert helpers from S-10/S-12 are the single place S-14–S-16 change. No slice in wave 5 is started before waves 0–4 are green: S-41 and S-42 edit `src/storage.c`, so their snapshots are the newest ones for that file and nothing later can overwrite them.

### S-1 Test-owned heap sensor detects a deliberate leak
- depends_on: none
- files: `tests/test_heapcheck.h`, `tests/test_storage.c`
- forbidden: `src/**`, `src_build/nob_common.h`, `tests/suites.txt`, `tests/package.json`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_heapcheck_detects_deliberate_leak`
- command: `.\nob.exe -test-only test_storage`
- done_when: the header exists with the two `static` helpers and the all-heaps platform branches of AC-1; the case prints `PASS: test_heapcheck_detects_deliberate_leak`; the slice report quotes the all-heaps calibration numbers — growth **at least 1048576 bytes** for the 16 held 64 KiB blocks and residual **at most 65536 bytes** after release — not just the PASS line; the recorded mutant (remove the 16 held blocks so nothing leaks) prints `FAIL: test_heapcheck_detects_deliberate_leak` and the suite exits 1; production build unchanged.
- note: **test-only.** No build wiring, no compile flag, no production file.

### S-2 Test-owned heap sensor is stable on a balanced loop
- depends_on: S-1
- files: `tests/test_storage.c`, `tests/test_heapcheck.h`
- forbidden: `src/**`, `src_build/nob_common.h`, `tests/suites.txt`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_heapcheck_stable_on_balanced_loop`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case passes with the 64 KiB bound while the process is single-threaded, and the slice report records the measured delta against that bound; three consecutive runs of the suite report the same pass/fail set (no flake).

### S-3 Remove the ten unused NIP send wrappers
- depends_on: none
- files: `src/nips/nip05.c`, `src/nips/nip10.c`, `src/nips/nip17.c`, `src/nips/nip18.c`, `src/nips/nip25.c`, `src/nips/nip32.c`, `src/nips/nip38.c`, `src/nips/nip51.c`, `src/nips/nip70.c`, `src/nips/nip88.c`, `tests/test_build_gate.js`
- forbidden: `src/nips/nip_template.c`, `src/nips/nip_capability.c`, `src/storage.c`, `docs/**`, `README.md`, `config.json`, `tests/suites.txt`, `thirdparty/**`
- test_name: `dead_code:unused_nip_send_json_wrappers_removed`
- command: `node tests/test_build_gate.js dead_code:unused_nip_send_json_wrappers_removed`
- done_when: the case was registered and fails before the edit (10 matches), passes after (0); the report records the per-symbol pre-edit reference sweep; `.\nob.exe -test` is green.

### S-4 Remove the OK-batch subsystem
- depends_on: none
- files: `src/relay/connection_session.c`, `src/relay/connection_session.h`, `src/transport/server.c`, `tests/test_build_gate.js`
- forbidden: `src/relay/relay.c`, `src/subscriptions/**`, `src/storage.c`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `dead_code:ok_batch_subsystem_removed`
- command: `node tests/test_build_gate.js dead_code:ok_batch_subsystem_removed`
- done_when: the three functions, the five `ok_batch_*` session fields, and the `connection_session_flush_expired_ok_batches(relay)` call at `server.c:70` are gone; `.\nob.exe -test` is green; no remaining reference exists in `src/**`.

### S-5 Characterise the protocol message free
- depends_on: none
- files: `tests/test_runtime.c`
- forbidden: `src/**`, `src_build/nob_common.h`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_characterise_protocol_message_free`
- command: `.\nob.exe -test-only test_runtime`
- done_when: the case is added, `main()` calls it, and it prints `PASS: test_characterise_protocol_message_free` on the pre-refactor tree; its output is recorded as the S-6 baseline.
- note: **characterisation before consolidation.** Must be green before S-6 starts.

### S-6 Collapse the duplicate protocol message free
- depends_on: S-1, S-2, S-5
- files: `src/protocol/parser.c`, `src/protocol/parser.h`, `src/protocol/protocol.c`, `src/protocol/protocol.h`, `src/runtime/validation_pool.c`, `tests/test_runtime.c`, `tests/test_build_gate.js`
- forbidden: `src/storage.c`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_protocol_message_free_preserves_owned_state`
- command: `.\nob.exe -test-only test_runtime && node tests/test_build_gate.js consolidation:protocol_message_free_single_implementation`
- done_when: the supplemental structural gate case fails before the edit (two definitions) and passes after (one); `validation_pool.c` includes `protocol.h` for it; `tests/test_runtime.c` retains the completed S-5 `test_characterise_protocol_message_free` case with only its free call switched to `protocol_message_free` (fixtures, assertions, and recorded baseline unchanged), and adds `test_protocol_message_free_preserves_owned_state`, which reproduces the AC-5 successful-message baseline and covers successful REQ/CLOSE/AUTH plus failed invalid REQ/COUNT ownership cleanup and zeroing. The new runtime case is red first: temporarily omit the canonical rejected-ID free, run it, record its `FAIL` plus >65536-byte live growth, and restore; green then proves both invalid fixtures allocate the expected IDs, cleanup reduces live-byte growth to at most 65536 bytes, and the destructor frees the ID regardless of command. The runtime suite and supplemental gate command pass.
- note: without the `tests/test_runtime.c` edit the suite stops compiling the moment S-6 removes the symbol the AC-5 case calls, so AC-5 and AC-6 would both go red for the wrong reason.
- rollback: before any further S-6 edit, create supplemental snapshots of the current `src/protocol/protocol.c` and `src/protocol/protocol.h` at `specs/src-consolidation/rollback/S-6/src/protocol/protocol.c.pre-edit.c` and `specs/src-consolidation/rollback/S-6/src/protocol/protocol.h.pre-edit.h`, respectively. These two files were newly authorized by the 2026-11-19 amendment and were not edited in the initial S-6 implementation; the supplemental snapshots therefore record their pre-edit baseline for their first S-6 changes. Do not overwrite any existing S-6 snapshot. Verify each snapshot is byte-identical to its source before editing either source file. For rollback, restore every original S-6 snapshot plus both supplemental protocol snapshots, then remove only test additions made by S-6.

### S-7 Characterise the hex validators
- depends_on: none
- files: `tests/test_runtime.c`
- forbidden: `src/**`, `src_build/nob_common.h`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_characterise_hex_validator_vectors`
- command: `.\nob.exe -test-only test_runtime`
- done_when: the case passes on the pre-refactor tree and its accept/reject vector is recorded as the S-8 baseline.
- note: **characterisation before consolidation.**

### S-8 Collapse the hex validators
- depends_on: S-7
- files: `src/json_util.c`, `src/json_util.h`, `src/protocol/event_tags.c`, `tests/test_build_gate.js`
- forbidden: `src/storage.c`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `consolidation:single_lowercase_hex_validator`
- command: `node tests/test_build_gate.js consolidation:single_lowercase_hex_validator`
- done_when: the case fails before (three predicates) and passes after (one); both old entry points route through it with an explicit length; `test_json_util` and `test_runtime` are green including `test_characterise_hex_validator_vectors`.

### S-9 Characterise the DELETE outcomes
- depends_on: none
- files: `tests/test_storage.c`
- forbidden: `src/**`, `src_build/nob_common.h`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_characterise_delete_scope_outcomes`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case passes on the pre-refactor tree and its six-scope outcome vector, row counts and `integrity_check` are recorded as the S-10 baseline.
- note: **characterisation before consolidation.** Uses only `build/test_storage_tmp.sqlite`.

### S-10 Collapse the DELETE builder
- depends_on: S-9
- files: `src/storage.c`, `src/storage.h`, `tests/test_build_gate.js`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `consolidation:single_delete_implementation`
- command: `node tests/test_build_gate.js consolidation:single_delete_implementation`
- done_when: the case fails before (two occurrences of `DELETE FROM event WHERE %s`) and passes after (one); both entry points delegate; `test_storage` is green with `test_characterise_delete_scope_outcomes` unchanged from its recorded vector.

### S-11 Characterise the upsert visibility
- depends_on: none
- files: `tests/test_storage.c`
- forbidden: `src/**`, `src_build/nob_common.h`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_characterise_upsert_visibility`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case passes on the pre-refactor tree and its row-visibility vector plus `integrity_check` are recorded as the S-12 baseline.
- note: **characterisation before consolidation.**

### S-12 Collapse the upsert sequences
- depends_on: S-11
- files: `src/storage.c`, `tests/test_build_gate.js`
- forbidden: `src/storage.h`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `consolidation:single_upsert_implementation`
- command: `node tests/test_build_gate.js consolidation:single_upsert_implementation`
- done_when: the case fails before (the insert literal appears three times: `:503`, `:1522`, `:1609`) and passes after (two: `storage_insert_event` and the shared helper); `test_storage` is green with `test_characterise_upsert_visibility` identical to its recorded vector.

### S-13 NIP-32 frees the `L` list once
- depends_on: S-1, S-3
- files: `src/nips/nip32.c`, `tests/test_nip_policies.c`, `tests/test_heapcheck.h`, `src_build/nob_common.h`
- forbidden: `src/nips/nip_capability.c`, `src/storage.c`, `src/json_util.c`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_nip32_frees_l_tag_once`
- command: `.\nob.exe -test-only test_nip_policies`
- done_when: the new suite links `nip32.c`, `nip_capability.c`, `event_tags.c`, `tag_iter.c`, `json_util.c`, `nostrogotho.c`, mongoose and sqlite3 — and **not** `nip_env.c`; the named case passes; the pre-fix run is recorded as `HeapValidate(GetProcessHeap(), 0, NULL) returned 0 after iteration k` or as an abnormal exit code, quoted verbatim per AC-13 (`heapcheck_verify()` is not evidence on MinGW).
- note: **build wiring.** One `nob_c_tests` entry plus a source list. No compile flag.
- note: **S-3 must land first, and `nip_env.c` stays out of the source list.** `src/nips/nip32.c:30` (`nip_env_send_json`) is the only reference from the linked objects into `nip_env.c`, and it sits inside the `nip32_send_json` wrapper S-3 deletes. Linking `nip_env.c` before S-3 would pull `relay_send_json` (host branch) and the crypto layer into the test binary — a scope escalation to report, not to absorb.

### S-14 DELETE limit deletes the newest N
- depends_on: S-10
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_delete_limit_deletes_newest_n`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case fails before (returns false, 0 deleted) and passes after (2 deleted, newest first); both entry points, `integrity_check` and row counts asserted; a scope with `offset > 0` still returns false at this point (the offset skip lands in S-16); `test_characterise_delete_scope_outcomes` is updated for scope (ii) in the same edit with the new expectation recorded.

### S-15 Reject DELETE offset without limit
- depends_on: S-14
- files: `src/storage.c`, `tests/test_storage.c`
- forbidden: `src/storage.h`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_delete_offset_without_limit_rejected`
- command: `.\nob.exe -test-only test_storage`
- done_when: the explicit rejection exists before SQL construction; the case passes; the mutant (rejection removed **and** `limit == 0` treated as unlimited via `LIMIT -1 OFFSET`) is recorded as `FAIL: test_delete_offset_without_limit_rejected` with 1 row removed (`C`; `A`, `B`, `D` present, `COUNT(*)` 4 → 3).
- note: **guard with mutant.** Passes before the edit because the statement fails at prepare.

### S-16 DELETE applies offset before limit
- depends_on: S-15
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_delete_offset_skips_newest_before_limit`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case fails before (returns false) and passes after (only the second-newest row removed, `COUNT` 4→3, `integrity_check` ok); `test_characterise_delete_scope_outcomes` scope (iv) is updated to true/1 deleted in the same edit.

### S-17 find_ids bounds and dynamic SQL
- depends_on: none
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/subscriptions/**`, `src/nips/**`, `src/json_util.c`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_find_ids_by_tags_rejects_over_bounds`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case fails before on (a) (the fixed 4 KiB buffer rejects a 64-name scope the contract accepts) and (c) (257 binds write past the 256-slot arrays) and passes after; (b) is a guard proven by mutant (drop the 64-name check, `(b)` returns true with 65-name results, restore); no fixed `bind_names[256]`/`bind_values[256]` write exists without a prior bound check; the SQL buffer is sized from the computed clause length.

### S-18 Pin find_ids per-name OR and duplicate handling
- depends_on: S-17
- files: `tests/test_storage.c`
- forbidden: `src/**`, `src_build/nob_common.h`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_find_ids_by_tags_matches_any_value_per_name`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case passes before and after S-17; the mutant (`IN` → `AND` within a name) is recorded as a failure and then restored.
- note: **pin with mutant.** Not a defect fix.

### S-19 Bind 64-bit timestamps
- depends_on: none
- files: `src/storage.c`, `tests/test_storage.c`
- forbidden: `src/storage.h`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_created_at_filter_above_2038`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case fails before (the 64-bit lower bound wraps negative, so the `t=100` event is returned too) and passes after (exactly the `INT32_MAX + 1` event, and its stored value reads back 64-bit); every `created_at`/`until`/`since` bound and every `created_at` filter value is bound with the 64-bit API; no `(int)` cast remains on a timestamp bound.

### S-20 Release the search LIKE pattern
- depends_on: S-1
- files: `src/storage.c`, `tests/test_storage.c`
- forbidden: `src/storage.h`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_search_query_frees_like_term`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case fails before (delta ≈ 515 KiB) and passes after (≤ 64 KiB); every caller of the WHERE builder releases the owned LIKE pattern; the stale comment claiming no owned path is removed.

### S-21 Release the match-collect builder
- depends_on: S-1
- files: `src/subscriptions/subscription_manager.c`, `tests/test_runtime.c`, `tests/test_heapcheck.h`
- forbidden: `src/subscriptions/subscription_manager.h`, `src/storage.c`, `src/json_util.c`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_match_collect_no_builder_leak`
- command: `.\nob.exe -test-only test_runtime`
- done_when: the case fails before (delta ≈ 4 MiB) and passes after (≤ 64 KiB) on the normal return path; the realloc-failure path is fixed in the same edit and recorded as a review note.

### S-22 Release NIP-50 empty tag lists
- depends_on: S-1
- files: `src/subscriptions/subscription_manager.c`, `tests/test_runtime.c`, `tests/test_heapcheck.h`
- forbidden: `src/storage.c`, `src/json_util.c`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_nip50_empty_tag_list_is_freed`
- command: `.\nob.exe -test-only test_runtime`
- done_when: the case fails before and passes after; the `tag_count == 0` branch frees the result array on every path that receives a non-NULL array.

### S-23 NIP-50 nsfw matches the tag value
- depends_on: S-22
- files: `src/subscriptions/subscription_manager.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/json_util.c`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip50NsfwExtensionMatchesTagValue`
- command: `.\nob.exe -test-only test_integration`
- done_when: the case is added to `TESTS`, opens the subscription before publishing, fails before (`["nsfw","true"]` is not delivered) and the whole suite passes after; port 7494.

### S-24 NIP-50 domain matches the tag value
- depends_on: S-22
- files: `src/subscriptions/subscription_manager.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/json_util.c`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip50DomainExtensionMatchesTagValue`
- command: `.\nob.exe -test-only test_integration`
- done_when: opens the subscription before publishing, fails before (`["domain","example.com"]` is not delivered), whole suite passes after; port 7495.

### S-25 NIP-50 language matches the tag value
- depends_on: S-22
- files: `src/subscriptions/subscription_manager.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/json_util.c`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip50LanguageExtensionMatchesTagValue`
- command: `.\nob.exe -test-only test_integration`
- done_when: opens the subscription before publishing, fails before (`["language","en"]` is not delivered), whole suite passes after; port 7496.

### S-26 NIP-50 sentiment matches the tag value
- depends_on: S-22
- files: `src/subscriptions/subscription_manager.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/json_util.c`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip50SentimentExtensionMatchesTagValue`
- command: `.\nob.exe -test-only test_integration`
- done_when: opens the subscription before publishing, fails before (`["sentiment","positive"]` is not delivered), whole suite passes after; port 7497.
- note: unnamed instance of the same defect (`subscription_manager.c:987`), added so the fix does not leave one extension broken; drop this slice alone if the user declines the extra scope.

### S-27 Apply since to live delivery
- depends_on: none
- files: `src/subscriptions/subscription_manager.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/json_util.c`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testSinceFilterExcludesBackdatedLiveEvent`
- command: `.\nob.exe -test-only test_integration`
- done_when: the case fails before (backdated event delivered) and the whole suite passes after; the dead `created_at < 0` check at `:1020` is removed; `until` behaviour unchanged.

### S-28 Count without the client limit
- depends_on: none
- files: `src/subscriptions/subscription_manager.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/storage.h`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testCountIgnoresClientLimit`
- command: `.\nob.exe -test-only test_integration`
- done_when: the case fails before (`count === 1`) and the whole suite passes after (`count === 5`), no EVENT frame before the COUNT.

### S-29 Detect a valueless protected tag
- depends_on: none
- files: `src/nips/nip70.c`, `src/protocol/event_tags.c`, `src/protocol/event_tags.h`, `tests/test_integration.js`
- forbidden: `src/nips/nip42.c`, `src/nips/nip51.c`, `src/storage.c`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip70RejectsValuelessProtectedTag`
- command: `.\nob.exe -test-only test_integration`
- done_when: `event_tag_has_name` is declared and implemented; the case fails before (event accepted) and the whole suite passes after; port 7500.

### S-30 Accept an authenticated author's protected event
- depends_on: S-29
- files: `src/nips/nip70.c`, `tests/test_integration.js`
- forbidden: `src/nips/nip42.c`, `src/nips/nip42.h`, `src/nips/nip51.c`, `src/storage.c`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip70AcceptsAuthenticatedAuthorProtectedEvent`
- command: `.\nob.exe -test-only test_integration`
- done_when: the case fails before (P's valueless protected event is rejected, or Q receives it) and the whole suite passes after; accept and delivery policies consult `nip42_is_pubkey_authenticated`; the S-29 rejection still holds; port 7501.

### S-31 Reject a tagless list event
- depends_on: none
- files: `src/nips/nip51.c`, `tests/test_integration.js`
- forbidden: `src/nips/nip70.c`, `src/storage.c`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip51RejectsTaglessListEvent`
- command: `.\nob.exe -test-only test_integration`
- done_when: the case fails before (accepted) and the whole suite passes after; the `["d","x"]` event is accepted; the kind range is unchanged (Open question 1); port 7502.

### S-32 Advertise max_filters
- depends_on: none
- files: `src/nips/nip11.c`, `tests/test_integration.js`
- forbidden: `src/nips/nip11.h`, `src/relay/config.c`, `src/storage.c`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip11AdvertisesMaxFilters`
- command: `.\nob.exe -test-only test_integration`
- done_when: the test writes `build/test_nip11_max_filters.json` with `max_filters_per_subscription = 7` and starts the relay with `--config`; the case fails before (`undefined`) and the whole suite passes after (`7`); mutant (hardcode 16) recorded as a failure; port 7503.

### S-33 Do not claim a duplicate on a NIP-09 miss
- depends_on: none
- files: `src/nips/nip09.c`, `tests/test_integration.js`
- forbidden: `src/storage.c`, `src/nips/nip70.c`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `testNip09TargetMissKeepsOkWithoutDuplicateMessage`
- command: `.\nob.exe -test-only test_integration`
- done_when: the case fails before (`duplicate: already have this event` on the miss) and the whole suite passes after; port 7504.

### S-34 Reject a duplicate `ids` key
- depends_on: none
- files: `src/json_util.c`, `tests/test_json_util.c`
- forbidden: `src/storage.c`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_filter_duplicate_ids_key_rejected`
- command: `.\nob.exe -test-only test_json_util`
- done_when: the case is added as a `RUN(...)` entry, fails before, passes after; no partially built array survives; `test_json_fuzz` stays green.

### S-35 Reject a duplicate `authors` key
- depends_on: S-34
- files: `src/json_util.c`, `tests/test_json_util.c`
- forbidden: `src/storage.c`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_filter_duplicate_authors_key_rejected`
- command: `.\nob.exe -test-only test_json_util`
- done_when: fails before, passes after; no partially built `authors` array survives; `test_json_fuzz` stays green. Duplicate `kinds`/`since`/`until`/`limit`/`search`/`#<name>` keys are out of scope (Open question 7) and are not asserted in this case.

### S-36 Preserve an explicit limit
- depends_on: S-34
- files: `src/json_util.c`, `tests/test_json_util.c`
- forbidden: `src/storage.c`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `test_filter_limit_preserved_by_parser`
- command: `.\nob.exe -test-only test_json_util`
- done_when: fails before (`500`), passes after (`5000`); the absent-key default stays 500; a negative limit still fails.

### S-37 Reject a debug level with trailing garbage
- depends_on: none
- files: `src/main.c`, `tests/test_build_gate.js`
- forbidden: `src/relay/**`, `src/storage.c`, `src/protocol/**`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `cli:debug_level_rejects_trailing_garbage`
- command: `node tests/test_build_gate.js cli:debug_level_rejects_trailing_garbage`
- done_when: the case rebuilds the host (`.\nob.exe` with no target, so `build\main.exe` carries the edited `src/main.c`), then fails before (`--debug=2abc` starts the relay and the case kills it) and passes after (exit non-zero, message present, port never bound); the case terminates every process it spawns and removes `build\test_cli_debug.sqlite*`; a host build failure fails the case, never skips it.

### S-38 Accept a valid debug level
- depends_on: S-37
- files: `tests/test_build_gate.js`
- forbidden: `src/**`, `tests/suites.txt`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `cli:debug_level_accepts_valid_level`
- command: `node tests/test_build_gate.js cli:debug_level_accepts_valid_level`
- done_when: the case rebuilds the host the same way S-37 does, then passes before and after S-37; mutant (reject `"2"`) recorded as a failure and restored; port 7506.
- note: **guard with mutant.** Not a defect fix.

### S-39 Run NIP lifecycle shutdown before unloading the module
- depends_on: none
- files: `src/relay/relay.c`, `tests/test_build_gate.js`
- forbidden: `src/nhr.c`, `src/nhr.h`, `src/nips/**`, `src/storage.c`, `docs/**`, `README.md`, `thirdparty/**`
- test_name: `hot_reload:shutdown_hooks_run_before_module_unload`
- command: `node tests/test_build_gate.js hot_reload:shutdown_hooks_run_before_module_unload`
- done_when: the case fails before (`nip_composition_run_shutdown` at `:850` follows `nhr_runtime_shutdown` at `:843`) and passes after (order swapped inside `relay_destroy`, registry destroyed last); `.\nob.exe -test` is green.

### S-40 Test-side failing-write VFS
- depends_on: none
- files: `tests/test_failvfs.c`, `tests/test_failvfs.h`, `tests/test_storage.c`, `src_build/nob_common.h`
- forbidden: `src/**`, `tests/suites.txt`, `tests/package.json`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_failvfs_fails_wal_commit_once`
- command: `.\nob.exe -test-only test_storage`
- done_when: the wrapper is registered as the default VFS before the connection opens and unregistered before the case returns; `failvfs_failed_writes()` is exactly 1 and the failed call is a `COMMIT`; the file it failed on ends in `-wal`; the same connection then commits successfully; `.\nob.exe -test-only test_storage` is green; the `src_build/nob_common.h` edit is exactly one added source line in `nob_storage_test_srcs` and changes no flag.
- note: **test-only.** No `src/**` file changes, no compile flag, no path outside `tests/**` except the source-list line.

### S-41 Keep the transaction owned by the caller when commit fails
- depends_on: S-9, S-40
- files: `src/storage.c`, `src/storage.h`, `tests/test_storage.c`
- forbidden: `src/event_cache.c`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_commit_failure_leaves_transaction_usable`
- command: `.\nob.exe -test-only test_storage`
- done_when: the case is red pre-fix — the aborting exit code or `HeapValidate(GetProcessHeap(), 0, NULL) returned 0` is quoted verbatim per AC-41 — and green after; `storage_transaction_commit` frees `tx` on success only and on failure leaves it to the caller, which `storage_transaction_rollback` frees; `src/event_cache.c` is unedited and `.\nob.exe -test-only test_runtime` is green (its writer path calls the same API through `event_cache.c`).
- note: **use-after-free / double free.** `event_cache.c` stays forbidden on purpose: the ownership change makes its existing `transaction_commit` → `transaction_rollback` sequence correct without touching it.

### S-42 Roll back both upsert failure paths
- depends_on: S-11, S-12, S-40
- files: `src/storage.c`, `tests/test_storage.c`
- forbidden: `src/storage.h`, `src/subscriptions/**`, `src/nips/**`, `docs/**`, `README.md`, `config.json`, `thirdparty/**`
- test_name: `test_upsert_commit_failure_rolls_back`
- command: `.\nob.exe -test-only test_storage`
- done_when: both upserts return `STORAGE_ERROR` with `failvfs_failed_writes()` exactly 1, leave the superseded row present and the new row absent, and a following `storage_transaction_begin()`/commit and `storage_insert_event` succeed; the failure path executes `ROLLBACK` (in the shared helper after S-12) as recorded by source read; the mutant in AC-42 is recorded as `FAIL: test_upsert_commit_failure_rolls_back` and then restored; `test_characterise_upsert_visibility` is unchanged.
- note: **guard with mutant.** On this SQLite build a failed `COMMIT` is auto-rolled-back (`thirdparty/sqlite3.c:65573-65575`), so the pre-fix tree is already green on the behavioural assertions. The slice is still required — the explicit `ROLLBACK` is the contract — but the report must label it a guard, not claim a red-first fix.

## Rollback

This program changes DELETE from "prepare fails, deletes nothing" to real deletion (S-14–S-16). S-14 and S-16 remove rows; S-15 only rejects a scope. None of them ever touches a database with value:

- Every suite uses a fresh temp DB: `test_storage` uses `build/test_storage_tmp.sqlite` (removed with its `-wal`/`-shm` at the start of every run, `tests/test_storage.c:29-41`); `test_runtime`'s writer case removes `./test_writer_unit.sqlite` before use (`tests/test_runtime.c:893-899`); the JS suites delete `test_nostrogotho_<port>.sqlite*` before start and after stop (`tests/relay.js:232-240`, `:300-306`); `test_nip_policies` creates its DB under `build/`.
- Never point a test or a manual check at `nostrogotho.sqlite` or at `config.json`'s `database`.
- Every DELETE AC asserts `PRAGMA integrity_check` = `ok` and an explicit before/after `SELECT COUNT(*) FROM event` on a test-owned SQLite handle to the suite's temp DB.
- No slice changes the schema, adds a migration, or backfills.

**Snapshot protocol (per slice, before the first edit):**

1. Snapshots are **per slice**. For each pre-existing file in the slice's `files`, create
   `specs/src-consolidation/rollback/<SLICE-ID>/<relative path>.pre-edit.<ext>`.
   Example: `src/storage.c` in S-14 → `specs/src-consolidation/rollback/S-14/src/storage.c.pre-edit.c`;
   `tests/test_integration.js` in S-24 → `specs/src-consolidation/rollback/S-24/tests/test_integration.js.pre-edit.js`.
   A file edited by three slices has three independent snapshots under three slice directories.
2. Create the parent directory first on Windows:
   `cmd /c "mkdir specs\src-consolidation\rollback\S-14\src 2>nul & copy /Y src\storage.c specs\src-consolidation\rollback\S-14\src\storage.c.pre-edit.c"`.
3. Never snapshot or overwrite a file named `AGENTS.md` (or any path containing an `AGENTS.md` component). Those files are not part of `files` for any slice; if one appears in a directory being mirrored, skip it.
4. Files created by a slice (new test file, new header) need no snapshot; rollback deletes them.

**Supplemental S-6 snapshots (before any further S-6 edit):** `src/protocol/protocol.c` and `src/protocol/protocol.h` were newly authorized by the 2026-11-19 amendment and had no edits in the initial S-6 implementation. Their current bytes are the unchanged pre-amendment state and are the pre-edit baseline for their first S-6 changes. Create `specs/src-consolidation/rollback/S-6/src/protocol/protocol.c.pre-edit.c` and `specs/src-consolidation/rollback/S-6/src/protocol/protocol.h.pre-edit.h` only if those exact snapshot paths do not already exist; never overwrite any existing S-6 snapshot. Before editing either source, verify byte identity for each source/snapshot pair (for example, `fc /b src\protocol\protocol.c specs\src-consolidation\rollback\S-6\src\protocol\protocol.c.pre-edit.c` and the corresponding `.h` paths); a mismatch blocks the edit until resolved. The completed S-6 snapshot tree must contain all original S-6 snapshots and both supplemental snapshots.

**Restore (per slice):** `cmd /c "copy /Y specs\src-consolidation\rollback\S-14\src\storage.c.pre-edit.c src\storage.c"`, then delete any file the slice created, then rebuild and run the slice's `command`. A restored source with the new test still present produces a red test — that is the intended rollback signal, not a regression.

**What a per-slice snapshot actually restores.** Each snapshot is that slice's *pre-edit* state for one file. Restoring it reverts every edit made to that file by that slice **and by every later slice that edited the same file** — it does not produce "the tree minus one slice". A single-slice restore is therefore valid only (a) for the newest slice that touched the file, or (b) as the last step of a reverse-order replay that has already restored every later snapshot of that file.

**Cross-slice restore (required rule).** To take `src/storage.c` from its post-wave-5 state back to its pre-S-14 state, restore every snapshot of that file from the newest slice back to S-14 in reverse slice order — S-42 → S-41 → S-20 → S-19 → S-17 → S-16 → S-15 → S-14 — then rebuild. Restoring the S-16 snapshot alone is **not** a valid rollback: it silently reverts S-17's, S-19's, S-20's, S-41's and S-42's edits to the same file. The same rule applies to `src/subscriptions/subscription_manager.c` (S-21 … S-28), `tests/test_integration.js`, and `tests/test_storage.c`.

**Destructive-work rollback (S-14, S-15, S-16):** the DELETE rollback is the reverse-order replay above over `src/storage.c` and `tests/test_storage.c`, newest slice first; after it DELETE is back to prepare-failure semantics. No stored data outside the suite temp DBs was ever deleted, so no data restore step is needed. If a manual DELETE check was run against a copied database, delete the copy; do not restore it over anything.

**Program-level rollback:** restore every snapshot in reverse slice order (wave 5 first), including all original S-6 snapshots and both supplemental S-6 protocol snapshots, delete `tests/test_nip_policies.c`, `tests/test_heapcheck.h`, `tests/test_failvfs.c`, `tests/test_failvfs.h`, `build/test_nip11_max_filters.json`, revert the two `src_build/nob_common.h` edits (the `test_nip_policies` entry and the `tests/test_failvfs.c` source line), then run `.\nob.exe -test` and `node tests/test_build_gate.js`. `specs/src-consolidation/spec.md` and the complete snapshot tree are kept as the audit trail.

**Auth-specific rollback note (S-29, S-30):** these slices change only NIP-70 publication/delivery decisions. Reverting restores the current behaviour (every `["-"]` event accepted and delivered everywhere). No credential, challenge, or session state is written, so no key rotation or session invalidation is required.

## Verification

**Baseline before S-1.** `cmd /c ".\nob.exe -test > build\src-consolidation-baseline.txt 2>&1"` and `node tests/test_build_gate.js`. Record the exit codes and the skip list. `nob -test` also builds `build/main.exe` (the JS suites need it), which the CLI gate cases in S-37/S-38 spawn. Do not treat a green baseline as proof: `tests/test_build_gate.js` currently registers three cases (`build_gate:test_only_runs_named_suite`, `build_gate:test_rebuilds_stale_host`, `build_gate:skip_exit_code_is_reported`).

**Per-slice gate.** Run the slice's `command` before the edit (expect red, capture the output) and after (expect green). For gate slices the red proof is the new case failing against the pre-edit tree; register the case first, then run it. For characterisation and guard slices the red proof is the recorded mutant.

**Mandatory regression runs per slice group:**

| Group | Slices | Command |
|---|---|---|
| Storage | S-1, S-2, S-9, S-11, S-14 … S-20, S-40 … S-42 | `.\nob.exe -test-only test_storage` |
| Runtime | S-5, S-7, S-21, S-22 | `.\nob.exe -test-only test_runtime` |
| NIP policies | S-13 | `.\nob.exe -test-only test_nip_policies` |
| Parser | S-34 … S-36 | `.\nob.exe -test-only test_json_util` |
| Wire / integration | S-23 … S-33 | `.\nob.exe -test-only test_integration` |
| Gate | S-3, S-4, S-6, S-8, S-10, S-12, S-37, S-38, S-39 | `node tests/test_build_gate.js <case>` then the full `node tests/test_build_gate.js` |

**Guard/mutant proof.** S-1, S-15, S-17, S-18, S-32, S-38, S-42 assert behaviour that already passes or that the first edit introduces. For each, apply the inverse edit locally, capture the failing output, then restore. Record the mutant, the failing output, and the restored green output. A guard without a mutant record is reported as unreproduced. S-40's self-test is red only because the shim does not exist yet; S-41 is a red-first fix whose red is the double free (AC-41), not a mutant.

**Sensor proof.** S-1's self-test is the gate for every leak assertion in S-13, S-20, S-21, S-22. If `test_heapcheck_detects_deliberate_leak` cannot see a 1 MiB leak on the build machine, the sensor is invalid: stop and move S-13, S-20, S-21, S-22 to "Out of scope — verified but not fixed" with the recorded sensor output, and report `blocked` — do not relax the 64 KiB bound to make them pass. On Windows the gate proves the sensor with the AC-1 calibration — growth **at least 1048576 bytes** for the held 1 MiB, residual **at most 65536 bytes** after release — measured across **all** process heaps: every heap returned by `GetProcessHeaps()`, plus the heap from `_get_heap_handle()` when that enumeration does not already cover it. glibc 2.33 or newer uses `mallinfo2().uordblks`; older glibc skips with exit 77, which is a skip and not evidence. The all-heaps requirement exists because `HeapWalk(GetProcessHeap())` measured growth 0 for a 1 MiB msvcrt `malloc` leak on the gate machine. AC-13's corruption observation does not use the sensor at all: it uses `HeapValidate(GetProcessHeap(), 0, NULL)` (see AC-13). A suite that exits 77 (skip) is not evidence of a fix; `nob` prints `SKIP <suite>: <reason>` and counts it separately.

**End-of-program gate.**

1. `.\nob.exe -test` — every C suite and every registry JS suite, no failures and no unexplained skips.
2. `node tests/test_build_gate.js` — the three existing cases plus all nine new ones.
3. `cmd /c "git status --porcelain"` — only `src/**`, the named test files, `tests/test_heapcheck.h`, `tests/test_failvfs.c`, `tests/test_failvfs.h`, `tests/test_nip_policies.c`, `tests/test_build_gate.js`, `src_build/nob_common.h`, and `specs/src-consolidation/**`.
4. `cmd /c "findstr /S /C:\"NOSTRO_TEST\" src\*.c src\*.h"` — no matches; `cmd /c "findstr /S /C:\"nostro_test_\" src\*.c src\*.h"` — no matches.
5. `cmd /c "findstr /S /R \"nip[0-9][0-9]*_send_json\" src\nips\*.c"` — no matches (the ten definitions are gone and no other file defines one).
6. `cmd /c "findstr /S /C:\"DELETE FROM event WHERE %s\" src\storage.c"` — exactly one match.

`npm test`, `-test-only` wiring changes, docs contracts, and the SIGINT host are **not** part of this gate; they belong to the audit program.

## Open questions

1. **NIP-51 vs NIP-01 kind-range ownership (39093–39999).** NIP-51 claims `30000–39092` for list kinds (`src/nips/nip51.c:82,98,114`), while NIP-01/NIP-09 treat `30000–39999` as addressable/replaceable (`src/nips/nip01.c:53-56,77`; `src/nips/nip09.c:65`). Kinds `39093–39999` are addressable but no NIP enforces a `d` tag. **Recommended default:** change nothing in this program; record the ranges as-is, keep S-31 scoped to the existing `30000–39092` claim, and open a dedicated NIP-ownership spec (with its own red tests) for the gap. Do not widen or narrow a kind range without a wire test.
2. **Canonical NIP-26 delegation semantics (strict vs lenient).** `nip26_set_crypto_services` still has no caller (`src/nips/nip26.c:28,149-150`), so module builds reject delegations while the in-process build verifies them. **Recommended default:** no code change here; `nip26.h` stays untouched; the strict/lenient decision and the crypto-service wiring belong to the audit's Phase 2 NIP-26 item.
3. **Deprecation shim for removed public symbols.** This program removes three `connection_session_*` declarations and `protocol_free_message`. **Recommended default:** no shim. `connection_session_enqueue_ok` has zero callers, the two flush entry points only serve the removed subsystem, and `protocol_free_message` is a duplicate of a symbol that remains. If an out-of-tree module consumes any of them, add a thin wrapper-only shim in a follow-up rather than re-exporting dead logic.
4. **Build wiring for `test_nip_policies` and for the failing-write VFS.** S-13 adds one `nob_c_tests` entry and its source list; S-40 adds one source line to the existing `nob_storage_test_srcs`. **Recommended default:** accept both. These are the only two build changes in this program; no compile flag changes, and the former `-DNOSTRO_TEST` change is withdrawn.
5. **`tests/test_nip09.c` is absent from `nob_c_tests`.** The file exists but no entry references it (`src_build/nob_common.h:941-971`), and audit S-1e owns only the orphan JS suite. **Recommended default:** defer; this program does not wire it.
6. **Commit-failure coverage is in this program, through a test-side VFS.** The remaining unproven finding is the NULL-scope `WHERE` builder (`build_where_clause(NULL)`, `src/storage.c:220-222`), which stays in "verified but not fixed" because its red depends on stack contents. The commit-ownership and upsert-rollback defects are slices S-41 and S-42, driven by a test-owned VFS that returns `SQLITE_IOERR_WRITE` on the first `-wal` write (S-40). No production hook exists, so the old arguments against induction no longer apply: the failure is induced entirely from the test process. **Recommended default:** accept S-40 … S-42; decide independently whether the NULL-scope one-liner is fixed blind (it is a one-line initialisation with no red test) or left to the audit. Nothing else in this spec assumes either answer.
7. **Duplicate keys other than `ids`/`authors`.** Today `kinds` appends, `since`/`until`/`limit` take the last value, `search` leaks the earlier string, and `#<name>` appends a second tag. Only `ids` and `authors` are rejected here (the two that overflow and that touch author policy). **Recommended default:** no change in this program; add one red case per remaining key (and free the overwritten `search` string) in a follow-up parser spec. Do not widen this spec's contract without the matching tests.

## Revision notes

- 2026-11-20 — AC-6 characterisation-note wording clarified; no acceptance change.
- 2026-11-20 — S-6 wording fix: the retained AC-5 case switches only its free call to `protocol_message_free`; AC-5's `protocol_free_message` step is labelled as the historical S-5 pre-refactor run. No acceptance behavior change; AC-6/S-6 test-name mapping and rollback unchanged.
- 2026-11-19 — clarified S-6 rollback safety: create non-overwriting supplemental pre-edit snapshots for newly authorized `protocol.c`/`protocol.h` before any further S-6 edit, verify byte identity before editing, and include both files in S-6 and program-level restore.
- 2026-11-19 — resolved the S-6 schema mismatch: merged rejected-ID cleanup assertions into AC-6's single runtime behavior test, changed S-6's `test_name` to match it, and retained the structural gate as a required supplemental S-6 command/done_when check. Removed AC-43; kept the completed S-5 characterization case and its ownership unchanged.
- 2026-11-19 — amended S-6 after quality review found that consolidation dropped the old destructor's cleanup of message-owned `rejected_subscription_id`: ownership trace confirms parser allocations on invalid-filter REQ/COUNT, old generic cleanup in the S-6 snapshot, no corresponding cleanup in the canonical destructor, and one synchronous relay caller free. AC-6 requires command-independent cleanup while preserving the AC-5 success baseline; the initial amendment added separate AC-43 coverage, later consolidated into AC-6 to satisfy the one-test-per-criterion/slice mapping. S-6 authorizes protocol.c/h with rollback snapshots. Validation-pool caller-flow repair and unrelated parser failure cleanup remain out of scope.
- 2026-10-28 — S-1 execution evidence: HeapWalk(GetProcessHeap()) blind to msvcrt malloc heap; sensor amended to sum GetProcessHeaps(); no scope change.
- 2026-10-25 — critic round 1 findings applied (seams removed, characterisation-first, per-slice rollback, AC fidelity/scoping/runnability, honest partial supersession, falsifiable config test).
- 2026-10-25 — critic round 2 applied: commit-failure slices restored via a test-side failing-write VFS (AC-40 … AC-42, S-40 … S-42); S-6 now lists `tests/test_runtime.c` and switches the AC-5 case to `protocol_message_free`; AC-15 mutant arithmetic corrected to 1 row (`C`); duplicate-key contract narrowed to the two keys with named tests; AC-13 red evidence moved from `heapcheck_verify()` to `HeapValidate`; S-13 ordered after S-3 with `nip_env.c` deliberately excluded; cross-slice rollback replay rule stated; heap sensor gated on glibc 2.33+.
