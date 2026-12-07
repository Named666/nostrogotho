# explore-tests — Current test suite + audit-report inventory

Read-only inventory produced for the planned test-suite refactor. No files outside `.context/` were touched.
Canonical runner: `nob -test` (see §4). The audit report lives at `tests/TEST_AUDIT_REPORT.md`
(**not** repo root as the task prompt said), dated 2026-10-02, and describes an earlier repo state —
several of its findings are already addressed (noted as "drift" below).

---

## 1. TEST_AUDIT_REPORT.md — cited sections, verbatim

Report structure: §1 not-verifying, §2 cleanup, §3 NIP refs, §4 flaky, §5 architecture, §6 fixes (Fix 1–12), §7 coverage table, §8 reorg, §9 action items.

### §5.4 "Violation: No Tests for REQ Filter → SQL Mapping" (report:547–551)
> `PLAN.md §1.6:` "Composable Nostr REQ filter -> SQL query mapping"
> **Status:** Not tested. `test_integration.js` tests query results but not the SQL generation.

(`PLAN.md` itself lives at `.opencode/PLAN.md`; §1.6 heading at line 37: "Composable Nostr REQ filter -> SQL query mapping".)

### §6.1 Immediate (Critical) Fixes — Fix 1 prescribes the withRelay helper (report:565–585)
```javascript
// Add to relay.js
export async function withRelay(port, fn, extraArgs = [], envOverrides = {}) {
  const relay = new Relay(port);
  try {
    await relay.start(extraArgs, envOverrides);
    return await fn(relay);
  } finally {
    await relay.stop();
  }
}
```
Also §6.1: Fix 2 "Delete or Replace `test_relay.c`" (drift: file already deleted, but still referenced by the build — see §4); Fix 3 "Enhance `test_crash.c` to Actually Test Crash Handling" via `test_crash_fixtures` subprocess (drift: test_crash.c already does this; fixture binary is not built by the nob test table).

### §6.2 High-Priority Fixes — Fix 4 prescribes the NIP header format (report:603–613)
```javascript
/**
 * Test: <description>
 * NIPs: NIP-01 (event flow), NIP-42 (AUTH), NIP-45 (COUNT)
 * Spec sections: NIP-01 § "Communication", NIP-42 § "Authentication"
 * PLAN.md sections: §1.5 (Protocol/Transport), §1.6 (Filter->SQL)
 */
```
Drift: most current test files already carry this header style (e.g. `tests/test_json_util.c:1–10`, `tests/test_nip_composition.c:1–9`, `tests/test_crypto.c:1–20`); `test_nip_composition.c:9` and `test_hotreload.c:8` explicitly say "TEST_AUDIT_REPORT.md §6.2: Standardized NIP header format applied." §6.2 also contains Fix 7 (hot-reload race, see below).

### §6.3 Medium-Priority Fixes — Fix 10 "Map Composition Rules to NIPs" (report:653–654)
> "Add comments linking each composition rule to originating NIPs."
Drift: already applied in `tests/test_nip_composition.c:4–20` (header maps publication/delivery/kind/query/maintenance/auth to NIP-01/09/25/26/40/42/45; body has no per-assertion NIP labels, header only). §6.3 also has Fix 8 (complete test_storage.c — drift: done) and Fix 9 (remove duplicate test_sha256.c — drift: still present and still built).

### §6.4 Low-Priority Fixes (report:658–668) — the refactor's two citations do not land as stated
- **Hot-reload race condition** is NOT in §6.4. It is **Fix 7 under §6.2** (report:631–636):
  > "Replace polling with host IPC notification" / "Host should signal reload completion via WebSocket or file" / "Test waits for signal instead of polling filesystem"
  Analysis lives in §4.2 (report:432–450, "Race Condition on Generation Detection") and §4.3 (report:454–465, "Same Race + Linux-Only").
- **§6.4 actually contains**: Fix 11 "Make `test_integration.js::testSubscriptionLimits` Configurable — Read limit from relay config instead of hardcoding 50"; Fix 12 "Use Fixed Timestamps in `testNip40Expiry`" with `const FIXED_NOW = 1700000000;`.

