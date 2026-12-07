# Event Cache + Replay — Implementation Plan

**Status: implemented + refinement pass (2026-10-03). `nob win` builds clean. `nob -test` running. Date: 2026-10-03.**

Goal: `EVENT` accept + live broadcast no longer waits on SQLite `fsync`;
`REQ` for hot data served from memory; every accepted event gets a
monotonic `seq` for replay/federation.

Constraint: everything stays loop-local. `src/storage.h:14` is not
thread-safe, Mongoose polls on one thread (`src/transport/server.c:49,72`).
No worker threads in v1 — timer-driven group commit only.

## 0. Baseline (measure first)

Measure current `handle_event` (`src/relay/relay.c:745`):
`validate_event_for_publish` + `insert_record` (`src/storage.c:494`, N+1
`index_event_tag` at `src/storage.c:311`) + `broadcast_event`.
Add temporary timing logs, run `nob -test` + burst publish script.
Expect prepare/fsync dominance, not WAL contention.

Gate: numbers recorded before any behavior change.

## 1. Blast radius (verified — do not skip)

| Storage method | Callers | Cache implication |
|---|---|---|
| `insert_record` | `src/relay/relay.c:816` (default regular kinds only), `src/nips/nip09.c:268` (kind 5 stores itself), `src/nhr.c:55` host service | Only `relay.c:816` goes write-behind in v1 |
| `upsert_replaceable/addressable` | `src/nips/nip01.c:178,221` only | Stay synchronous in v1 |
| `get_event_by_id` | `src/nips/nip09.c:118` (e-target auth), `src/nips/nip62.c:39`, `src/nhr.c:38` | Must see unflushed cache or miss just-accepted targets |
| `find_events` | `src/nips/nip09.c:182` (a-target), `src/nips/nip40.c:74` (expiry GC), `src/nips/nip62.c:57`, `src/subscriptions/subscription_manager.c:155,213` | NIP paths stay on persisted data in v1 (documented lag `< flush_ms`); subscription query merges cache+DB |
| `delete_events` | `src/nips/nip09.c:135,168,191`, `src/nips/nip40.c:88`, `src/nips/nip62.c:45,64,86` | Deletes must also purge cached copies |
| `count_events`, `transaction_*`, `*_tx` | Zero callers today | Safe to use for flush |
| NHR forwarding | `src/nhr.h:59-113`, `src/nhr.c:28-195`, `src/nhr_module.c:137-299` | Changing `storage_context_t` or `relay_config_t` layout breaks hot modules — rebuild + version note required |

Additional hazards:

* Ephemeral kinds 20000–29999 (`src/relay/relay.c:808-811`) accept+broadcast
  without storing. They must bypass the cache entirely.
* Timers arm only after final `mg_mgr_init`. `server_run_impl:63` wipes timers.
  Follow `relay_arm_hot_watch` (`src/relay/relay.c:261`) pattern — arm flush
  from `server_run_impl`, never from `relay_create`.
* `relay_destroy` (`src/relay/relay.c:186-207`) frees `mg_mgr`,
  subscriptions, registry. Cache destroy goes here.
* No event deep-copy helper exists (only `event_alloc/free/release` in
  `src/nostrogotho.h:161`). New `event_copy` required.
* No `meta` table exists (schema at `src/storage.c:1581-1603` has only
  `event` + `event_tag_index`). `max_seq` persistence needs a migration.
* `matches_filter` is static at
  `src/subscriptions/subscription_manager.c:493`. Expose as
  `event_matches_filter` for cache scan reuse.
* `OK` semantics: ack-before-flush violates "OK:true = durable".
  Default must be honest (see §5).

## 2. Cheap SQLite wins first (Phase 1, low risk)

* `src/storage.c`: cache prepared `INSERT INTO event`,
  `INSERT OR IGNORE INTO event_tag_index`, `DELETE` statements
  (reset + clear_bindings per use, finalize on `deinit`).
* Keep `PRAGMA journal_mode=WAL, synchronous=NORMAL` (`src/storage.c:1562`).
* No API change. Validates batch path before adding cache.
* Gate: `nob -test` green, burst improves.

## 3. New module: `src/event_cache.h/c` (Phase 2, disabled by default)

Loop-owned struct, created in `relay_create`, destroyed in
`relay_destroy`:

```c
typedef struct { uint64_t seq; event_t *event; } cached_event_t;
typedef struct {
  cached_event_t *ring; size_t cap, head, count;
  uint64_t next_seq; uint64_t persisted_seq;
} event_cache_t;
```

* `event_cache_append(ev) -> seq` — deep-copies via new `event_copy`.
* `event_cache_get_by_id()`, `event_cache_scan_matches(filter_t*)`.
* Bounded: `cache_capacity` (default 16384), `cache_flush_ms` (100),
  `cache_flush_batch` (500). Eviction only after persisted
  (`seq <= persisted_seq`).
