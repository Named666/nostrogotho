# Test Suite

Every test in this folder runs under one command, with each outcome verified:

```
nob -test            # Windows and Linux (auto-detects)
nob win -test        # force target
```

`nob -test` builds the relay first (the JS suites spawn it themselves),
then runs three phases -- C suites, Node.js suites -- and fails if ANY
suite exits nonzero. No network and no pre-running relay needed, except a
C compiler on PATH and (for the JS phase) Node 18+; missing `node_modules`
is installed automatically via `npm --prefix tests install`.

`nob -bench` builds the same things and runs ONLY the benchmark suites
(each in its own process, ports 7480-7482 and 7485, clear of -test).
Perf numbers are report-only; broken protocol behavior exits nonzero:

```
nob -bench             # all bench suites (several minutes)
nob -bench --quick     # fast smokes of every suite (<1 min)
```

| Bench | File | What it proves |
|---|---|---|
| generic | `test_bench.js` | publish pipeline/latency/throughput, live fanout, historical queries, duplicate-heavy ingest, stress ladders |
| follow-list | `test_bench_followlist.js` | NIP-02 kind 3 at realistic volumes: the 100/300/1000/3000-follow ladder with publish+author-fetch tag integrity, reverse `#p` + COUNT, chunked content walks, same-author churn, a ceiling ladder that reports where the relay stops accepting (500/5000/5001/11000 follows) and asserts every refusal is answered with an OK, a multi-user stage (default 12 users x 3000 follows, `--users`/`--follow-size`/`--shared`) where a key everybody follows must return every author's list, a private key exactly one, and one author's replacement must not disturb another's, and a feed-latency stage (`--feed`/`--feed-chunk`) that asserts the 100 ms user-experience budget |

`tests/hotreload_live_smoke.js` is the only file NOT run by `-test` or
`-bench`: it is interactive by design (it idles 20s for a manual module
rebuild). Its automated counterpart is `test_hotreload_ws.js`.

## Follow-list ceilings (measured, not guessed)

A kind-3 follow list hits these walls in this order. Every one is a
*refusal* -- never a silent drop: a publisher that gets no OK waits for
ever (nostr-tools gives up after 4.4 s with no reason at all), so the relay
echoes the event id in the OK whenever the payload carried a well-formed
one.

| Wall | Limit | Default | Answer to the publisher |
|---|---|---|---|
| configurable tag limit | `limits.max_event_tags` | 5000 tags | `["OK", id, false, "too many tags"]` |
| relay event-size ceiling | `MAX_TAGS_SIZE` (1 MiB of tags) | ~10,900 follows | `["OK", id, false, "error: tags too large"]` |
| parse ceiling | `MAX_EVENT_TAGS_PARSE` | 25,000 tags | behind the size wall |
| WS frame ceiling | `limits.max_ws_message_length` | 5 MiB | NOTICE (frame too large to trust an id from) |

Filter width has its own boundaries, all clean rejections rather than
errors: 256 authors per filter, 255 values per `#e`/`#p` list, 16 filters
per REQ by default (`limits.max_filters_per_subscription`, configurable up
to 1000), 500 events per REQ (`limits.max_query_limit`), and 512 SQL bind
parameters per query (under the vendored SQLite limit of 999).

### Many users at once

The ceilings above are per event. Loading many of them at the same time
adds up on the shared machinery, and the multi-user stage measures it
(`--users N --follow-size N --shared N`, 100 users x 10,000 follows = 1M
tag-index rows was the largest run):

| Users x follows | Index rows | Publish | Shared `#p` | Private `#p` | COUNT | On disk |
|---|---|---|---|---|---|---|
| 12 x 3,000 | 36k | 601 ms | 53 ms | 4 ms | 19 ms | |
| 20 x 5,000 | 100k | 1.72 s | 202 ms | 6 ms | 89 ms | |
| 30 x 10,000 | 300k | 6.75 s | 683 ms | 17 ms | 262 ms | |
| 100 x 10,000 | 1M | 24.3 s | 4.33 s | 16 ms | 924 ms | 528 MiB |

