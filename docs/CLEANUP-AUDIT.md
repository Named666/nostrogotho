# Cleanup audit (t53u, branch chord-cleanup on Chord-DSHT ddc3ead)

Order followed: question the requirement, delete, simplify, accelerate,
automate. Hard constraints kept: gnu99, no new dependencies, one SQLite
writer, FULL sync with OK after COMMIT, the Windows nob_win.c path, NIP-77
off by default, NIP-42 lazy (mode 1) on, Phase E deferred.

Totals (ddc3ead..chord-cleanup): src/ +574 / -844 (net -270 lines);
tests and tools +300 / -173; docs and config +386 / -17.

## 1. Requirements questioned

| Requirement | Verdict |
|---|---|
| A config copy per module (relay_config_t, nip13/nip42/relay_core statics, ng_limits / ng_relay_info globals, server_set_config) | Not needed: one immutable snapshot, read where used. Deleted. |
| A plugin needs its settings handed over at init | No: it reads the snapshot in its hooks. init(storage, ctx) only. |
| NIP-11 document cached at startup | Only because config was static. Rendered per request now (one small malloc per HTTP NIP-11 request). |
| Core must know which kinds/tags are cache-unsafe | No: the plugin that gates delivery knows. Two hooks. |
| Hex helpers per module (case rules differ) | One strict lowercase primitive; uppercase accepted only where an operator types it (ban lists) and in JSON \u escapes. |
| secp256k1 modules ecdh, recovery, musig, ellswift, silentpayments | Never called. Not compiled. |
| A test binary links every plugin, including the template | No: the template registered a kind-1 handler that rejects empty content inside every C test. Moved to docs/. |
| Serial suite with fixed ports | Only history: tests already used free ports through ngtest. Parallel. |

## 2. Findings and actions

| # | Finding | Action |
|---|---|---|
| 1 | nip42_open_challenge, ngdb_rank_reset, aq_tls_anchor_count: no caller (gc-sections) | delete |
| 2 | secp256k1 ECDH/recovery/musig/ellswift/silentpayments compiled, unused | delete (build defines) |
| 3 | relay_config_t + server_configure/server_set_config/server_set_debug wrappers | delete; relay_core_configure(storage) |
| 4 | ng_limits / ng_relay_info globals + per-module copies (min_pow, service_url, created_at window) | merge into ng_cfg()/ng_lim()/ng_info() snapshot |
| 5 | Two positional default initializers for limits/info | merge (limits_defaults / info_defaults) |
| 6 | nip01 precheck: seven repeated reject blocks, dead min_pow parameter | merge (rejectf), delete parameter |
| 7 | 17 hand-rolled hex encode/decode loops (ring, segment, storage_query/read/write/project, json_util, ng_config x2, nip45 x2, dedupe, ratelimit x2, relay_wire, acquire, crypto) | merge into src/util/hex.h; ring_to_hex, sq_is_hex64, two hexv() deleted |
| 8 | relay_core cache_unsafe_event hard-coded NIP-17/29/40 kinds and tags, and missed NIP-29 39004/39005 (the plugin gates 39000-39005) | move behind plugin hook cache_unsafe (bug fixed) |
| 9 | relay_core called nip42_authenticated_pubkey for the cache bypass | move behind plugin hook personalized |
| 10 | nip_template.c compiled into the C tests (a live kind-1 plugin) | move to docs/nip_template.c; strict_check compiles it |
| 11 | test_ws.py exits 0 when it cannot connect (vacuous) | delete (test_core covers it) |
| 12 | ngtest summary() passed with zero checks | fail when no check ran |
| 13 | Positive asserts after fixed sleeps (qcache stats, fetch x4, acquire provenance / backfill state / relay health) | poll with ngtest.until() |
| 14 | Five local copies of wait/until | merge into ngtest.until() |
| 15 | test_nip13.py: fixed port 7449 (same as dedupe), 1.5 s sleep, DB left in the repo root | free port, poll, temp dir |
| 16 | run_all_tests / run_dedupe_tests: fixed ports and pkill -f patterns that match another tree's relay | per-test free ports, no pkill; dedupe folded in |
| 17 | test_memidx fixed /tmp path (collides between concurrent runs) | per-pid path |
| 18 | run_ctests recompiled all shared sources once per test (15x) | compile once, link/run in parallel |
| 19 | storage_write purge comment (no JSON1, server.c) stale | fixed |
| 20 | server.h included config and storage headers it does not use | trimmed |
| 21 | Test-only functions: check_event, json_parse_event, json_builder_status, filter_alloc/free, escape_like, memidx_key_stats, rl_trusted_proxy, ngws_loop_alloc_frame | keep: unit-test entry points of live code |
| 22 | ring.c vshard_*/ring_* (Phase E) only reached from tests | keep: Phase E deferred; segment.c uses ring_from_hex |
| 23 | Replaceable/addressable kind ranges in relay_core | keep: NIP-01 core semantics |
| 24 | NIP-40 purge query in storage_write | keep: storage-level sweep the NIP-40 plugin's timer drives (documented) |
| 25 | repair_* metric help text says NIP-77 | keep: acquisition repair metrics, not plugin logic |
| 26 | uSockets in thirdparty | keep: ngws runs on it |
| 27 | json_parse_filter / per-filter limit read the limits once per item / three times | one snapshot read per filter (fewer loads, one consistent view) |

