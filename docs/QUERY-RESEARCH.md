# Query research: why startup EOSE was slower than strfry, and what fixed it

Scope: the stored-event part of a REQ (parse → plan → read → render → write)
under the realistic workload (`/workspace/bench/realwl/w1`: 96k stored events,
2000 connections opening with ~7000 REQs in one storm). Measured with
`tools/bench/reqshape.py` (per-shape service time, one REQ at a time),
relay CPU per shape (`/proc/<pid>/stat` around a shape replay), `perf record
--call-graph dwarf` on the relay, EXPLAIN QUERY PLAN, and `tools/loop.sh`
(interleaved realbench, 3 reps).

## 1. Where the time went (before, 3775631)

Startup filter shapes (scenario.txt) and relay CPU per REQ:

| shape | REQs | events/REQ | relay CPU/REQ | share of storm CPU |
|---|---|---|---|---|
| authors (101-500) × 5 kinds, limit 500 | 500 | 337 | 6.9 ms | ~60% |
| authors (101-500) × 1 kind, no limit (500 cap) | 499 | 1.3 | 2.2 ms | ~19% |
| authors (11-100) × 5 kinds, limit | 203 | 95 | 1.4 ms | ~5% |
| #p + kinds (+limit), memidx | 3806 | 0-6 | ≤0.13 ms | ~6% |
| authors[1] × 4 kinds, kinds+limit, #t | ~1000 | 0-100 | 0.08-1.3 ms | rest |

(An earlier run showed a flat 44 ms per REQ: Nagle + delayed ACK in the Python
client, which sent CLOSE and the next REQ as two small writes. The relay sets
TCP_NODELAY on accepted sockets, uSockets `bsd.c:288` / `loop.c:217`; the
tool now sets it too.)

perf on the big home-feed shape (worker thread = 96% of relay CPU):

| stage | share |
|---|---|
| SQL compile (`sqlite3RunParser`, `whereLoop*`, `yy_reduce`, `resolveExprStep`, `sqlite3Reprepare`) | ~35% |
| B-tree reads (`sqlite3BtreeIndexMoveto`, `btreeInitPage`, record compare) | ~27% |
| render (`json_builder_quoted`, `jl_value_len` in the NIP-40 check) | ~10% + 6% |
| libc (memcpy, malloc, mutex) | ~10% |
| socket write (`writev`) | ~5% |

Two compile sources: (1) the per-REQ statement with a 500-parameter
`pubkey IN (...)` and `kind IN (...)` list, prepared and planned every time;
(2) the top-k threshold probes: one statement per REQ, rebound per (author,
kind), and SQLite 3.54 marks `LIMIT ?` as reprepare-on-bind
(`sqlite3ExprIsInteger` → `sqlite3VdbeReprepareOnBind`, sqlite3.c:115872), so
every probe re-ran the parser and planner (`sqlite3_step` →
`sqlite3Reprepare` in the dwarf call graph). Reader connections are NOMUTEX;
the mutex time was the allocator under the compiler.

Not the problem: the plan itself (EXPLAIN: `SEARCH event USING COVERING INDEX
pubkindtimeidx (pubkey=? AND kind=? AND created_at>? AND created_at<?)`, no
temp b-tree), the #p tag shapes (memidx, ≤0.13 ms), worker count (4 workers on
4 cores, the same as strfry's 3 reqWorkers + ingesters).

## 2. What the other relays do

**strfry** (LMDB, golpe):
- Index choice, `src/DBQuery.h` (DBScan constructor): ids → tags (smallest
  set) → pubkeyKind when authors × kinds < 1000 → pubkey → kind → created_at.
  Index keys end in created_at (`golpe.yaml` indexPrelude:
  `pubkeyKind = makeKey_StringUint64Uint64(pubkey, kind, created_at)`).
- One ScanCursor per key (per author × kind). Initial depth
  clamp(limit / cursors, 5, 50), refill 10×. Candidates are merged newest
  first (levId breaks ties). The limit is pushed into the merge, and the scan
  is index-only when the index answers the filter.
- Nothing is compiled per query. The cursors are LMDB range reads. Events go
  out as the stored JSON payload (`RelayReqWorker.cpp` onEvent:
  `decodeEventPayload` → `sendEvent`). Nothing is re-serialized.
- `QueryScheduler.h`: each reqWorker keeps a deque of running queries. A new
  query is pushed to the front and gets a slice of
  `queryTimesliceBudgetMicroseconds` (10 ms). An unfinished query goes to the
  back. Small queries are never stuck behind a big one. Events already sent
  for one filter are deduplicated across the REQ's other filters
  (`sentEventsFull`).

**khatru / eventstore**:
- `sqlite3/query.go` builds one SQL statement per filter (`pubkey IN (?...)`,
  `kind IN (?...)`, `tags LIKE`, `ORDER BY created_at DESC, id LIMIT ?`) and
  prepares it every time. `init.go` has the same indexes we started from
  (`pubkeyprefix`, `kindtimeidx`, `timeidx`).
