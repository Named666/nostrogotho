# Spec-completion review: Chord-DSHT vs docs/IMPLEMENTATION-SPEC.md

Reviewed at 611a157 + the hinted-backoff test fix, 2026-11-28. Gate K ran at 126ced8 (docs after that do not change the binary). Local branch, not pushed.
Per-item detail: docs/SPEC-MAPPING.md. Gate and bench logs:
/workspace/bench/gate-results/chord-progress.txt, chord-gateH/I/J/K.txt,
/workspace/bench/chordC/bench.txt.

## Status per milestone

| Milestone | Status | Evidence |
|---|---|---|
| M0 Baseline | done | pinned deps (thirdparty/VENDOR.md), strict + clang + cppcheck + ASan/UBSan + TSan gate (bench/fullgate.sh), fsync proof, baseline 1b877d5 bench; environment below |
| M1 Hardening | done | bounded queues, rate limits/bans, FULL sync default, live counters, `--backup`/`--check-db`, `db_max_mb` (`OK false "error: storage full"`), atomic per-step schema migration (T13 test_backup, T14 test_migration) |
| M2 Relay pool | done | acquisition, BearSSL wss://, NIP-65 hinted relays, backoff, source-schema migration (test_migration), T04 test_provenance |
| M3 Negentropy / NIP-77 | done (opt-in) | C99 negentropy v1 port byte-identical to JS and C++ references, NEG-OPEN/MSG/CLOSE/ERR, bounded policy-visible snapshot, limits, strfry interop both ways, acquirer repair client (off by default); T11 |
| M4 Acquisition | done | cache-first fetch, cursors, resubscribe; T05 test_handoff (exactly-once, 0 duplicates, no gap), T06 test_sub_release |
| M5 Discovery/sharing | done | NIP-65 projections, hinted routing, qcache single flight; T07 test_interest_share, T10 test_rebind |
| M6 Search/trust | done | FTS5, rank policy; T12 test_consistency |
| M7 Operator release | partial | docs/DEPLOYMENT.md written and its commands verified; full comparison vs strfry / nostr-rs-relay / khatru not run |

NIP-42 is on by default (lazy challenge, as strfry/khatru; `nip42 = 2`
challenges on connect as nostr-rs-relay/HAVEN; `nip42 = 0` off). NIP-86 was
skipped by decision, then implemented on 2026-12-05 (branch `nip86`, all 32 methods,
`nip86 = auto` by default, or `off`; NOSTR_COMPATABILITY.md). Phase E (NIP-666 ring 71c7be6, segments f8a8317) is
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

## Bench (zero regression vs 1b877d5)

Defaults: nip42=1, sync off, repair off. 5 alternating pub runs (64 conns,
pipeline 16) and 4 lh runs (real-load REQs) per build, quiet box (bench K,
after the handoff fix); medians:

| build | pub msgs/s (range) | pub p99 us | writer us/ev | lh wall ms | lh srv cpu ms |
|---|---|---|---|---|---|
| base 1b877d5 | 40785 (32530-45976) | 48234 | 22.4 | 8.52 | 5.95 |
| cur c022893 | 39688 (35226-42733) | 47710 | 23.0 | 8.61 | 5.78 |
| head 5e2d052 (exactly-once handoff) | 41132 (39963-42595) | 45089 | 22.2 | 8.66 | 6.10 |
| head, qcache off | 40009 (36883-41219) | 44040 | 23.1 | 8.79 | 5.95 |

Within noise everywhere. (Bench I, run while the box was busier, showed
2fef88e 8.5% low on publish with c022893 not low; bench K shows no such gap,
so that was run-order noise.) A tiny-REQ microbenchmark (author, limit 1,
1500 sequential REQs x5, TCP_NODELAY) gives 66-70 us per REQ for both
c022893 and the handoff build, so the per-REQ read snapshot (BEGIN +
max(seq) + COMMIT) costs nothing measurable. (1b877d5 answers the same in
395-418 us: the query cache and tag index work since then.)