### §6.11 (subscription limit hardcoded 50) — no such section; means Fix 11
Quote above (report:660–661). Drift: `test_integration.js` now has a parameterized factory `async function testSubscriptionLimits(maxSubs = 50, maxFilters = 10)` (line 169) but the call site is still hardcoded: `testSubscriptionLimits(50, 10)` (line 692). `testNip40Expiry` still uses wall clock `Math.floor(Date.now() / 1000)` (line 266).

### §7.13 (missing NIP coverage) — no such section; means §7 table + §9 item 12
The §7 coverage table (report:672–695) lists "None" coverage for NIP-02, 03, 04, 05, 10, 11, 12, 15, 16, 25, 50, 51, 57 and gaps for NIP-01 ("Filter→SQL mapping, protocol boundary"), 09, 13, 26, 40, 42, 45. §9 action item 12 (report:743): "**[P3]** Add missing NIP coverage (NIP-02, 03, 04, 05, 10, 11, 12, 15, 16, 25, 50, 51, 57)". (Note: the repo now has `tests/test_nips_10_12_18_20_25.js`, but it is not run by any runner and never contacts a relay — see §2.)

### Other sections that constrain cleanup/run scripts
- §2.1–2.7 cleanup failures (per-file: test_relay.c, test_integration.js, test_hotreload_ws.js, test_ws.js/ws2.js, test_hotreload_integration.js "No cleanup of any database files anywhere in this file", test_nip13.js, test_auth.js); §2.9 test_hotreload.c artifact cleanup.
- §4.1: `testSubscriptionLimits` "Depends on Test Order … The limit of 50 is an implementation detail, not protocol."
- §8 proposed structure: tests/{unit,fuzz,integration,hotreload,fixtures}/; §9 priority order: "**[P0]** Add `withRelay()` … migrate all Node.js tests", "**[P0]** Delete `test_relay.c`…", "**[P1]** Fix hot-reload race conditions (IPC instead of polling)".
- `tests/README.md` conventions (lines 50–62): C suites print `PASS:`/`FAIL:` lines + summary, "nonzero exit on any failure"; "Fuzz targets stay deterministic (fixed seed) and fast (<60s default)"; "JS tests spawn their own relays on fixed ports (7457+)… always `stop()` the relay in a `finally`."
- `tests/tasks.md` is the refactor's own tracker; statuses: P0 "Add withRelay() (already exists)", "test_relay.c does not exist", P2 includes hot-reload race + "Make subscription limit test configurable instead of hardcoding 50".

---

## 2. Every test file (and its invocation)

No test framework is used anywhere: C uses a `CHECK(cond,label)` macro (`g_pass/g_fail`, exit `g_fail?1:0`) except `test_sha256.c` which uses `<assert.h>`; JS uses plain Node scripts with custom `assert()` from `relay.js` and `process.exit(1)`.

