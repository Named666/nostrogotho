# trinity-summary — state/tracker files (read-only handoff)

All files listed in the task exist and were read. Written 2026-10-15 from working tree (no git commands run).

## 1. INDEX.md (root, 56 lines)

- Intent: project overview/index of the Nostr relay in C; points to `tasks.md` (active tasks) and `learnings.md` (bugs/quirks).
- Layout rules: `src/` main sources (flat `nipNN.c` names here; actual code lives partly in `src/nips/` per learnings.md), `tests/` = integration tests (Node.js + nostr-tools), `thirdparty/nips/` = NIP spec docs, `CMakeLists.txt` = build config, `config.json` = test config.
- Build & Test: build via `cmake --build .`; tests via `npm test` in `tests/`; example single runner `node test_nip13.js` for NIP-13.
- NIP references: convention is `@thirdparty/nips/` for spec references (used from tasks.md/learnings.md).
- DB cleanup / run scripts: INDEX.md contains NO rules on DB cleanup or run scripts beyond the above. Those live in `tests/tasks.md` (P0 DB cleanup) and `.context/explore-tests.md` (canonical runner `nob -test`).
- Pending NIPs section is empty; "Active Development Items" defers to tasks.md.

## 2. learnings.md (root, 67 lines) — entry list

Bugs & quirks:
1. NIP-13 PoW Mining — `leadingZeroBits()` must count hex nibble zeros (4 bits/hex char); verified by test_nip13.js. [TESTS]
2. NIP-10 Thread Tags — root/reply markers ("root" for top-level; both when replying to root). [TESTS]
3. NIP-18 Repost Tags — kind-6 needs `e`+`p`; kind-16 uses `k`+`e`. [TESTS]
4. NIP-25 Reactions — `+`/empty=like, `-`=dislike, emoji=display; `k` tag optional. [TESTS]
5. NIP-05 DNS Mapping — nip05 format local-part `a-z0-9-_.` enforced in src/nips/nip05.c accept_publish. [NIP ref]
6. NIP-17 Private DMs — kind:14 plain text, kind:15 URL content, p tags required; subject optional.
7. NIP-01 Protocol Messages — AUTH challenge/response format & timing; "refer test_auth.js". [AUTH/NIP-42, TESTS]
API quirks:
8. Event Hash Calculation — template {kind,pubkey,created_at,tags,content}; pubkey must be included; getEventHash from nostr-tools/pure.
9. Tag Format — e/p/q/k/a tag shapes as used by tests.
10. Created_at Timestamp — Unix seconds; used for ordering + PoW.
NIP-17 DM Implementation Notes — relay stores kind:14/15; encryption is client-side (NIP-44/59).
11. NIP-70 Protected Events — "-" tag rejected unless NIP-42 AUTH done and authenticated pubkey == event pubkey; delivery policy filters for unauthenticated conns; src/nips/nip70.c. [AUTH/NIP-42]

Flagged coverage: tests (1,2,3,4,7), auth/NIP-42 (7,11), NIP references (5). learnings.md says NOTHING about nob/build, DB files, hot-reload, or search — those topics live only in tests/tasks.md and PLAN.md.

## 3. tasks.md (root, 108 lines)

- "## Completed Tasks": 11 bullets, all ✅ (test suite test_nips_10_12_18_20_25.js w/ 28 cases; INDEX/learnings; NIP-10/17/05/70/32/38/51/88 handlers with capability tables).
- ACTIVE block (verbatim):
  "## Active Task: NIP-70 Sensitive Content Handling - Complete
  - **Objective**: Implement NIP-70 (Sensitive Content/Protected Events) handling in the C relay server
  - **Status**: Complete - NIP-70 implementation adds protected event support with NIP-42 AUTH
  - **Reference**: @thirdparty/nips/70.md, @thirdparty/nips/36.md
  - **Tests**: Integration tests pass (17/17); NIP-70 test cases added to test suite
  - **Done when**: Kind events with "-" tag are properly filtered - accepted only when published by
    their authenticated author via NIP-42 AUTH flow, and reposts of protected events are handled correctly"
  → marked Complete; so under the P0..P3 scheme this is not open work.
