# PERF-REFACTOR — first-principles pass on publish and per-connection memory

Branch Chord-DSHT, starting point b82c09c (2026-11-28). Method: requirements
audit → delete → simplify (profile first) → faster bench loop → automate.
Targets from xbench2: publish ≈ strfry (~24k ev/s, low variance, FULL sync);
idle memory per connection ≈ strfry (~296 B; we were ~610 B).

## 1. Requirements audit

### Publish path (irreducible work)
NIP-01 parse + schnorr verify (batched on the worker shards) → one SQLite
writer thread batches events → commit with `synchronous=FULL` → only then
`OK` + fan-out to matching subscriptions. Every stage was traced with
`perf record -g --call-graph dwarf` (bench/chordC/prof_pub.sh):

| where | share of samples (b82c09c, 64 conns × 16 in flight) |
|---|---|
| writer thread total | ~39 % |
| WAL page copy (`copy_page_from_iter_atomic`, pwrite in the x_sync VFS shim) | 11.3 % |
| index B-tree inserts (random keys: id index, pubkey/kind/time index) | dominant part of commit |
| schnorr verify (workers, parallel) | off the critical path |

Per event the writer spends ≈ 9 µs in dispatch + 13–17 µs in commit; batches
are ~500 events (bounded by the client's 64×16 in-flight window). `fdatasync`
latency measured at 0.3–1.5 ms (bench probes /tmp/fsl*.py) — not the
bottleneck; the variance in xbench2 came from box contention, not fsync.

**Finding:** on a quiet box with interleaved runs (bench/xrelay/xpub.sh,
relay pinned to CPUs 0-3, load generator to 4-7, fresh store per run) the
publish path was *already* ~1.8× strfry: ng b82c09c 40.3k / 39.2k / 42.1k
ev/s (p50 23 ms) vs strfry 21.3k / 23.8k / 22.8k (p50 45 ms), spread ±4 %.
The xbench2 "10–15k" readings were taken while other jobs loaded the box.
So the publish work in this pass is "do not regress"; the real gap was memory.

### Per-connection state (b82c09c, 10 000 idle WebSockets)
Measured 606–615 B/conn (strfry 295–299). glibc chunk = request + 8 rounded
up to 16. Live allocations per connection (LD_PRELOAD histogram,
bench/chordC/mhist.c) and why each field existed:

| object | request → chunk | fields and verdict |
|---|---|---|
| uSockets socket + `sockx_t` ext + user ptr | 48+200+8 → 272 | four doubly linked loop lists (dirty / all / backlog / paused) = 64 B of pointers; 64-bit sizes for buffers capped far below 4 GiB; `dirty`/`paused` flags duplicating list membership |
| `ng_conn_t` (embeds `relay_conn_t` 176 B) | ~248 → 256 | `id` (only used for shard choice and one log line), `backend` (unused), `peer[64]` text (re-derivable from 16 address bytes), `core` pointer to a separate core state, 8 plugin slots (2 plugins), separate `free_task`/`fail_task`, `loop` pointer, `size_t out_buffered` |
| `core_conn_t` (relay core) | 40 → 48 | sub list head + count (count never read) + IP key — belongs in the connection itself |
| **total** | **≈ 610 B** | |

Irreducible per connection: the socket itself, the parse state for a partial
frame, an output backlog *pointer* (buffers only when used), the
subscription list head, the client IP (rate limits / bans), a refcount, the
owning shard / loop, two plugin slots.

## 2. Deletions

* `relay_conn_t`: removed `id`, `backend`, `peer[64]`, `core`, `nsubs`;
  slots 8 → 2 (nip42, nip77); `shard` int → uint16; peer text replaced by
  `ip[16]` + `ip_len` (formatted on demand by `relay_conn_peer()` into a
  thread-local buffer; non-socket connections report the backend name).
  176 → 64 B.
* `core_conn_t` and its separate allocation deleted; subscriptions head,
  `core_open` flag and IP live in `relay_conn_t`.
* `ng_conn_t`: `free_task`+`fail_task` merged into one task (the fail path
  holds a ref, so it always runs before destroy reuses it); `loop` pointer
  → `base.lidx` (uint8, server lookup); `out_buffered` size_t → int (bounded
  by max_backpressure < 2 GiB). ~248 → 104 B (chunk 112).
* `sockx_t`: the "all open WebSockets" list (only user was a benchmark tool,
  which now keeps its own array) deleted; remaining three lists became
  loop-owned arrays with a 4-byte position per socket (O(1) add / swap-delete);
  `dirty` / `paused` bytes replaced by the positions; buffer sizes 32-bit
  (max_payload and max_backpressure clamped to 1 GiB at server creation);
  one `opened` byte replaces "is it in the all-list" for on_close.
  200 → 112 B (socket chunk 272 → 176).
* `ngws_loop_foreach()` public API removed.
* `ratelimit`: `rl_parse_peer()` / `rl_ip_banned()` work on the stored bytes;
  the string-based `rl_peer_key()` / `rl_peer_banned()` are gone.

Net source change b82c09c..fbdd6f2 in src/: 201 lines deleted, 217 added
(the array-set and idle-trim code replace four linked lists). Per
connection: 24 fields and one allocation removed (id, backend, peer[64],
core, 6 plugin slots, sub count, key length, loop pointer, one task, 8 list
pointers, dirty/paused flags), 7 small ones added (ip_len, core_open, lidx,
opened, 3 set positions); 610 → ~300 B.

## 3. Simplify / optimise survivors

* Idle trim: one second after a loop last queued output, its iteration
  scratch (frame arena 256 KiB, iovec node array, dirty array, defer list —
  ~370 KiB per loop after a connect burst) is freed and `malloc_trim(0)`
  returns the pages. Costs one coarse-clock read per iteration; trimming
  happens at most once per idle transition per loop.
* Dirty-set insertion happens before an iovec node is queued; on allocation
  failure the send fails (the caller still has to fill the bytes, so an
  immediate flush would be wrong). Other paths that append already-written
  bytes fall back to an immediate flush.

## 4. Faster loop

* `bench/xrelay/xpub.sh reps bin…` — interleaved quiet-box A/B against
  strfry: `MODE=pub|hold|both`, pinned CPUs, fresh store each run, prints
  ev/s, p50/p99, connect-phase B/conn, idle B/conn (after the hold), RSS.
  One rep of pub+hold for three binaries takes ~1.5 min.
* `tools/ngload` prints `idle_bytes_per_conn` (RSS after the run minus RSS
  before connecting) next to the connect-phase `bytes_per_conn`.
* `bench/chordC/mhist.c` — LD_PRELOAD live-allocation histogram by chunk
  size (SIGUSR2 dumps), how the table in §1 was produced.

  `malloc_trim` is glibc-only (`#ifdef __GLIBC__`); elsewhere the scratch is
  still freed but the allocator decides when pages go back. The Windows
  target (src_build/nob_win.c) builds only BearSSL and is unaffected.

## 5. Results

All runs on the same box, interleaved (A, B, strfry, A, B, strfry …), relay
on CPUs 0-3, load generator on 4-7, fresh store per run, nothing else
running. "b82" = b82c09c, "new" = this pass (fbdd6f2).

### Idle memory per connection (10 000 idle WebSockets, 4 reps)

| | connect-phase B/conn | idle B/conn (after the hold) | RSS end |
|---|---|---|---|
| b82 | 605–610 | 605–610 | 12.7 MB |
| new | 319–329 | **295–300** | 9.7–9.8 MB |
| strfry | 295–297 | 295–297 | 17.7 MB |

Connect-phase memory is the RSS right after the last handshake; it still
contains the per-loop handshake-burst scratch that the idle trim releases a
second later.

### Publish (64 conns × 16 in flight, FULL sync, 5 reps)

| | ev/s median | range | p50 latency | p99 |
|---|---|---|---|---|
| b82 | 41.0k | 37.9–42.6k | 22–26 ms | 40–82 ms |
| new | 41.8k | 39.6–44.9k | 21–24 ms | 37–62 ms |
| strfry | 22.4k | 21.8–23.3k | 45–48 ms | 66–107 ms |

### Other metrics (bench/xrelay/xfan.sh, 3 reps)

| | fan1k deliveries/s | fan1k p50 | trickle p50 / p99 | churn conn/s | store B/ev |
|---|---|---|---|---|---|
| b82 | 1.992M | 3.0–3.2 ms | 3.4–3.5 / 4.8–21 ms | 155–164k | 340 |
| new | 1.992–1.995M | 2.8–3.5 ms | 3.2–3.6 / 6.2–8.3 ms | 155–164k | 340 |
| strfry | aborted (crashed every rep) | — | 105 / 110 ms | 40–41k | 1165–1182 |

"trickle" publishes 0.7 events/s to 1 000 subscribers, so every gap is
longer than the 1 s idle-trim threshold: each event regrows the scratch the
trim just released, and latency is unchanged.

Conformance (relay-tester): 39/39 required with the default lazy NIP-42
(4 AUTH tests skipped), 43/43 with `nip42 = 2`. Test suite 44/44, C unit
tests 15/15, strict build 0 warnings.

Full gate N on fbdd6f2: gcc suite + strict clean, clang strict 0
warnings, cppcheck clean, TSan suite 44/44 with 0 reports, ASan/UBSan 0
reports but one test failure: test_consistency left 2 expired notes after
its 75 s window. Cause (pre-existing, timing-dependent): the NIP-40 purge
deleted rows while its own SELECT on the same connection was still walking
the table, which SQLite may answer by skipping rows. Fixed in 1b94566
(collect the ids, then delete); not yet re-run under the full gate.

Gate O (21480d7) found a real bug in the idle trim: under ASan the relay
crashed in glibc `malloc_trim` (sanitizers replace malloc, glibc's arenas
stay uninitialised). Fixed in 6777bf3 (no trim in sanitizer builds) and
5341fcb (runtime check: trim only when the bound `malloc` is glibc's
`__libc_malloc`, so a preloaded jemalloc / mimalloc turns it off; verified
with libjemalloc.so.2 → 0 trims, glibc → ~0.05 ms per trim). Gate P on
6777bf3: every stage clean (gcc + clang strict 0 warnings, cppcheck, suite,
ASan/UBSan suite + C tests with 0 reports, TSan suite with 0 reports).

## 5b. Second pass (t51u, 80ee676 / 2c3e1e9 / 6b5105a)

### Memory: 295 → 200 B/conn
Per idle connection now: uSockets socket 32 B + `sockx_t` 48 B + 8 B user
pointer (one 96 B chunk) and `ng_conn_t` 88 B (96 B chunk).

* Plugin slots (NIP-42 / NIP-77 state) allocated on first use; the
  `failed` flag moved into `relay_conn` padding (`ng_conn_t` 104 → 88).
* Vendored uSockets: dropped `alignas(LIBUS_EXT_ALIGNMENT)` on the poll
  state and the socket's poll member (`us_socket_t` 48 → 32). The ext is
  still 16-aligned (a 32 B header on a 16-aligned chunk).
* `sockx_t` 112 → 48: the socket and loop pointers are derived (`S(x)` =
  socket just before the ext; the loop sits in the context ext); the
  read/message/output/skip buffers and their sizes moved into a lazily
  owned `nx_io_t` (idle sockets point at a shared empty one and give
  theirs back once drained).

### Publish writer
Measured per event with `NG_WRITER_STATS=1` (bench/chordC/wstat.sh,
interleaved, lower noise than ev/s): dispatch 9.0 → 8.2 µs after a
table-driven hex decode and decoding id/pubkey once per insert (they were
decoded twice: tombstone check + insert). Commit stays 11–13 µs.

Where the commit goes (WAL frames per 500-event batch, measured with a
WAL-hook trace and reproduced by a schema simulation, ~350k events):
~1550 frames ≈ 3 pages per event. The random-key id index alone is ~700
(every insert lands on a different leaf, plus splits), pubkey/kind/time
~340 with 64 authors (random once authors are many), the time and
kind/time indexes ~10 each (append-only), the event rows ~45, FTS ~33.
So the WAL copy is B-tree physics of two random-key indexes, not overhead.

Tried and rejected (no gain measured, reverted): page size 1024 (more
splits, dispatch +0.8 µs), FTS5 `pgsz` below the page size (FTS frames
are ~2 % either way), a lower WAL restart threshold (WAL wraps at ~1.5 GB
under a 25 s burst; throughput unchanged). Sorting a batch by id would not
change the set of dirty leaves, only reorder seq — not done.

### Results (same box, interleaved, 5 reps pub/hold, new = fbdd6f2, h1 = 6b5105a)

| | pub ev/s median (range) | p50 | connect-phase B/conn | idle B/conn |
|---|---|---|---|---|
| new (t50u) | 43.4k (38.1–46.1k) | 20–23 ms | 315–335 | 293–299 |
| h1 (t51u) | **45.0k** (39.1–48.1k) | 20–22 ms | **223–229** | **199–200** |
| strfry | 24.9k (23.6–25.8k) | 38–44 ms | 295–298 | 295–298 |

Sustained 25 s publish (923k events) runs at ~34k ev/s as the id index
outgrows the page cache's hot set; the WAL is reset by the RESTART
checkpoint and stays at ~1.5 GB.

Fan-out, churn, storage (bench/xrelay/xfan.sh, 3 reps; trickle 13 reps
for the two ng builds):

| | fan1k deliveries/s | fan1k p50 | trickle p50 / p99 | churn conn/s | store B/ev |
|---|---|---|---|---|---|
| new | 1.992M | 2.75–2.95 ms | 3.2–3.9 / 5.2–7.5 ms | 157–172k | 340–341 |
| h1 | 1.992M | **2.72 ms** | 3.2–4.1 / 5.1–6.6 ms, 3 of 10 runs 16–74 ms | 164–168k | 340 |
| strfry | 0.24M (overloaded, p50 3.6 s) or aborted | — | 105 / 109–113 ms | 39–42k | 1154–1170 |

The trickle p99 is the slowest of 9 events × 1 000 deliveries, so one slow
event sets it.

### Trickle p99 outliers → one fsync per commit (6ef739e)
Traced with `NGLOAD_EVLAT=1` (ngload prints each event's slowest delivery)
and a temporary per-batch writer / per-fsync trace: every slow event
(17–54 ms) had a matching slow COMMIT whose WAL fsync alone took
14–26 ms; delivery after the commit was a steady ~3.5 ms. Not the lazy
`nx_io` or the idle trim (NGWS_NO_MALLOPT=1 made no difference).

The trace also showed **two** fsyncs per commit under light load. The
checkpointer ran a PASSIVE checkpoint every 250 ms, which fully backfilled
the WAL after each event; the next commit then restarted the WAL and had to
write and fsync a new WAL header (SQLite's `syncHeader`, required for
correctness) before its own frames. The checkpointer now waits until the WAL
holds ≥ 4096 frames (8 MiB at 2 KiB; `NG_CKPT_MIN_FRAMES`) or has been
unchanged for 30 s. Commits stay FULL-synced in the WAL; crash recovery
replays at most ~8 MiB.

| trickle, 8 interleaved reps | p50 | runs with p99 > 10 ms |
|---|---|---|
| h1 (6b5105a) | 3.3–8.3 ms (median 4.0) | 4 of 8 |
| h3 (6ef739e) | 3.3–3.7 ms (median 3.5) | 1 of 8 |

Publish is unchanged or slightly better (4 reps: h3 39.3–45.8k vs h1
34.8–45.5k, p50 20–24 ms both).

## 5c. Third pass (t52u): WAL size, and why every event dirties ~3 pages

### WAL size after a burst (1f96fa7)
Once writes have been idle for `NG_CKPT_IDLE_MS` (30 s) the checkpointer
runs a TRUNCATE checkpoint: backfill, then cut the WAL file to 0 bytes. It
does not wait (busy timeout 0): if a commit or a reader gets there first it
returns BUSY and the next 250 ms tick tries again. A 25 s publish burst left
a 1239 MB WAL; it was 0 bytes ~32 s after the load stopped (before: the
file stayed at its high-water mark until shutdown). Under load nothing
changes: FULL-synced commits, single writer, RESTART checkpoint at 262144
frames. tests/test_wal_truncate.py (in run_all_tests.sh) publishes 6000
events, checks the WAL shrinks to 0 after idle and every event survives a
restart; the previous binary fails it.

### Where the WAL pages come from
Measured on a real 6 s publish run by parsing the WAL (frame → page number)
and mapping page numbers to b-trees with `dbstat`: 1808 frames per
~500-event commit.

| b-tree | frames / commit | why |
|---|---|---|
| pubkindtimeidx | 767 | ngload gives each connection a contiguous slice of the event file, so 64 authors × 64 created_at regions = ~4000 insert points |
| ididx | 721 | random 32-byte keys: ~1 leaf per event plus interior pages and splits |
| kindtimeidx / timeidx | 126 / 124 | 64 created_at regions (bench artifact; live traffic is near "now" and appends) |
| event rows | 53 | append (seq) |
| FTS | 16 | |

A schema simulation (100k authors, created_at increasing, 300k events,
2 KiB pages) gives the realistic picture: id index 1.41 pages/event,
pubkey/kind/time 1.47, the two time indexes 0.03 each, rows 0.10 →
**3.0 pages ≈ 6.1 KB of WAL per event**. Each random-key index costs one
leaf per event plus ~0.4 for the interior page above it and splits; that is
the floor for a B-tree with random keys unless a batch is as large as the
index's leaf count.

| candidate | measured | verdict |
|---|---|---|
| Event table WITHOUT ROWID keyed by id (no ididx) | 4.25 pages/ev, 429 vs 236 B/ev; rows become random and every secondary index carries the 32 B id instead of seq (memidx also keys on seq) | rejected |
| id / pubkey stored as hex | already 32-byte BLOBs (`CHECK (length(id) = 32)`) | nothing to do |
| page size 1 K / 2 K / 4 K / 8 K | 4.0 / 6.1 / 9.8 / 16.0 KB/ev (3.9 / 3.0 / 2.4 / 2.0 pages); 1 K measured on the relay: dispatch +0.8 µs, commit not lower | keep 2 K |
| sort the batch by key | the set of dirty leaves is the same; only seq order would change | rejected |
| created_at DESC → ASC in the indexes | 0.68 vs 0.61 pages/ev with 64 authors, equal with 100k; SQLite scans either way | not worth a rebuild |
| delete an index | EXPLAIN QUERY PLAN on the REQ shapes: no filter → timeidx, kinds → kindtimeidx, authors (+kinds), top-k and replaceable lookups → pubkindtimeidx, ids → ididx (also the dedupe constraint) | all four used, none redundant |
| bigger group commit | sim: batch 500 / 1000 / 2000 / 4000 = 6.1 / 5.7 / 5.1 / 4.1 KB/ev. The writer already takes everything queued (cap 4096); the bench batch is ~500 because 64 × 16 events are in flight | nothing to add |
| the batch linger (NG_LINGER_US) | when enabled it starved batches to 1–5 events: 5.5k and 2.9k ev/s | **deleted** (d15889c) |
| tombstone lookup per event | skipped while `deleted_event` is empty (same cached flag as `vanished`): dispatch 8.41 → 8.09 µs/ev | **kept** (05bdb55) |

### Results (5 interleaved reps, h3 = 85da46f, w3 = d15889c)

| | pub ev/s median (range) | p50 median (range) | connect-phase B/conn | idle B/conn | WAL after a burst + idle |
|---|---|---|---|---|---|
| h3 | 41.8k (34.0–45.6k) | 23.3 ms (20.2–29.4) | 222–233 | 199–202 | stays at high-water (1.2–1.9 GB) |
| w3 | **46.0k** (35.5–47.8k) | **21.5 ms** (19.9–27.0) | 226–234 | 196–203 | **0 bytes** after ~30 s |
| strfry | 21.8k (7.3–24.5k) | 44.6 ms (40.9–48.8) | 296–297 | 296–297 | — |

w3 beat h3 in every rep (the box got noisier from rep 3 on, which also
hit strfry). WAL ≈ 3.0 pages ≈ 6.1 KB per event (realistic simulation;
3.6 pages on the bench with its slice artifact) and 340 B/event on disk
are unchanged: no schema change was worth it.

## 6. What is left

* Memory (optional, ~160 B/conn): `ng_conn_t` ≤ 72 (inline the IPv4
  address, IPv6 in an extension; task 16 → 8) and `sockx_t` 32 (flags as
  bits, buffer positions into `nx_io_t`). Kernel socket buffers are not in
  these numbers (they are the same for every relay).
* Publish: the WAL cost is ~3 pages per event from the two random-key
  indexes (id, pubkey/kind/time), which every query shape needs. The
  8-byte id-prefix index was declined (t52u). What remains is the B-tree
  floor; bigger batches only come from more publishers in flight.
* Bench: done (t53u). ngload now deals events round-robin (connection i
  sends events i, i+c, ...), so the in-flight window walks the file in
  order like live traffic. Same relay (d15889c), 64 conns × 16, 6 s, 2 reps
  each, frames per commit attributed by b-tree:

  | | ev/batch | frames/commit | frames/event | pubkindtimeidx | ididx | kindtimeidx | timeidx | event | ev/s |
  |---|---|---|---|---|---|---|---|---|---|
  | contiguous slices | 495–505 | 1773–1808 | **3.5–3.65** | 745–763 | 703–716 | 120–128 | 118–127 | 51–54 | 26.3–36.6k |
  | round-robin | 468–484 | 1047–1108 | **2.2–2.4** | 171–172 | 689–745 | 66 | 61–64 | 45–48 | 40.3–46.2k |

  The id index is the floor (~1.5 pages/event: random keys); the author
  index cost was mostly the slice artifact. Publish numbers from before
  this change used the slices for every relay, so the strfry comparisons
  stay like for like.
* REQ throughput was not worked on in this pass.

## 7. Fourth pass (t55u): the realistic workload, and following it

### Work loop

`tools/loop.sh` = incremental build (no-op 0.15 s, one .c 6.7 s, clean 34 s),
the tests mapped to the changed files (`tools/testmap.txt`, typically 60-70 s),
and `tools/bench/realbench.sh` on the realistic workload, REF and this build
interleaved (3 reps, order alternating), compared by `loopcmp.py` against the
noise (regression = worse by more than max(spreads, 5 %)). `abenv.sh` runs
one binary under several env/config variants the same way; `walattr.py`
attributes WAL frames to b-trees; `bisect_run.sh` drives `git bisect run`.

Workload (`realshape.py`): 46k real events (nos.lol, damus, primal samples)
re-signed with derived keys, 3 copies: 96k preload, 41k live, 2000 startup
REQ users, 20k browse REQs. Kind 1 49 %, 7 12 %, 1059 11.6 %, 7368 6.5 %;
size p50 730 B, p99 22 KB, mean content 1.5 KB.

### What the real workload contradicted

Earlier passes reasoned from a synthetic schema simulation (rows 0.1 page per
event, ~3 WAL pages per event). Real events are 7x larger and 20 % carry an
expiration tag. Measured at a9d97c0: 5.3 WAL frames/event, 2485 B/event,
publish 20k ev/s at p50 49 ms.

**Where the bytes are** (96k-event database, dbstat): event rows 223 MB
(78 %), FTS5 49 MB (17 %), pubkindtimeidx 5.5, ididx 4.5, kindtimeidx 1.6,
timeidx 1.4, expiry 0.25 MB. Tag index: memidx, 8.2 MiB of RAM plus a 5 MB
snapshot file, no table.

**Where the WAL frames are** (walattr, first 30k events, never checkpointed):

| b-tree | before (a87d8e2) f/ev | after (e7c6c1e) f/ev |
|---|---|---|
| event (rows + overflow) | 1.66 | 1.31 |
| ididx | 0.555 | 0.554 |
| pubkindtimeidx | 0.535 | 0.537 |
| event_fts_* | 0.33 | 0.10 |
| kindtimeidx + timeidx | 0.12 | 0.12 |
| total | 3.25 | 2.64 |

(A page is charged to its owner at the end, so pages FTS5 merges freed and
the event table reused count as "event"; FTS's real share was larger.)

### Decisions, each from an interleaved A/B (3 reps, medians)

| part | measured | decision |
|---|---|---|
| **FTS5 over all non-encrypted kinds** | `search = 0` vs on (09c5eaf): pub 25.5k vs 16.9k ev/s, pub p50 33 vs 53 ms, live p50 1.4 vs 2.6 ms, WAL 3.7 vs 5.4 f/ev. Of the indexed bytes, 44 % were kind 4420 (base64 payloads), 5 % 31733 (base64), 5 % 30078 (app JSON), 3 % reposts, 3 % encrypted mute lists; notes, articles and profiles were ~33 % | **revised** (621a8fb): index an allowlist of text kinds. FTS 49 -> 10.5 MB; existing databases rebuild once at start (1.5 s for 96k events). |
| FTS feed query | the loop flagged live p50 +120 % after the allowlist: `kind IN (...)` made the planner read the batch through kindtimeidx (every stored text event, per commit) | **bug, fixed** (e7c6c1e, `+kind`, EXPLAIN test). Live p50 back to 3.2 ms (= base), WAL 5.24 -> 4.57 f/ev, B/ev 2500 -> 2323 |
| **memidx** (tag index in RAM) | `tag_index = sqlite` vs memidx: WAL 6.9 vs 4.6 f/ev, pub 13.9k vs 17.9k, EOSE p50 1258 vs 797 ms, p99 2584 vs 1627 ms | **kept** |
| **projections** (opt-in) | `projections = 1`: pub 8.0k vs 17.9k, WAL 7.0 vs 4.6 f/ev, B/ev 3162 vs 2325 | **kept opt-in**; the cost is now documented; follower COUNT is 0.35 vs 2.7 ms when on (test_followers_count) |
| **qcache** (default 16 MB) | 47 % hits on startup REQs, 12 % on browse at 2000 REQ/s; EOSE, browse and publish equal with `query_cache_mb = 0` within noise | **default off** (219c064); kept for operators with one hot anonymous feed |
| page size 4 KiB | WAL 3.7 f/ev but 4 KiB frames (15 vs 11 KB/ev), pub equal, B/ev equal | kept 2 KiB |
| **SQLite page-cache truncate** | perf on the bench: `pcache1TruncateUnsafe` = 46 % of the writer thread's CPU. `balance_nonroot` rekeys a page to the lock-page number while swapping; that raises the cache's iMaxKey, so every commit's truncate scans the whole cache (any DB < 1 GiB) | **vendored patch** (4c960ea, VENDOR.md, test_sqlite_pcache). Live p50 2.3 -> 1.0 ms, pub 19.4k -> 21.9k, pub p50 48.8 -> 42.5 ms, browse p50 0.82 -> 0.66 ms |
| hot-path copies | perf: user-space memcpy/memmove 0.75 % of all samples (~1.3 % of busy CPU), kernel socket/WAL copies ~1 % | **no change**: nothing worth cutting |
| writer batch policy | not re-measured in this pass (the writer takes all queued work, cap 4096; see 5c) | unchanged |


## 8. Fifth pass (t66u): NIP-50 index fed after OK

The FTS5 index was about 29% of the writer's CPU (sync and merge 18.7%, feed 10.4%), all of it before
the batch's COMMIT and so before every OK in it. It now trails the event table:

- **Queue.** The event table is the queue. `meta.fts_done` is the seq up to which every row has been fed
  to `event_fts`. Rows above the mark are waiting. The mark is written in the same transaction as the
  rows it covers, so a crash (kill -9 included) loses nothing and feeds nothing twice. The next start
  continues from the mark.
- **Who feeds.** Only the single writer feeds, in two places:
  - each batch's transaction feeds the whole backlog when it is at most `NG_FTS_STEP` (64) seqs
    (steady load: no lag), and otherwise only down to `NG_FTS_LAG_MAX` (100 000) waiting. A batch
    keeps search current; it does not drain a burst;
  - when its queue is empty, the writer feeds `NG_FTS_IDLE_CHUNK` (1 024) seqs per short transaction
    until it catches up, but only once no stored query has been queued or running for
    `NG_FTS_IDLE_QUIET` (100) ms, or one chunk a second under nonstop queries. A new event waits for at
    most one chunk.
  - Why the gate: the first version drained a burst's backlog 64 seqs per batch and between batches,
    straight into the next REQ storm. realbench startup EOSE went from 241 to 407 ms p50. Yielding
    only while queries were in flight recovered part of it (about 273 ms). Moving all draining to the
    quiet gate brought it back to cbd39a7's level within noise (c1 245 / 264 ms p50 over interleaved
    reps, p99 432 / 445 ms).
- **Durability unchanged.** synchronous=FULL; OK is sent only after the event row's durable commit. The
  index is derived data, fed by later durable commits.
- **Deletes.** The FTS delete trigger fires only for `seq <= fts_done`. A row deleted, replaced, expired
  or vanished before it was fed has nothing to remove, and the feed never sees it, so nothing can come
  back.
- **Reused seqs.** tag_index = sqlite takes max + 1, and memory mode restarts past max(seq) when its
  snapshot is unusable. A new row at or below the mark therefore pulls the mark back to just under it.
  tests/test_fts_lag found this case through the crash test.
- **Caches.** qcache never caches a filter with `search` (no change generation covers the index).
- **Visibility semantics.**
  - REQ, COUNT, ids, authors and tags see an event as soon as it is OK'd, as before.
  - NIP-50 `search` sees it once the index catches up. Under normal load that happens in the same commit
    (a batch of ≤ 64 events leaves no backlog, so there is no lag).
  - Under a burst or saturation, search lags by at most `NG_FTS_LAG_MAX` events.
  - Because the backlog drains only while queries are quiet, a sustained heavy query load can hold search
    near that cap (one 1 024-seq chunk a second still runs). That is a real operator risk, not only a
    theoretical one.
- **Tests.** tests/test_fts_lag.c runs in both tag modes with tiny knobs:
  - the lag bound;
  - an exact index at every mark;
  - pending delete, replace, expire and vanish;
  - idle catch-up;
  - seq reuse and rollback;
  - kill -9 during catch-up, then restart, with every event indexed exactly once;
  - no backlog with the default knobs.
  tests/test_nips.py nip50b waits up to 30 s for a pipelined burst to be searchable before checking
  replace/delete (an immediate check failed under TSan timing).
- **Measured results (t66u, 2026-12-05, America/Chicago).** All figures in this block are measured.
  Writer CPU *before* this change, w8, 257k events (`/workspace/bench/pub15/w8_children.txt`, inclusive
  shares of the writer thread): FTS 29% (`sqlite3Fts5StorageSync` 18.7%, `ngdb_fts_flush` 10.4%), WAL
  frames 19% (`pagerWalFrames`), memidx 14.6%. That FTS share was all before COMMIT; this pass moved it
  after OK.

  Head-to-head, realistic workload w1, 3 interleaved reps, medians [min–max]
  (`/workspace/bench/pub15/final_h2h.txt`). pub2 is de2ba3a (the relay binary matches 295128c); c1 is
  the memidx-on-worker commit (8d73355). Each pub2 run stored 58–61k events, under the 100k cap, so the
  publish rate still includes deferred FTS work.

  | Metric | pub2 | c1 | strfry |
  |---|---|---|---|
  | Publish ev/s | **29,830** [29,051–32,425] | 25,333 [24,244–26,897] | 13,857 [13,644–14,081] |
  | Publish p50 (ms) | 29.4 | 37.7 | 70.3 |
  | Live p50 (ms) | 0.68 | 0.93 | 956 |
  | EOSE p50 (ms) | 266 [222–277] | 227 [216–243] | 445 |
  | EOSE p99 (ms) | 390 | 407 | 763 |
  | Browse p50 (ms) | 0.37 | 0.38 | 864 |
  | WAL frames/event | 3.96 | 4.96 | — |
  | Idle B/sub | 220 | 221 | 306 |
  | Active B/sub | 31,981 | 27,341 | 81,554 |
  | B/stored event | 2,347 | 2,332 | 5,557 |

  EOSE p50 is a bit higher on pub2 in this 3-rep set (ranges overlap at the low end). p99 is not worse.

  Search lag, lagprobe on w8 (257,280 events published, 2 reps, `/workspace/bench/pub15/final_lag.txt`).
  The probe is `max(seq) - meta.fts_done`. pub2 peaked at the 100,000 cap both reps and caught up 1.0 s
  and 1.5 s after publish stopped (burst 24,575 and 24,860 ev/s). The same probe is not comparable on c1
  (no `fts_done` key, so the backlog reads as the whole table).

  The burst gain is work moved, not removed: the catch-up runs later, when the relay is quiet. Past the
  lag bound, batches feed the index so the backlog does not grow further (design; this w1 run did not
  stay at the cap, so it does not measure that floor).
- **What was not done (in-memory id / author indexes).** A probe that dropped the two random-key
  indexes, on top of pub2, same w8nr workload, 3 reps (`/workspace/bench/pub15/noidx.txt`):

  | Variant | ev/s median [range] | dispatch µs/ev | commit µs/ev | WAL frames/ev |
  |---|---|---|---|---|
  | pub2 (both indexes) | 27,761 [26,059–29,457] | 12.3 | 20.2 | 4.37 |
  | No `pubkindtimeidx` | 31,609 [30,909–31,976] (+14%, +5..+23%) | 11.0 | 17.4 | 3.41 |
  | No `pubkindtimeidx` and no `ididx` | 37,626 [34,887–38,085] (+36%, +18..+46%) | 7.4 | 15.4 | 2.43 |

  Deferred: replacing them is not a small change built from memidx parts. About 25 SQL sites use pubkey
  and about 15 use id. memidx can fall back to a JSON scan; authors and ids queries would become table
  scans if a RAM index broke. `ididx` is the exact UNIQUE duplicate check, while memidx keys are 8 bytes
  and can collide. A replacement would also need a startup rebuild or snapshot, plus the memory to hold
  it. Skipped for now.
