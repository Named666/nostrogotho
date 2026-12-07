# Test-Suite Refactor — P0–P2 Hardening Program

Status: v6 — ready for implementation (spec-critic round 1 findings 1–10 + S1/S2 implementation amendments applied).
Revision: v2 after spec-critic round 1: addressed findings 1–10.
Revision: v3 after S1 implementation: closed Gap A (src/storage.c semicolon, added to S1) and S1/S2 ordering (joint C-green at S2).
Revision: v4 after S2 implementation: D1 includes added to S2; D2/D3 storage-test reality folded into S15 (temp-file DBs, scope-API migration); full 9/9 C green pinned to S15.
Revision: v5: S10/S13 acceptance reworded to be achievable at their position; full-suite exit-0 gate remains at the S16/S17 end-state re-runs.
Revision: v6: S5 extended with test_hotreload_ws.js minimal syntax fix (pre-existing parse error); §1 status refresh after S1/S2 landed.
Scope: P0 (green tree + DB hygiene + one run-all script per OS), P1 (NIP-42, NIP-13, storage
coverage), P2 (standardized NIP headers, configurable subscription limit).
Audience: implementer subagents working slice by slice; behavioral criteria are Given/When/Then
and name their test function; command/script criteria give the exact command and the asserted
exit code or filesystem evidence.

---

## 1. Problem

The repository is not green from a clean checkout, tests leak SQLite files, there is no single
run-all entry point, and three areas have coverage the audit calls placeholders. Concrete,
verified findings (line numbers are the current tree):

1. **C test build is broken.** `src_build/nob_common.h:766-770` still lists a `tests/test_relay.c`
   row, but that file does not exist; the build fails before running anything.
2. **`tests/test_hotreload.c` does not compile.** The header block is terminated early: the `*/`
   sits on line 9, so lines 10–29 are parsed as code.
3. **`tests/test_storage.c` crashes at exit.** `main()` ends with
   `storage_context_t cleanup_ctx = {0}; cleanup_ctx.deinit();` (lines 609–610) — a call through
   a zero-initialized function pointer.
4. **`test_crash` depends on a binary that nob never builds.** `tests/test_crash.c:47-49` runs
   `build\test_crash_fixtures(.exe)` via `popen`, but no build rule exists for
   `tests/crash_fixtures.c`; today a stale binary in `build/` masks this.
5. **Relay/module build errors — confirmed and fixed in S2.**
   `src/subscriptions/subscription_manager.c:843` called
   `mg_str_contains(mg_str(content), mg_str(base_term))` while the declaration
   (`src/json_util.h:80`) is `bool mg_str_contains(struct mg_str haystack, const char *needle)`.
   The clean-checkout relay build failed exactly as suspected, and `.\nob.exe` additionally
   failed with 14 include-class errors in `src/nips/nip32.c`, `nip38.c`, `nip51.c`, `nip88.c` —
   all missing `#include "protocol/event_tags.h"` for `event_tag_get_all`. Both classes are
   fixed in S2 (no behavior change intended — arity and include fixes only).
6. **`tests/test_auth.js` cannot run.** It uses `signEvent` (lines 81, 175, 300) and `sleep`
   (line 149) without importing them; it installs two runners (`runAllTests()` at line 199 and
   `main()` at line 327) which both start on import and race on port 7481; and it contains
   mutually contradictory expectations — "replay is accepted, idempotent" (lines 104–111) vs
   "replayed challenge must be rejected" (lines 255–263). `testMissingRelayTag` passes a nested
   array as the `relayTag` argument (line 215) instead of constructing a tagless event.
7. **`tests/test_nip13.js` cannot pass as written.** Every `withRelay(...)` block uses
   `relay.connect()` (e.g., line 81) and publishes `EVENT`s without authenticating, but the
   write gate rejects every unauthenticated EVENT (`src/nips/nip42.c:549-553`); and no block
   configures `-min-pow`, so the "rejected" expectations (tests 2, 3, 4, 9, 10b) would fail even
   after a login. (The file's own header says the relay must start with
   `MIN_POW_DIFFICULTY=16` — the wiring is simply missing.)
8. **DB leaks.** `tests/test_hotreload_integration.js:121-125` spawns the relay with no
   `-database`, so it writes the repo-root `./nostrogotho.sqlite` (currently present as a stray
   file) and kills the process without deleting the database. `tests/test_runtime.c:898-914`
   early-returns before its cleanup block, leaking `./test_writer_unit.sqlite` (plus sidecars).
9. **Orphaned test file.** `tests/test_nips_10_12_18_20_25.js` is in no runner; line 496 has a
   stray `'\ '` escape (`'\  NIP-12: ...'` instead of `'\n  NIP-12: ...'`).
10. **No run-all script.** There is no `scripts/` directory; a fresh machine (Node + C compiler
    only) has no single command that builds everything, runs C and JS suites, and leaves the
    tree free of test databases.
11. **Coverage gaps.** NIP-42 negative cases are absent/contradictory; NIP-13 boundary behavior
    (exact/one-below/committed-target/multi-nonce/non-kind-1) is untested; only 10 storage tests
    exist and none pin ordering, inclusive time bounds, tag AND/OR, `ids`, raw LIKE search,
    `escape_like`, delete-by-scope, or count-vs-limit; the subscription limit is hardcoded at 50.
12. **No standardized headers.** The audit's §6.2 header format is present in some test files
    (and partially in others) but not enforced anywhere.

Goal of this program: a clean checkout runs one script per OS that ends with every suite green,
no leaked `*.sqlite*` files, and the P1/P2 coverage above in place as named tests.

## 2. In Scope / Out of Scope

### In scope

- **P0 — green tree**: fix items 1–7 above (compile blockers, `subscription_manager` arity
  check, `test_auth.js`, `test_nip13.js`); fix DB leaks (items 8–9); adopt the orphan JS suite;
  add `tests/test_db_hygiene.js`; add the run-all scripts (`scripts/run-tests.sh`,
  `scripts/run-tests.cmd`) and tree hygiene (`*.sqlite-journal` ignore, remove the stray root DB).
- **P1.1 — NIP-42**: negative-case tests (wrong relay URL, missing relay tag, replayed
  challenge, expired challenge, malformed: bad kind, bad signature, missing challenge tag, wrong
  challenge) plus the minimal production change that makes replay rejection and TTL real:
  per-connection pubkey dedupe (an AUTH event whose pubkey is already authenticated on the
  connection is rejected; the challenge is never consumed or rotated) and a challenge TTL with a
  configurable knob.
- **P1.2 — NIP-13**: expand `tests/test_nip13.js` to the boundary set: exact difficulty, one bit
  below, committed target above/below actual and min, multiple nonce tags (first wins),
  non-kind-1 mined/unmined. Test-only: the current relay policy is pinned as-is.
- **P1.3 — storage**: add the ten named tests listed in S15 (ordering/limit/offset, inclusive
  time bounds, tag AND/OR, `ids`, raw unescaped LIKE search, `escape_like` contract,
  expiration-style delete by time scope, delete-by-scope, count ignores limit/offset,
  duplicate insert). These are the filter→SQL mapping verification (audit §5.4).
- **P2.1 — headers**: the audit §6.2 header (four fields) on every `tests/test_*.c` and
  `tests/test_*.js` file, enforced by a new `tests/test_headers.js`.
- **P2.2 — subscription limit**: make `max_subscriptions_per_connection` settable via env and
  CLI (config-file key already exists), and add a test that a *configured* limit is enforced.

### Out of scope (do not implement here)

- **P3 items** (per `tests/tasks.md`): missing-NIP coverage (NIP-02/03/04/05/10/11/12/15/16/25/50/
  51/57), search→SQL fixes, full `filter_to_json()` round-trip, NIP-50 base-term consistency
  across cache+storage.