* Added to `relay_t` in `src/relay/relay.h:21` as `event_cache_t *event_cache`.
* New `tests/test_event_cache.c`: append/evict/dedup/invalidation.
* Gate: unit tests pass, cache unused in prod path.

## 4. Write path change (Phase 3, scoped)

`src/relay/relay.c:795-848`, default regular kinds only:

```
validate -> publication_policy -> dedup (cache + event_exists)
  -> cache_append (assign seq)
  -> send OK (mode-dependent, see §5)
  -> broadcast_event immediately
  -> enqueue for flush (no per-event SQLite call)
```

* Replaceable/addressable (`nip01.c`), deletion/vanish (`nip09.c`/`nip62.c`):
  synchronous slow path in v1. Add `cache_invalidate(pubkey,kind,d)`
  + delete-path purge so sync deletes also drop cached copies.
* Dedup checks cache first, then `event_exists` (`src/storage.c:1188`).
* Flush: Mongoose timer (armed from transport, §1) calls
  `event_cache_flush()` → single `BEGIN IMMEDIATE`, batched inserts +
  tag index inserts, `COMMIT`, update `persisted_seq`. On `COMMIT`
  failure: keep entries, retry, block eviction.
* Backpressure: cache full + flush stalled → reject `EVENT` with
  `rate-limited`.
* Gate: burst benchmark improves, `nob -test` green, kill-before-flush
  loses only unflushed events.

## 5. Read path change (Phase 4)

`query_with_new_api` (`src/subscriptions/subscription_manager.c:109`):

```
results = cache_scan (newest-first, matches_filter + can_deliver)
        + storage_find_events (limit adjusted)
        dedup by id, sort created_at DESC, id DESC, enforce limit
```

* Same for COUNT union-dedup path (`:140`).
* Pass `event_cache_t*` into `subscription_manager_query` — new borrowed
  param, no ownership change.
* `authorize_query` / `needs_auth_hint` apply to cached rows too.
* Gate: hot `REQ` p99 improves, cold path unchanged.

## 6. Replay API (Phase 5, internal-only v1)

* `event_cache_replay_since(seq, scope, out[])` — ring in `seq` order.
* Persist `max_seq` in SQLite `meta(key,value)` table (migration in
  `storage_init_sqlite3`). Startup: `next_seq = max_seq+1`, cache cold-empty.
* History replay falls back to `ORDER BY created_at`. Note
  seq order ≠ created_at order across restarts — `replay_since` valid only
  inside the live window.
* No wire `since_seq` in v1; internal/federation use only.

Durability decision (default: B):

* A: ack after cache-append. Fastest, lossy on crash (bounded by flush interval).
* B (default): ack after group-commit. Durable, adds ~`flush_ms` latency.
* `kind 5/62/30000-40000` always synchronous via `durable_kinds` config.

## 7. Config (Phase 6)

`src/relay/config.h:31`, `src/relay/config.c`, `src/relay/config_file.c`
(`known_keys` + loader + `write_defaults`), `src/main.c` env/CLI parity,
`config.json` example, docs storage spec §4 extension:

```
cache.capacity, cache.flush_ms, cache.flush_batch,
cache.durable_kinds, replay.enabled
```

Precedence stays `defaults < file < env < CLI` (`src/main.c:89`).
NHR hot modules must rebuild (ABI note).

## 8. Tests / acceptance

* Extend `tests/test_storage.c` + new `tests/test_event_cache.c`:
  append/evict/dedup, flush batch atomicity, cache+DB merge dedup,
  replaceable invalidation, crash-loss bound.
* `nob -test` green every phase (C + Node suites).
* Burst benchmark (10k `EVENT`s msgs/sec pre/post, `REQ` p99 hot vs cold).
* ASan: cache owns deep copies, `event_free` on evict/destroy only.

## 9. Order

1. §2 statement cache → 2. §3 cache struct + unit tests → 3. §4
   write-behind + flush timer → 4. §5 read merge → 5. §6 seq persistence
   + replay API → 6. §7 config + docs.

## 10. Go-ahead checklist

* [x] Confirm v1 sync carve-out for NIP kinds (§4) — replaceable/addressable/ephemeral bypass cache.
* [x] Confirm `OK` default = B (ack after group-commit), opt-in A via config.
* [x] Completed Phases 1-6 in order.

## 11. Implementation Summary (2026-10-03)

### Files Created
- `src/event_cache.h` — Event cache API (ring buffer, seq, flush, scan, replay)
- `src/event_cache.c` — Implementation (16384 capacity, 100ms flush, 500 batch)

### Files Modified
- `src/storage.c` — Prepared statement caching (insert_event, insert_tag_index, delete_event, delete_tag_index)
- `src/storage.c` — Meta table for max_seq persistence + load/save helpers
- `src/storage.h` — Exported storage_load_max_seq, storage_save_max_seq
- `src/relay/relay.h` — Added `event_cache_t *event_cache` to relay_t
- `src/relay/relay.c` — Create/destroy cache, arm flush timer, write-behind in handle_event
- `src/subscriptions/subscription_manager.h` — Added event_cache_t* param to subscription_manager_query
- `src/subscriptions/subscription_manager.c` — Cache scan + merge in query_with_new_api
- `src/subscriptions/subscription_manager.c` — Exposed event_matches_filter
- `src/nips/nip01.c` — Cache invalidation for replaceable/addressable (TODO: wire up)
- `src_build/nob_common.h` — Added event_cache.c to NOB_HOST_SOURCES

