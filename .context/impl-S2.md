# impl-S2 — S1 amend-gap (Gap A) + slice S2 (Gap B): C-build closure unit

Date: 2026-10-17 (session ~16:20–16:45). Agent role: implementer (one closure unit).
Spec: `specs/test-suite-refactor/spec.md` v3 — S1 amended file list + S2 entry + AC-1/AC-3.
Note: the assigned input `.context/impl-S1.md` does NOT exist in the tree (only
`explore-core.md`, `explore-tests.md`, `trinity-summary.md` are present). S1's actual edits were
re-verified directly from the working tree instead (see "Prior S1 state" below).

## Files changed (exactly two, both named in the handoff)

1. `src/storage.c` — add the missing `;` terminating the `pragmas_sql` declaration (S1 amend-gap,
   spec v3 Gap A). No behavior change.
   - before: line 1685 `        "PRAGMA wal_autocheckpoint = 1000;"` (declaration unterminated)
   - after:  line 1685 `        "PRAGMA wal_autocheckpoint = 1000;";`
2. `src/subscriptions/subscription_manager.c` — line 843 arity/type fix (S2, spec v3 Gap B).
   - before: `            if (!mg_str_contains(mg_str(content), mg_str(base_term))) {`
   - after:  `            if (!mg_str_contains(mg_str(content), base_term)) {`
   - Rationale: `src/json_util.h:80` declares `bool mg_str_contains(struct mg_str haystack, const char *needle)`;
     `base_term` is `char base_term[128]` (`subscription_manager.c:789`), NUL-terminated. Sibling
     call site `src/relay/relay.c:1031` passes a plain C string as `needle`. Semantics preserved
     (needle = last plain search token, case-sensitive byte substring via `strlen`+`memcmp`).

No other files were modified. No git commands were run.

## Prior S1 state (verified in-tree, since impl-S1.md is missing)

- `src_build/nob_common.h`: no `test_relay` row; `relay_srcs[]` gone; `crash_fixtures.c` build step
  present (lines 750–762). Edits dated 10/17 4:15 PM.
- `tests/test_hotreload.c` (10/17 4:14 PM) and `tests/test_storage.c` (10/17 4:14 PM): edited;
  `test_storage.c` `main()` (lines 592–610) no longer calls the zero-initialized `deinit()`.

## Exact commands and results