- **Hot-reload redesign** (audit Fix 7). Only the minimal comment fix in `tests/test_hotreload.c`
  is in scope; `test_hotreload_ws.js`/`test_hotreload_integration.js` logic is untouched beyond
  the DB-path fix.
- **`test_relay.c` replacement.** Remove the stale build row; do not create a new boot smoke test.
- **Changing NIP-13 policy or NIP-42 semantics beyond TTL + replay rejection** (e.g. challenge
  rotation, consumed-event-id stores, challenge caching, NIP-42 without signed event behavior,
  `auth_required_for_write` config interpretation). Rejecting `kind:22242` via `EVENT` stays
  as-is.
- **Changing any default** (`min_pow_difficulty=0`, `max_subscriptions_per_connection=50`, TTL
  600 s), the protocol-layer limit clamp (500), or storage semantics.
- **`storage_delete_events` limit/offset branch** is broken under the current SQLite build (no
  `SQLITE_ENABLE_UPDATE_DELETE_LIMIT`, no `ORDER BY`) — deferred production fix, not covered by
  these tests (see §3.6 and AC-41).
- **`:memory:` storage contexts** are unsupported by the current two-connection design
  (`db_read_conn` opens a fresh separate database), so in-memory contexts cannot serve reads —
  deferred production fix; storage tests use per-test temp files instead (S15).
- **Crash-test enhancement beyond the fixture build rule** (no new crash fixtures).
- **`tests/test_bench.js`, `tests/hotreload_live_smoke.js`, `tests/dbg_probe.js`** as suite
  members; only `test_bench.js` receives a header (it matches `test_*`).

## 3. Public Contracts

### 3.1 Runners

- `nob -test` is the single C+JS entry point: it builds and runs the C test table
  (`src_build/nob_common.h`) and then runs every JS suite in the `nob_run_node_tests()` list.
  C suite set after this program: `test_crypto`, `test_json_fuzz`, `test_nip_composition`,
  `test_hotreload`, `test_sha256`, `test_storage`, `test_json_util`, `test_runtime`, `test_crash`.
  JS suite set after this program (order matters — both lists below must stay identical):
  `test_auth.js`, `test_nip13.js`, `test_integration.js`, `test_hotreload_integration.js`,
  `test_ws.js`, `test_ws2.js`, `test_hotreload_ws.js`, `test_nips_10_12_18_20_25.js`,
  `test_db_hygiene.js`, `test_headers.js`.
- `tests/package.json` `test:all` must chain exactly the same JS files in the same order.
- The JS phase builds the relay only if `build/main(.exe)` is missing. The run scripts (3.1.1)
  force a fresh relay build; by itself `nob -test` may reuse a stale relay binary.
- npm dependencies install on demand (`nob_ensure_node_deps`); Node 18+ and a C compiler are
  prerequisites, nothing else.

#### 3.1.1 Run-all scripts

- Files: `scripts/run-tests.sh` (bash, Linux/macOS) and `scripts/run-tests.cmd` (Windows cmd).
- Invocation contract (identical observable behavior):
  1. Resolve the repo root from the script's own location and `cd` there; works from any cwd.
  2. If the nob binary (`nob` / `nob.exe`) is missing, compile it per README:
     `gcc -std=c99 -Wall -Wextra -Wpedantic nob.c -o nob` (`-o nob.exe` on Windows).
  3. Pre-clean `test_*.sqlite*` in the repo root.
  4. Delete the relay binary (`build/main` / `build/main.exe`) so the JS phase rebuilds it from
     source; do not touch other `build/` artifacts.
  5. Snapshot all `*.sqlite*` files in the tree (recursive, excluding `.git/`).
  6. Run `nob -test`, capturing its exit code.
  7. Snapshot again; any path present after but not before is a leak: print the paths.
  8. Exit non-zero if `nob -test` failed or a leak was found; otherwise exit 0.
- Scripts must not leave temp files in the repo.

`tests/relay.js` is the shared JS harness: `Relay` spawns `build/main(.exe)` with
`-database <ROOT>/test_nostrogotho_<port>.sqlite -port <port> -service-url ws://127.0.0.1:<port>`
plus `extraArgs`/`envOverrides`; `start()` and `stop()` both delete the database and its
`-shm`/`-wal`/`-journal` sidecars; `withRelay(port, fn, extraArgs, envOverrides)` guarantees
cleanup via `try/finally`; `withAuthConn(...)` adds a NIP-42-authenticated connection and returns
the AUTH `OK` frame. Tests must keep using these helpers (or an equivalent `try/finally`).

### 3.2 Test conventions

- JS tests are clients over WebSocket to a relay spawned per test (or per test block): one relay
  at a time, fresh database per spawn, no cross-test state.
- Deterministic: no fixed sleeping for synchronization. The only sanctioned fixed wait is the
  TTL-expiry test (≥2 s, S12; the threshold is provable — see AC-23); everything else uses
  `waitFor`/condition polling with timeouts.
- All AUTH events must be signed for the spawned relay's actual URL (`relay.wsUrl`), never a
  bare port.