- "## Pending Tasks": only NIP-05 DNS Mapping - Integration Testing (Status: Planned).
- Build Status: "compiles with existing pre-existing SQLite errors (not related to NIP changes)". Duplicated Build Status + progress table (one copy omits NIP-70) — stale duplication.
- "## Next Priority: NIP-70 Sensitive Content" is STALE (contradicts the Complete status above it).
- No P0/P1/P2/P3 markers in root tasks.md.

## 4. tests/tasks.md (33 lines)

- Active block (verbatim):
  "## Active Task: P0 - Add withRelay() helper and fix DB cleanup
  ### Status: In Progress
  #### P0 Items:
  1. **Add `withRelay()` helper** to `relay.js` and migrate all Node.js tests
     - Status: `withRelay()` already exists in relay.js
     - Action: Verify all test files use it, fix those that don't
  2. **Fix DB cleanup** in all Node.js test files (use `withRelay` with try/finally)
     - Status: Most files already use `withRelay()`, need to verify test_hotreload_ws.js and test_hotreload_integration.js
  3. **Delete or replace `test_relay.c`** - it performs zero functional verification
     - Status: test_relay.c does not exist in tests/ directory"
- Done vs open: P0 = open/in-progress (items 1–3 each already partially satisfied per their Status lines; remaining work is verification of hot-reload test files). P1–P3 = open/planned.
- Priority order (explicit): P0 → P1 → P2 → P3.
  - P1: NIP-42 negative cases in test_auth.js; boundary tests in test_nip13.js; complete test_storage.c.
  - P2: NIP reference headers in all test files; composition-rule→NIP mapping in test_nip_composition.c; hot-reload races (test_hotreload_ws.js, test_hotreload_integration.js); configurable subscription limit (hardcoded 50).
  - P3: missing NIP coverage (NIP-02,03,04,05,10,11,12,15,16,25,50,51,57); search in storage scope; filter_to_json() round-trip; NIP-50 base term across cache+storage.

## 5. .opencode/PLAN.md (58 lines)

- Title "Developer API Improvement Plan - NIP Module Architecture", Date 2026-09-28, Status: Draft.
- Phase structure: NONE. Only §1 "Architectural Design Philosophy (Core Principles)" exists — §1.1 Hot Reload Without State Loss (host owns mutable state; module owns pure logic; stateless reload via pre/post_reload), §1.2 Capability-Based Composition, §1.3 Host Services as ABI Boundary (Nhr_Host/Nhr_Module), §1.4 Composability/Extensibility, §1.5 Protocol/Transport Boundary, §1.6 REQ filter→SQL composable mapping, §1.7 Storage Layer (SQLite ORM, no NIP logic). Then "Core Components" list (Transport, Relay, Sessions, Protocol, Subscriptions, Crypto, Hot Reload, Storage, NIPs-as-plugins).
- About test refactoring: PLAN.md says NOTHING. Test refactoring is governed only by tests/tasks.md (P0–P3) and .context/explore-tests.md.

## 6. .context/ inventory (2 files, both just written by sibling agents; not read in full)

- explore-core.md — core contract map: production contracts (REQ/filter/storage, NIP-42, NIP-13, subs, hot-reload, NIP-50); baseline commit fda3c00 with many uncommitted mods (refactor in progress).
- explore-tests.md — test inventory: canonical runner `nob -test`; audit report at tests/TEST_AUDIT_REPORT.md (NOT repo root), dated 2026-10-02, describes an earlier repo state.

## 7. Conflicts / cautions for orchestrator

- Two different "active lines": root tasks.md = NIP feature work (its active NIP-70 item is DONE; its "Next Priority: NIP-70" line is stale). tests/tasks.md = P0 test refactor, In Progress. The test-refactor line is the only genuinely open tracked work.
- Root tasks.md has duplicated Build Status/table sections (one copy missing NIP-70) — don't trust the older copy.
- Prior task prompt's claim that the audit report is at repo root is wrong: explore-tests.md places it at tests/TEST_AUDIT_REPORT.md.
- Build note: "pre-existing SQLite errors" mentioned in root tasks.md (not NIP-related).