All logs under `C:\Users\ruizx\AppData\Local\Temp\opencode\` (outside the repo).

| # | Command | Exit | Log |
|---|---------|------|-----|
| 1 | `cmd /c ".\nob.exe > s2-red-relay.log 2>&1"` | 1 | relay build RED |
| 2 | `cmd /c ".\nob.exe -test > s2-red-test.log 2>&1"` | 1 | C-phase RED + JS RED |
| 3 | `gcc -fsyntax-only ... src/nips/nip32.c` (same flags) | 1 | isolated proof (3b) |
| 4 | `gcc -fsyntax-only` on both edited files | 0 | post-edit syntax check |
| 5 | `cmd /c ".\nob.exe -test > s2-green-test.log 2>&1"` | 1 | C-phase GREEN attempt |
| 6 | `cmd /c ".\nob.exe > s2-green-relay.log 2>&1"` | 1 | relay build GREEN attempt |
| 7 | `build\test_storage.exe` (fresh binary from run 5) | 0xC0000005 | s2-test-storage-run.log |
| 8 | `gdb -batch -ex run -ex 'bt 12' --args build\test_storage.exe` | – | s2-test-storage-gdb.log |
| 9 | `build\test_sha256.exe` | 0 | s2-sha256-run.log |

## RED evidence (re-captured before fixing)

C-phase RED (run 2, `s2-red-test.log`): the C table produced **7/9 passing binaries**
(test_crypto, test_json_fuzz, test_nip_composition, test_hotreload, test_sha256, test_json_util,
test_crash); two binaries failed to compile:

- test_storage build (`[ERROR] TEST build failed: tests/test_storage.c`):
  ```
  src/storage.c: In function 'storage_init_sqlite3':
  src/storage.c:1687:5: error: expected ',' or ';' before 'char'
   1687 |     char *errmsg = NULL;
  src/storage.c:1688:57: error: 'errmsg' undeclared (first use in this function)
  ```
- test_runtime build (`[ERROR] TEST build failed: tests/test_runtime.c`):
  ```
  thirdparty/mongoose/mongoose.h:1597:19: error: incompatible type for argument 2 of 'mg_str_contains'
   1597 | #define mg_str(s) mg_str_s(s)
  src/subscriptions/subscription_manager.c:843:51: note: in expansion of macro 'mg_str'
    843 |             if (!mg_str_contains(mg_str(content), mg_str(base_term))) {
  In file included from src/subscriptions/subscription_manager.c:6:
  src/json_util.h:80:58: note: expected 'const char *' but argument is of type 'struct mg_str'
  ```
- Relay build RED (run 1, `s2-red-relay.log`) additionally contained 14 errors in
  `src/nips/nip32.c`, `nip38.c`, `nip51.c`, `nip88.c` (see Blocker B1 — out of scope).

## GREEN evidence (after the two fixes)

C phase (run 5, `s2-green-test.log`):

- All 9 C test binaries now COMPILE and RUN (no `TEST build failed` lines). Per-binary results:
  - `test_crypto` — run line 169; `crypto: 83 passed, 0 failed`
  - `test_json_fuzz` — run line 173; `fuzz: 200111 cases, 0 failures`
  - `test_nip_composition` — run line 177; `composition: 47 passed, 0 failed`
  - `test_hotreload` — run line 181; `hotreload: 17 passed, 0 failed`
  - `test_sha256` — run (line 1285, interleaved with its own output); direct re-run exit 0,
    `ALL SHA-256 VECTORS PASSED`
  - `test_storage` — run line 1289; **`[ERROR] TEST failed: build/test_storage.exe`** (see B2/B3)
  - `test_json_util` — run line 1294; `json_util: 7 passed, 0 failed`
  - `test_runtime` — run line 1298; `runtime: 267 passed, 0 failed` (Gap B fixed: was a
    build failure in RED, now fully green)
  - `test_crash` — run line 1302; `crash: 5 passed, 0 failed`
- Summary: 8 of 9 C binaries green; `test_storage` red at runtime (not compile). The C phase did
  not regress anywhere; test_runtime went red→green.

`test_storage` runtime failure detail (runs 5/7/8): first two tests fail on reads
(`[ERROR] [STORAGE] [GET_EVENT] SQL error: no such table: event`,
`FAIL: event NOT found by ID after insert`, `FAIL: find_events by kind=1 failed`), then the process
dies with `0xC0000005`:
```
Thread 1 received signal SIGSEGV, Segmentation fault.
#3  snprintf (__stream=0x0, __n=8, __format="alice_pubkey") ...
#4  test_query_by_pubkey () at tests/test_storage.c:212
#5  main () at tests/test_storage.c:597
```
Root causes (both independent of the one-char `;` fix):
- B2: reads go through a second connection (`db_read_conn`, `storage.c:529/868/932/1546`);
  `storage_init_sqlite3` opens it with the same DSN (`storage.c:1740`). For `:memory:` each
  connection is a *separate* empty database, so every read in a `:memory:` context sees no schema.
  (The file's own comment at `storage.c:1617` names the shared-cache DSN form that would fix it:
  `file:...?mode=memory&cache=shared`.)
- B3: `tests/test_storage.c` writes into the refactored `const char *` scope fields
  (`storage.h:72/80/133`) via `snprintf(scope.<pointer>, sizeof(...), ...)` — lines 212, 258,
  300, 301, 364, 396, 397 (compile warnings `-Wdiscarded-qualifiers` in run 5, log lines
  190–232). At line 212 `scope` is zero-initialized, so it is `snprintf(NULL, 8, "alice_pubkey")`.

Relay build (run 6, `s2-green-relay.log`, AC-3): the `storage.c:1687` and `mg_str_contains`
errors are GONE; the relay compile now fails **only** on 14 errors in four NIP files (B1):

```
src/nips/nip32.c:75:28: error: implicit declaration of function 'event_tag_get_all' [-Wimplicit-function-declaration]
src/nips/nip32.c:75:28: error: initialization of 'char ***' from 'int' makes pointer from integer without a cast [-Wint-conversion]
src/nips/nip32.c:83:21: error: implicit declaration of function 'event_tag_free_all' [-Wimplicit-function-declaration]
... same for src/nips/nip38.c:82, src/nips/nip51.c:79, src/nips/nip88.c:87
```
`build/main.exe` was NOT produced (the pre-existing 10/3 binary remains untouched).

JS phase (expected at this stage): 4 known suites fail — `test_auth.js`, `test_nip13.js`,
`test_integration.js`, `test_hotreload_ws.js` (`TESTS: 4 JS suite(s) failed` in both runs);
`test_hotreload_integration.js` (Windows SKIP), `test_ws.js`, `test_ws2.js` pass. No JS files
were touched.

## AC / slice coverage

- S1 amend-gap (Gap A) — **done**: `src/storage.c` compiles; `test_storage` builds (runtime
  failure is B2/B3, not the semicolon).
- S2 (Gap B, AC-3 relay build) — **fix applied and compile-verified** (the arity error is gone
  from every build); AC-3 end state still blocked by B1.
- AC-1 (C suite green) — **not fully met**: 9/9 compile + 8/9 exit 0; `test_storage` blocked by B2/B3.
- AC-2 (crash fixture) — unaffected, `test_crash` green (`crash: 5 passed, 0 failed`).

## Blockers / deviations (adversarial findings — all outside the two allowed files)

- **B1 — `src/nips/nip32.c`, `nip38.c`, `nip51.c`, `nip88.c` do not include
  `protocol/event_tags.h`**, so `event_tag_get_all`/`event_tag_free_all` are implicitly declared
  and GCC 14 (C99) errors out. This is the ONLY remaining relay-build blocker after S2.
  Minimal fix direction (not applied — files not in the allowed list): add
  `#include "protocol/event_tags.h"` to each of the four files (compare `src/nips/nip01.c:10`).
- **B2 — `:memory:` DSN + second read connection** (`storage.c:1740`): all reads miss the schema.
  Needs a storage.c design decision (share-cache DSN for memory DBs or reuse `db_conn`), or the
  tests must use file-backed DBs. This also affects S15's planned `:memory:` tests (§3.2, §5).
- **B3 — `tests/test_storage.c` is stale against the refactored `storage_event_scope_t`
  (`const char *` fields)**: 7 `snprintf`-into-pointer lines, crash at line 212. S15's spec text
  says "keep the existing 10 tests unchanged", which cannot hold until this is resolved.
- Spec-vs-code contradiction: spec v3 (S1/S2, AC-1/AC-3) assumes these two fixes close the C
  build; the tree contains the five additional out-of-scope problems above. Reported instead of
  expanding scope.
- `.context/impl-S1.md` (assigned input) is missing; S1 edits were re-verified in-tree.
- The working tree is being edited concurrently by a sibling session (today: `tests/test_nip02.js`
  4:35 PM, `dbg_nip02_red.js` 4:37 PM, `dbg_nip02_boundaries.js` 4:38 PM; a `test_nostrogotho_7496.sqlite`
  trio appeared at 4:41 PM from `dbg_nip02_wire.js`). Not touched; no interference with this unit.

## Artifacts / hygiene

- No new DB files were left by this unit. Before my runs the tree had `nostrogotho.sqlite` (9/25)
  and `test_nostrogotho_7481.sqlite{,-shm,-wal}` (10/15); both remain (pre-existing strays — left
  for S9). My JS-phase runs refreshed the 7481 trio (mtime 4:35 PM) but created no new paths;
  `test_writer_unit.sqlite*` is absent (writer cleanup intact). The 7496 trio is the sibling
  session's (see above). `build/` test binaries were refreshed by the builds (normal).
- Raw logs kept outside the repo in `C:\Users\ruizx\AppData\Local\Temp\opencode\s2-*.log`.