### C — `tests/test_*.c` (compiled by nob test table to `build/<name>(.exe)`; see §4)
| File | What it verifies today |
|---|---|
| `tests/test_crypto.c` | Header (1–20): hex conversion, SHA-256 vectors, event-ID canonical serialization vs OS-hashed vectors, Schnorr sign-in-test vs verify-in-crypto, full `check_event` incl. NIP-26 delegation, `json_escape`, NIP-13 difficulty. NIPs: 01/13/26. |
| `tests/test_sha256.c` | 4 FIPS 180-4 vectors through public `sha256()`; `#include "../src/crypto.c"` directly (line 3); audit §1.7 calls it a duplicate of test_crypto.c. |
| `tests/test_storage.c` | 10 real in-memory tests: insert/read-back, query by kind/pubkey/id, delete + delete-nonexistent, COUNT, created_at filtering, filter→SQL/search+combined, find_ids_by_tags (see §9). |
| `tests/test_json_util.c` | 7 security regressions: 40-id filter intactness, ~65KB tags boundedness/termination, oversized-tag rejection, size prediction vs serialization, hex64 enforcement, empty-filter defaults (`limit == 500`), builder key-number format. NIPs: 01/45. |
| `tests/test_json_fuzz.c` | Deterministic xorshift64*+splitmix64 structured fuzzing of `json_array_parse`/`json_parse_event`/`json_parse_filter` (200k cases per README), bounds/free-safety/determinism, Windows `_heapchk()`. Repro args: `build/test_json_fuzz [iterations] [seed] [-v] [only-N]` (header:17–19). |
| `tests/test_nip_composition.c` | 10 test fns on `nip_capability.c`: registry basics/deep-copy/NULL-safety, publication AND, delivery veto+short-circuit, kind-handler reject-wins+determinism, query AND, maintenance ALL + challenge broadcast, eose/count/metadata first-wins, auth-hint OR, clear/re-register reload swap, iterate. |
| `tests/test_hotreload.c` | Builds `hr_test_policy.c` into a module 3x via `system(gcc …)`: allow→permit, deny→reject after unload/reload, bad-ABI→refused, missing file→graceful. Mirrors `nhr_library_open()` (comment lines 11–19). **Compile blocker: header comment closes at line 9 (` */`) then text lines 10–29 sits outside the comment — file cannot compile as-is.** Artifacts cleaned via `cleanup_artifacts()` (hr_case_* / hr_run_*). |
| `tests/test_runtime.c` | 13 fns: event_dup, validate_event_crypto (bounds+reasons), duplicate screen (bloom), append_owned, inbox ordering, validation pool roundtrip, fanout collect equivalence, fanout worker, concurrent collect churn, peek, pool bytes, maybe_dup, writer thread (creates `./test_writer_unit.sqlite`). |
| `tests/test_crash.c` | `crash_print_stacktrace()` smoke + 4 fixtures (`null_deref`, `abort_call`, `div_by_zero`, `module_crash`) run via `popen("build\\test_crash_fixtures.exe …")` checking exit!=0 + expected frame names. Fixture exe is **not** built by nob (grep found no build rule; stale binary exists in build/). |

CRLF note: files are ordinary text; no special encoding found.

### JS — `tests/*.js` (run via `node <file>`; nob -test runs 7 of them, see §4)
| File | What it verifies today | Invocation |
|---|---|---|
| `tests/test_auth.js` | NIP-42: happy path, wrong relay URL, "missing relay tag", replay, delayed replay, malformed. **Defects found: `signEvent` is used at lines 81/175/300 but NOT imported (import block 15–24) → `ReferenceError` when test 2 runs; both `runAllTests()` (line 199) and `main()` (line 327) are invoked at top level, so a fixed file would run twice.** Also `testMissingRelayTag` calls `authEvent(sk,'',first[1],[['challenge',first[1]]])` — 4th param is `relayTag`, so it builds `['relay', [['challenge',…]]]`, not a missing relay tag. | `node tests/test_auth.js`, npm `test:auth`; in nob list |
| `tests/test_nip13.js` | NIP-13 diff 16: mined accept, unmined reject (`/pow/` reason), insufficient difficulty, wrong committed difficulty, non-kind-1/kind-0 PoW, boundary ≥16 vs 15, multiple nonce tags. Port 7449. | `node tests/test_nip13.js`, npm `test:nip13`; in nob list |
| `tests/test_integration.js` | 17-entry `TESTS` array (lines 688–706): basic pub/sub + CLOSE behavior, multiple filters, tag filtering, subscription limits (50/10), COUNT, NIP-09 delete, NIP-40 expiry, stored/live equivalence, invalid sig + future ts, malformed messages, concurrency, duplicates, PoW (`-min-pow 8`), durable writes, `WAIT_FOR_SEQ` barrier, NIP-42 wrong relay, kind-4 DM gating. Ports 7457–7475. Supports `node tests/test_integration.js <name-substring>` (line 720–722). | npm `test` default; in nob list |
| `tests/test_ws.js` | AUTH + REQ/EOSE connectivity. `--uri` argv 2 is accepted but `withRelay` still spawns its own relay on 7472 (`runCase(wsUrl)` ignores it for spawning). | `node tests/test_ws.js`; in nob list |
| `tests/test_ws2.js` | AUTH + REQ + id-filtered REQ + COUNT, asserts EOSE/COUNT frames. Port 7473. | `node tests/test_ws2.js`; in nob list |
| `tests/test_hotreload_ws.js` | Live reload over WS: spawns hot host (`--hot-reload --module build/nostrogotho.dll`), REQ/EOSE before, rebuild via `build/nob_configed -module-only`, poll for new `nhr_<pid>_*.dll` in `build/`, REQ/EOSE after on same socket. SKIP (exit 0) if prerequisites missing. | npm `test:hotreload-ws`; in nob list |
| `tests/test_hotreload_integration.js` | Same but Linux-only (SKIP elsewhere), 2 module publications, reads `build/` + `/proc/<pid>/maps`. | npm `test:hotreload`; in nob list |
| `tests/test_nips_10_12_18_20_25.js` | **Pure client-side event-construction assertions** (tags/kind/content shape for NIP-10/12/18/20/25) — never spawns or connects to a relay; NIP-12/20 tests are `[INFO]` print-only. Not referenced by nob list nor package.json scripts (runnable only manually: `node tests/test_nips_10_12_18_20_25.js`). Cosmetic defect: `console.log('\  NIP-12…')` stray backslash line 496. |
| `tests/test_bench.js` | Bench suite (publish/fanout/query/stress/soak), `--quick/--events/…`; ports 7480–7482. **Port 7481 collides with test_auth.js PORT=7481** despite README claiming "clear of the -test range". | `nob -bench` or `node tests/test_bench.js`; deliberately NOT in `-test` |

