# Test Refactoring Tasks

## Active Task: P0 - Bring tree to green + DB hygiene + run-all scripts

### Status: In Progress — S1+S2 closed; next slice S3 (see Slice status)

### Active spec: specs/test-suite-refactor/spec.md (v6)
- Scope P0–P2; P3 deferred to its own later spec (per USER DECISION)

#### Slice status (2026-10-17)
- **S1+S2 DONE (RED→GREEN evidence):** `.context/impl-S2.md`, `.context/impl-S2-ext.md` (impl-S1.md absent; S1 edits re-verified in-tree)
  - `.\nob.exe` exit 0 → `build/main.exe` rebuilt; all 9 C binaries compile; C phase 8/9 runtime-green (test_runtime 267/0)
  - Only C red: `test_storage` — S15-owned (stale `snprintf`-into-NULL scope API + `:memory:` two-connection reads)
  - JS red, all expected at this position: test_auth (S3→S11–13), test_nip13 (S4→S14), test_integration (S13 flip), test_hotreload_ws (S5 syntax fix)
  - test_hotreload_integration.js SKIPs on Windows; its DB-leak fix is S5
- **Order:** S3 → S4 → S5 → … → S15 → S16/S17 final full-suite exit-0 re-runs; spec + quality review per slice
- Foreign tree edits from the concurrent session (e.g. tests/test_nip02*.js) are not to be reverted

#### P0 Items:
1. **Bring tree to green** — `nob -test` must build and run end-to-end
   - `src_build/nob_common.h` still has the test-table build row for deleted `tests/test_relay.c` (source de/nonexistent) → breaks build
   - `tests/test_hotreload.c:9` — premature `*/` closes the header comment, file cannot compile
   - `tests/test_auth.js` — missing `signEvent` import + double runner (`runAllTests()` and `main()`)
   - Suspected type error `src/subscriptions/subscription_manager.c:843` (`mg_str` passed to `mg_str_contains` expecting `const char*`, `src/json_util.h:80`)
2. **`withRelay()` helper** — already exists in `tests/relay.js`; verify all Node.js tests use it, fix those that don't
3. **DB cleanup/hygiene** — all `.db` files must be cleaned by their tests, including `-shm`/`-wal`/`-journal` sidecars
   - `tests/test_hotreload_integration.js` — spawns relay without `-database` → repo-root `nostrogotho.sqlite`, no cleanup
   - `tests/test_runtime.c` — early-return path leaks `./test_writer_unit.sqlite`
4. **Run-all scripts** — one run-all script per OS required (bash for Linux + Windows counterpart); being created under the current program

#### Runner facts (current)
- C tests: `nob -test` (nob.c dispatcher + src_build/nob_common.h test table)
- JS tests: tests/package.json scripts; `test:all` chains 7 files
- `tests/test_nips_10_12_18_20_25.js` is orphaned — not in any runner

#### USER DECISIONS
- Scope P0–P2 now; P3 deferred to its own later spec
- Minimal NIP-42 production change APPROVED (challenge TTL + replay rejection) so replayed/expired negative tests can be green
- Hot-reload race redesign (IPC) DEFERRED — only the minimal `test_hotreload.c` compile-fix and the `test_hotreload_integration.js` DB-leak fix are in scope
- One run-all script per OS required (Linux bash + Windows counterpart)
- All `.db` files must be cleaned by their tests, including `-shm`/`-wal`/`-journal` sidecars

#### P1 Items (ready to start after P0):
1. Expand `test_auth.js` with NIP-42 negative case tests
2. Expand `test_nip13.js` with boundary tests
3. Complete `test_storage.c` with real storage tests (already has comprehensive tests)

#### P2 Items (ready after P1):
1. Add NIP references to all test files (standardized header format per TEST_AUDIT_REPORT.md §6.2)
2. Map composition rules to NIPs in `test_nip_composition.c`
3. Make subscription limit test configurable instead of hardcoding 50

#### P3 Items (deferred to its own later spec):
1. Add missing NIP coverage (NIP-02, 03, 04, 05, 10, 11, 12, 15, 16, 25, 50, 51, 57)
2. Implement search in storage scope
3. Full `filter_to_json()` round-trip
4. NIP-50 base term across cache+storage