## Findings

**History/live handoff: fixed, now exactly-once (T05).** test_handoff (24
subscribers opened during a 3000-event commit stream; no-limit, two-filter
limits, and a tag filter) found at-least-once delivery before: an event
committed while a REQ's history was read could arrive in the history and
again live (54, 2, 0 duplicates in three runs of the old build). Fix: a REQ
is registered live first and answered from ONE read snapshot (all filters
consistent) whose highest event seq M is recorded; stored events carry their
seq into the broadcast; a subscription drops live events with seq <= M (they
are in its history) until the first broadcast past M, and only when its
shard has not already processed seq M. Cached replies carry their snapshot
seq. With no pending subscription the extra cost is one compare per
broadcast. Now: 0 duplicates and no gap in 14 consecutive runs (default,
tag_index = sqlite, query cache off). Limits of the guarantee: relay-generated
(NIP-29/43) and ephemeral events have no seq and are never suppressed (they
are never in history); a subscription's REQ replaced by the same id starts a
new window. Needs the SQLite backend (read_begin/put_seq); other backends keep
at-least-once.

**Live NIP-77 (docs/NIP77-LIVE.md).** Of the relays advertising 77 in NIP-11,
six completed all sessions correctly (strfry 1.1.x and ditto-relay), one
advertises 77 without implementing it, two could not be tested. NIP-11 is not
a reliable signal: strfry-based damus / nos.lol / primal do not list 77.


## Gate K (126ced8, 2026-11-28, America/Chicago)

gcc: warnings 0, suite_rc=0, ctest_rc=0.
clang (zig cc): 0. cppcheck: 0.
ASan/UBSan: suite_rc=0, ctests_san 15 pass, reports 0.
TSan: reports 0, suite_rc=1 on one assertion: test_acquire_hinted
"backs off before being proposed again (2^failures min)" saw failures=3
and 315s remaining, with a bound of 450-480s (8 min minus 30s). The
backoff itself was right (retry_at = 2^3 minutes); later waits in the
same test consumed ~165s under TSan, so a remaining-time window of 30s
was too tight. No other TSan or functional failure (handoff 5/5, the
rest of the TSan suite passed). fsync_check: OK.
The assertion now measures the interval from when retirement was
observed (and still requires it to be in the future). Rechecked 16/16
on build/main and on gate K's TSan binary. The full TSan suite was not
re-run.

## What is left

1. Live NIP-77 with large sets / multi-round (live relays were tested with <= ~240 events, one round); the local strfry interop covers multi-round.
2. Full cross-relay workload comparison (strfry, nostr-rs-relay, khatru) and
   10M-event / connection-scale runs (M7).
3. Thin spots noted under section 13 above (T08, T09 audit, real ENOSPC).
4. Phase E (NIP-666) remains deferred by decision.
5. Container recipe is untested (no docker on the box).
6. Cache budget / eviction (spec 13 T13 first clause) is not implemented.

## Open questions

1. NIP-77 and repair ship off (`sync_enabled = 0`, `acquire_repair_secs = 0`).
   Turn either on by default?
2. An idle NIP-77 client holds its slot until `sync_idle_secs` (60) reclaims
   it; per-connection cap is 4 sessions, relay-wide 4. Raise?
3. `sync_max_items` is 500000 per session (larger sets get NEG-ERR
   "blocked:"). Right size for archive profiles?
4. Handoff exactly-once needs the SQLite backend hooks; keep the
   at-least-once fallback for other backends (none exist today)?
5. Add NIP-77 detection by probing (NEG-OPEN of an empty window) rather than
   trusting NIP-11, for the repair client's relay choice?
6. The "needs decision" items stay open: sqlite tag mode, read_pause,
   db_sync normal, env knobs, VFS, docs merge.