Support files: `tests/relay.js` (shared helpers, §3), `tests/crash_fixtures.c` (manual crash fixtures; doc comment lists 6 fixtures), `tests/hr_test_policy.c` (compile-time allow/deny/ABI-override module for test_hotreload.c), `tests/hotreload_live_smoke.js` (interactive, 20s manual window, not in -test), `tests/dbg_probe.js` (not a test: debug RTT probe on port 7499 using withRelay-equivalent try/finally).

---

## 3. relay.js — withRelay and exports

`withRelay()` **exists** (`tests/relay.js:351–359`) and matches the audit's Fix 1 shape exactly:
```javascript
export async function withRelay(port, fn, extraArgs = [], envOverrides = {}) {
  const relay = new Relay(port);
  try {
    await relay.start(extraArgs, envOverrides);
    return await fn(relay);
  } finally {
    await relay.stop();
  }
}
```
Additional helper beyond the audit: `withAuthConn(port, fn, sk = testSecretKey(), extraArgs = [], envOverrides = {})` (lines 372–385, returns `{relay, conn, ok}` inside `fn`, closes conn then stops relay in nested finally).

Full export list (signatures):
- `ROOT` (repo root), `RELAY_EXE` (`build/main(.exe)`), `TEST_SK_HEX`, `TEST_PUBKEY`
- `skFromHex(hex)`, `testSecretKey()`, `randomSecretKey()`, `pubkeyOf(sk)`
- `signEvent(sk, {kind, tags=[], content='', created_at})` (default `created_at = now`)
- `authEvent(sk, wsUrl, challenge, relayTag)` — tags `['relay', relayTag ?? wsUrl]`, `['challenge', challenge]`
- `sleep(ms)`
- `class Conn`: `static async open(url, timeout=5000)`, `sendJson(value)`, `async next(timeout=5000)` (queued inbound frames; null on close/timeout), `async waitFor(pred, timeout=5000, what='message')` (non-matching frames retained), `async close()`
- `class Relay`: `constructor(port)` (`dbPath = ROOT/test_nostrogotho_${port}.sqlite`), `static checkBinary()`, `async start(extraArgs=[], envOverrides={})` (pre-deletes db suffixes; spawns `main -database <db> -port <p> -service-url ws://127.0.0.1:<p>`; 1s wait), `async stop()` (closes tracked conns, kill w/ 5s grace then SIGKILL, deletes db suffixes), `track(conn)`, `async connect()`, `async connectAndAuth(sk)`
- `assert(cond, message)`, `withRelay`, `withAuthConn`

Note: `test_hotreload_ws.js` imports only `{ Conn, sleep, ROOT, authEvent, randomSecretKey, assert }` and manages spawn/cleanup itself.

---

## 4. How tests are built and run today

