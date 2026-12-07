# Nostrogotho Relay - Project Index

## Overview
This repository implements a Nostr relay server in C. The project follows Nostr Implementation Possibilities (NIPs) standards documented at @thirdparty/nips/.

## Core Structure
- `src/` - Main source files
  - `relay.c` - Core relay logic
  - `nip01.c` - NIP-01 protocol implementation (foundation)
  - `nip05.c` - NIP-05 DNS-based identifier mapping (new)
  - `nip09.c` - NIP-09 event deletion
  - `nip13.c` - NIP-13 Proof of Work
  - `nip17.c` - NIP-17 Private Direct Messages (kind:14 chat, kind:15 file) (new)
  - `nip18.c` - NIP-18 Reposts (kind:6 and kind:16)
  - `nip20.c` - NIP-20 Command Results (deprecated, moved to NIP-01)
  - `nip25.c` - NIP-25 Reactions (kind:7)
  - `nip40.c` - NIP-40 Expiration timestamp
  - `nip42.c` - NIP-42 Client authentication
  - `nip45.c` - NIP-45 Counting results
- `tests/` - Integration tests (Node.js + nostr-tools)
  - `test_nip13.js` - NIP-13 PoW tests
  - `test_nips_10_12_17_18_20_25.js` - New: NIP-10/12/17/18/20/25 tests
  - `test_integration.js` - Comprehensive integration tests
- `thirdparty/nips/` - NIP specification documents
- `CMakeLists.txt` - Build configuration (SUPERSEDED — no CMakeLists.txt at repo root; build via nob, see Build & Test)
- `config.json` - Test configuration

## Active Development Items
- See `tasks.md` for current active tasks
- See `learnings.md` for bugs and quirks discovered
- Active spec: specs/production-readiness-audit/spec.md (Phase 1, approved 2026-10-19; 47 serial slices) — PAUSED 2026-10-25: src-level correctness slices superseded by src-consolidation; remaining slices resume after it closes.
- Active spec: specs/src-consolidation/spec.md (APPROVED 2026-10-25; 42 slices, src/ dedup, dead-code removal, defect fixes; supersedes the audit's src-level correctness slices) — S-1…S-5 done; S-6 blocked pending user scope decision.
- Active approved task: `specs/nip42-optional-auth/spec.md` — NIP-42 is optional by default (`nip42.enabled=false`); ordinary access stays open with no proactive challenges while NIP-70 protected events and kind-4 DMs remain fail-closed. Production may enable general authentication.

## NIPs Implemented
- NIP-01: Basic protocol flow (foundation)
- NIP-05: DNS-based identifier mapping (NIP-05) - new
- NIP-09: Event deletion requests
- NIP-10: Text Notes and Threads - tests created, integration pending
- NIP-12: Generic Tag Queries - deprecated, reference only
- NIP-17: Private Direct Messages (kind:14 chat, kind:15 file) - new
- NIP-18: Reposts - tests created, integration pending
- NIP-20: Command Results - deprecated, moved to NIP-01
- NIP-25: Reactions - tests created, integration pending
- NIP-40: Expiration timestamp
- NIP-42: Client authentication
- NIP-45: Counting results
- NIP-70: Protected Events (content warning/NSFW filtering) - new
- NIP-32: Labeling - labels events with L (namespace) and l (value) tags, kind 1985
- NIP-38: User Statuses - kind 30315 events with `d` tag for status type
- NIP-51: Lists - user-created lists/curators, kinds 30000-39092
- NIP-88: Polls - kind 1068 polls with options, relay targets, expiration
- NIP-28: Public Chat Channels (kinds 40-44) - implemented in src/nips/nip28.c (relay-side tag-shape validation; no kind-41 per-channel replaceability)

## Pending NIPs

## Build & Test
- Use CMake to build: `cmake --build .` (SUPERSEDED — no CMakeLists.txt at repo root; build via nob, see below)
- Run tests: `npm test` in tests/ directory
- Test runner: `node test_nip13.js` for NIP-13 specific tests
- C tests via `nob -test`: nob.c dispatcher + src_build/nob_common.h test table
- JS tests via npm scripts in `tests/` (tests/package.json; `test:all` chains 7 files)
- Two run-all scripts (bash for Linux + Windows counterpart) are being created under the current program
- Active test-hardening spec: `specs/test-suite-refactor/spec.md` v6 (scope P0–P2; P3 deferred to its own later spec); S1+S2 closed, next slice S3 — status in `tests/tasks.md`
- Note: `specs/p0-test-refactor/` was an empty superseded placeholder (removed)

## Decisions
- NIP-28 policies pinned by user 2026-10-18: marker-agnostic e/p validation (41/42), kind-40 JSON-object content rule, nob -test-only flag deferred. Non-goals: kind-41 latest-per-channel replaceability engine, NIP-29.
