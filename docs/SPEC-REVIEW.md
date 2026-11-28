# Spec-completion review: Chord-DSHT vs docs/IMPLEMENTATION-SPEC.md

Reviewed at c022893 (+ this document), 2026-11-28. Local branch, not pushed.
Per-item detail: docs/SPEC-MAPPING.md. Gate and bench logs:
/workspace/bench/gate-results/chord-progress.txt, chord-gateH/I/J.txt,
/workspace/bench/chordC/bench.txt.

## Status per milestone

| Milestone | Status | Evidence |
|---|---|---|
| M0 Baseline | done | pinned deps (thirdparty/VENDOR.md), strict + clang + cppcheck + ASan/UBSan + TSan gate (bench/fullgate.sh), fsync proof, baseline 1b877d5 bench; environment below |
| M1 Hardening | done | bounded queues, rate limits/bans, FULL sync default, live counters, `--backup`/`--check-db`, `db_max_mb` (`OK false "error: storage full"`), atomic per-step schema migration (T13 test_backup, T14 test_migration) |
| M2 Relay pool | done | acquisition, BearSSL wss://, NIP-65 hinted relays, backoff, source-schema migration (test_migration), T04 test_provenance |
| M3 Negentropy / NIP-77 | done (opt-in) | C99 negentropy v1 port byte-identical to JS and C++ references, NEG-OPEN/MSG/CLOSE/ERR, bounded policy-visible snapshot, limits, strfry interop both ways, acquirer repair client (off by default); T11 |
| M4 Acquisition | done | cache-first fetch, cursors, resubscribe; T05 test_handoff, T06 test_sub_release |
| M5 Discovery/sharing | done | NIP-65 projections, hinted routing, qcache single flight; T07 test_interest_share, T10 test_rebind |
| M6 Search/trust | done | FTS5, rank policy; T12 test_consistency |
| M7 Operator release | partial | docs/DEPLOYMENT.md written and its commands verified; full comparison vs strfry / nostr-rs-relay / khatru not run |

NIP-42 is on by default (lazy challenge, as strfry/khatru; `nip42 = 2`
challenges on connect as nostr-rs-relay/HAVEN; `nip42 = 0` off). NIP-86 is
skipped by decision. Phase E (NIP-666 ring 71c7be6, segments f8a8317) is
kept and deferred; nothing added here conflicts with author-keyed placement,
origin context or range-sync semantics (NIP-77 filters by author/time and
the repair window is an author-agnostic time range).

## Acceptance tests (section 13)

T01-T16 each have a covering test (table in SPEC-MAPPING.md). Known limits:
T03 power loss is not physically tested (fsync ordering is checked by
tools/fsync_check); T13 disk-full is exercised through the page cap
(`db_max_mb`), not a real ENOSPC; T12 eviction is n/a because no durable-data
eviction/cache budget exists; T07 covers exact sharing only (no semantic
filter union, per the spec's order); T08 deadline/queue-budget assertions and
the T09 restricted-kind acquisition audit remain thin.

## M0 baseline environment (for the section 13 report)

8 vCPU Intel Xeon (1 thread/core), 15 GiB RAM, /workspace on virtio disk
(111 GiB free), Linux 6.12.113, gcc 14.2.0, vendored SQLite 3.54.1 with
FTS5. Bench pinning: relay on CPUs 0-3, load generator on CPUs 4-7
(`taskset`). `clang` is not on the interactive PATH; the gate's clang stage
reports 0 warnings (it uses zig cc, clang-based, from the python venv).

## Bench I (zero regression vs 1b877d5)

Defaults: nip42=1, sync off, repair off. 5 alternating pub runs (64 conns,
pipeline 16) and 4 lh runs (real-load REQs) per build; medians:

| build | pub msgs/s (range) | writer us/ev | lh wall ms | lh srv cpu ms |
|---|---|---|---|---|
| base 1b877d5 | 38742 (35029-43383) | 23.3 | 9.49 | 6.60 |
| head 2fef88e | 35447 (34321-40374) | 25.4 | 8.65 | 5.93 |
| cur c022893 | 38869 (32563-39026) | 23.5 | 8.95 | 6.33 |
| head, qcache off | 36527 (35186-37985) | 24.9 | 8.89 | 6.25 |

Reads: lh is 6-9% faster than base in every build. Publish: cur equals base;
2fef88e is 8.5% lower in the median but the ranges overlap and cur (same hot
path, plus migration code that does not run in steady state) is not lower,
so this reads as run-order noise on a shared box; no p99 regression
(44-77 ms across all builds). It is not proof of equality: see open question 5.

## Findings

**At-least-once history/live handoff (T05).** test_handoff opens 24
subscribers while one publisher commits 3000 events. Result: no gap at the
EOSE boundary and per-filter limits hold, but an event committed while a
subscription's history is being read can be delivered both in the history
and again as a live event (0-28 such repeats per 24 subscribers per run;
never twice within one side). NIP-01 clients de-duplicate by id, so this is
at-least-once delivery, not loss. Exactly-once would need the live
registration and the history snapshot to share one ordering point (for
example register the subscription, remember the writer's commit sequence at
EOSE, and drop live events at or below it). Not changed: it touches the hot
dispatch path, which the zero-regression rule protects. Test asserts
"no gap" and prints the overlap.

## What is left

1. Full cross-relay workload comparison (strfry, nostr-rs-relay, khatru) and
   10M-event / connection-scale runs (M7).
2. Thin spots noted under section 13 above (T08, T09 audit, real ENOSPC).
3. Phase E (NIP-666) remains deferred by decision.
4. Container recipe is untested (no docker on the box).
5. Cache budget / eviction (spec 13 T13 first clause) is not implemented.

## Open questions

1. NIP-77 and repair ship off (`sync_enabled = 0`, `acquire_repair_secs = 0`).
   Turn either on by default?
2. An idle NIP-77 client holds its slot until `sync_idle_secs` (60) reclaims
   it; per-connection cap is 4 sessions, relay-wide 4. Raise?
3. `sync_max_items` is 500000 per session (larger sets get NEG-ERR
   "blocked:"). Right size for archive profiles?
4. Fix the at-least-once handoff (finding above) at the cost of touching the
   dispatch path, or document it?
5. Re-run the publish bench alone (head vs cur vs base, 10 runs) on a quiet
   box to close the 2fef88e median gap?
6. The "needs decision" items stay open: sqlite tag mode, read_pause,
   db_sync normal, env knobs, VFS, docs merge.