- **No CMakeLists.txt / Makefile at repo root** (only thirdparty ones). `INDEX.md:25,54–55` saying "CMakeLists.txt – Build configuration / Use CMake to build" is stale.
- `nob.c` is a dispatcher: builds `build/nob_configed.exe` from `src_build/nob_win.c` (or `nob_linux.c`) and forwards `-test|-bench|-hr|-asan` (nob.c:13, 35–37, 109–116). Usage: `nob [win|linux] [-hr] [-test] [-bench] [-asan]`.
- Test runner lives in `src_build/nob_common.h` (shared by both platform shims; `nob_win.c:15` / `nob_linux.c:15` call `nob_build_and_run_tests()`):
  - C suites compiled with relay flags + explicit source lists (never globbed), run sequentially, failure = nonzero exit (`nob_build_one_test`, `nob_run_test_argv`, lines 531–574).
  - Test table (lines 743–780): `test_crypto`, `test_json_fuzz`, `test_nip_composition`, `test_hotreload`, `test_sha256`, `test_storage`, `test_json_util`, **`test_relay` (file `tests/test_relay.c` does not exist — stale row, will fail build)**, `test_runtime`, `test_crash`.
  - JS list (lines 615–624): `test_auth.js`, `test_nip13.js`, `test_integration.js`, `test_hotreload_integration.js`, `test_ws.js`, `test_ws2.js`, `test_hotreload_ws.js`. Requires `node`; auto-`npm --prefix tests install` if `tests/node_modules/ws/package.json` missing (lines 593–613); builds relay if `build/main(.exe)` missing.
  - Explicitly NOT run by -test (lines 800–803): `tests/hotreload_live_smoke.js`.
- `tests/package.json` scripts: `test` = `node test_integration.js`; `test:all` = the same 7 JS files chained with `&&` (line 9); `test:auth|nip13|ws|ws2|hotreload|hotreload-ws|bench|smoke` individual scripts. `test_nips_10_12_18_20_25.js` appears in **no** script.
- `tests/README.md`: "Every test… runs under one command": `nob -test` / `nob win -test`; C phase then Node phase; exit codes only.
- No test-related `*.sh`, `*.bat`, `*.ps1`, `*.cmd` exist outside `thirdparty/` (glob confirmed). No `ctest` usage anywhere.
- Current `build/` spill-over includes stale `test_relay.exe`, `test_crash_fixtures(.exe)_manual`, `test_storage_manual.exe`, and 7 leftover `nhr_<pid>_3.dll` generation images.

---

## 5. DB hygiene — files created, patterns, cleanup

JavaScript (via `relay.js`):
- `Relay.dbPath = path.join(ROOT, 'test_nostrogotho_${port}.sqlite')` (relay.js:214). `start()` deletes `['', '-shm', '-wal', '-journal']` before spawn (225–233); `stop()` after kill does the same (293–299). Cleanup pattern verbatim:
```javascript
for (const suffix of ['', '-shm', '-wal', '-journal']) {
  try { fs.unlinkSync(this.dbPath + suffix); } catch { /* ignore */ }
}
```
- `withRelay`/`withAuthConn` guarantee `stop()` in finally (relay.js:351–385). Used by test_auth, test_nip13, test_ws, test_ws2, test_integration, test_bench (`withRelayBase`).
- `test_hotreload_ws.js`: `dbPath = path.join(ROOT, 'test_hotreload_ws_${port}.sqlite')`; `cleanupDb()` same unlink loop; `finally { cleanupDb(); host.kill(); await sleep(500); cleanupDb(); }` with comment "Give host time to release DB locks" (99–104, 164–172). Uses ephemeral OS-assigned port.
- `test_hotreload_integration.js`: spawns relay **without** `-database` (line 121–125) → relay default `./nostrogotho.sqlite` (src/relay/config.c:6 `#define DEFAULT_DATABASE_PATH "./nostrogotho.sqlite"`), cwd=ROOT. No DB cleanup anywhere (matches audit §2.5). Repo root currently contains `nostrogotho.sqlite`. It also wraps the external-relay probe in `withRelay(0, …)` — spawning an extra relay on port 0 with db `test_nostrogotho_0.sqlite` whose cleanup depends on that child exiting; the embedded comment admits "withRelay won't work here since we're connecting to an external relay".
- `test_nips_10_12_18_20_25.js`: no relay, no DBs. `dbg_probe.js`: uses Relay(7499) → cleans via its own try/finally.

