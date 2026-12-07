# Real-Time Database + App Runtime — Multi-Threading Transformation Plan

**Status: Design phase. Date: 2026-10-03. Rev 3 (first-principles rewrite).**
**Decisions locked: no WASM; single SQLite file; everything-is-an-event.**

---

## 0. First Principles (constraints everything else obeys)

1. **Mutation is one signed event.** No multi-row client writes exist. Atomicity unit = 1 event + its tag-index rows + its internal projection rows in one `BEGIN IMMEDIATE…COMMIT`. There is no need for general multi-statement transactions.
2. **SQLite has one writer.** All designs with N writer DBs fail on merge/query-federation/backup complexity. One file, one writer thread/conn, N reader conns (WAL allows concurrent readers). Throughput comes from batching (events per fsync), not fsyncs per second.
3. **Physics caps fsync.** NVMe fsync ≈ 0.5–1ms. 1,000 fsync/s = 100% I/O wait. Target is **100–200 fsync/s × 100–500 events = 10K–100K events/s headroom** at 10ms/5ms intervals. The old "1,000+/s" line was wrong and is removed.
4. **Validation is CPU-bound, fanout is serialize-bound.** secp256k1 verify (~500µs today, parallelizable across cores, no magic batch-crypto claim) and per-sub JSON serialize dominate. Parallelize both; never share mutable match state on the hot path.
5. **Nostr owns the wire.** Per-connection ordering (`OK` per `EVENT`, `EOSE` after history), NIP-01/33 replacement and NIP-09 deletion semantics are non-negotiable. "OK batching" means flushing N `OK` messages back-to-back in one write, never one merged frame. Client-cache convergence uses replacement events + kind-5 deletes, never a new opcode.

---

## 1. Bottlenecks + Must-Fix Thread Hazards

| Component | Current | Root Cause |
|-----------|---------|------------|
| Event loop | 1 thread `mg_mgr_poll`, 100% of 1 core | I/O + compute serialized |
| Validation | ~500µs/event, ~2,000/s theoretical ceiling | Schnorr + SHA256 + policy, single-threaded |
| SQLite writes | 10 fsync/s (100ms group commit) | Single writer, small batches |
| Fanout | O(subs) linear scan + per-sub serialize | No sub sharding, serialize per delivery |
| Match | O(subs × filters) full scan | No filter index |

Not thread-safe today: `src/storage.c:db_conn` (global), `src/event_cache.c` ring + dedup index, `src/subscriptions/` lists, `src/nips/nip_capability.c` registry, `src/relay/connection_session.c` map. Rule: registry/config read-only after load (swap via `relay_hot_swap_capabilities()`); everything else thread-local or single-owner + SPSC rings.

---

## 2. Architecture (single DB, pipeline parallelism)

```
Acceptor (1 thread, owns listen socket; round-robin handoff, NO SO_REUSEPORT v1 — Windows portability)
  └─> Workers ×N (each: own mg_mgr + conns + read-only SQLite conn + local sub-set + validate)
        ├─> Writer (1 thread, SOLE write SQLite conn; owns seq + group commit 5–10ms / ≤500)
        └─> Event broadcast: worker publishes committed event POINTER to all workers' rings (cheap), each matches own subs in parallel
Background: expiry/reactor tick, checkpoint, metrics. (Replication: read-replicas via WAL copy later; NIP-77 Negentropy separate.)
```

Why this and not the old draft:

- **Old draft contradicted itself** (per-thread DB files vs shared DB; pubkey-sharded subs vs kind/tag queries). This rev picks one: single file.
- **Subs shard by connection/sub-id, not pubkey.** Most filters select on kind/tag/time, not author — pubkey sharding would force every event to fan out to every shard anyway while adding routing complexity. Shard by connection gives disjoint match sets with zero cross-talk; the event pointer broadcast to N workers is O(N_workers), not O(N_subs).
- **Writer owns `next_seq/persisted_seq/meta(max_seq)`.** Workers never assign seq; they queue validated events, writer appends in commit order. `replay_since(seq)` becomes the resume cursor (subscription-handle equivalent).

---

## 3. Phase 1 — Threads + Connections (Week 1–2)