- NIP references cite the vendored texts under `thirdparty/nips/*.md`.
- Test functions are named `testX` (JS) / `test_x` (C), one behavior per function; a failing
  suite exits non-zero (`process.exit(1)` / nob's exit-code check).
- New C storage tests use a per-test temp-file database removed (with sidecars) on every exit
  path (S15; `:memory:` is unsupported — see §2) and free every returned event; new JS tests
  clean up every connection via the existing `finally` blocks.

### 3.3 DB hygiene

- Every test that creates a database uses a controlled path and removes it **and** its
  `-shm`/`-wal`/`-journal` sidecars on success **and** on failure (JS: `withRelay`/`try/finally`;
  C: single cleanup path).
- No test may cause writes to the repo-root default `./nostrogotho.sqlite`.
- C tests use a controlled `./test_*.sqlite` path removed on every exit path (SQLite
  `:memory:` is unsupported by the current two-connection design — see §2).
- `.gitignore` covers `*.sqlite`, `*.sqlite-shm`, `*.sqlite-wal`, and after this program
  `*.sqlite-journal`.
- The run scripts enforce the zero-leak rule via the before/after snapshot (3.1.1).

### 3.4 NIP-42 AUTH contract

Source: `thirdparty/nips/42.md`; implementation `src/nips/nip42.c`.
Current, unchanged elements:

- Client AUTH is `["AUTH", <signed-kind-22242-event>]`; the relay answers with an `OK` frame
  (42.md:37). Relay challenges are `["AUTH", <challenge>]` (42.md:26).
- `kind` must be 22242; `created_at` within ±600 s; the `"challenge"` tag must match the current
  session challenge; the `"relay"` tag is required (presence-checked even without a service URL)
  and, when `service_url` is configured, normalized-compared (`nip42.c:304-354`).
- Success: `["OK", <auth-event-id>, true, ""]`. Failure (any reason):
  `["OK", <auth-event-id>, false, "error: failed to authenticate"]`. Client AUTH without a
  signed event falls through to `["NOTICE", "error: invalid auth"]` (unchanged).
- The write gate rejects unauthenticated EVENT writes with
  `"auth-required: authentication required for event writes"` (unchanged; tests must
  authenticate before publishing).

New in P1.1:

- **Challenge format**: 24 ASCII chars = 16 lowercase-hex random chars followed by the 8-hex-digit
  unix issue time (`<16 hex random><8 hex epoch>`, buffers `char[25]`). Generated by
  `nip42_make_challenge`; parsing lives in `nip42_authenticate_by_id`, which already receives a
  `now` parameter.
- **TTL**: a challenge is valid while `now − issued <= ttl`; unusable formats, unparseable
  challenges, and `issued > now` are rejected (fail closed). Default TTL 600 s, configurable:
  env `AUTH_CHALLENGE_TTL`, CLI `-auth-challenge-ttl <seconds>`, config file
  `limits.auth_challenge_ttl_seconds`; validated to 1..86400 following the `-min-pow` /
  `MIN_POW_DIFFICULTY` / `limits.min_pow_difficulty` wiring trace (`config.c` defaults+validate,
  `config_file.c` known-key + apply_int + defaults template, `main.c` env + CLI, README table).
  The live value is read from `relay_config_t` in the nip42 lifecycle init and stored in the
  module ctx (survives reload like `service_url` does).
- **Replay rejection via per-connection pubkey dedupe (no rotation)**: after all existing
  validations pass, `nip42_authenticate_by_id` checks
  `nip42_is_pubkey_authenticated(connection_id, event->pubkey)` (the existing
  `nip_env_session_has_auth` path); if the pubkey is already authenticated the event is rejected
  with the standard `OK false "error: failed to authenticate"` and is not re-added, otherwise
  the pubkey joins the connection's auth set (existing `nip_env_session_add_auth`). No new host
  services, no ABI change.
- The challenge is **never consumed or replaced on AUTH**: it stays valid until TTL expiry (or
  until the relay sends a new challenge; this relay sends challenges only to unauthenticated
  connections). 42.md:63 "valid for the duration of the connection" holds as-is.
- 42.md's multi-pubkey example is preserved exactly: two AUTH events signed by **different**
  pubkeys against one challenge are both answered `OK true`, including when both are sent
  back-to-back before the client reads either `OK` (42.md:73-76; 42.md:35 "Clients MAY provide
  signed events from multiple pubkeys"). A re-sent identical AUTH event — or any AUTH event for
  a pubkey already authenticated on the connection — is a replay and fails. Same-pubkey
  re-authentication on a live connection is therefore rejected; a reconnecting client gets a
  fresh challenge.
- Success still answers only `["OK", <id>, true, ""]` — no extra frames are emitted, so
  `withAuthConn`/`connectAndAuth` and raw-frame readers are unaffected.

### 3.5 NIP-13 PoW policy (pinned current behavior — no production change)

Quotes from `thirdparty/nips/13.md`: "`difficulty` is defined to be the number of leading zero
bits in the `NIP-01` id" (13.md:11); "The third entry to the nonce tag `SHOULD` contain the
target difficulty" (13.md:26); "clients `MAY` reject a note matching a target difficulty if it
is missing a difficulty commitment" (13.md:26).

Pinned relay policy (`src/nips/nip13.c`):

- The check is active only when `min_pow_difficulty > 0` (config `-min-pow` /
  `MIN_POW_DIFFICULTY` / `limits.min_pow_difficulty`; default 0 disables).
- It applies to **all kinds**, not just kind 1.
- Committed target = the **first** `nonce` tag's element index 2, parsed as a full decimal
  integer in 1..256; missing/invalid/out-of-range ⇒ 0 (no commitment; later `nonce` tags are
  ignored entirely).
- Required = `max(committed, min_pow_difficulty)`; actual = leading zero bits of the event id;
  accepted iff `actual >= required`.
- Rejection reason is exactly `"pow: difficulty <actual> is less than required <required>"`.
- A commitment below the relay minimum does not reject by itself (the relay accepts when
  `actual >= min`); this is one of the NIP's permitted policies.
- Known latent bug, deferred (see §7): `nip13_committed_target(event)` is called before the
  `event == NULL` check (`nip13.c:109-111`).

### 3.6 Storage scope contract

Source: `src/storage.h` (scope struct and API contracts).

- `storage_find_events`: `ORDER BY created_at DESC, id DESC`; `limit == 0` means no limit;
  `offset` skips the newest N matches; zero matches = success with count 0.
- Time bounds come in inclusive and strict pairs: `created_at_at_or_after` (>=) /
  `created_at_after` (>) and `created_at_at_or_before` (<=) / `created_at_before` (<).
- Tag matching: **AND across distinct names, OR within values of one name** (NIP-01 semantics;
  `storage.c:287-342`), implemented over the tag index (`insert_record(indexed_tags…)`).
- `ids`/`ids_count` = exact-ID IN-list; `id`/`pubkey`/`kinds`/`excluded_kind(s)` as declared.
- `search` = NIP-50 term applied as `content LIKE '%<term>%'`: the raw term is inserted without
  escaping, so `%`/`_` inside the term act as wildcards and matching is ASCII case-insensitive.
  Empty/NULL search is ignored. `escape_like()` (storage.c:458-499) is a retained public utility
  (escapes `%`, `_`, `\` with a leading `\`; caller adds `ESCAPE '\'`; NULL-safe; 1 MiB cap
  returns NULL; caller frees) but is **not** on the search path.
- `storage_count_events` has the same scope semantics but **ignores limit and offset**.
- `storage_delete_events` deletes every row matching the scope; zero matches = success with 0
  deleted. Its `limit`/`offset` branch is broken under the current SQLite build (`DELETE …
  LIMIT/OFFSET` requires `SQLITE_ENABLE_UPDATE_DELETE_LIMIT`, which is defined nowhere in the
  build, so `sqlite3_prepare_v2` fails and the call returns false; there is also no `ORDER BY`)
  — deferred production fix (§2), so tests pin delete-by-scope without limit only.
- Duplicate inserts are rejected as `STORAGE_DUPLICATE` (unique event id).
- Layer boundary and mapping intent: request-level `limit` clamping to 500 happens in
  `src/protocol/filter_builder.c:211` (config `limits.max_query_limit`), not in storage;
  `filter_to_scope` is a static helper (`src/subscriptions/subscription_manager.c:32`) not
  linked into `test_storage`. The P1.3 tests are therefore the demanded filter→SQL mapping
  verification (audit §5.4): each pins one scope field that a REQ filter compiles down to —
  `ids` (ID IN-list), tag pairs (AND across names, OR within one name), inclusive
  `since`/`until` bounds, `limit`/`offset` on find, `search` (NIP-50 LIKE), count, and
  delete-by-scope — against `storage_find_events` / `storage_count_events` /
  `storage_delete_events`; wire-level end-to-end coverage stays in `test_integration.js`.

### 3.7 Subscription limit contract

- Field `max_subscriptions_per_connection` already exists: default `DEFAULT_MAX_SUBSCRIPTIONS`
  50 (`config.c:10`), file key `limits.max_subscriptions_per_connection` (`config_file.c:352`),
  validated 1..100000 (`config.c:132`).
- New: env `MAX_SUBSCRIPTIONS_PER_CONNECTION`, CLI `-max-subscriptions <n>` (layering:
  defaults → config file → env → CLI, following `-min-pow`).
- Enforcement (unchanged): when a new `REQ` would exceed the limit the relay answers
  `["CLOSED", <sub-id>, false, "error: too many subscriptions"]` and does not create the
  subscription (`relay.c:1389-1391`).

### 3.8 Standardized NIP headers (audit §6.2)

Exact format (audit `tests/TEST_AUDIT_REPORT.md` lines 606–612):

```javascript
/**
 * Test: <description>
 * NIPs: NIP-01 (event flow), NIP-42 (AUTH), NIP-45 (COUNT)
 * Spec sections: NIP-01 § "Communication", NIP-42 § "Authentication"
 * PLAN.md sections: §1.5 (Protocol/Transport), §1.6 (Filter->SQL)
 */
```

Required: every file matching `tests/test_*.c` or `tests/test_*.js` carries a first block
comment with those four fields, in that order. C files use `/* … */` with the same `*` line
prefix (style of `tests/test_nip_composition.c`); JS files use the `/** … */` form above.
`NIPs:` is `N/A (…)` for infrastructure tests. Fields must describe the file's actual content;
glossary/citation lines may follow. Enforcement: new `tests/test_headers.js`
(`testHeadersOnAllTestFiles`) — kept as a test because it is the only automatable check for this
criterion (a review-only requirement would silently drift as files are added; the checker fails
on any new `test_*.{c,js}` file without a header).

## 4. Acceptance Criteria

Every criterion is Given/When/Then. Behavioral criteria name the test function that verifies
them; build/script criteria give the exact command plus the exit-code or filesystem evidence
asserted.

### P0

- **AC-1 — Clean-checkout C suite is green.** Given a tree with no `build/` directory, when
  `nob -test` runs, then every C test in the table compiles (no `test_relay.c` row) and each
  binary exits 0. Command: `nob -test`; evidence: the C-phase output shows all nine binaries
  run with no C-phase failure line (`test_crypto`, `test_json_fuzz`, `test_nip_composition`,
  `test_hotreload`, `test_sha256`, `test_storage`, `test_json_util`, `test_runtime`,
  `test_crash`). The command's overall exit code becomes 0 only once the JS phase is fixed too
  (S3–S10). C-phase green is reached in three steps: at S1, 7/9 binaries are runtime-green with
  `test_storage` compile-fixed but runtime-red (owned by S15) and `test_runtime` pending S2; S2
  makes all 9 compile with 8/9 runtime-green (only `test_storage` red); the full nine-binary
  runtime green (9/9) is required at S15 completion (see S1/S2/S15 verification).
- **AC-2 — Crash fixture is built by nob.** Given a clean `build/`, when `nob -test` reaches
  `test_crash`, then nob has just produced `build/test_crash_fixtures(.exe)` from
  `tests/crash_fixtures.c` and the test's four fixture subprocesses run. Command: `nob -test`;
  assertion: `test_crash` exits 0 and `build/test_crash_fixtures(.exe)` exists after the build
  step.
- **AC-3 — Relay builds from clean checkout.** Given no `build/main(.exe)`, when `nob` runs,
  then the relay compiles and links without errors (the confirmed `mg_str_contains` arity fix
  in `subscription_manager.c` plus the missing `protocol/event_tags.h` includes in the NIP
  modules; see S2). Command: `nob`; assertion: exit code 0 and `build/main(.exe)` exists.
- **AC-4 — `test_auth.js` is green under current relay behavior.** Given the fixed file, when
  `node tests/test_auth.js` runs, then the module has exactly one runner, imports everything it
  uses, and all assertions pass against the *current* relay (no replay-refusal expectation yet).
  Test: `tests/test_auth.js` (whole file).
- **AC-5 — `test_nip13.js` is green.** Given the fixed file, when `node tests/test_nip13.js`
  runs, then every block starts the relay with `-min-pow 16` and authenticates its connection
  before publishing, and all existing checks pass. Test: `tests/test_nip13.js` (whole file).
- **AC-6 — Hot-reload integration test creates no root DB.** Given the Linux prerequisites,
  when `node tests/test_hotreload_integration.js` runs, then the spawned relay is started with
  `-database ./test_hotreload_integration_<port>.sqlite` and the file removes that database and
  all sidecars on success and failure. Test: `test_hotreload_integration.js` (file-level,
  Linux; Windows SKIP path unchanged).
- **AC-7 — `test_writer_thread` leaves no DB on any path.** Given a storage-init failure or the
  normal path, when `nob -test` runs `test_runtime`, then `./test_writer_unit.sqlite` and its
  sidecars are removed on every exit path. Test: `test_runtime` (`test_writer_thread`).
- **AC-8 — Orphan NIP suite is adopted.** Given the wired runners, when
  `node tests/test_nips_10_12_18_20_25.js` runs and when `nob -test` runs the JS phase, then the
  file executes with all client-side assertions passing and appears in both runner lists in the
  same position (the stray escape at line 496 is fixed). Test:
  `tests/test_nips_10_12_18_20_25.js`.
- **AC-9 — `withRelay` removes the DB on success.** Given `tests/test_db_hygiene.js`, when a
  `withRelay` body returns normally, then `<dbPath>` and `-shm`/`-wal`/`-journal` do not exist.
  Test: `testWithRelayRemovesDbOnSuccess`.
- **AC-10 — `withRelay` removes the DB when the body throws.** Given the same file, when the
  body throws, then the error propagates and the database plus sidecars are still gone. Test:
  `testWithRelayRemovesDbWhenBodyThrows`.
- **AC-11 — Run-all scripts execute the full suite and propagate failures.** Given Node and a C
  compiler on PATH, when `scripts\run-tests.cmd` (Windows) or `bash scripts/run-tests.sh`
  (Linux) is invoked from any directory, then bootstrap/pre-clean/relay-rebuild/snapshot steps
  run and `nob -test` covers every C test and every JS suite. Command:
  `scripts\run-tests.cmd` (check `%ERRORLEVEL%`) or `bash scripts/run-tests.sh` (check `$?`);
  assertion: exit code 0 on a green tree, non-zero iff a suite failed.
- **AC-12 — Run-all scripts leave no new databases.** Given the pre-run snapshot, when the run
  completes, then no `*.sqlite*` path exists that did not exist before; any leak is printed and
  forces a non-zero exit. Command: same script invocations as AC-11; assertion: the snapshot
  diff output is empty and the exit code is 0 (a leaked path would make it non-zero).
- **AC-13 — No known test database exists after a full run (filesystem assertion).** Given a
  clean tree and a full `scripts\run-tests.cmd` / `bash scripts/run-tests.sh` run that exits 0,
  when it completes, then none of these paths exists under the repo root or `tests/`:
  `nostrogotho.sqlite`, `test_nostrogotho_*.sqlite*`, `test_writer_unit.sqlite*`,
  `test_hotreload_integration_*.sqlite*` — nor any other `*.sqlite*`. Command:
  `Get-ChildItem -Recurse -Filter *.sqlite*` (Windows) / `find . -name '*.sqlite*' -not -path
  './.git/*'` (Unix) prints nothing. (The stray-file deletion and `*.sqlite-journal` ignore land
  in S9.)

### P1.1 — NIP-42

- **AC-14 — Wrong relay URL rejected; failed AUTH does not consume the challenge.** Given a
  relay with its service URL configured, when an AUTH event carries `wss://evil.example.com/`,
  then the relay answers `OK false "error: failed to authenticate"`; when a correct AUTH with
  the same original challenge follows, then it succeeds. Test: `testWrongRelayUrl`.
- **AC-15 — Missing `"relay"` tag rejected.** Given a signed kind-22242 event with only a
  `"challenge"` tag, when sent via AUTH, then the relay answers `OK false`. Test:
  `testMissingRelayTag`.
- **AC-16 — Bad kind rejected.** Given a signed event with `kind` ≠ 22242 carrying valid
  challenge/relay tags, when sent via AUTH, then the relay answers `OK false`. Test:
  `testAuthBadKind`.
- **AC-17 — Bad signature rejected.** Given a kind-22242 AUTH event whose `sig` is corrupted,
  when sent, then the relay answers `OK false`. Test: `testAuthBadSignature`.
- **AC-18 — Missing challenge tag rejected.** Given a signed kind-22242 event with only a
  `"relay"` tag, when sent, then the relay answers `OK false`. Test:
  `testAuthMissingChallengeTag`.
- **AC-19 — Wrong challenge value rejected.** Given an AUTH event whose `"challenge"` tag is a
  syntactically plausible but different string, when sent, then the relay answers `OK false`.
  Test: `testAuthWrongChallenge`.
- **AC-20 — Happy path.** Given a fresh connection, when the client receives `["AUTH", c]`
  and sends a correct signed AUTH event, then the relay answers `OK true` (empty reason). Test:
  `testHappyPath`.
- **AC-21 — Replayed AUTH rejected.** Given a successful AUTH (the pubkey is now authenticated
  on the connection), when the identical signed event is sent again, then the relay answers
  `OK false "error: failed to authenticate"`. Test: `testReplayedChallenge`.
- **AC-22 — Multi-pubkey auth over one challenge (NIP-42 example).** Given a fresh connection
  and its challenge `c1`, when two AUTH events signed by **different** keys, both carrying
  `challenge: c1`, are sent back-to-back before the client reads either answer (mirroring
  `thirdparty/nips/42.md:73-76`), then the relay answers `OK true` for both; when a third AUTH
  event from a third key carrying `c1` is sent after those OKs, it also succeeds (the challenge
  is still valid — no rotation); when either of the first two events is re-sent, it is rejected
  as a replay (`OK false "error: failed to authenticate"`). Test:
  `testMultiPubkeySingleChallenge`.
- **AC-23 — Expired challenge rejected.** Given a relay started with `-auth-challenge-ttl 1`,
  when a client waits **≥2 s** after receiving its challenge (threshold: the challenge's
  embedded issue second is floor-time, so waiting 2 s guarantees `now − issued ≥ 2 > ttl = 1`)
  and then sends a correct AUTH, then the relay answers `OK false`; when another connection
  authenticates immediately, then it succeeds, proving a live challenge within TTL works. Test:
  `testExpiredChallenge`.
- **AC-24 — Challenge TTL config: default 600, range 1..86400, invalid values abort startup.**
  Given a temp path with no config file, when the relay starts with `--config <tmp>/config.json`
  (via `withRelay`), then the generated file parses as JSON with
  `limits.auth_challenge_ttl_seconds == 600` and an immediate AUTH succeeds (the default path
  works); when the relay binary (`RELAY_EXE`) is spawned directly with the same flags
  `tests/relay.js` uses plus `-auth-challenge-ttl 0` or `-auth-challenge-ttl 86401`, then it
  exits non-zero before serving. Test: `testChallengeTtlConfig` (clean up the temp file).

### P1.2 — NIP-13 (policy pinned in §3.5)

- **AC-25 — Mined event accepted.** Given `-min-pow 16`, when a kind-1 event with a valid
  `["nonce", <n>, "16"]` commitment and ≥16 leading zero id bits is published, then `OK true`.
  Test: `testMinedAccepted`.
- **AC-26 — Unmined event rejected with exact reason.** Given `-min-pow 16` and a kind-1 event
  with **no** `nonce` tag whose id has **exactly 15** leading zero bits, when published, then
  `OK false` with the reason exactly `pow: difficulty 15 is less than required 16`. Test:
  `testUnminedRejectedWithPowReason`.
- **AC-27 — Exact difficulty accepted (boundary).** Given `-min-pow 16` and an id with exactly
  16 leading zero bits whose (only) `nonce` tag commits `"16"`, when published, then `OK true`.
  Test: `testExactDifficultyAccepted`.
- **AC-28 — One bit below rejected (boundary).** Given `-min-pow 16` and an id with exactly 15
  leading zero bits whose `nonce` tag commits `"16"`, when published, then `OK false` with the
  reason exactly `pow: difficulty 15 is less than required 16`. Test:
  `testOneBitBelowRejected`.
- **AC-29 — Committed target above actual rejected.** Given `-min-pow 16` and a `nonce` tag
  committing `"20"` while the id has exactly 16 leading zero bits, when published, then
  `OK false` with the reason exactly `pow: difficulty 16 is less than required 20`. Test:
  `testCommittedTargetAboveActualRejected`.
- **AC-30 — Committed target below min still uses min.** Given `-min-pow 8` and a `nonce` tag
  committing `"4"` while the id has exactly 8 leading zero bits, when published, then `OK true`
  (required = `max(4, 8)` = 8). Test: `testCommittedTargetBelowMinStillUsesMin`.
- **AC-31 — First nonce tag wins.** Given `-min-pow 8` and an id with exactly 16 leading zero
  bits: (a) tags `[["nonce","x","21"], ["nonce","y","2"]]` → `OK false` with the reason exactly
  `pow: difficulty 16 is less than required 21` (required 21 from the first tag); (b) tags
  `[["nonce","x","2"], ["nonce","y","21"]]` → `OK true` (required `max(2, 8)` = 8). Test:
  `testMultipleNonceTagsFirstWins`.
- **AC-32 — Non-kind-1 mined accepted.** Given `-min-pow 16`, when a kind-7 event with a
  `["nonce", <n>, "16"]` commitment and an id with exactly 16 leading zero bits is published,
  then `OK true`. Test: `testNonKindOneMinedAccepted`.
- **AC-33 — Non-kind-1 unmined rejected.** Given `-min-pow 16` and a kind-7 event with no
  `nonce` tag whose id has exactly 15 leading zero bits, when published, then `OK false` with
  the reason exactly `pow: difficulty 15 is less than required 16`. Test:
  `testNonKindOneUnminedRejected`.

### P1.3 — Storage (contract in §3.6; filter→SQL mapping intent per audit §5.4)

- **AC-34 — Limit, offset, ordering (find).** Given events with distinct `created_at`, when
  queried with `limit`/`offset`, then results follow `created_at DESC, id DESC`, `offset` skips
  the newest matches, and `limit == 0` returns all. Test: `test_scope_limit_and_ordering`.
- **AC-35 — Inclusive time bounds.** Given events exactly on `T`, when queried with
  `at_or_after`/`at_or_before` vs strict `after`/`before`, then the inclusive bounds include the
  boundary and the strict ones exclude it. Test: `test_scope_time_range_inclusive`.
- **AC-36 — Tag AND across names, OR within a name.** Given `#e`-tagged and `#p`-tagged events,
  when scoped with two names, then only events having both match; when scoped with two values
  of one name, then events having either value match. Test:
  `test_scope_multi_tag_and_semantics`.
- **AC-37 — ID list.** Given events A/B/C, when scoped with `ids = [A, C]`, then A and C are
  returned and B is not. Test: `test_scope_ids_list`.
- **AC-38 — Search is a raw LIKE pattern.** Given contents `50% off` and `5000 off`, when the
  scope search is `"0%"`, then both match (the `%` acts as a wildcard) — pinning the current
  unescaped behavior. Test: `test_search_like_unescaped_current_behavior`.
- **AC-39 — `escape_like` contract.** Given input containing `%`, `_`, `\`, when escaped, then
  each is prefixed with `\`; NULL input returns NULL; >1 MiB input returns NULL; result is
  caller-owned. Test: `test_escape_like_contract`.
- **AC-40 — Expiration-style delete by time scope.** Given old and new events, when
  `storage_delete_events` runs with a `created_at_before` bound, then only the older events are
  deleted and the reported count matches. Test: `test_delete_expired_by_time_scope`.
- **AC-41 — Delete by scope (no limit).** Given events of two kinds, when
  `storage_delete_events` runs with a scope filtering one kind and no `limit`/`offset` (that
  branch is broken under the shipped SQLite build — see §3.6), then exactly the matching rows
  are deleted, the reported count matches, and a following find returns only the survivors.
  Test: `test_delete_events_by_scope`.
- **AC-42 — Count ignores limit/offset.** Given a scope with matches and a limiting `limit`,
  when `storage_count_events` runs, then the full match count is returned. Test:
  `test_count_ignores_limit_and_offset`.
- **AC-43 — Duplicate insert rejected.** Given a successfully inserted event id, when the same
  id is inserted again, then the result is `STORAGE_DUPLICATE` and only one row exists. Test:
  `test_duplicate_insert_rejected`.

Mapping intent and case justification: each case above pins one scope field that
`filter_to_scope` compiles a REQ filter down to (see §3.6); `escape_like` and duplicate-insert
are retained because both are public, currently uncovered contracts (`STORAGE_DUPLICATE` is the
writer's dedupe signal; the README storage row already advertises `escape_like` boundaries).

### P2

- **AC-44 — Standardized headers everywhere.** Given the final file set, when
  `node tests/test_headers.js` runs, then every `tests/test_*.c` and `tests/test_*.js` file has
  the §3.8 four-field header in order, and the checker itself runs in both runner lists. Test:
  `testHeadersOnAllTestFiles`.
- **AC-45 — Configured subscription limit enforced.** Given a relay started with
  `-max-subscriptions 5` via `withAuthConn(port, fn, testSecretKey(), ['-max-subscriptions',
  '5'])` (3rd parameter is `sk`, 4th is `extraArgs` — `tests/relay.js:372`), when a connection
  opens 5 subscriptions (all EOSE) and sends a 6th REQ, then the relay answers
  `["CLOSED", "sub-5", false, "error: too many subscriptions"]` and the default-limit test
  (`testSubscriptionLimits(50, 10)`) still passes. Test: `testConfiguredSubscriptionLimit`.

## 5. Edge Cases and Non-Goals

- **Replay semantics (S13).** Rejection is per-connection pubkey dedupe, not a consumed-challenge
  list: an AUTH event whose pubkey is already authenticated on the connection is rejected; the
  challenge itself is never consumed and stays valid until TTL expiry. Both a re-sent identical
  event and a freshly signed same-pubkey event are rejected. Two AUTH events with different
  pubkeys over one challenge are both accepted, in any order — including both sent before the
  client reads either `OK` (42.md:73-76).
- **Same-pubkey re-AUTH on a live connection is rejected** (already authenticated); the relay
  sends challenges only to unauthenticated connections, so this is a replay path by definition.
  A reconnecting client gets a fresh challenge. Cross-connection replay of a captured event
  fails at the per-connection challenge comparison.
- **No extra frames after login**: success still answers only `OK true`; `withAuthConn`/
  `connectAndAuth` and raw-frame readers are unaffected.
- **TTL test sleep.** One bounded sleep (≥2 s) in `testExpiredChallenge` is the sole exception
  to the no-fixed-sleep rule; 2 s guarantees `now − issued ≥ 2 > ttl = 1` despite the
  second-granular embedded issue time.
- **Mining boundaries.** "Exactly N bits" / "one bit below" cases must mine until the id has
  *exactly* the target bit count (loop over nonce/content), never "≥ candidate" — otherwise the
  boundary assertions are flaky.
- **NIP-13 latents** (deferred): the `nip13_committed_target` NULL-order call; commitment below
  min is accepted (NIP permits stricter); out-of-range committed values are treated as absent.
- **Search quirks pinned, not fixed:** searching `%`-containing input is a wildcard query; the
  LIKE path never calls `escape_like`; case-insensitivity is SQLite's ASCII default. NIP-50
  improvements remain P3.
- **Storage layer boundary and mapping verification:** request `limit` clamp 500 lives in
  `filter_builder.c:211`; the storage scope takes `limit` literally (0 = unlimited).
  `filter_to_scope` is static and not unit-testable, so the P1.3 scope tests are the mapping
  checks (audit §5.4): ids list, tag AND/OR, raw LIKE, inclusive time bounds, find limit/offset,
  count, delete-by-scope.
- **`storage_delete_events` limit/offset is broken** under the shipped SQLite build (no
  `SQLITE_ENABLE_UPDATE_DELETE_LIMIT`, no `ORDER BY`): deferred production fix (§2); delete
  coverage is by time scope (AC-40) and by filter scope (AC-41), both without limit.
- **`test_storage.c` null `deinit` fix** is a deletion/guard, not new behavior; S15 migrates
  the per-test contexts to temp-file databases, so each test's single cleanup path deinits its
  own context and removes the database + sidecars (success and failure; no `:memory:` fallback
  — see §2).
- **`nob -test` without the scripts** may reuse an existing relay binary; only the run scripts
  force a rebuild. This is accepted for S1–S9 timing but the scripts are the supported entry.
- **Windows cannot exercise** `test_hotreload_integration.js` (SKIP); its DB fix is verified on
  Linux builders only.
- **`./config.json`** (auto-created with defaults, read for every relay spawn since tests run
  with cwd = repo root) is intentionally left outside this program's control; all tests must
  pass with default values. See §7.
- Non-goals mirror §2: P3, hot-reload redesign, NIP-13 policy changes, new defaults, crash
  fixtures, benchmark/smoke tooling.

## 6. Task Slices

Slices are ordered P0→P1→P2 and serialized where files overlap (nob_common.h / package.json are
shared by S1, S7, S8, S16; test_auth.js by S3, S11–S13; test_nip13.js by S4, S14;
test_storage.c by S1, S15; test_runtime.c by S6 alone; test_integration.js by S13, S16, S17).
Each slice is one behavior; "verification" is the command that must pass at slice completion.

### P0

- **S1 — Restore the green C build** (AC-1, AC-2).
  Files: `src_build/nob_common.h` (drop the stale `test_relay` row and its comment; remove the
  now-dead `relay_srcs[]` array whose only consumer was that row — leaving it triggers an
  unused-variable warning in nob's own build; this removal is an authorized part of S1; add a
  build step compiling `tests/crash_fixtures.c` — same compiler/flags and dependency set as
  `test_crash` — to `build/test_crash_fixtures(.exe)` before `test_crash` runs),
  `src/storage.c` (add the missing `;` terminating the `pragmas_sql` string literal after
  `"PRAGMA wal_autocheckpoint = 1000;"` (line 1685) — current build error
  `src/storage.c:1687:5: error: expected ',' or ';' before 'char'`; one-character production
  fix, no behavior change — Gap A), `tests/test_hotreload.c` (terminate the header comment
  correctly at line ~29; no logic change), `tests/test_storage.c` (remove the NULL `deinit`
  call at lines 609–610 or guard it; exit code stays `g_fail ? 1 : 0`), `README.md` (drop the
  stale `| relay | tests/test_relay.c | …` row from the C-suite table, line ~95).
  Test names: `nob -test` C phase; `test_hotreload`; `test_storage`; `test_crash`.
  Deps: none. Verification (S1 completion evidence): `nob -test` C phase → the four S1 edits +
  Gap A make `test_storage` compile, but its existing 10 tests are runtime-red under the
  refactored scope API (D2/D3 — owned by S15) and `test_runtime` still fails to compile pending
  S2's arity fix; the other 7 binaries are runtime-green. Closure unit (S1 gap + S2): all 9 C
  binaries compile, `test_runtime` is green (267/0), 8/9 runtime-green — `test_storage` is the
  only C-phase runtime red. The full 9/9 C phase is required at S15 completion (see S15
  verification). Capture the C-phase lines as evidence. The command's overall exit code may
  still be non-zero at this slice because the JS phase is not yet fixed (S3–S10).
- **S2 — Relay builds clean; all 9 C binaries compile; test_runtime green** (AC-3).
  Files: `src/subscriptions/subscription_manager.c` (fix the confirmed arity error at line 843:
  the build fails with `mongoose.h:1597:19: error: incompatible type for argument 2 of
  'mg_str_contains'`; use `mg_str_contains(mg_str(content), base_term)`, declaration
  `src/json_util.h:80`), `src/nips/nip32.c`, `src/nips/nip38.c`, `src/nips/nip51.c`,
  `src/nips/nip88.c` (add the missing `#include "protocol/event_tags.h"` for `event_tag_get_all`
  — the 14 remaining `.\nob.exe` errors are all of this class; include-class fix only — if new
  error classes appear once the includes resolve, stop and report, do not expand).
  Test name: relay build (no unit test; downstream suites depend on it).
  Deps: S1 (compile fixes + fixture rule). Verification: `.\nob.exe` builds `build/main(.exe)`
  with zero errors; all 9 C binaries compile; `test_runtime` is runtime-green (267 passed /
  0 failed); the only remaining C-phase runtime red is `test_storage` (owned by S15 — the full
  9/9 C phase lands there). The JS phase may still be red until S3–S10; this slice closes the
  build and the C phase except `test_storage`.
- **S3 — Make `test_auth.js` runnable and green under current behavior** (AC-4).
  Files: `tests/test_auth.js`. Fix imports (`signEvent`, `sleep`), collapse to a single runner,
  fix `testMissingRelayTag` to build a genuinely tagless event, build every AUTH event with
  `relay.wsUrl`, and keep only assertions that hold against the current relay: drop the
  "replay accepted" expectation (AC-21 flips it in S13) and the no-assertion synthetic tests;
  keep the second-pubkey-same-challenge assertion (it matches AC-22 both before and after S13).
  Replay/TTL/single-use expectations arrive in S11–S13.
  Test name: `tests/test_auth.js` (whole file). Deps: S2. Verification:
  `node tests/test_auth.js` exits 0.
- **S4 — Make `test_nip13.js` green** (AC-5).
  Files: `tests/test_nip13.js`. Every block: `withRelay(PORT, fn, ['-min-pow',
  String(DIFFICULTY)])` and authenticate via `relay.connectAndAuth(...)` (assert the OK) instead
  of `relay.connect()`. No renames here (that is S14).
  Test name: `tests/test_nip13.js`. Deps: S2. Verification: `node tests/test_nip13.js` exits 0.
- **S5 — Hot-reload test hygiene: integration DB leak + `test_hotreload_ws.js` syntax fix** (AC-6).
  Files: `tests/test_hotreload_integration.js` (pass
  `-database ./test_hotreload_integration_<port>.sqlite` to the spawn at line 121 and delete the
  database + sidecars in `finally`; Linux path, Windows SKIP stays), `tests/test_hotreload_ws.js`
  (pre-existing syntax error — file mtime 2026-10-15, likely a half-applied edit, not a race
  condition; minimal syntax fix so the suite parses and runs to completion; do NOT touch the
  test's race/polling semantics or any hot-reload production behavior (deferred per scope)).
  Test names: `test_hotreload_integration.js`; `test_hotreload_ws.js`. Deps: S2.
  Verification: on Linux, `node tests/test_hotreload_integration.js` exits 0 and leaves no
  `*.sqlite*`; `node tests/test_hotreload_ws.js` runs to completion (pass/skip, no parse error)
  with the DB cleanup invariants holding; on Windows verify the integration fix by code review +
  `nob -test`; no hot-reload semantics changed.
- **S6 — Stop the `test_runtime` writer DB leak** (AC-7).
  Files: `tests/test_runtime.c`. Give `test_writer_thread` one cleanup path (e.g. `goto`
  cleanup) that removes `./test_writer_unit.sqlite`, `-shm`, `-wal`, `-journal` on the
  early-return path too.
  Test name: `test_runtime` (`test_writer_thread`). Deps: S1. Verification: `nob -test`
  (test_runtime) and no `test_writer_unit.sqlite*` remains afterwards.
- **S7 — Adopt the orphan NIP suite** (AC-8).
  Files: `tests/test_nips_10_12_18_20_25.js` (fix `'\  NIP-12'` → `'\n  NIP-12'` at line 496),
  `src_build/nob_common.h` (append to the JS list), `tests/package.json` (append to `test:all`;
  lists stay identical in set and order).
  Test name: `tests/test_nips_10_12_18_20_25.js`. Deps: S1 (same file), S3, S4 (green JS list).
  Verification: `node tests/test_nips_10_12_18_20_25.js` exits 0.
- **S8 — Add `tests/test_db_hygiene.js`** (AC-9, AC-10).
  Files: `tests/test_db_hygiene.js` (new; `testWithRelayRemovesDbOnSuccess`,
  `testWithRelayRemovesDbWhenBodyThrows` asserting `<dbPath>` and sidecars are absent after
  return and after a thrown body), `src_build/nob_common.h`, `tests/package.json` (wire it).
  Test names: the two functions above. Deps: S7 (shared runner files). Verification:
  `node tests/test_db_hygiene.js` exits 0.
- **S9 — Tree hygiene** (AC-13).
  Files: `.gitignore` (add `*.sqlite-journal`); working tree (delete the stray root
  `nostrogotho.sqlite`).
  Test name: none (covered by AC-12/AC-13 evidence). Deps: none. Verification: the stray root
  DB is gone and the AC-13 filesystem command prints nothing; `git check-ignore -v
  test_foo.sqlite-journal` matches `*.sqlite-journal`.
- **S10 — Run-all scripts per OS** (AC-11, AC-12).
  Files: `scripts/run-tests.sh`, `scripts/run-tests.cmd` (new), implementing §3.1.1.
  Test names: script invocations. Deps: S1–S9 (full suite must be green for the exit-0 path).
  Verification: `scripts\run-tests.cmd` (Windows) and `bash scripts/run-tests.sh` (Linux), run
  from a clean state, perform the §3.1.1 steps (nob bootstrap if missing, `test_*.sqlite*`
  pre-clean, forced relay rebuild, before/after snapshots), invoke the full suite via `nob -test`
  (C phase + every JS suite in both runner lists, adopted files included) to completion and
  propagate its exit code (non-zero is expected at this position — C is 8/9 until S15), leaving
  no stray DB artifacts; the "exit 0 from a clean state, full suite green" gate is evaluated at
  the final end-state step — the S16/S17 re-runs of both scripts (see S16/S17), not here.

### P1

- **S11 — NIP-42 negative-case tests (no production change)** (AC-14…AC-20).
  Files: `tests/test_auth.js` (final function set: `testHappyPath`, `testWrongRelayUrl`,
  `testMissingRelayTag`, `testAuthBadKind`, `testAuthBadSignature`, `testAuthMissingChallengeTag`,
  `testAuthWrongChallenge`).
  Test names: those seven. Deps: S3. Verification: `node tests/test_auth.js` exits 0.
- **S12 — Challenge TTL** (AC-23, AC-24; no rotation or dedupe exists yet, so this slice adds
  only expiry + config validation).
  Files: `src/nips/nip42.c`, `src/nips/nip42.h` (24-char challenge, `char[25]` buffers, TTL check
  in `nip42_authenticate_by_id` using its `now`, value from module ctx), `src/relay/config.c` +
  `config.h` (`DEFAULT_AUTH_CHALLENGE_TTL 600`, `CHECK_RANGE` 1..86400, env/CLI fields),
  `src/relay/config_file.c` (known key + apply_int + defaults template line
  `"auth_challenge_ttl_seconds": 600`), `src/main.c` (env `AUTH_CHALLENGE_TTL`, CLI
  `-auth-challenge-ttl` via `parse_int`, usage line), `README.md` (configuration table row),
  `tests/test_auth.js` (`testExpiredChallenge` with `-auth-challenge-ttl 1` and a ≥2 s wait;
  `testChallengeTtlConfig`: spawn `RELAY_EXE` directly with the relay.js flags plus
  `-auth-challenge-ttl 0` / `86401` → non-zero exit; spawn via
  `withRelay(port, fn, ['--config', <tmp>/config.json])` → `JSON.parse` the generated defaults
  and assert `limits.auth_challenge_ttl_seconds === 600`, then authenticate).
  Test names: `testExpiredChallenge`, `testChallengeTtlConfig`. Deps: S11. Verification:
  `node tests/test_auth.js` exits 0.
- **S13 — Replay rejection via per-connection pubkey dedupe** (AC-21, AC-22).
  Files: `src/nips/nip42.c` (in `nip42_authenticate_by_id`, after the existing validations:
  reject when `nip42_is_pubkey_authenticated(connection_id, event->pubkey)` is already true,
  else add as today; the challenge is not consumed or replaced and no extra frames are sent),
  `tests/test_auth.js` (`testReplayedChallenge`, `testMultiPubkeySingleChallenge`),
  `tests/test_integration.js` (flip the wrong-relay scenario's replay expectation at lines
  ~560-566 from `OK true` to `OK false` and update its comment; the second-pubkey assertion
  stays `OK true`).
  Test names: `testReplayedChallenge`, `testMultiPubkeySingleChallenge`. Deps: S12.
  Verification: `node tests/test_auth.js` exits 0; `node tests/test_integration.js` exits 0 (the
  auth-related JS suites reach green here); the `nob -test` C phase shows no regressions vs the
  post-S2 end-state (8/9 runtime-green with `test_storage` the sole C-phase runtime red, owned
  by S15) — dedupe can affect any suite that re-auths a pubkey on one connection.
- **S14 — NIP-13 boundary expansion** (AC-25…AC-33).
  Files: `tests/test_nip13.js` (rename/expand to `testMinedAccepted`,
  `testUnminedRejectedWithPowReason`, `testExactDifficultyAccepted`, `testOneBitBelowRejected`,
  `testCommittedTargetAboveActualRejected`, `testCommittedTargetBelowMinStillUsesMin`,
  `testMultipleNonceTagsFirstWins` (relay `-min-pow 8`, exact-16-bit ids, both tag orders),
  `testNonKindOneMinedAccepted`, `testNonKindOneUnminedRejected`). Policy is pinned by §3.5;
  every boundary case fixes its exact `-min-pow` value, nonce commitment and id bit-count (see
  AC-25…AC-33). If any case shows the code disagreeing with §3.5, stop and raise an open
  question instead of changing production code.
  Test names: the nine functions. Deps: S4. Verification: `node tests/test_nip13.js` exits 0.
- **S15 — Storage contract tests (filter→SQL mapping verification)** (AC-34…AC-43).
  Files: `tests/test_storage.c` (add `test_scope_limit_and_ordering`,
  `test_scope_time_range_inclusive`, `test_scope_multi_tag_and_semantics`, `test_scope_ids_list`,
  `test_search_like_unescaped_current_behavior`, `test_escape_like_contract`,
  `test_delete_expired_by_time_scope`, `test_delete_events_by_scope` (kind-filtered delete with
  no `limit` — the limit branch is broken under the shipped SQLite build, §3.6),
  `test_count_ignores_limit_and_offset`, `test_duplicate_insert_rejected`; register them in
  `main()`; update the existing 10 tests to the refactored scope API where required (e.g. remove
  the snprintf-into-NULL-buffer pattern at `tests/test_storage.c:212` and similar) while
  preserving their assertions). Each case pins one scope field a REQ filter compiles down to
  (mapping intent, §3.6 / audit §5.4); `escape_like` and duplicate-insert are retained because
  both are public, currently uncovered contracts (`STORAGE_DUPLICATE` is the writer's dedupe
  signal; the README storage row already advertises `escape_like` boundaries).
  DB convention: each test opens its own temp-file database `./test_storage_<test_name>.sqlite`
  (repo root, matching the `./test_writer_unit.sqlite` precedent) and deletes it plus
  `-shm`/`-wal`/`-journal` sidecars through a single cleanup path that runs on success **and**
  failure (no `:memory:` contexts — §2 non-goal).
  Test names: those ten. Deps: S1 (same file), S2 (C-phase green). Verification: `nob -test` C
  phase → `test_storage` exits 0 and the C phase completes with all 9 C test binaries
  runtime-green (9/9, no C-phase failure lines) — the C-green end-state required by AC-1 lands
  here.

### P2

- **S16 — Standardized headers + checker** (AC-44).
  Files: all files matching `tests/test_*.c` / `tests/test_*.js` (including
  `test_bench.js`, `test_db_hygiene.js` from S8, and `test_headers.js` from this slice — the new
  files need full headers), plus `tests/test_headers.js` (new; `testHeadersOnAllTestFiles`) and
  the two runner lists. Current gaps to fill (field → present already): `test_bench.js` (none),
  `test_crash.c` (NIPs/Spec/PLAN), `test_crypto.c` (Test), `test_hotreload.c` (Spec),
  `test_hotreload_integration.js` (Spec), `test_hotreload_ws.js` (Spec), `test_integration.js`
  (Spec), `test_json_fuzz.c` (Test), `test_json_util.c` (Test),
  `test_nips_10_12_18_20_25.js` (Test/Spec/PLAN), `test_nip_composition.c` (Test),
  `test_runtime.c` (all), `test_sha256.c` (all); already complete: `test_auth.js`,
  `test_nip13.js`, `test_storage.c`, `test_ws.js`, `test_ws2.js`.
  Test name: `testHeadersOnAllTestFiles`. Deps: S8, S11–S15 (files final), S10 (runner lists).
  Verification: `node tests/test_headers.js` exits 0; `nob -test` still green; re-run
  `scripts\run-tests.cmd` (Windows) and `bash scripts/run-tests.sh` (Linux) from a clean state —
  both exit 0 and print no leaked DB paths.
- **S17 — Configurable subscription limit** (AC-45).
  Files: `src/main.c` (env `MAX_SUBSCRIPTIONS_PER_CONNECTION`, CLI `-max-subscriptions`, usage
  line), `README.md` (configuration table row), `tests/test_integration.js`
  (`testConfiguredSubscriptionLimit` using the verified signature
  `withAuthConn(port, fn, testSecretKey(), ['-max-subscriptions', '5'])` — 3rd positional is
  `sk`, 4th is `extraArgs` (`tests/relay.js:372`): 5 × EOSE then a 6th REQ expects
  `["CLOSED", "sub-5", false, "error: too many subscriptions"]`; keep
  `testSubscriptionLimits(50, 10)` as default-limit coverage).
  Test name: `testConfiguredSubscriptionLimit`. Deps: S16 (same test file authored for headers
  first). Verification: `node tests/test_integration.js` exits 0; re-run
  `scripts\run-tests.cmd` (Windows) and `bash scripts/run-tests.sh` (Linux) from a clean state —
  both exit 0 and print no leaked DB paths.

## 7. Open Questions

1. **`nip13.c` NULL-order bug.** `nip13_committed_target(event)` runs before the `event == NULL`
   check (lines 109–111) — harmless with today's callers, but a latent crash if a future caller
   passes NULL. Deferred; should become a follow-up ticket.
2. **Windows coverage gap.** `test_hotreload_integration.js` SKIPs on Windows, so its DB-cleanup
   fix (S5) and any regression there are only verifiable on Linux builders.
3. **Script prerequisites.** `run-tests.*` bootstrap requires a working `gcc` (for nob) and Node
   18+ on PATH; there is no bundled toolchain fallback. Acceptable?
4. **Hermetic config.** Every relay spawn reads/auto-creates `./config.json` in the repo root
   (tests run with cwd = repo root). A developer-local file with non-default limits silently
   changes test outcomes. Out of scope here; consider pinning `--config` to a generated file in
   a future slice (the AC-24 temp-config case already models this).
5. **Stale relay binary under bare `nob -test`.** Only the run scripts force a relay rebuild;
   plain `nob -test` still reuses an existing `build/main(.exe)`. Fine for interactive use, but
   CI-like runs should prefer the scripts.
6. **32-bit epoch in the challenge.** The 8-hex issue-time field wraps in 2106; TTL math uses
   `time_t` seconds. Acceptable for now.
