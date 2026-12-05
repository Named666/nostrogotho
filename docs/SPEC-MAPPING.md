# IMPLEMENTATION-SPEC.md -> Chord-DSHT: what exists, what was built, gaps

Status of the owner's specification (docs/IMPLEMENTATION-SPEC.md, rev
2026-11-21) against branch Chord-DSHT. "Exists" cites the commits that
already deliver an item; "Gap" is open work. Phase E (NIP-666 ring 71c7be6,
segments f8a8317) is deferred and kept: new work keeps author-keyed
placement (full 32-byte pubkey, `successor(pubkey)`), origin context and
author-interval range-sync semantics possible (spec section 15).

## Milestones (section 14)

| Milestone | Exists | Built now | Gap |
|---|---|---|---|
| M0 Baseline | pinned vendored deps (thirdparty/VENDOR.md, 9b7de8d), strict/clang/cppcheck/ASan/UBSan/TSan gate (bb999f9, tools/strict_check.sh, bench/fullgate.sh), fsync proof (1f961ac), ngload + realistic workload (b05b045), baseline 1b877d5 bench (run3) | - | written baseline report in the repo format of section 13 (pinned CPU/RAM/disk per run) |
| M1 Hardening | bounded queues/budgets (08c7170, 13d81b8), rate limits + bans (f7846d6), FULL sync default (06a0d72), live counters (cbdd6e1), checked OOM paths (735c1cd, 5eee98b) | `--backup`/`--check-db`, `db_max_mb` disk-full answer + tests (bdde119, T13); atomic per-step schema migration + interrupted-migration test (T14) | - |
| M2 Relay pool | acquire: config (2ee8d6a), schema (619ccb0), ingestion (686ac72), hostile upstreams (0ad439f), targeted subs (b0f6521), BearSSL wss:// (8fc289b), NIP-65 hinted relays (f17894b) + backoff (5fccbe6) | source schema migration tests (v1 -> v2 keeps relays/provenance/cursors, newer version refused; tests/test_migration.py), T04 three-upstream single-row/single-dispatch test (tests/test_provenance.py) | - |
| M3 Negentropy | - | NIP-77: C99 port (src/util/negentropy.c, byte-identical to the JS and C++ references), relay NEG-OPEN/MSG/CLOSE/ERR (src/nips/nip77.c), bounded policy-visible snapshot (relay_core_scan + ngdb_scan_records), limits, tests (tests/test_nip77.py, tests/test_negentropy.py), bytes-vs-replay bench (tools/bench/nip77_bytes.py) | - (acquirer repair client: acquire_repair_secs, tests/test_acquire_repair.py; strfry interop: tests/interop_strfry.py) |
| M4 Acquisition | cache-first on-demand fetch (1b324d9), cursors (6dc41d6), resubscribe after CLOSED (9e78fed) | T05 test_handoff, T06 test_sub_release (fakeup: slow-answer mode) | - |
| M5 Discovery/sharing | NIP-65 projections (7da0e7f), hinted routing (f17894b), qcache single flight (6e4ac06) | T07 test_interest_share, T10 test_rebind | - |
| M6 Search/trust | FTS5 (2f1138c, e6c656a), fed after OK (1d4204b, 295128c), rank policy (79dc0d5) | T12 test_consistency, test_fts_lag | eviction n/a until a cache budget exists |
| M7 Operator release | nostrogotho.conf presets, README/NIPS/SCALING docs | docs/DEPLOYMENT.md (build, run, proxy, readiness, shutdown, backup/restore, upgrades, profiles); `Dockerfile` (podman-verified); cross-relay workload comparison + relay-tester conformance vs strfry / khatru / nostr-rs-relay and gap matrix (docs/COMPETITIVE-GAPS.md); P0 compat fixes (49067ee), `/metrics` (38cf2e2), JSONL `--export`/`--import` (531668c) | - (open P1s listed in docs/COMPETITIVE-GAPS.md: write-policy plugin, push mirroring, permessage-deflate; config reload is done) |

## Acceptance tests (section 13)

| ID | Covered by | Gap |
|---|---|---|
| T01 | test_core, test_nips (both tag modes), auth_off / auth_lazy sections | - |
| T02 | test_core invalid id/sig, test_acquire_bad | - |
| T03 | test_durability (SIGKILL), tools/fsync_check | power loss not tested |
| T04 | dedupe tests, test_acquire, test_provenance (history and live from three upstreams, local-first then upstream copies: one row, one EVENT, three event_source rows) | - |
| T05 | test_nips EOSE/limits, test_fetch, test_handoff (24 subscribers opened during a 3000-event commit stream, incl. a tag filter: no gap at EOSE, per-filter limits, 0 duplicates = exactly-once) | - |
| T06 | test_core CLOSE/reuse, test_sub_release (CLOSE, reused sub id, disconnect; slow upstream fetch answered after CLOSE/replace/disconnect goes to nobody stale; fetch REQ closed after EOSE and after the 15 s timeout) | - |
| T07 | test_interest_share (100 identical id / profile misses -> one fetch item, each client the event once; 100 later clients replay locally with no upstream REQ; 100 REQs for a followed author add no upstream subscription) | semantic union not done (spec: exact sharing first) |
| T08 | test_acquire_bad, acquire backoff | deadline/queue budget assertions |
| T09 | test_nips (NIP-17/42/29), test_qcache viewer isolation, test_nip77 private exclusion | acquisition of restricted kinds (default reject) audit |
| T10 | test_acquire_hinted (URL policy, NIP-65 change reroutes), test_rebind (public-looking names resolving to ::1 / 127.0.0.1 refused by connected address, not retried; skipped without unshare -rm) | - |
| T11 | test_nip77 (set repair, deleted/replaced not offered), test_negentropy, interop_strfry (strfry sync both ways) | - |
| T12 | test_rank, test_projections, test_consistency (FTS postings and projections vs the event table after replacement, NIP-09, NIP-40 sweep, NIP-62 vanish and a rebuild of both; the index is fed after OK, so this holds once the feed has caught up), test_fts_lag (lag bound, mark, pending deletes, crash), test_nips nip50b (waits for the burst to be searchable) | eviction: no durable-data eviction exists (cache budget not implemented) |
| T13 | test_backup (backup while writing, restore, check-db, db_max_mb full + recovery) | real ENOSPC not tested (page cap stands in) |
| T14 | test_migration (old layout -> current, interrupt mid-step rolls back, OLD_RELAY_BIN for a real old build) | - |
| T15 | test_overload, ngload storm | - |
| T16 | test_durability restart, signals (4ba90b6) | - |

## Configuration keys (section 12)

`sync_enabled` (false) and `sync_max_sessions` (4) as specified; added
`sync_max_items` (500000), `sync_idle_secs` (60), `sync_frame_limit` (60000).
NIP-42 follows the relays the owner named (see chord-progress.txt DECISION):
`nip42 = 1` default (lazy challenge), `2` on connect, `0` off.
`bootstrap_relays` defaults to the seven NIP-77-compatible relays in
docs/NIP77-LIVE.md and is the acquire / repair seed when `acquire_relays`
is empty; `sync_enabled = 0` and `acquire_repair_secs = 0` stay off, so
the default list is not contacted until the operator turns one of those on.
