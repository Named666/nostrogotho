# impl-S2-ext — S2 v4 amendment: `protocol/event_tags.h` includes (AC-3 closure)

Date: 2026-10-17 (session ~16:48–17:00). Agent role: implementer (one unit: include-class fix).
Spec: `specs/test-suite-refactor/spec.md` v5 — S2 entry ("Relay builds clean; all 9 C binaries
compile; test_runtime green", AC-3) + the v4 revision note ("D1 includes added to S2").
Prior evidence: `.context/impl-S2.md` (read, NOT modified) — contains the S1 Gap A + S2 arity
fixes; this unit closes the 14 remaining relay-build errors (its Blocker B1).

## Files changed (exactly four, all named in the handoff)

One line added per file, identical in all four: `#include "protocol/event_tags.h"` inserted in
the `protocol/` include group, before `protocol/tag_iter.h`. Placement matches the sibling
convention of `src/nips/nip42.c:37-39` (same include-block shape:
`nip_capability.h` → `nips/nip_env.h` → `protocol/event_tags.h` → `protocol/tag_iter.h` →
`protocol/protocol.h`) and `nip01.c:10-11` / `nip09.c:10-11` (`event_tags.h` before
`tag_iter.h`).

| file | inserted at | context |
|---|---|---|
| `src/nips/nip32.c` | line 11 | between `nips/nip_env.h` (10) and `protocol/tag_iter.h` (12) |
| `src/nips/nip38.c` | line 13 | between `nips/nip_env.h` (12) and `protocol/tag_iter.h` (14) |
| `src/nips/nip51.c` | line 13 | between `nips/nip_env.h` (12) and `protocol/tag_iter.h` (14) |
| `src/nips/nip88.c` | line 12 | between `nips/nip_env.h` (11) and `protocol/tag_iter.h` (13) |

No other file was modified by this unit. No git commands were run. No tests, JS files, or the
concurrent sibling's edits were touched.

## Exact commands and results

All logs outside the repo in `C:\Users\ruizx\AppData\Local\Temp\opencode\`.

| # | Command | Exit | Result |
|---|---------|------|--------|
| 1 | `cmd /c ".\nob.exe > …\s2ext-red-main.log 2>&1"` | 1 | RED — 14 errors, `build/main.exe` untouched (10/3 stale binary) |
| 2 | four one-line `edit`s (table above) | – | fix applied |
| 3 | `cmd /c ".\nob.exe > …\s2ext-green-main.log 2>&1"` | 0 | GREEN — 0 error lines; `build/main.exe` rebuilt |
| 4 | `cmd /c ".\nob.exe -test > …\s2ext-green-test.log 2>&1"` | 1 | C phase as spec'd; JS phase red (expected at this stage, S3–S10 pending) |

## RED evidence (recaptured before fixing, run 1)

`error-line count: 14` — all in the four nip files, all of the implicit-declaration class
(no other error class):

```
src/nips/nip32.c:75:28: error: implicit declaration of function 'event_tag_get_all' [-Wimplicit-function-declaration]
src/nips/nip32.c:75:28: error: initialization of 'char ***' from 'int' makes pointer from integer without a cast [-Wint-conversion]
src/nips/nip32.c:83:21: error: implicit declaration of function 'event_tag_free_all' [-Wimplicit-function-declaration]
src/nips/nip38.c:82:28: error: implicit declaration of function 'event_tag_get_all' [-Wimplicit-function-declaration]
src/nips/nip38.c:82:28: error: initialization of 'char ***' from 'int' makes pointer from integer without a cast [-Wint-conversion]
src/nips/nip38.c:89:21: error: implicit declaration of function 'event_tag_free_all' [-Wimplicit-function-declaration]
src/nips/nip51.c:79:28: error: implicit declaration of function 'event_tag_get_all' [-Wimplicit-function-declaration]
src/nips/nip51.c:79:28: error: initialization of 'char ***' from 'int' makes pointer from integer without a cast [-Wint-conversion]
src/nips/nip51.c:86:21: error: implicit declaration of function 'event_tag_free_all' [-Wimplicit-function-declaration]
src/nips/nip88.c:87:32: error: implicit declaration of function 'event_tag_get_all' [-Wimplicit-function-declaration]
src/nips/nip88.c:87:32: error: initialization of 'char ***' from 'int' makes pointer from integer without a cast [-Wint-conversion]
src/nips/nip88.c:98:17: error: implicit declaration of function 'event_tag_free_all' [-Wimplicit-function-declaration]
src/nips/nip88.c:117:32: error: initialization of 'char ***' from 'int' makes pointer from integer without a cast [-Wint-conversion]
src/nips/nip88.c:138:32: error: initialization of 'char ***' from 'int' makes pointer from integer without a cast [-Wint-conversion]
```

Grouped: 4× implicit `event_tag_free_all` + 4× implicit `event_tag_get_all` + 6× consequent
`char ***`-from-`int` int-conversions = 14. `build/main.exe` remained the stale 10/3 binary
(6,860,962 bytes) — the build never linked.

## GREEN evidence (after the four includes)

### Run 3 — `.\nob.exe` main build (AC-3)

```
exit=0
error lines: 0
Name          : main.exe
Length        : 7010679
LastWriteTime : 10/17/2026 4:54:40 PM
```

Include-class fix only: no new error classes appeared, no errors remain. The four files'
pre-existing `-Wunused-parameter` warnings are unchanged (line numbers shift by +1 only).

### Run 4 — `.\nob.exe -test`, C phase (AC-1's S2 step; log line numbers from `s2ext-green-test.log`)

All 10 builds present (9 test binaries + `tests/crash_fixtures.c`); exactly one
`[ERROR] TEST failed:` line, and it is `test_storage`:

```
[INFO] TEST build: tests/test_storage.c
[INFO] TEST run: build/test_storage.exe
[ERROR] TEST failed: build/test_storage.exe
```

Per-binary results (8/9 runtime-green):

| binary | result line | log line |
|---|---|---|
| test_crypto | `crypto: 83 passed, 0 failed` | 92 |
| test_json_fuzz | `fuzz: 200111 cases (1905819/sec), 0 failures [seed=0x123456789abcdef]` | 93 |
| test_nip_composition | `composition: 47 passed, 0 failed` | 142 |
| test_hotreload | `hotreload: 17 passed, 0 failed` | 164 |
| test_sha256 | `ALL SHA-256 VECTORS PASSED` (+ no failure line) | 189 |
| test_storage | **`[ERROR] TEST failed: build/test_storage.exe`** (S15-owned) | 1261 |
| test_json_util | `json_util: 7 passed, 0 failed` | 456 |
| test_runtime | `runtime: 267 passed, 0 failed` | 924 |
| test_crash | `crash: 5 passed, 0 failed` | 945 |

`test_storage` failure detail (matches impl-S2.md B2: `:memory:` context + separate read
connection — D2/D3, S15's):

```
[ERROR] [STORAGE] [GET_EVENT] SQL error: no such table: event
FAIL: event NOT found by ID after insert
[ERROR] [STORAGE] [STORAGE] SQL error: no such table: event
FAIL: find_events by kind=1 failed
```

### Run 4 — JS phase (EXPECTED red at this position; nothing changed there)

4 suites failed — the same set as the prior S2 run in `.context/impl-S2.md`:

```
[ERROR] TEST failed: tests/test_auth.js
[ERROR] TEST failed: tests/test_nip13.js
[ERROR] TEST failed: tests/test_integration.js
[ERROR] TEST failed: tests/test_hotreload_ws.js
[ERROR] TESTS: 4 JS suite(s) failed
[ERROR] TESTS: 2 suite(s) failed
```

`test_ws.js` and `test_ws2.js` passed; `test_hotreload_integration.js` SKIPs on Windows
(prints `SKIP: this integration test requires the Linux builder`). `test_integration.js`
reported `RESULTS: 3 passed, 14 failed` with a NIP-17/kind-4 assertion — pre-S13/S16 state.
`test_hotreload_ws.js` fails on a pre-existing syntax error (see Notes). Overall command exit
1 is the expected outcome until S3–S10.

## AC / slice coverage

- **AC-3 — relay builds from clean** — PASS. `.\nob.exe` exits 0 and (re)produces
  `build/main.exe`; the 14-error class is gone; `mg_str_contains` arity fix (impl-S2.md) and
  these D1 includes together close the relay build.
- **AC-1 (C-phase, S2 step of the 9/9 ladder) — PASS at this position.** All 9 C test binaries
  compile; 8/9 runtime-green; `test_runtime` 267/0; only `test_storage` runtime-red (owned by
  S15). Full 9/9 lands at S15 per spec v4.
- JS acceptance criteria (S3–S14, S16–S17) intentionally untouched.

## Notes

- **Working tree is dirty from the in-progress refactor / concurrent session; none of it was
  touched.**
  - `tests/test_hotreload_ws.js` (mtime 10/15 1:40 PM — not a fresh edit) has a pre-existing
    syntax error at lines 164–166: `} finally` without an opening `{` before `cleanupDb();`,
    yielding `SyntaxError: Unexpected identifier 'cleanupDb'`. Same suite failed in the prior
    S2 run; JS files are forbidden here.
  - Foreign sqlite leftover: `test_nostrogotho_7490.sqlite{,-shm,-wal}` (mtime 10/17 4:52:56 PM)
    appeared during the concurrent window. My RED command was compile-only and my `-test` run
    started 16:54:40 using ports 7449–7475/7481 (all cleaned by `relay.js`); the 7490 trio was
    not created by this unit and was left in place. Pre-existing strays left alone:
    `nostrogotho.sqlite`, `test_nostrogotho_7481` trio (refreshed by the `-test` run),
    `test_nostrogotho_7491` trio, `test_nostrogotho_7496` trio. No new DB artifacts from this
    unit; no `test_writer_unit.sqlite*`.
- Raw logs: `C:\Users\ruizx\AppData\Local\Temp\opencode\s2ext-{red-main,green-main,green-test}.log`.
- `.context/impl-S2.md` read for context, not overwritten.
- Commands: no git operations, no commits, no nested agents; only the four allowed files edited.