- `lmdb/query_planner.go` uses one prefix query per (author, kind) on
  `indexPubkeyKind`, or per author on `indexPubkey` when there are no kinds.
  `lmdb/query.go` merges them in batches (`BatchSizePerNumberOfQueries`),
  keeps a running "oldest" cut-off, and finishes with `MergeSortMultiple`
  to the limit. `GetTheoreticalLimit` caps the limit for replaceable kinds
  (one event per author × kind).

**nostr-rs-relay**:
- `src/repo/sqlite.rs` `query_from_filter` builds dynamic SQL per filter
  (`author=?` OR list, `kind IN (...)`, tag subquery
  `e.id IN (SELECT event_id FROM tag WHERE name=? AND value IN (...))`,
  `ORDER BY created_at DESC LIMIT n`) and uses `tx.prepare` with no cache.
- It returns the stored full JSON (`SELECT e.content`).
- `sqlite_migration.rs` adds many composite indexes, including
  `author_kind_index` and `tag_covering_index(name,kind,value,created_at,event_id)`,
  and sets `mmap_size = 0` and `cache_size = 20000`.

**rnostr**:
- `db/src/db.rs` keeps LMDB trees keyed (pubkey, kind, time) and others.
- A filter becomes a `Group` of `Scanner`s, one per key, merged by time,
  with the limit applied in the merge (`Iter::limit`).

**SQLite practice**:
- Prepare once and reuse (`SQLITE_PREPARE_PERSISTENT`, `sqlite3_reset`).
- Keep plans stable under rebinding (`SQLITE_DBCONFIG_ENABLE_QPSG`).
- Use covering indexes whose key order equals the ORDER BY, so there is no
  temp b-tree.
- A k-way merge of per-key ranges beats `col IN (big list) ORDER BY x LIMIT`.
  For the IN form SQLite either sorts every matching row or runs one seek
  per IN value inside a single statement, and planning a 500-term IN costs
  more than running it.
- Reuse the read transaction per REQ (we already do: `ngdb_read_begin`).
- mmap vs pcache: mmap pages are re-initialized (`btreeInitPage`) on every
  descent. Measured `mmap_size=0`: −6% CPU on the home-feed shape, inside
  noise, not changed.

## 3. What applies to us, and what was done

| # | Change (commit) | Evidence | Effect |
|---|---|---|---|
| 1 | **QPSG** on every connection (e959462) | perf: `sqlite3Reprepare` under `sqlite3_step` | home feed 6.9 → 4.5 ms CPU/REQ alone |
| 2 | **authors × kinds merge** (7c441a2): strfry/eventstore/rnostr's per-key merge on SQLite. Cached covering probe `PS_Q_PROBE` per unique (author, kind); keep rows ≥ the running heap minimum; T = (limit+1)-th newest; re-read ties at T past a probe's LIMIT; sort by (created_at DESC, id ASC), reading ids only for ties; fetch rows by seq (`PS_Q_ROW`). No SQL compiled per REQ. | perf, EXPLAIN, test_query_merge (45 checks; the duplicate-author checks fail on the old binary) | with 1: home feed 6.9 → 3.2 ms; 1-kind 500 authors 2.2 → 0.8 ms; realbench EOSE p50 788 → 273 ms, p99 1711 → 638 ms, browse p50 0.73 → 0.45 ms |
| 3 | **Render** (d98ecdc): literal key segments, content escaped by length with an 8-byte plain-prefix scan, integer formatting without snprintf | perf: render 24% → 15% of the shape | home feed ~1.44 → ~1.28 s CPU per 500 REQs (−11%) |
| 4 | **NIP-40 skip** (981fabc): no backslash and no `"expiration"` → no tag walk; the insert and the SQL backfill now index an escaped name | perf: `event_expiration` 5.7% → gone | inside noise on CPU; fixes a missed sweep |

Bug found by the wrong-result tests: repeated authors or kinds in one filter
were probed and counted twice. This raised the top-k threshold, so a filter
with an author listed twice returned about half its rows (limit 50 → 26).
Both the merge path and the remaining no-kinds top-k path now deduplicate.

Not taken, and why:
- **Store the serialized event JSON** (strfry, nostr-rs-relay): this would
  remove the rest of the render cost (~15%). It doubles the event row (tags
  and content are stored already) and the WAL bytes per write, and t55u
  measured bytes/WAL per b-tree as the publish limit. Not worth it for 15% of
  one shape.
- **QueryScheduler-style time slicing**: the reason for it is head-of-line
  blocking behind big queries. After 1+2 the biggest REQ costs ~3 ms CPU, and
  EOSE p50 is already below strfry's. Revisit if a heavier shape appears.
- **pubkey-only cursor when authors × kinds ≥ 1000** (strfry): we have no
  (pubkey, created_at) index, and adding one costs a b-tree on every write.
  The probes on (pubkey, kind, created_at) are index-only and cost ~1 µs each.
- **mmap off**: −6% on one shape, inside noise. Larger per-reader pcache
  memory. Not taken.
- **Cross-filter dedupe in one REQ** (strfry `sentEventsFull`): a separate
  behavior change, with no startup shape that has overlapping filters.