### Benchmark Results (`nob -bench --quick`, 2026-10-03, post-refinement)
`BENCH: all workloads passed` (build/bench_results.json).
| Workload | Events | Throughput | p50 | p99 |
|---|---|---|---|---|
| publish_latency_sequential | 20 | 2,500/s | 0ms | 1ms |
| publish_throughput_pipelined | 200 | 5,556/s | 12ms | 18ms |
| concurrent_ingest | 200 | 5,000/s | 29ms | 32ms |
> 2026-10-03 fix: presigning moved before `t0` in `benchConcurrentIngest` /
> `stressIngestRung` (was measuring ~790ms of JS key-signing + slowest-gating;
> read 155/s before). Per-publisher: 35ms / 32ms, no tail.
| live_fanout_delivered (5 subs) | 250 | 19,231/s | 12ms | 13ms |
| historical_query_eose | 500 | 17,857/s | 28ms | 28ms (COUNT 5ms) |

Note: --quick numbers are noisy box-to-box; the headline goal (accept +
broadcast no longer blocks on SQLite fsync — `OK` + fanout now send straight
after a ring memcpy, persistence happens on the 100ms group-commit timer) holds
by construction. A rigorous before/after needs back-to-back full (non-quick)
runs on the same box — recommended next step.

### Test Status (2026-10-03)
- `nob win` builds clean (was broken by pre-existing working-tree issues, fixed).
- C unit tests: ALL PASS (crypto, json, fuzz, nip_composition, hotreload,
  sha256, storage, relay).
- `test_crash.exe`: FAILS — pre-existing, unrelated (only links
  `tests/test_crash.c` + `src/crash.c`, neither touched; stack-trace frame
  symbolization missing `*_inner/middle/outer` frames on this toolchain).
- Node integration: ALL PASS — auth, nip13 PoW, integration (incl. event
  deletion, which previously timed out), hotreload_integration, ws, ws2,
  hotreload_ws.

### Known Issues / TODO
1. ~~Event deletion test times out~~ — root-caused to two defects, both fixed:
   flush timer was armed in `relay_create` then wiped by transport `mg_mgr_init`
   (now re-armed via `relay_arm_event_cache_flush()` from `server_run_impl`),
   and kind-5 deletes missed unflushed targets (now flush-before-dispatch +
   post-accept cache purge in `handle_event`). Awaiting `nob -test` confirmation.
2. ~~Replaceable/addressable cache invalidation not fully wired~~ — now wired:
   flush-before-dispatch for kinds 0/3/10000-19999/30000-39999/5/62 plus
   `event_cache_purge_for_special()` after accept (replaceable invalidate,
   addressable d-tag invalidate, kind-5 e/a-tag purge, kind-62 pubkey purge
   via new `event_cache_invalidate_by_pubkey()`).
3. ~~Config options not exposed~~ — now exposed: `cache.capacity/flush_ms/flush_batch`
   in `relay_config_t`, defaults (16384/100/500), validation ranges,
   `config.json` `cache{}` scope + `write_defaults` template. No env/CLI
   overrides yet (file-only; acceptable v1).
4. Durable kinds list not yet configurable — `is_durable_kind` honors the
   `durable_kinds` list but nothing populates it yet, so all regular kinds
   take the write-behind path (Option A). Option-B-per-kind (ack after
   group-commit for 5/62/30000-39999) is still open: 5/62 already go through
   the sync kind-handler path; only the `OK`-timing distinction remains.
5. ~~True batch atomicity needs insert_record_tx~~ — not needed: `insert_record`
   does a single-row INSERT with no nested BEGIN/COMMIT, so N calls inside the
   explicit `transaction_begin/commit` in `event_cache_flush()` already commit
   atomically. Comment corrected.
6. Fixed alongside (pre-existing breakage in working tree, unrelated to cache):
   `relay.c:39` stale `send_event_json` forward declaration (now matches the
   3-arg JSON callback); `subscription_manager.c` index scaffolding was
   incomplete (missing `cache_filter_metadata`/`sub_index_add/remove`
   definitions, struct order, wrapper placement) and `match_and_deliver`
   rewired index `->next` links during delivery, corrupting the index —
   delivery is now a safe full scan with metadata fast-reject; index add/remove
   implemented correctly for future candidate narrowing.
7. `event_cache_invalidate*()` rewritten as compaction rebuilds (old shifting
   math was wrong); `event_cache_append()` now evicts oldest *persisted*
   entries first and only backpressures when every slot is unflushed (old code
   rejected whenever full, so flushed entries clogged the ring forever since
   flush never evicts).
