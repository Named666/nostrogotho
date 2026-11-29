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

## 6. What is left

* Memory: the remaining ~300 B/conn is the uSockets socket (48 B) +
  `sockx_t` 112 B + 8 B user pointer (chunk 176) and `ng_conn_t` 104 B
  (chunk 112). Next cuts, in order: move the 2 plugin slots into one lazily
  allocated extension (−16 B → `ng_conn_t` chunk 96), merge `rbuf`/`msg`
  (never both live outside fragmented messages) and fold `skip` into it
  (`sockx_t` → ≤ 96 B, socket chunk 160). That would be ≈ 256 B/conn,
  below strfry.
* Publish: already ~1.85× strfry. The writer's commit (13–17 µs/event)
  is dominated by dirtying random pages of the id index and the
  pubkey/kind/time index plus copying WAL frames. Candidates
  (unmeasured, each needs a quiet-box A/B): a larger page size for the
  index-heavy tables, sorting each batch by index key before insert so
  neighbouring keys share pages, and dropping indexes that a query-plan
  audit shows unused. Not done in this pass: no clear win was measurable
  above the ±4 % noise, and the target was already exceeded.