`src/runtime/thread_pool.h/c`: `worker_t { mg_mgr, worker_id, read_db, local_subs, inbox(SPSC), running }`, `pool { workers[N], acceptor, writer, shutdown }`. Acceptor hands accepted socket FD to worker's `mg_mgr` (Mongoose `mg_wrap_fd` / socket-transfer per platform; fallback: proxy-read in acceptor, forward bytes — measure first). Workers run parse→policy-check→validate→queue-to-writer→match/fanout for committed events→history reads on own `read_db`.

## 4. Phase 2 — Subscription Sharding + Filter Index (Week 2–3)

- Shard key = `hash(conn_id, sub_id) % N`. Each worker owns its subs exclusively; mutations under per-worker mutex (cold path), matching lock-free (hot path).
- `sub_id` stays an opaque client-chosen routing nonce per NIP-01 (scoped to `(conn_id, sub_id)`); it is never the pubkey. Identity comes only from event signatures and NIP-42 sessions; `authors` filter values remain the indexable pubkey signal, not the sub-id.
- On commit, writer publishes to all workers; each runs `event_matches_filter` over own subset, serializes once per matched sub. Add minimal filter index first: `kind → sub-list`, then `(kind, author)`, then tag-name routing for `e/p/a/d`. Full-sub scan remains fallback.
- `REQ` history: requesting worker queries shared DB via own `read_db` + `event_cache_scan_matches`, merges, sends `EVENT…EOSE`. No cross-shard merge needed because history is global, live-match is partitioned by subscriber.

## 5. Phase 3 — Write Path (Week 3–4)

- Validation pool = workers themselves (no separate crypto threads v1). Target scales as cores × ~2,000/s, not via unproven batch-Schnorr.
- Writer group commit: `FLUSH_INTERVAL_MS 10` (100 fsync/s nominal, 5ms optional), `FLUSH_BATCH_MAX 500`. One `BEGIN IMMEDIATE + up to 500×(event + tag rows + proj rows) + COMMIT` = 1 fsync. Durable-kinds bypass stays (synchronous write path).
- `OK` flush: per-worker 1ms/256-deep queue emitting individual `["OK",id,…]` frames back-to-back. Protocol-correct, syscall-amortized.

## 6. Phase 4 — Storage (single file, Week 4–5)

One SQLite file (`PRAGMA journal_mode=WAL, synchronous=NORMAL, busy_timeout=5000, wal_autocheckpoint=1000`). Writer = only `INSERT/DELETE`. Readers = per-worker conns running `storage_find_events/count_events` (existing `build_where_clause` path). Replaceable/addressable keep current `delete_older_*` semantics inside the same tx (unique-constraint-as-replacement-rule). Bloom + prepared statements + fixed indexes (`id/pubkey/time/kind/tag_lookup`) unchanged v1; per-kind declared tag indexing follows in Phase 5.

---

## 7. Phase 5 — Native App Runtime, Event-Native Parity (Week 6–8)

> No WASM (dropped 2026-10-03). Logic stays native C capabilities + existing `nhr_*` hot-reload. The table below is the whole "SpaceTimeDB without tables" argument: log as source of truth, everything else a deterministic fold (CQRS).

| SpaceTimeDB | Event-native equivalent |
|---|---|
| Typed table + PK/unique | Kind-stream + replacement key. Append-only (1,7…) = by `id`; replaceable (0,3,10000–19999) = `LATEST BY (pubkey,kind)`; addressable (30000–39999) = `LATEST BY (pubkey,kind,d)`. New app state = new kind-range + `kind_manifest_t{replacement_key, indexed_tags[], ttl_s, persist, public}` — manifest, never DDL. |
| Index / FK | Tags. `e/p/a` (+`d`) already FKs in `event_tag_index`. Work item: replace hardcoded `e/p/a` extraction (`event_cache.c`, `nip01.c`) with manifest-declared tag names. |
| System tables | `meta` + NIP-11 + capability registry. Schema IS the NIP set; expose it. |
| Reducer tx | Single-event tx (§0.1): sig/id → policy AND → kind-handler → tag + `proj_*` rows, one COMMIT. `proj_*` tables internal, rebuildable by fold, never client-writable. |
| Procedure / cron | Reactor outside tx fed by `replay_since(seq)`: Blossom/NIP-96, webhooks, NIP-77, expiry/vanish tick (bounded `DELETE WHERE expiration < now`). |
| View | Stored REQ + fold: `LATEST`, `THREAD` (follow `e`), `COUNT` (NIP-45, reference impl), profile+contacts (kind 0+3 read-time join). |
| Cache deltas | Nostr-native: replacement arrives as new `EVENT`, deletion as kind-5. Fix = **supersede fanout**: when writer commits a replacement/delete, publish superseding event to every sub holding the old id (storage+cache already invalidate via `event_cache_invalidate[_by_id]`; fanout is the missing half). |
| Ephemeral | Per-kind `persist` flag: AUTH challenges, rate buckets broadcast-then-drop from ring, never flushed. |
| Sequence | `next_seq/persisted_seq/meta(max_seq)` = auto-inc + resume cursor. |
| AuthN/Z | Sig IS credential (`sender = pubkey`); session challenge only gates reads (DM/giftwrap vetoes = RLS). No OIDC. |