The shared `#p` column is the one that grows: it returns every author's
list, so it moves the full payload of all of them (100 x 932 KB at the top
rung). The private lookup stays flat -- it is an index seek, not a scan.

### Feed latency (the user-experience budget)

Opening the feed must deliver the content of *all* your follows within
100 ms. The bench stage publishes one note per follow, then reads the feed
back the way a client does (one REQ per 256-author chunk, pipelined) and
asserts the budget. Measured on the dev box (the range is the spread over
repeated runs -- the box was not idle, so treat it as an order of
magnitude):

| Follows | Feed time | Per follow |
|---|---|---|
| 1,000 | 14-22 ms | 14-22 us |
| 2,000 | 22-42 ms | 11-21 us |
| 4,000 | 52-91 ms | 13-23 us |
| 6,000 | 71-103 ms | 12-17 us |
| 8,000 | 99-140 ms | 12-18 us |
| 10,000 | 110-176 ms | 11-18 us (budget missed) |

So the budget holds to roughly 4,000-8,000 follows depending on machine
load, and breaks around 10,000. The cost is linear in the number of
follows -- each follow is one index seek plus one event delivered.

Getting there took four fixes, each of which used to cost O(relay size)
or O(follows) per request:

- **Author membership was a linear scan.** Matching an event against a
  filter's authors compared the event's pubkey against every author in
  turn (with a `strlen` per step), so a REQ over 256 authors cost
  `O(cached events x 256)`. Filters now carry a hash index: one probe per
  event.
- **The authors query ignored the author list.** SQLite picked the kind
  index and walked every event of that kind; an author-scoped query now
  forces the pubkey index (`INDEXED BY`), so it costs
  `O(followed authors)` instead of `O(relay size)`.
- **The cache scan repeated the storage query.** The cache holds events
  the storage already has, so a REQ re-matched all of them. The scan now
  stops at the persisted frontier -- a REQ is a page, and the storage
  query already covers the rest.
- **Every delivered event allocated 64 KiB and leaked it.** The JSON
  builder started at 64 KiB per event and was never freed. It now starts
  at 4 KiB and is released.

The query dedup also moved from an O(n^2) scan over the ids already sent
to a hash set, which matters for a 500-event page.

## Suites

### C (compiled with relay-identical flags to `build/test_<name>(.exe)`)

| Suite | File | What it proves |
|---|---|---|
| crypto | `test_crypto.c` | SHA-256 NIST vectors; hex encode/decode incl. uppercase, odd/overflow/non-hex rejection and exhaustive round-trips; event-ID canonical serialization byte-identical to OS-hashed vectors; Schnorr sign (libsecp256k1, in-test) vs verify (`crypto.c`) incl. tamper matrix; full `check_event` incl. NIP-26 delegation accept + condition/signature rejection; `json_escape` table; NIP-13 difficulty |
| sha256 | `test_sha256.c` | FIPS 180-4 vectors (`""`, `"abc"`, 56-byte, 1M `'a'`) through the public `sha256()` API |
| storage | `test_storage.c` | File-backed unit storage (the read connection needs the same DSN): insert, query by kind/pubkey/id+pubkey, delete + delete-nonexistent, COUNT with no/ kind/pubkey filters and boundary arity, created_at `<=` filtering with pre-filter visibility probe, NIP-09 `find_ids_by_tags`; scope structs carry BORROWED `const char *` (assign, never snprintf) |
| json_util | `test_json_util.c` | Security regressions: 40-id filter intactness, ~65 KB builder boundedness/termination, oversized-tag rejection, size prediction, hex64 enforcement, empty-filter defaults, builder number format |
| json_fuzz | `test_json_fuzz.c` | Deterministic structured fuzzing of `json_array_parse`, `json_parse_event`, `json_parse_filter`: 200k mutated protocol frames asserting bounds, free-safety, determinism, and (Windows) heap integrity. Reproduce any case: `build/test_json_fuzz 1 <seed> -v <N>`; single baseline seed: extra 6th arg |
| composition | `test_nip_composition.c` | `nip_capability.c` rules with two conflicting mock policies per type: publication/delivery/query AND (deny wins either order), kind-handler AND (reject wins either order), first-wins for EOSE/metadata, OR for auth hints, broadcast for challenges/maintenance, clear/re-register swap, NULL-safety |
| hotreload | `test_hotreload.c` + `hr_test_policy.c` | Builds a real module DLL (allow policy), loads it via the platform loader with full ABI-symbol validation, verifies sends are permitted; rebuilds with a deny policy **while v1 is loaded**, unloads, reloads, verifies sends are rejected; refuses a bad-ABI module and a missing file |
| relay | `test_relay.c` | Boot smoke test: storage init + `relay_create` + listen on :7457, then exit (artifacts removed) |