C:
- `test_storage.c`: every context is `":memory:"` → no files.
- `test_runtime.c::test_writer_thread` (893–986): `const char *dbpath = "./test_writer_unit.sqlite"` in CWD (repo root when run by nob), removes the 4 suffixes at end. Early return at 910–913 (`if (!cache || !writer || !storage.init)`) skips cleanup; CHECK failures continue so ordinary failures still reach the removes (lines 982–985).
- `test_hotreload.c`: cleans `build/hr_case_*` / `build/hr_run_*`; calls `cleanup_artifacts()` on the early build-failure return and at the end.
- `test_crash.c`: no files; but depends on `build/test_crash_fixtures.exe`, which nob never builds.
- Search for leftover `*.sqlite*` repo-wide: only `C:\SAP\GitHub\nostrogotho\nostrogotho.sqlite` exists. No leftover `test_*.sqlite*`.

---

## 6. Spec/trinity infrastructure at repo root

- `INDEX.md` — exists (project index; NIP list; build/test section stale: CMake, "test_nips_10_12_17_18_20_25.js" filename that doesn't exist).
- `learnings.md` — exists (bugs/quirks + tag-format/API notes; does not mention the refactor).
- `tasks.md` — exists (NIP implementation tracker, not test-refactor).
- `specs/` — exists, containing exactly one empty directory: `specs/p0-test-refactor/` (0 entries).
- `tests/tasks.md` — test-refactor tracker with statuses (quoted in §1).
- `.opencode/PLAN.md` — the PLAN.md the test headers cite (`.opencode/plan/` only contains `REALTIME_DB.md`; `.opencode/` also has ARCHITECTURE*, RECOMMENDATIONS, MIGRATION_PLAN, etc.).
- Root also has `AUDIT_FILTERS_SUBSCRIPTIONS_SEARCH.md` (a different audit, filters/subscriptions/search) and other planning docs (IMPLEMENTATION_PLAN.md, EVENT_CACHE_PLAN.md, REALTIME_DB_PLAN.md, TODO.md, BENCH_RESULTS.md).

---

## 7. Hot-reload tests — how reload completion is detected today

`tests/test_hotreload_ws.js` (mechanism + values verbatim):
- Generation detection = filesystem polling of `build/` for `nhr_<pid>_*.dll`:
```javascript
function loadedGenerations(pid) {
  const prefix = `nhr_${pid}_`;
  return new Set(fs.readdirSync(BUILD).filter((f) => f.startsWith(prefix) && f.endsWith(MODULE_EXT)));
}
```
- Poll loop after rebuild: `const dl2 = Date.now() + 30000; … await sleep(200);` until a fresh generation appears (lines 138–151); EOSE waits use `waitFor(..., 20000, ...)`; listener-up probe deadline 15000ms @100ms; auth/OK waits 5000ms; initial `Conn.open(wsUrl, 10000)`. No IPC — audit §4.2's race still stands.
`tests/test_hotreload_integration.js`:
- Same polling idea but reads `build/` `.so` files first and falls back to parsing `/proc/<pid>/maps` (lines 36–58); loop `deadline = Date.now() + 20000; … await sleep(100);` (88–97); EOSE 20000ms; listener probe 10000ms @100ms; `Conn.open(uri, 10000)`. SKIPs unless `os.platform() === 'linux'`.
- Interactive reference: `hotreload_live_smoke.js` waits a fixed `20000` ms manual window (line 30).

---

## 8. test_nip_composition.c — composition rules ↔ NIP mapping

Rules are encoded as two conflicting mock policies per capability type, registered in both orders, with expected verdicts:
- publication AND ("any deny wins, order-independent") → mapped `-- NIP-01, NIP-26, NIP-40, NIP-42`
- delivery veto ("any veto wins", short-circuits) → `-- NIP-01, NIP-42`
- kind handler AND ("any reject wins") → `-- NIP-01, NIP-09, NIP-25, NIP-45`
- query AND → `-- NIP-01, NIP-42, NIP-45`
- maintenance ALL run → `-- NIP-01`
- eose/count/metadata first-non-NULL wins, auth hint OR → `-- NIP-42`, challenge ALL hooks → `-- NIP-42`
(header lines 11–22). **Yes — rules are already mapped to NIP numbers in the file header.** The 10 test functions themselves carry behavioral labels only (e.g. "publication conflict denies (allow,deny)"). File header line 9: "TEST_AUDIT_REPORT.md §6.2: Standardized NIP header format applied." No relay/DB involvement; builds against `nip_capability.c` only.

---

## 9. test_storage.c — placeholder status vs audit

The audit (§1.6) described `tests/test_storage.c` (lines 1–81) as having `test_get_event_by_id_memory()` (no-op, "requires database") and `test_filter_free_no_double_free()` (manually constructed filter) and only `escape_like`/`filter_free` coverage. **Those placeholder functions no longer exist in the current file** — it has been rewritten to 10 real tests and the README's storage row ("`escape_like` boundaries; `filter_free` ownership", tests/README.md:28) is now stale.

Current tests (verbatim names) and what each does:
1. `test_insert_event` — insert + read-back by ID (id/kind/created_at equality), `:memory:`.
2. `test_query_by_kind` — 3 events, kind=1 finds 2, kind=3 finds 1.
3. `test_query_by_pubkey` — alice (2) vs bob (1).
4. `test_query_by_id` — exact-ID scope returns 1 and ID matches.
5. `test_delete_event` — delete by id+pubkey, deleted_count==1, gone from find.
6. `test_count_events` — count all==5, by kind==5, by pubkey_0==2.
7. `test_delete_nonexistent` — delete returns true with 0 deleted.
8. `test_expiration_filtering` — `created_at_at_or_before` finds 2 of 3 (named "expiration" but tests created_at, not NIP-40 tags).
9. `test_filter_sql_mapping` — search term LIKE (3 matches), kind-only (3), combined kind+search (3).
10. `test_find_ids_by_tag` — `find_ids_by_tags(name="author", value="alice")` → 2 IDs, freed via `storage_free_id_list`.

Header (lines 4–13) maps to NIP-01/09/40/45/50 and cites "TEST_AUDIT_REPORT.md §5.4 for filter→SQL mapping verification requirements". No placeholder/no-op body remains; nothing obviously "must be replaced" except that the file name/section names are the ones the audit flagged as incomplete (audit's specific fix request is satisfied).

---

## 10. Drift/defect summary (facts a spec must not trip over)

1. Report lives at `tests/TEST_AUDIT_REPORT.md`, describes pre-refactor state; Fixes 1, 2 (source deletion), 3, 8, 10 are already (partially) done; Fixes 7, 9, 11, 12 are not.
2. `src_build/nob_common.h:766–770` still builds `tests/test_relay.c` (missing) → `nob -test` fails at test build before running anything.
3. `tests/test_hotreload.c` header comment is closed early (line 9) — file cannot compile as checked in.
4. `tests/test_auth.js` uses unimported `signEvent` (lines 81/175/300) and invokes both `runAllTests()` and `main()`.
5. `tests/test_nips_10_12_18_20_25.js` is in no runner and tests no relay behavior; `tests/README.md` and root `INDEX.md`/`tasks.md`/`learnings.md` contain stale claims (test_relay.c row, CMake, escape_like/filter_free, filename test_nips_10_12_17_18_20_25.js).
6. `test_crash_fixtures` has no build rule in nob test table though `test_crash.c` executes it.
7. Port collision: `test_auth.js` PORT 7481 == `test_bench.js` PORT_FANOUT 7481 (bench excluded from -test, so latent).
8. Hot-reload generation detection is still `readdirSync` polling (30s/200ms and 20s/100ms); root `nostrogotho.sqlite` is the default DB target of the Linux-only integration test with no cleanup.
9. `specs/p0-test-refactor/` exists but is empty; `tests/tasks.md` is the only in-repo refactor tracker.

Unknowns: whether `build/test_crash_fixtures.exe` gets produced by some manual path (only stale binaries exist today); whether `nob -test` is expected to pass on a clean checkout given items 2–4.