Non-goals: client SQL, client-created tables, multi-DB host, metering, codegen SDKs (ship a thin JS cache wrapper: subscribe → replace-on-newer / drop-on-kind-5).

---

## 8. Phase 6 — Scale-Out (deferred, Week 8+)

Single process first. When needed: N read-replica processes (WAL ship, serve `REQ`/`COUNT`), one primary writer; LB routes `EVENT` to primary. No sharded-writer federation in this plan — it breaks single-log ordering.

---

## 9. Config / Targets / Migration / Risks / Deliverables / Success

```json
{
  "runtime": { "worker_threads": 0, "validation_batch_size": 256, "ok_flush_ms": 1 },
  "storage": { "main_db_path": "nostrogotho_main.sqlite", "flush_interval_ms": 10, "flush_batch_max": 500 },
  "subscriptions": { "filter_index": ["kind", "kind_author", "tag"] },
  "app_runtime": { "nip_modules": ["nip01","nip13","nip42","nip09","nip26"], "kind_manifests_enabled": false, "reactors_enabled": false },
  "replication": { "enabled": false }
}
```

| Metric | Now | Ph1–2 | Ph3–4 | Ph5+ |
|---|---|---|---|---|
| Ingest | 160/s | 600/s | 2,000–10K/s | 5K+/s sustained |
| fsync | 10/s | 50/s | 100–200/s | 100–200/s |
| Fanout @800 subs | 52K/s | 80K/s | 150K/s | 250K/s |
| p99 ingest / fanout | 3300/756ms | 200/50ms | 50/20ms | 20/10ms |

Migration: `experimental_multithread=false` default → canary on :7448 with mirrored traffic → 10/50/100% → remove single-thread path. Risks: writer-backpressure (bounded queue + `BACKPRESSURE` OK message, never silent drop); WAL growth (autocheckpoint + size alert); slow-sub head-of-line (per-conn queue cap + drop-oldest-live-events with `NOTICE down`); module fault (ABI-versioned hot-reload, unload without dropping sockets).

Deliverables: `src/runtime/thread_pool.h/c`, `src/runtime/writer.h/c` (group commit + seq), `src/subscriptions/subscription_shard.h/c` (by-conn sharding + kind/author/tag index), `src/validation/validation_batch.h/c`, `src/app/nip_pipeline.h/c` (tx-wrapped native pipeline), `src/app/kind_manifest.h/c`, `src/app/views.h/c` (+ supersede fanout), `src/app/reactor.h/c` (seq feed + tick GC). Success: bench 500 pubs/2000 subs passes, ingest >2K/s, fsync 100+/s, p99 <50/20ms, zero loss on kill -9 (WAL + ring replay), `nob -test` green.

---

## Appendix: Parity Score (utility, not language)

~2 have-ish (persistence shape, pub/sub shape), ~10 partial converging event-natively (tx, views, indexes, auth, hosting, perf), 3 structural non-goals by design (client SQL/DDL, multi-DB host, codegen SDKs). Moat SpaceTimeDB cannot copy: Nostr wire compat, per-write Schnorr self-auth, PoW, replaceable/addressable + delete/vanish, tag-query shape, `COUNT`/EOSE. **Log as truth, tables as folds; 10ms/500-event commits.**