## 3. Core / plugin boundary

Core (relay_core, backend, storage) calls plugins only through
nip_plugin_t hooks: kinds + on_event, init(storage, ctx), on_connect /
on_disconnect / on_message, accept_publish, can_deliver, accept_query,
count_hll_offset, eose_auth_hint, build_count, timer, info_document and the
two new cache hooks:

- cache_unsafe(event): delivery depends on more than an anonymous viewer
  (NIP-17 restricted kinds, NIP-40 expiration, NIP-29 group events), so a
  reply holding the event is not stored in the response cache.
- personalized(conn): replies to this connection may differ from an
  anonymous viewer's (NIP-42 authenticated), so its queries bypass the cache.

Plugins read settings live (ng_cfg / ng_lim / ng_info). relay_core includes
only nips/nip01.h (the core protocol), nip_event.h and nip_plugin.h.
Remaining NIP-specific code outside src/nips: replaceable/addressable kind
ranges (NIP-01) and the NIP-40 purge query in storage (row 24).

## 4. Config hot reload

- On by default: config_reload = 1 stats the file every second (mtime ns,
  size, inode); SIGHUP always reloads. config_reload = 0: SIGHUP only.
- A reload re-reads the file with the same command-line / environment
  overrides, applies the policy (rate limits, bans, ban_file re-read) and
  publishes a new snapshot with one atomic store. Readers take the current
  snapshot; nothing is freed while the relay runs (a few KB per reload).
- Startup-only keys (storage, threads, budgets, tag index, query cache,
  acquisition, metrics, relay_url, relay_self, nip43, max_message_length)
  keep their running value; the log says a restart is needed.
- An invalid file (or ban file) is rejected whole, logged, and the running
  config stays.
- Connections and subscriptions are untouched: no listener, loop or
  connection state is rebuilt. Rate-limit bucket tables are kept when a
  class is unchanged.
- Covered by tests/test_reload.py (18 checks) and test_config_parse.c
  (publish clamps, keep_startup).

## 5. Module reload

Plugins are compiled in and register from a constructor; there is no
dlopen. Questioned and kept that way: loading code at run time would add an
ABI between core and plugins, a second (Windows) loader, and unload safety
for hooks running on every worker, for no requirement we have. What a
plugin does is driven by the config snapshot, so module behaviour reloads
with the config without touching connections: NIP-42 mode, NIP-13
difficulty, NIP-11 document, created_at window, limits, policy, NIP-77
sync_* (sessions opened after the reload). tests/test_reload.py checks a
plugin setting (NIP-13) applies live on an open connection. Startup-only
for plugins: nip43 (member list loaded at init) and the relay key that
enables NIP-29/43. New plugin code needs a restart, which closes
connections (clients reconnect; nothing acknowledged is lost).

## 6. Tests

| Tier | Command | What | Time (this box, 8 CPUs) |
|---|---|---|---|
| fast | tools/test_fast.sh | build (0 warnings), strict check, 15 C tests, 43 functional tests in parallel | 1m48 (build 40 s, strict 2 s, C tests 4 s, suite 62 s); was ~10 min serial |
| full | tools/test_full.sh | fast + clang strict + cppcheck + ASan/UBSan suite and C tests + TSan suite | 10m21 (ASan suite 110 s, TSan suite 167 s at J=4); the old serial gate took ~35 min |

C tests alone: 1m56 -> 5 s.

Sanitizer tiers run the suite with J=4 (heavy relays). Running in
parallel exposed two of this pass's own test bugs (a poll counting a live
copy twice; a since=now+1 subscription missing an event in the same
second); both fixed before the final gate. Final full tier on 045d82f:
0 warnings (gcc, strict, clang), cppcheck 0, suite 43/43, C tests 15/15,
ASan/UBSan suite + C tests 0 reports, TSan suite 0 reports.

## 7. Performance (same box, interleaved A/B; before = ddc3ead relay code, after = chord-cleanup)

| Workload | before | after | strfry |
|---|---|---|---|
| xpub 64 conns x 16 in flight, ev/s (3 reps) | 39.5k / 38.3k / 41.5k | 38.1k / 39.0k / 41.9k | 21.7k / 23.5k / 22.7k |
| xpub p50 ms | 24.1 / 24.4 / 22.3 | 23.6 / 23.1 / 22.5 | 47.7 / 42.5 / 44.0 |
| idle hold 10k conns, B/conn | 196 / 208 / 199 | 200 / 202 / 207 | 296 / 297 / 296 |
| fan1k msgs/s (6 reps) | 1.98-2.00M | 1.99M | 0.24M (overloaded, p50 3.5 s) |
| fan1k p50 ms (6 reps) | 2.75-2.92 | 2.72-3.38 | 3490-3620 |
| churn conn+REQ+close/s (6 reps) | 156-165k | 144-167k | 39.5-40.8k |
| trickle p50 ms | 3.6 / 3.3 | 3.1 / 3.3 | 105 |
| store 50k, bytes/event | 340 / 341 | 340 / 341 | 1174 / 1159 |

No regression beyond run-to-run noise. relay-tester: 39/39 required (4 AUTH
skips, nip42 lazy), optional 20 pass / 17 fail / 1 skip, unchanged.
