# Nostrogotho Benchmark Results

Date: 2026-10-03. Build: write-behind event cache enabled (100ms group commit).
Box: Windows dev machine (shared). `--quick` numbers are smoke-level; `--stress`
is the limit run. Raw JSON: `build/bench_results.json`, `build/bench_stress.json`.

## Publish regime: 25 events/sec per connection

Every bench/stress publisher paces sends through `pacedSend()` at
`MAX_EVENTS_PER_SEC = 25` (game-tick updates). Throughput numbers below are
therefore *offered-load* numbers: per_sec ≈ connections × 25/s, and the p50/p99
columns carry the signal — near-zero means the relay answers instantly and the
pacer is the bottleneck. Pre-pacing unpaced peaks for reference: pipelined
5,556/s, concurrent 5,000/s, fanout up to 143k deliveries/s.

Paced `--quick` re-run (2026-10-03, all PASS):
| Workload | Events | Throughput | p50 | p99 |
|---|---|---|---|---|
| publish sequential (20) | 20 | 21.3/s | 47ms | 50ms |
| publish pipelined (200, 1 conn) | 200 | 25/s | 0ms | 0ms |
| concurrent ingest (2×100) | 200 | 49.9/s | 0ms | 1ms |
| live fanout (5 subs × 50) | 250 delivered | 124.4/s | 967ms | 1,962ms |
| historical query (500) | 500 | 100,000/s | 5ms | 5ms (COUNT 3ms) |

## EVENT service-time breakdown (2026-10-03)

Instrumentation: per-stage µs accumulators in `handle_event`
(`src/relay/relay.c`), reported to `build/event_timings.log` every 200
events. Quiet relay (no `--debug`). Bench no longer passes `--debug` by
default (`tests/relay.js`; restore with `BENCH_DEBUG=1`).

Average µs per accepted kind-1 EVENT (4 relay runs, cumulative avgs):

| Stage | µs | % | What it is |
|---|---|---|---|
| validate | ~90–110 | ~60% | `check_event_id` + sha256 + schnorr verify + bounds |
| dedup | ~52–76 | ~35% | `event_cache_get_by_id` linear scan + `get_event_by_id` SELECT |
| oksend | ~5–7 | ~3% | `protocol_serialize_ok` + WS send |
| policy | ~1–2 | ~1% | NIP publication checks |
| store | ~0.6–0.9 | <1% | `event_cache_append` memcpy — the cache works |
| dispatch | ~0.5 | <1% | kind-handler lookup (no handler) |
| broadcast | ~0.3–0.5 | <1% | no subscribers in ingest runs |

Total ≈ 175µs/event → ~5.7k/s single-connection ceiling, matching the
measured unpaced pipelined 5.5k/s. Model closes.

Ranked optimization targets:
1. Dedup hash index (replace `event_cache_get_by_id` linear scan; bound hot
   window on flush) — dedup grows O(cache size), extrapolates to ms at
   16k entries. Expected: dedup → ~5–10µs, ceiling → ~8.7k/s (+50%).
2. Schnorr verify is the remaining floor (~100µs of the ~115µs left) —
   past that needs a verify thread pool (breaks loop-local v1).
3. Per-event mallocs in parse/serialize paths (small, do last).

## Limit run: tick regime at scale (2026-10-03)

`node tests/test_bench.js --stress --max-publishers 128 --max-subs 1600
--soak-seconds 60 --soak-pubs 16 --soak-subs 100`. Zero breaking points,
relay alive afterwards. New flags: `--soak-pubs`, `--soak-subs`; ladders
extended to 256 pubs / 3200 subs.

### Ingest ladder (100 events/pub @ 25/s per conn, fresh relay per rung)

| Publishers | Events | Wall | Aggregate | Verdict |
|---|---|---|---|---|
| 4 | 400 | 4.0s | 99.8/s (= 4×25) | pacer-limited |
| 8 | 800 | 4.0s | 199.6/s | pacer-limited |
| 16 | 1,600 | 4.0s | 398.9/s | pacer-limited |
| 32 | 3,200 | 4.0s | 796.6/s | pacer-limited |
| 64 | 6,400 | 4.0s | 1,594/s | pacer-limited |
| 128 | 12,800 | 5.0s | 2,563/s | ~1s over pace, all acked |

### Fanout ladder (50 events @ 25/s, fresh relay per rung)

| Subscribers | Deliveries | Throughput | Wall |
|---|---|---|---|
| 50 | 2,500 | 1,245/s | 2.0s |
| 100 | 5,000 | 2,499/s | 2.0s |
| 200 | 10,000 | 4,983/s | 2.0s |
| 400 | 20,000 | 9,950/s | 2.0s |
| 800 | 40,000 | 19,891/s | 2.0s |
| 1,600 | 80,000 | 38,685/s | 2.1s |

### Soak: 60s, 16 publishers + 100 subscribers @ tick rate

| Sent | Acked | Publish rate | Delivered | Delivery rate | Errors |
|---|---|---|---|---|---|
| 8,875 | 8,875 | 145/s | 812,600 | 13,304/s | 0 |

First real pressure point: publishers sustained ~9/s each instead of the
offered 25/s — OK round-trips stretched under 13k/s fanout load. Zero errors,
zero rejections; the relay degrades by slowing ACKs, not by dropping load.