### Node.js (`node tests/<script>`, also via `npm --prefix tests run test:all`)

| Suite | File | What it proves |
|---|---|---|
| auth | `test_auth.js` | NIP-42 AUTH challenge round trip against a spawned relay |
| nip13 | `test_nip13.js` | NIP-13 PoW mining accepted / unmined rejected (`-min-pow 8`) |
| nip02 | `test_nip02.js` | NIP-02 kind 3 end-to-end at realistic sizes: 300-follow publish with mixed tag shapes, author fetch intact, same-second + newer-v replaceable replacement, `#p` reverse lookups (CLOSE/reuse, multi-sub), chunked content walks from a follow list, `MAX_TAG_ELEMENTS` 256 + 17-filter parse rejections, duplicate-id rejection, refusal contract (a refused event -- malformed payload, oversized content, 5001-follow list, 11000-follow list -- is answered with an OK naming the event id and the limit it hit), and the many-users contract (8 authors x 300 follows: a shared key returns every author, a private key exactly one, live `#p` delivery, one author's replacement leaves the others untouched and drops the stale index rows) |
| integration | `test_integration.js` | 15 end-to-end scenarios: publish/subscribe, filters, tags, limits, COUNT, NIP-09 deletion, NIP-40 expiry, stored/live equivalence, invalid events, malformed messages, concurrency, duplicates, PoW, wrong-relay AUTH, kind-4 DM gating |
| hotreload_integration | `test_hotreload_integration.js` | Linux: two live module publications preserve socket + REQ/EOSE. Self-SKIPs elsewhere (exit 0) |
| ws | `test_ws.js` | AUTH + REQ/EOSE round trip (spawns own relay on :7472; `--uri` probes a running one) |
| ws2 | `test_ws2.js` | REQ + id-filtered REQ + COUNT with response assertions (own relay on :7473; `--uri` override) |
| hotreload_ws | `test_hotreload_ws.js` | Live reload over WS: hot host up, REQ/EOSE pre-reload, module rebuilt, new `nhr_<pid>_*` generation observed, same socket REQ/EOSE post-reload |

Shared helpers live in `tests/relay.js` (relay lifecycle, queued WS client,
nostr-tools signing).

## Conventions for new tests

- One file per unit under test, `PASS:`/`FAIL:` lines, summary count,
  nonzero exit on any failure. `nob -test` trusts exit codes only.
- Crypto/signing tests: sign in-test with libsecp256k1 directly (fixed
  keys + fixed aux randomness = deterministic), verify through `crypto.c`
  -- never assert the code against itself. Hash vectors must come from an
  independent implementation (e.g. OS hash of the exact byte string).
- Fuzz targets stay deterministic (fixed seed) and fast (<60s default);
  print the failing input on violation.
- Mock policies over real composition functions, not re-implementations.
- JS tests spawn their own relays on fixed ports (7457-7477 for -test
  suites, 7480-7485 for -bench suites); keep new ports clear of existing
  ones and always `stop()` the relay in a `finally`.
