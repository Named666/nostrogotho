# T2 — Architecture comparison: `main` vs `usockets` vs `hot-reload`

**Question.** What exists on each branch, where do the branches overlap, and which pieces are compatible as-is versus requiring semantic reconciliation for an incremental feature merge?

**Posture.** Read-only. The source repository was not checked out, merged, built, tested, or mutated. Analysis used `git show`, `diff`, `ls-tree`, `grep`, `log`, and `merge-base` against a temporary bare clone at `%TEMP%\opencode\nostro-recon\origin.git`. The working tree and refs were left untouched; another agent owns `git status`.

**Refs under analysis.**

| Label | Ref | SHA | Note |
|---|---|---|---|
| `main` | `main` | `cd3dbbf` | Also `origin/main` |
| `usockets` | `usockets` | `167e35a` | Remote-only; fetched into the bare clone |
| `hot-reload` | `hot-reload-local` | `4386094` | Local `hot-reload`; `origin/hot-reload` is older (`fda3c00`) |

Citations use the form `ref:path:line`. Line numbers are from the cited ref. `usockets` is always the remote branch above; `hot-reload` is the local `4386094` head.

**Merge-base.** `git merge-base cd3dbbf usockets` = `cd3dbbfcbdb09ba40461d81d3afc06a72c6f604a`; `git merge-base cd3dbbf hot-reload-local` = the same commit (`main` tip). Both branches are direct descendants of `main` with no shared post-`main` commits.

---

## 0. One-screen answer

| Branch | What it actually is | Compatibility posture |
|---|---|---|
| `main` | Mongoose + single-threaded event loop relay; `server.c` owns transport, dispatch, and plugin wiring; monolithic `storage.c`; NIP plugins are self-registering `nip_plugin_t` records | Baseline |
| `usockets` | A substrate rewrite: vendored uSockets + in-tree `ngws` RFC 6455 codec, N I/O loops, N protocol worker shards, one SQLite writer plus checkpointer, transport-neutral `relay_core`, split storage backend, new config module, Linux/POSIX only | Changes the ground under every feature; not incrementally mergeable as a feature patch |
| `hot-reload` | A policy-boundary feature on top of the existing Mongoose relay: NIPs move into a reloadable `.so`/`.dll` with a 6-symbol ABI and host-service shims; sockets, SQLite, sessions, and subscriptions stay in the host | Adds a module boundary, but its host half is Mongoose-coupled |

Key findings:

1. `usockets` touches **300 files (+321,832/−85,402)**; excluding `thirdparty`, **144 files (+20,358/−3,720)**. It is a rewrite with a feature payload, not a feature branch.
2. `hot-reload` touches **152 files (+37,064/−5,835)**; all of it is non-thirdparty churn. It is also large because the core was split into host/module halves.
3. The two branches touch **48 non-thirdparty paths in common**, including every build entry point, `README.md`, the shared core types (`nostrogotho.*`, `crypto.*`, `json_util.*`), `storage.h`, `main.c`, and most shared NIP files.
4. The decisive incompatibility is not textual: `hot-reload`’s core dispatch is typed on `struct mg_connection *` (`hot-reload:src/relay/relay.c:1246`, `:1388`, `:1759`; 64 `mg_` references in that file), while `usockets` deletes Mongoose and routes protocol through `relay_conn_t` (`usockets:src/relay_core.h:4-27`; 0 `mg_` references in `relay_core.c`).
5. There are only **two** viable extension-ABI families, and they are mutually exclusive as the owner of NIP dispatch: `usockets`’ `nip_plugin_t` (connection-pointer hooks, constructor registration) and `hot-reload`’ `nip_capability_t` (opaque `uintptr_t` connection IDs, capability table + `NHR_REGISTER`). The registries do not coexist in either tree: `hot-reload` deletes `nip_plugin.*`, which `usockets` modifies; `usockets` has no `nip_capability.*` at all.
6. Wire behavior is not identical even where both claim the same NIP. The largest observable deltas are NIP-67 EOSE hints, NIP-45 HLL, NIP-62 tombstone semantics, and NIP-26 retention.

---

## 1. Size and shape of the two branches

| Metric | `usockets` | `hot-reload` |
|---|---|---|
| Commits since `main` | 117 | 18 |
| Files changed (all) | 300 | 152 |
| Insertions / deletions (all) | +321,832 / −85,402 | +37,064 / −5,835 |
| Files changed (non-thirdparty) | 144 | 152 |
| Insertions / deletions (non-thirdparty) | +20,358 / −3,720 | +37,064 / −5,835 |
| Merge-base | `cd3dbbf` | `cd3dbbf` |

`usockets`’ thirdparty delta is the vendoring work itself: Mongoose is removed, secp256k1 becomes an in-tree tree instead of a gitlink, SQLite moves from 3.8.7.1 to 3.54.1, and uSockets is added (`usockets:thirdparty/VENDOR.md:5-17`). `hot-reload` leaves all three gitlinks intact (`hot-reload:thirdparty/mongoose`, `secp256k1`, `nips`) and keeps SQLite 3.8.7.1.

---

## 2. Baseline: `main`

`main` is an 11-file `src/` root plus `src/nips/`:

```
src/main.c  src/server.c  src/server.h
src/crypto.c/h  src/json_util.c/h  src/nostrogotho.c/h
src/storage.c/h  src/nips/
```

- `src/server.c` is 515 lines and owns the Mongoose listener, WebSocket upgrade, message dispatch, subscription handling, and plugin calls.
- `src/storage.c` is 1,374 lines and is a single SQLite backend (WAL) behind `storage.h`.
- NIP modules self-register by constructor into `nip_plugin_t`; the build globs `src/nips/*.c` and excludes `nip_template.c` (`main:src_build/nob_linux.c:48-65`).
- NIP-11 is a fixed list: `{1, 9, 11, 13, 16, 17, 26, 33, 40, 42, 45, 62, 67}` (`main:src/nips/nip11.c:22`).
- NIP-67 lives in a plugin (`main:src/nips/nip67.c:18-54`); NIP-45 is exact-count only (`main:src/nips/nip45.c:13-30`).
- Build: `gcc -std=c99 -Wall -Wextra -Wpedantic nob.c -o nob.exe; .\nob.exe` (Windows default) or `nob linux`; output is `build/main` (`main:src_build/nob_linux.c:20`, `main:src_build/nob_win.c:20`). The README claims `build/nostrogotho.exe` and `thirdparty/install` + OpenSSL (`main:README.md:190-193`), neither of which matches the build scripts.
- Tests: four C files in `tests/` (`test_crypto.c`, `test_json_util.c`, `test_sha256.c`, `test_storage.c`) and no test target in `src_build/nob_linux.c` or `nob.c`. No CI configuration in the tree.
- Windows and Linux are both buildable by target selection (`main:nob.c:9-12`, `:63-80`); Windows links `-lbcrypt -lws2_32 -lwinpthread` (`main:src_build/nob_win.c:68`), Linux links `-lpthread -lm -ldl` (`main:src_build/nob_linux.c:68`).
- `main` has **no config file**. Configuration is CLI flags plus environment variables (`main:README.md:74-83`).

This baseline matters because both branches are *additive-plus-refactor* relative to it, not rewrites of each other.

---

## 3. `usockets`

### 3.1 Dependency and transport

`usockets` replaces Mongoose with an in-tree WebSocket server:

- `thirdparty/usockets` is uSockets `166a048`, epoll backend only, SSL/QUIC/io_uring/libuv sources removed, built with `-DLIBUS_NO_SSL`; TLS is delegated to nginx (`usockets:thirdparty/VENDOR.md:7`, `:13-17`).
- One local patch: `us_set_listen_backlog()` and process-wide `us_listen_backlog` replace upstream’s hard-coded `listen(fd, 512)` (`usockets:thirdparty/VENDOR.md:18-25`; call site `usockets:src/ngws/ngws.c:376`).
- `ngws` supplies TCP/HTTP upgrade, RFC 6455 framing, corked `writev`, and the NIP-11 HTTP response (`usockets:src/backend_ngws.c:1-33`).
- Platform contract is explicit: ISO C99 compiled as `gnu99`, POSIX.1-2008, GCC/Clang atomics and builtins, pthreads (`usockets:PLATFORM.md:6-16`). Windows is not a supported target: `src_build/nob_win.c` is an error stub (`usockets:src_build/nob_win.c:7-18`), despite the README’s Windows quick-start (`usockets:README.md:48-62`).

### 3.2 Runtime topology

The thread layout is documented in `backend_ngws.c`:

- **I/O loops** (`io_threads`, `NG_IO_THREADS`, default = usable CPUs): each loop owns a uSockets loop and a listener on the same port via `SO_REUSEPORT`; they do no protocol work (`usockets:src/backend_ngws.c:15-24`; `usockets:src/ngws/ngws.c:370-404`). The `SO_REUSEPORT`/`SO_REUSEADDR` options come from vendored `bsd.c` (`usockets:thirdparty/usockets/src/bsd.c:509-526`).
- **Workers** (`workers`, `NG_WORKERS`, default = CPUs): each connection is pinned to one worker by `id % W`; that worker owns its protocol state, subscriptions, JSON parse, signature verification, REQ queries on its own read-only SQLite connection, and broadcast matching (`usockets:src/backend_ngws.c:19-23`).
- **Writer**: exactly one thread owns the only read-write SQLite connection and commits in batches (`usockets:src/ngb_writer.h:1-23`). A separate checkpointer issues PASSIVE WAL checkpoints every 250 ms (`usockets:src/ngb_writer.h:17-18`).
- Cross-thread traffic is batched: loop→worker messages are queued per worker and pushed with one lock/signal per iteration; worker/writer→loop output uses a thread-local outbox per loop (`usockets:src/backend_ngws.c:27-30`, `usockets:src/ngb_outbox.h:1-32`).
- Shutdown order is explicit: loops stop → writer/checkpointer drain → workers drain → core shutdown (`usockets:src/backend_ngws.c:32-33`). `ngws_server_run` blocks the caller; SIGINT/SIGTERM are blocked before threads start and unblocked on the caller after the loop threads exist (`usockets:src/ngws/ngws.c:396-403`; commit `4ba90b6`).
- Loop/worker sets are 64-bit masks with static asserts (`usockets:src/backend_ngws.c:66-68`).

### 3.3 Connection and dispatch

The protocol core is transport-neutral by construction:

- `relay_conn_t` is an opaque handle; the core and all NIP plugins use only `relay_conn_send`, `relay_conn_send_event`, `relay_conn_close`, `relay_conn_peer`, and per-connection slots (`usockets:src/relay_conn.h:4-60`).
- `relay_core` is the Nostr engine: `relay_core_on_open` / `_on_message` / `_on_close`, `relay_core_commit_event`, `relay_core_send_ok`, timers, and sharded broadcast. Protocol state is sharded by connection; the writer alone performs kind dispatch/storage writes (`usockets:src/relay_core.h:4-27`, `:36-82`).
- The backend adapter `backend_ngws.c` maps ngws callbacks: `on_open` (`:150`), `on_message` (`:221`), `on_close` (`:242`), `server_run` (`:265`), read-pause/resume (`:181-240`), admission/shedding (`:98-128`).
- Dispatch is `json_lite`-based: `relay_core_on_message` parses a JSON array and calls `handle_req` / `handle_event` (`usockets:src/relay_core.c:867-886`); `handle_req` at `:648`; `query_events` at `:521`; `handle_event` at `:771`.
- Broadcast bodies are immutable refcounted `relay_body_t` objects serialized once and framed per subscription with zero copies (`usockets:src/relay_conn.h:36-47`).
- The outbox uses a pool of 32 KiB chunks (`OUTTASK_BASE 32768`), capped at 2 MiB retained; oversized records get exact allocations (`usockets:src/ngb_outbox.c:36-43`).

### 3.4 Storage and durability

`storage.c` is split into a backend interface plus implementation files:

- `storage.h` defines a per-thread connection contract: workers open read-only WAL connections; exactly one writer opens read-write; the checkpointer has its own connection (`usockets:src/storage.h:16-29`).
- `send_records(sender, sub, filters, count, do_count, out_count, out_more)` streams events through a callback and reports `out_more` when a filter matched beyond its effective limit (`usockets:src/storage.h:244-276`). `count_hll` computes a 256-register HLL for one eligible filter (`usockets:src/storage.h:278-282`).
- Durable outcomes are typed: `STORAGE_PUT_INSERTED`, `_DUPLICATE`, `_TOMBSTONED` (NIP-09), `_VANISHED` (NIP-62), `_FAILED` (`usockets:src/storage.h:36-43`).
- NIP-62 records `(pubkey, until)` durably in a `vanished` table via `storage->vanish` (`usockets:src/storage.h:193-207`); re-publication after a vanish is refused at insert time.
- Implementations: `storage_sqlite.c` (764 lines), `storage_query.c` (331), `storage_read.c` (525), `storage_write.c` (727), plus `storage_vfs.c` for WAL write-coalescing. The memory tag index (`memidx.c`) or SQLite tag table is selected by `tag_index`; NIP-50 uses an FTS5 external-content table with `bm25` ranking (`usockets:NIPS.md:16`, `:25`; `usockets:src/storage_query.c:263-321`).
- Verified durability: `tools/fsync_check/` traces WAL `fdatasync` before OK; `NIPS.md` records 2400/2400 OKs covered and 0 violations in both coalescing modes (`usockets:NIPS.md:44-52`).

### 3.5 Config, CLI, limits

- `src/ng_config.c` is a single strict key table with per-key kind, range, and `offsetof` target (`usockets:src/ng_config.c:89-120`). Keys include `db_sync`, `io_threads`, `workers`, `listen_backlog`, outbound/queue budgets, NIP-11 identity, limits, `relay_secret_key_file`, `tag_index*`, `search`, rate limits, bans, and `trusted_proxies`.
- Runtime config is `./nostrogotho.conf`, or `--config path` (required when explicitly selected) (`usockets:README.md:195-196`; `usockets:src/main.c:33`, `:185`). CLI keeps `-database/--db`, `-port/--port`, `-service-url`, `--debug`, `--config`, `--help`, plus the legacy `-min-pow` and `-created-at-{lower,upper}-limit` overrides (`usockets:src/main.c:167-198`).
- Environment overrides remain for `NG_IO_THREADS` and `NG_WORKERS` (`usockets:src/backend_ngws.c:73-75`).
- Rate limits are GCRA per IP and per pubkey, with IPv6 keyed per `/64`; bans load once at startup; `trusted_proxies` selects the client IP from `X-Forwarded-For`/`X-Real-IP` (`usockets:NIPS.md:31`; commit `f7846d6`).

### 3.6 NIP model

- Every `src/nips/nipXX.c` self-registers a `nip_plugin_t` from an `__attribute__((constructor))`; being compiled is the only opt-in (`usockets:src/nips/nip_plugin.h:18-43`, `:149-154`).
- Hooks are connection-pointer based: `init`, `on_connect`, `on_disconnect`, `on_message`, `accept_publish`, `can_deliver`, `accept_query`, `count_hll_offset`, `eose_auth_hint`, `build_count`, `timer`, `info_document` (`usockets:src/nips/nip_plugin.h:77-147`).
- Threading contract is explicit: `on_connect`/`on_message`/`can_deliver`/`eose_auth_hint`/`build_count` run on the connection’s worker shard; kind handlers and timers run on the writer; `info_document` runs once on the main thread (`usockets:src/nips/nip_plugin.h:32-42`).
- NIP-29 is a 700-line plugin gated on `relay_secret_key_file` (`usockets:src/nips/nip29.c:699`; commit `cd73744`, later slices `6ec0dbe`, `0dc4ea3`, `63bf842`). NIP-43 is a 234-line plugin gated on `nip43 = 1` plus a relay key (`usockets:src/nips/nip43.c:234`; commit `6b8f91d`).
- NIP-26 is removed: delegation tags are ordinary tags, no delegation verification, no delegator matching (`usockets:src/nips/` has no `nip26.c`; commit `e822225`).
- NIP-67 is **not** a plugin. The `nip67.c`/`nip67.h` files are deleted, and completeness hints are emitted inside `query_events` (`usockets:src/relay_core.c:566-588`; commit `fe947c5` and the later removal in `2b3870b`).
- NIP-70 is folded into `nip42.c` (protected `["-"]` publish gating plus repost-embedding rejection), not a standalone file (`usockets:src/nips/nip42.c:165-193`).
- NIP-50 is implemented in the storage query layer rather than a NIP file (`usockets:src/storage_query.c:263-321`).

### 3.7 Wire behavior

- **EOSE / NIP-67**: always `["EOSE", sub, [...]]`. The array may contain `auth`, and contains `more` if a filter exceeded its effective limit or the reply byte budget dropped rows; otherwise `finish`, except it is suppressed for live-only (`limit:0`) queries or render failure (`usockets:src/relay_core.c:566-590`). This is a conditional variant of the always-hinted form.
- **COUNT / NIP-45**: `{"count":N}` plus an optional 512-hex-character `hll` field when the filter is eligible (`usockets:src/nips/nip45.c:15-37`; `usockets:src/storage.h:278-282`).
- **CLOSED / OK reasons**: `invalid:`, `error:`, `rate-limited:`, `blocked:`, `auth-required:` prefixes, with specific messages such as `error: query too complex (see NIP-11 limitation)` and `error: server unavailable (out of memory)` (`usockets:src/relay_core.c:540-545`; `usockets:src/nips/nip42.c:192-193`).
- **NIP-62**: durable tombstone. A vanish records `(pubkey, until)`; later inserts by that pubkey at or after `until` return `STORAGE_PUT_VANISHED` (`usockets:src/storage.h:41`, `:198-207`; `usockets:src/nips/nip62.c:33-38`).
- **Filter IDs/authors**: exact 64-hex for both IDs and authors. The only 8-hex prefix handling is for NIP-29 `previous` references, not filters (`usockets:src/nips/nip29.c:559-571`).

### 3.8 Build, test, OS

- Bootstrap: `gcc -std=c99 -Wall -Wextra -Wpedantic nob.c -o nob.exe`, then `./nob` (`./nob linux` on Linux). Documented alternative: `cc -o nob nob.c && ./nob` (`usockets:README.md:181-187`).
- Outputs: `build/main`, `build/ngload`, `build/ngws_bench_server` (`usockets:README.md:184`).
- Knobs: `NG_OPT` (default `-O3 -march=native -flto=auto`), `NG_SAN=address|thread` (`-O1 -g -fsanitize=...`), `NG_PGO=gen|use`, `NG_WERROR=1`, `NG_TOOLS_ONLY=1` (`usockets:src_build/nob_linux.c:37-50`, `:103-117`).
- C tests: `tools/run_ctests.sh` globs `tests/test_*.c` (13 files at this ref) and treats a non-zero exit or a `^FAIL` line as failure (`usockets:tools/run_ctests.sh:1-19`).
- Functional suites: `tools/run_all_tests.sh [binary]` runs core/ws/dedupe/config/NIP-13/listen-backlog/overload/NIPs in both tag-index modes/durability/follow-list/memidx-crash/RFC 6455/WS split fuzz. `PY` defaults to `/workspace/ngvenv/bin/python`, an environment-specific path (`usockets:tools/run_all_tests.sh:8-30`).
- OS: Linux/POSIX only (`usockets:PLATFORM.md:6-16`); `nob win` fails with a deliberate error (`usockets:src_build/nob_win.c:14-18`).
- CI: none.

### 3.9 Commit evidence

The branch’s own commit messages document the scale and the semantic choices:

> `ecaf2ab` — “uSockets backend (build/main_us): vendored uSockets, RFC6455 layer, IO/worker/single-writer threads; canonicalize tags for event id check; test_core.py”
>
> `00ec72f` — “relay: port to ngws, delete mongoose; shared broadcast bodies, subscription index, alloc-free tag checks, writer rollback, sanitizer builds; fix parse_tags_json leak”
>
> `fe947c5` — “NIP-67: EOSE completeness hints … storage binds LIMIT limit+1 and reports a row past any filter’s effective limit … as `more` … otherwise `finish` (not for limit:0 filters or unrenderable rows). `auth` when an unauthenticated kind-less filter had gift wraps withheld … ”
>
> `2b3870b` — “Store ids, pubkeys and sigs as BLOBs … drop delegation backfill migration, NIP-67 EOSE-hint plugin, build_eose hook and has_more plumbing (no compat)”
>
> `8991ee3` — “Config module: one key table, pure parsing, precise errors … main.c no longer parses config text … ”
>
> `4ba90b6` — “signals: block SIGINT/SIGTERM before any thread starts; ngws_server_run unblocks them in the caller once its loop threads exist … SIGTERM now shuts down cleanly like SIGINT”

`2b3870b` is especially important: it explicitly removes the `build_eose` hook and `has_more` plumbing, then `fe947c5` reintroduces NIP-67 inside the core. The branch therefore has no stable “EOSE builder” extension point for hot-reload to hook into.

---

## 4. `hot-reload`

### 4.1 What it retains

`hot-reload` keeps the `main` substrate:

- Mongoose remains the HTTP/WebSocket transport. `src/transport/server.c` is a 77-line adapter that calls `mg_mgr_init`, `mg_http_listen`, and `mg_mgr_poll` (`hot-reload:src/transport/server.c:8-76`).
- SQLite remains 3.8.7.1 with the monolithic `storage.c` (now 2,085 lines) plus a new `event_cache.c` (791 lines).
- `src/relay/relay.c` grows to 2,016 lines and remains Mongoose-typed: `handle_req`, `handle_event`, and `handle_message` all take `struct mg_connection *` (`hot-reload:src/relay/relay.c:1246`, `:1388`, `:1759`). `connection_session.h` includes `<mongoose.h>` and stores the `mg_connection` (`hot-reload:src/relay/connection_session.h:8`, `:38-48`, `:87`).
- The Windows target is real: `nob_win.c` builds, links `-lbcrypt -lws2_32 -lwinpthread`, and sets `MG_ENABLE_POLL=1` to avoid the Winsock `FD_SETSIZE=64` stall (`hot-reload:src_build/nob_common.h:173-186`).

What changes is the *policy boundary*.

### 4.2 Host/module split

The build defines the split explicitly:

> “Module = capabilities + stateless helpers. Host owns relay.c (event loop, dispatch), storage.c, nhr.c — never compiled into the module so a reload swaps only behavior, never sockets/SQLite/subs.” — `hot-reload:src_build/nob_common.h:215-217`

- Module sources (`NOB_MODULE_SOURCES`): `nhr_module.c`, `crypto.c`, `json_util.c`, `nostrogotho.c`, `log.c`, `relay/connection_session.c`, `relay/config.c`, `subscriptions/subscription_manager.c`, `protocol/protocol.c`, `protocol/parser.c`, `protocol/tag_iter.c`, `protocol/event_tags.c`, plus all NIP files (`hot-reload:src_build/nob_common.h:218-229`).
- Host sources (`NOB_HOST_SOURCES`): `main.c`, `crypto.c`, `storage.c`, `event_cache.c`, `nostrogotho.c`, `json_util.c`, `log.c`, `relay/relay.c`, `relay/connection_session.c`, `relay/config.c`, `relay/config_file.c`, runtime pools, `subscriptions/subscription_manager.c`, and the protocol files (`hot-reload:src_build/nob_common.h:231-247`). The hot host links **only** `nip_capability.c`, not the NIP implementations (`hot-reload:src_build/nob_common.h:319-325`).
- Module and host are rebuilt separately; module output is staging-built and atomically renamed to `build/nostrogotho.so|dll` (`hot-reload:src_build/nob_common.h:271-299`).

### 4.3 NHR ABI and lifecycle

- `NHR_ABI_VERSION` is `8`; `NHR_STATE_VERSION` is `1` (`hot-reload:src/nhr.h:33-43`). The version history records v5 removing `storage_delete_matching`, v6 removing composition toggles, v7 removing `modify_results`, and v8 adding `nip42_enabled` (`hot-reload:src/nhr.h:33-41`).
- The module exports exactly six symbols, generated from one macro list: `abi_version`, `init`, `shutdown`, `pre_reload`, `post_reload`, `register_capabilities` (`hot-reload:src/nhr.h:164-180`). `Nhr_Host` carries host services: send, storage insert/upsert/find, crypto verify/hash, connection lookup, NIP-42 session state, multi-pubkey auth, alloc/free (`hot-reload:src/nhr.h:54-162`).
- Lifecycle is `pre_reload -> shutdown -> unload -> fresh LOAD/ABI validation -> post_reload -> RUN` (`hot-reload:src/nhr.c:527-581`). `pre_reload` returns a versioned `Nhr_State`; the shipped module returns an empty state because all durable state is host-owned (`hot-reload:src/nhr_module.c:208-229`).
- The old image is unloaded before the candidate is loaded; if activation fails, the host attempts to load the previously published artifact as a rollback generation (`hot-reload:src/nhr.c:538-573`).
- `nhr_runtime_shutdown` calls the active module’s `shutdown` and closes the handle (`hot-reload:src/nhr.c:592-599`).
- The module registry deep-copies capability descriptors into host-owned heap, so the host can clear and re-register without retaining pointers into an unloaded image (`hot-reload:src/nips/nip_capability.h:38-56`).

### 4.4 Watch and reload path

- The watcher is a repeating Mongoose timer at **1000 ms**, armed only after `mg_mgr_init` (`hot-reload:src/relay/relay.c:904-910`).
- Change detection uses `stat` plus a 64-bit FNV-1a hash of the file contents, comparing mtime, size, and hash (`hot-reload:src/relay/relay.c:1875-1896`, `:1902-1919`).
- On change it builds a preflight candidate, validates ABI, then activates synchronously on the event-loop thread. `relay_hot_swap_capabilities` re-points the host registry at the new generation; old function pointers never survive (`hot-reload:src/relay/relay.c:1921-1942`, `:2010`).
- `nhr_runtime_load_generation` copies the candidate to `build/nhr_<pid>_<generation>.so|dll` before loading, so rebuilding the published artifact does not lock or overwrite the loaded image (`hot-reload:src/nhr.c:361-384`).
- POSIX uses `dlopen(path, RTLD_NOW | RTLD_LOCAL)` (`hot-reload:src/nhr_posix.c:12`); Windows uses `LoadLibraryA` (`hot-reload:src/nhr_windows.c:10`).
- Reload does not run module callbacks concurrently with dispatch: activation is synchronous in the timer (`hot-reload:src/relay/relay.c:1927-1932`).

### 4.5 Supervisor and build loop

`nob -hr` builds the module and host, starts the host with `--hot-reload --module build/nostrogotho.so|dll`, then watches inputs (`hot-reload:src_build/nob_common.h:423-440`, `:382-385`).

- Watched inputs are the module inputs plus the registry and the relay/protocol/subscription headers (`NOB_WATCH_PATHS`, `hot-reload:src_build/nob_common.h:253-269`); NIP add/remove/change is detected by directory scan (`:248-251`).
- On a change it debounces **100 ms × 3** while inputs are still moving, then rebuilds module-only (`hot-reload:src_build/nob_common.h:512-537`).
- A failed module build keeps the active image and retries (`hot-reload:src_build/nob_common.h:530-533`).
- If the host crashes (non-zero/signal death), the supervisor logs and restarts it; a clean exit 0 stops supervision (`hot-reload:src_build/nob_common.h:423-429`, `:464-478`).
- Ctrl-C/SIGTERM stops and reaps the child (`hot-reload:src_build/nob_common.h:431-433`).

### 4.6 Config and CLI

- Runtime config is `./config.json` by default; `--config path` selects another file; absent keys keep compiled defaults; unknown keys are warned after log verbosity is set (`hot-reload:src/main.c:54-61`; `hot-reload:src/relay/config_file.c:1-15`).
- `hot_reload.enabled` and `hot_reload.module_path` are config keys, defaulting to false and the platform module path (`hot-reload:src/relay/config.c:89-92`; `hot-reload:src/relay/config_file.c:414-426`).
- CLI adds `--hot-reload` and `--module path` alongside `--config`, `--db/-database`, `--port/-port`, `-service-url`, `--debug[=LEVEL]`, `-min-pow`, and timestamp limits (`hot-reload:src/main.c:54-61`, `:138-172`).
- This is a **different config schema and file name** from `usockets`’ `nostrogotho.conf`, and a different mechanism from `main`’s CLI/env-only configuration.

### 4.7 NIP model

`hot-reload` deletes the `nip_plugin_t` model and replaces it with capability tables:

- Ten capability types: lifecycle, connection, message intercept, publication policy, kind handler, delivery policy, query policy, maintenance, metadata, protocol response (`hot-reload:src/nips/nip_capability.h:63-74`).
- Connection hooks take an opaque `uintptr_t connection_id`, not a transport pointer (`hot-reload:src/nips/nip_capability.h:86-95`). Protocol-response hooks build EOSE/COUNT and supply `needs_auth_hint` and `send_auth_challenge` (`:138-148`).
- Each NIP is a single file with `NIP_REGISTER(name, caps)`; there are no per-NIP headers (`hot-reload:README.md:175`; e.g. `hot-reload:src/nips/nip45.c:54`, `nip67.c:61`).
- `nip_env.h` is the only surface NIP code may use for send/session/validation; it selects direct relay calls vs `Nhr_Host` shims in one `#ifdef` (`hot-reload:src/nips/nip_env.h:10-22`).
- NIP-11 builds `supported_nips` dynamically from capability names: `nip_registry_get_supported_nips` parses `nipNN-...`, deduplicates, and sorts 1–99 (`hot-reload:src/nips/nip_capability.c:348-392`; `hot-reload:src/nips/nip11.c:48-70`).
- Several added NIPs are **registration-only** advertisements: NIP-12 registers a kind-handler capability with NULL hooks (`hot-reload:src/nips/nip12.c:14-28`); NIP-20 registers NULL protocol-response hooks (`hot-reload:src/nips/nip20.c:14-30`). NIP-05/10 have real policy/serialization behavior (`hot-reload:src/nips/nip05.c:38-45`; `nip10.c:21-25`).
- NIP-26 is retained and verified, including in the module build (`hot-reload:src/nips/nip26.c:306`; `hot-reload:src/nhr_module.c:146-161`). This is the opposite decision from `usockets` (`e822225`).

### 4.8 Wire behavior

- **EOSE / NIP-67**: the plugin always appends `finish` or `more`, plus optional `auth` (`hot-reload:src/nips/nip67.c:21-36`). The subscription manager computes `has_more` from a per-filter `limit+1` fetch (`hot-reload:src/subscriptions/subscription_manager.c:309-314`) and calls `build_eose` (`:420-431`).
- **COUNT / NIP-45**: exact count only; the file says “no NIP-45 HLL/approximate” (`hot-reload:src/nips/nip45.c:8-9`, `:19-31`).
- **CLOSED reasons**: `error: invalid filter`, `error: too many subscriptions`, `error: server unavailable` (`hot-reload:src/relay/relay.c:1261`, `:1298`, `:1306`), plus `auth-required:` / `rate-limited:` / `blocked:` prefixes where applicable.
- **NIP-62**: deletes the author’s events and gift-wraps, but explicitly has no tombstone: “NIP-62 MUST prevent re-broadcast requires a tombstone (pubkey, vanish_at) checked in a …” (`hot-reload:src/nips/nip62.c:156`). Re-publication is therefore not blocked.
- **Filter IDs/authors**: exact 64-hex; prefixes are documented as rejected per NIP-01 (`hot-reload:README.md:207-210`).

### 4.9 Build, test, OS

- Bootstrap: same `nob.c` pattern; `.\nob.exe` on Windows or `./nob` on Linux. Default output `build/main(.exe)` (`hot-reload:src_build/nob_common.h:173-190`).
- Modes: `nob [win|linux] [-hr] [-test] [-test-only <suite>] [-bench] [-asan] [-- relay-args...]` (`hot-reload:nob.c:42-57`).
- `-hr` = build module + host and supervise; `-test` = build host, run registered C tests, then JS suites; `-test-only` accepts a C test name or JS suite name; `-bench`; `-asan` is Linux-only (`hot-reload:src_build/nob_common.h:331-359`; `nob.c:37-57`).
- 12 registered C tests in `nob_c_tests[]` (`hot-reload:src_build/nob_common.h:987-1026`): crypto, json_fuzz, nip_composition, nip28, hotreload, sha256, storage, json_util, runtime, crash, config, nip09.
- `tests/test_nip42_config.c` exists but is not registered in the table.
- JS suites are listed in `tests/suites.txt`: `test_auth.js`, `test_nip02.js`, `test_nip13.js`, `test_integration.js`, `test_hotreload_ws.js`, `test_nip28.js` (`hot-reload:tests/suites.txt`). Node 18+ is required; `tests/node_modules` is auto-installed (`hot-reload:tests/README.md:10-14`).
- `tests/test_hotreload.c` builds a real module, checks symbol loading and ABI handshake, flips policy, reloads, and verifies bad-ABI/missing-file refusal (`hot-reload:tests/test_hotreload.c:1-28`).
- OS: Windows and Linux. ASan/UBSan is Linux-only (`hot-reload:src_build/nob_common.h:331-337`). No CI.
- Hazard: `hot-reload`’s `.gitignore` ignores `tests/`, `config.json`, `build/`, `.opencode/`, `.context/`, and `.venv/` (`hot-reload:.gitignore:1-19`; `tests/` is line 16). Tracked tests remain tracked, but newly added test files are silently ignored.

### 4.10 Commit evidence

`hot-reload`’s 18 commits are far less legible than `usockets`’:

> `4fc72d0` — “Hotreloading test”
>
> `ac9882e` — “Hot-reloading test”
>
> `163a711` — “Refactor”
>
> `7c10487` — “Storage API refactor”
>
> `fda3c00` — “Just trust me bro”
>
> `24ceab3` — “stuff”
>
> `4386094` — “i forgot”

The substance is in the diff and in `tests/TEST_AUDIT_REPORT.md`, not in the history. This makes review-by-commit impossible and review-by-invariant necessary.

---

## 5. NIP comparison

### 5.1 File-level deltas

`usockets` vs `main` in `src/nips`:

- Added: `nip29.c` (700 lines), `nip43.c` (234).
- Removed: `nip26.c`/`.h`, `nip67.c`/`.h`, `nip13.h` (header inlined).
- Modified: `nip01`, `nip09`, `nip11`, `nip13`, `nip17`, `nip40`, `nip42`, `nip45`, `nip62`, `nip_event`, `nip_plugin`, `nip_template`.

`hot-reload` vs `main` in `src/nips`:

- Added (14): `nip05.c` (284), `nip10.c` (254), `nip12.c` (28), `nip18.c` (233), `nip20.c` (30), `nip25.c` (261), `nip28.c` (276), `nip32.c` (214), `nip38.c` (224), `nip51.c` (216), `nip70.c` (244), `nip88.c` (274), `nip_capability.c` (405), `nip_env.c` (142), plus `nip_capability.h`/`nip_env.h`.
- Removed: all other per-NIP headers (`nip01.h`, `nip09.h`, `nip11.h`, `nip13.h`, `nip17.h`, `nip40.h`, `nip45.h`, `nip62.h`, `nip67.h`), `nip_event.*`, `nip_plugin.*`.
- Modified: `nip01`, `nip09`, `nip11`, `nip13`, `nip17`, `nip26`, `nip40`, `nip42`, `nip45`, `nip62`, `nip67`, `nip_template`.

`usockets` vs `hot-reload` therefore has almost no shared NIP-file set except the baseline NIPs; each side has features the other lacks.

| Capability | `main` | `usockets` | `hot-reload` |
|---|---|---|---|
| NIP-01/09/11/13/17/40/42 | yes | yes | yes |
| NIP-16/33 aliases | advertised | advertised | implemented in `nip01.c` but **not advertised** |
| NIP-26 delegation | yes | **removed** | yes |
| NIP-05/10/12/18/20/25/28/32/38/51/70/88 | no | no | yes (12/20 registration-only) |
| NIP-29 groups | no | yes (700 lines, key-gated) | no |
| NIP-43 membership | no | yes (234 lines, key-gated) | no |
| NIP-45 HLL | no | yes | no (exact only) |
| NIP-50 search | no | yes (FTS5) | no |
| NIP-62 tombstone | no | yes (durable) | no (delete only) |
| NIP-67 hints | plugin | in `relay_core.c` | plugin |
| Rate limits / bans / trusted proxies | no | yes | no |

### 5.2 Advertised NIPs (NIP-11)

| Branch | `supported_nips` source | List |
|---|---|---|
| `main` | static array (`main:src/nips/nip11.c:22`) | `1, 9, 11, 13, 16, 17, 26, 33, 40, 42, 45, 62, 67` |
| `usockets` | static array + conditional 29/43/50 (`usockets:src/nips/nip11.c:29`, `:71-76`) | `1, 9, 11, 13, 16, 17, 29*, 33, 40, 42, 43*, 45, 50*, 62, 67, 70` |
| `hot-reload` | dynamic from capability names (`hot-reload:src/nips/nip11.c:48-70`; `nip_capability.c:352-392`) | `1, 5, 9, 10, 11, 12, 13, 17, 18, 20, 25, 26, 28, 32, 38, 40, 42, 45, 51, 62, 67, 70, 88` |

Consequences:

- `usockets` advertises 16, 33, and 67 even though there is no `nip16.c`, `nip33.c`, or `nip67.c`; those behaviors live in `nip01.c`, `nip01.c`, and `relay_core.c` respectively.
- `usockets` advertises 70 although there is no `nip70.c`; the behavior is in `nip42.c`.
- `hot-reload` does **not** advertise 16 or 33 even though `nip01.c` implements them (`hot-reload:src/nips/nip01.c:2`, `:90`, `:146`); its README table nevertheless lists 16 and 33 as supported (`hot-reload:README.md:218`, `:222`).
- `hot-reload`’s README says “implements 12 NIPs” (`hot-reload:README.md:154`) while its own list has 23 numbers and its second table has 15 rows (the 12 NIP-table rows plus 16, 33, and an `AC` WebRTC row). The dynamic list is the only mechanically derived claim.

### 5.3 Protocol entry points

| Layer | `main` | `usockets` | `hot-reload` |
|---|---|---|---|
| Transport | Mongoose in `server.c` | `ngws` + uSockets | Mongoose in `transport/server.c` |
| Message parse | `json_util` in `server.c` | `json_lite` in `relay_core.c` | `protocol/parser.c` + `protocol/protocol.c` |
| Dispatch | `server.c` | `relay_core_on_message` (`relay_core.c:867`) | `handle_message` (`relay.c:1759`) |
| REQ/COUNT | `server.c` | `handle_req` (`relay_core.c:648`) | `handle_req` (`relay.c:1246`) |
| EVENT | `server.c` | `handle_event` (`relay_core.c:771`) | `handle_event` (`relay.c:1388`) |
| Subscription state | `server.c` | `relay_core` shard + writer | `subscriptions/subscription_manager.c` |
| Storage | `storage.c` | `storage_*.c` split | `storage.c` + `event_cache.c` |

The two branches do not share a protocol-message type. `usockets` passes `json_value_t *` into handlers; `hot-reload` has `protocol_message_t` with typed payloads. A merge that keeps both dispatch paths would need an adapter at the message boundary, not just at the transport boundary.

### 5.4 Wire-semantic deltas

| Behavior | `usockets` | `hot-reload` | Compatibility note |
|---|---|---|---|
| EOSE shape | `["EOSE", sub, hints]` always; `finish` suppressed for live-only/render failure (`relay_core.c:566-590`) | `["EOSE", sub, hints]` always; `finish`/`more` always present (`nip67.c:21-36`) | Both are 3-element when hints are present; clients that expect plain NIP-01 `["EOSE", sub]` already see a non-baseline shape in both |
| EOSE `more` source | storage `out_more` = limit+1 probe or byte-budget drop (`storage.h:260-262`; `relay_core.c:576`) | per-filter limit+1 in subscription manager (`subscription_manager.c:309-314`) | Same intent, different owner |
| COUNT | count + optional HLL (`nip45.c:15-37`) | count only (`nip45.c:8-9`, `:19-31`) | HLL is additive but must not be advertised on hot’s exact-only path |
| CLOSED reasons | `invalid:`, `error:`, `rate-limited:`, `blocked:`, `auth-required:` | `error: invalid filter`, `error: too many subscriptions`, `error: server unavailable`, auth prefixes | Client-visible strings differ; tests assert some exact strings |
| NIP-62 re-publish | refused via `vanished` table (`storage.h:198-207`) | allowed; no tombstone (`nip62.c:156`) | Behavior difference, not just formatting |
| NIP-26 | removed (`e822225`) | retained and verified (`nip26.c:306`; `nhr_module.c:146-161`) | A merged NIP set must decide whether delegation is honored |
| Filter IDs/authors | exact 64-hex; 8-hex only for NIP-29 `previous` (`nip29.c:559-571`) | exact 64-hex; prefixes rejected (`README.md:207-210`) | No filter-prefix delta |
| NIP-70 | folded into `nip42.c:165-193` | separate `nip70.c` | Same policy, different plug-in point |

### 5.5 Test coverage drift

| Area | `usockets` | `hot-reload` |
|---|---|---|
| C runner | `tools/run_ctests.sh` glob; 13 files | `nob -test`; 12 registered files |
| NIP coverage in C/Python/JS | `tests/test_nips.py` sections: `tags`/`limit0`/`limits`/`complexity`/`okreasons` (NIP-01), `nip11`, `nip17` (AUTH/NIP-42 paths), `nip26`, `nip29`/`nip29b`, `nip43`, `nip45`, `nip50`/`nip50b`, `nip62` (incl. NIP-09 delete), `nip67`, `nip70`, `ratelimit`, `xff`; no dedicated NIP-09/42 sections | `test_integration.js` covers 01, 09, 40, 42, 45; `test_nip02.js`, `test_nip13.js`, `test_nip28.js`, `test_auth.js`; no JS coverage for 05/10/12/18/20/25/32/38/51/70/88 |
| Hot-reload | none | `test_hotreload.c` + `test_hotreload_ws.js` + `tests/hotreload_live_smoke.js` |
| NIP-29/43 | `test_nips.py` sections `nip29`, `nip29b`, `nip43` | none |
| NIP-50 | `test_nips.py` `nip50`, `nip50b` | none |
| NIP-62 durability | `test_nips.py` `nip62` across SIGKILL restart | `test_integration.js` expiry/deletion, no tombstone test |
| Windows | impossible (no target) | C tests + JS suites run via `nob win -test` |
| CI | none | none |

The hot side’s extra NIPs are largely untested relative to their surface: 11 of the 12 added NIP implementation files have no dedicated JS/C suite (only NIP-28 does), and two of those files are registration-only. The usockets side has broad Python coverage but no Windows and no automated CI.

---

## 6. Overlap and semantic conflicts

### 6.1 Overlap inventory

Computed exactly as:

```
git diff --name-status cd3dbbf usockets -- . ':!thirdparty'
git diff --name-status cd3dbbf hot-reload-local -- . ':!thirdparty'
```

Result: **48 paths** are touched by both branches. The full list is in Appendix A. Class counts:

| Class (usockets / hot) | Count | Examples |
|---|---|---|
| modify / modify | 26 | `.gitignore`, `README.md`, `src/main.c`, `src/crypto.*`, `src/json_util.*`, `src/nostrogotho.*`, `src/storage.h`, `src_build/nob_linux.c`, `src_build/nob_win.c`, shared NIPs, `tests/test_crypto.c`, `tests/test_json_util.c`, `tests/test_storage.c` |
| modify / delete | 13 | `INDEX.md`, `NOSTR_COMPATABILITY.md`, `QUICKSTART.md`, `docs/creating_nip_plugin.md`, `src/server.h`, `src/nips/nip_event.*`, `src/nips/nip_plugin.*`, `src/nips/nip01.h`, `nip11.h`, `nip45.h`, `test_nip13.py` |
| delete / delete | 5 | `src/server.c`, `src/nips/nip13.h`, `src/nips/nip67.h`, `src_build/nob_configed.c`, `test_ws2.py` |
| delete / modify | 4 | `src/storage.c`, `src/nips/nip26.c`, `src/nips/nip26.h`, `src/nips/nip67.c` |

There are no `add / add` collisions: the two branches add disjoint file sets. This is the one structural advantage: new files do not conflict textually; the conflict is in the shared core and build entry points.

### 6.2 The transport conflict (central)

`hot-reload`’s core is Mongoose-shaped; `usockets`’ core is transport-neutral. This is not a naming difference:

- `hot-reload:src/relay/relay.c` has 64 `mg_` references and `handle_req(relay_t *, struct mg_connection *, ...)` signatures (`:1246`, `:1388`, `:1759`).
- `hot-reload:src/relay/connection_session.h:8` includes `<mongoose.h>`; `connection_session_create` takes both `uintptr_t connection_id` and `struct mg_connection *` (`:38-39`), and exposes `connection_session_get_mg_connection` (`:87`).
- `usockets:src/relay_core.c` has zero `mg_` references; all connections are `relay_conn_t *` (`usockets:src/relay_core.h:4-27`).
- `usockets` deletes `src/server.c` but **modifies** `src/server.h` (it keeps the header as a thin interface); `hot-reload` deletes both, moving the loop into `src/transport/server.c` (77 lines) and the protocol into `src/relay/relay.c`.

Consequence: the upper half of hot’s NIP ABI (`uintptr_t` connection IDs, `nip_env` send/session shims) is already transport-agnostic. The lower half (session lookup, `mg_ws_send`, `mg_mgr_poll`, wakeups) is not. Any integration has to choose whether hot’s host-module boundary is re-implemented over `relay_conn_t` or whether the Mongoose transport is retained. There is no third option in the current code.

### 6.3 The NIP extension-model conflict

Both branches claim to make NIPs “drop-in files”, but the interfaces are incompatible:

| Aspect | `usockets` `nip_plugin_t` | `hot-reload` `nip_capability_t` |
|---|---|---|
| Registration | `__attribute__((constructor))` + `nip_plugin_register` (`nip_plugin.h:18-43`, `:149-151`) | `NIP_REGISTER(name, caps)` static table (`nip_capability.h:312`; e.g. `nip45.c:54`) |
| Connection argument | `relay_conn_t *` (`nip_plugin.h:99-132`) | `uintptr_t connection_id` (`nip_capability.h:86-95`) |
| Hook set | flat `nip_plugin_t` fields (`nip_plugin.h:77-147`) | tagged capability structs, 10 types (`nip_capability.h:63-74`) |
| Shutdown | none | `shutdown` lifecycle hook (`nip_capability.h:81-84`) |
| State transfer | process-global/per-connection slots (`relay_conn.h:56-60`) | `Nhr_State` versioned blob (`nhr.h:45-49`) |
| EOSE/COUNT | `build_count` + core-owned EOSE (`nip_plugin.h:134-136`; `relay_core.c:566-590`) | `build_eose` + `build_count` capability (`nip_capability.h:138-148`) |
| Kind handling | `kinds[]` ranges + `on_event` (`nip_plugin.h:85-94`) | `handles_kind` + `process_event` (`nip_capability.h:103-112`) |
| Threading | hooks on worker shard / writer / main documented (`nip_plugin.h:32-42`) | composition runs where the host calls it; module reload on loop thread (`relay.c:1927-1932`) |

A merged tree cannot have both registries as the source of truth. Either the merged NIPs are `nip_plugin_t` providers (and hot’s module wrapper adapts them), or they are `nip_capability_t` providers (and usockets’ plugin registry is replaced). The `nip_event.*`/`nip_plugin.*` files are delete/modify conflicts, so this is visible even at the file level.

### 6.4 The storage conflict

`storage.h` is a modify/modify overlap and the APIs are not source-compatible:

- `usockets`: streaming `send_records` callback; `do_count` + `out_count` + `out_more`; `count_hll`; per-thread connection contract (`usockets:src/storage.h:16-29`, `:244-282`).
- `hot-reload`: materialized `find_events(scope, **out_events, *out_count)` returning caller-owned arrays; `count_events(scope, *out_count)`; `delete_events(scope, *out_deleted)`; transaction variants (`hot-reload:src/storage.h:250-284`).
- `usockets` adds `STORAGE_PUT_*` outcomes including `_TOMBSTONED` and `_VANISHED` (`usockets:src/storage.h:36-43`); `hot-reload` uses `storage_insert_result_t` / `storage_put_t` with different fields.
- Diffstat: `usockets` changes `storage.h` by +149/−28; `hot-reload` by +331/−100.

Hot’s NIPs iterate materialized arrays. Usockets’ core streams and bounds memory. Porting hot’s NIPs to the streaming API is not a rename; porting usockets’ streaming semantics into hot’s NIPs changes their control flow and error behavior.

### 6.5 The config conflict

Three incompatible configuration models:

| Branch | File | Parser | Hot-reload keys |
|---|---|---|---|
| `main` | none | CLI + env (`README.md:74-83`) | none |
| `usockets` | `nostrogotho.conf` | strict key table, range-checked (`ng_config.c:89-120`) | none |
| `hot-reload` | `config.json` | targeted key scanner, nested scopes (`config_file.c:1-15`) | `hot_reload.enabled`, `hot_reload.module_path` (`config_file.c:414-426`) |

A merge must pick a schema and a parser; keeping the hot-reload feature requires adding its two keys (or their equivalent) to whichever schema wins. `usockets`’ `ng_config.c` is the only implementation with a single key table and uniform error reporting; `hot-reload`’s loader is the only one with nested JSON scopes.

### 6.6 Build, test, and docs conflicts

- Both rewrite `src_build/nob_linux.c` and `src_build/nob_win.c`; `usockets` keeps per-target logic in those files, `hot-reload` moves shared logic to a new `src_build/nob_common.h` (not present on `main` or `usockets`).
- Both rewrite `src/main.c` for their respective CLI/config model.
- Both edit `README.md`, `INDEX.md`, `NOSTR_COMPATABILITY.md`, `QUICKSTART.md`, and `docs/creating_nip_plugin.md`; `hot-reload` deletes four of them.
- Test entry points are disjoint: shell scripts + Python (usockets) vs `nob -test` + Node (hot).
- `tests/test_crypto.c`, `tests/test_json_util.c`, and `tests/test_storage.c` are modify/modify; their assertions encode different API assumptions.
- `src_build/nob_configed.c` is delete/delete: both branches abolish the `main` two-stage config generator, for different reasons (usockets replaces it with `ng_config`, hot replaces it with `config.json` + direct host build).

---

## 7. Build / test / OS / dependency matrix

| Dimension | `main` | `usockets` | `hot-reload` |
|---|---|---|---|
| Bootstrap | `gcc -std=c99 -Wall -Wextra -Wpedantic nob.c -o nob.exe` | same, or `cc -o nob nob.c` | same |
| Default target | auto (`win` on Windows, `linux` otherwise) (`nob.c:31-39`) | Linux only; `nob win` errors (`nob_win.c:14-18`) | auto; `win` and `linux` both build (`nob_common.h:171-197`) |
| Main artifact | `build/main(.exe)` | `build/main` | `build/main(.exe)` |
| Extra artifacts | none | `build/ngload`, `build/ngws_bench_server` | `build/nostrogotho.so|dll`, `build/main_asan` |
| Build config | `build/config.h` generated by `nob.c:46-61` | `nostrogotho.conf` runtime; no generated config | `config.json` runtime; no generated config |
| Transport | Mongoose | uSockets + `ngws` | Mongoose |
| TLS | reverse proxy (README) | reverse proxy; `-DLIBUS_NO_SSL` (`VENDOR.md:17`) | reverse proxy |
| SQLite | 3.8.7.1 | 3.54.1 | 3.8.7.1 |
| secp256k1 | gitlink `a9a61831` | in-tree tree at `a9a61831` | gitlink `a9a61831` |
| Mongoose | gitlink `140fa6c` | removed | gitlink `140fa6c` |
| NIP discovery | glob `src/nips/*.c` (`nob_linux.c:48-65`) | glob `src/nips/*.c` (`nob_linux.c:17-35`) | glob `src/nips/*.c` into module; host links registry only (`nob_common.h:302-325`) |
| C tests | 4 files; no target | `tools/run_ctests.sh`; 13 files | `nob -test`; 12 registered |
| Functional tests | none automated beyond 4 C files | `tools/run_all_tests.sh`; Python | `nob -test`; Node suites |
| Sanitizers | none | `NG_SAN=address|thread` | `nob -asan` (Linux only) |
| PGO | none | `NG_PGO=gen|use` | none |
| Windows | yes | no | yes |
| CI | none | none | none |
| Hot reload | no | no | yes (`nob -hr`) |

---

## 8. Documentation drift and source-of-truth hazards

These are not cosmetic: each one misstates a contract that a merge would have to preserve.

**`main`**

- Claims Windows as the current target and `build/nostrogotho.exe`, `thirdparty/install`, and OpenSSL (`main:README.md:5`, `:190-193`). Actual build compiles Mongoose/SQLite/secp from `thirdparty/` directly, outputs `build/main`, links `-lpthread -lm -ldl` on Linux and `-lbcrypt -lws2_32 -lwinpthread` on Windows (`main:src_build/nob_linux.c:38-68`, `main:src_build/nob_win.c:38-68`).
- Links `IMPLEMENTATION.md`, `API_REFERENCE.md`, and `NOSTR.md`, none of which exist in the tree (`main:README.md:122-126`).
- NIP-11 list and README both omit later NIPs consistently for this baseline, but the README’s “13 NIPs” count includes 16/33 aliases.

**`usockets`**

- README says “targets Linux with GCC” (`usockets:README.md:6`) but also gives a Windows PowerShell quick build and `.exe` run (`:48-62`), contradicting `nob_win.c` (`:14-18`) and `PLATFORM.md:6-16`.
- NIP status table still says “13 NIPs”, lists NIP-26 as removed, and has a stale “Target supported_nips” line (`usockets:README.md:87-104`). The actual `nip11.c` list is `1, 9, 11, 13, 16, 17, 29*, 33, 40, 42, 43*, 45, 50*, 62, 67, 70` (`usockets:src/nips/nip11.c:29`).
- The “Protocol Modules” section lists `nip33` as a file that does not exist (`usockets:README.md:157`).
- `INDEX.md` and `NOSTR_COMPATABILITY.md` still reference `src/nips/nip67.c` and `nip67_build_eose_response(_ex)` (`usockets:INDEX.md:62`, `NOSTR_COMPATABILITY.md:161-168`), both removed. `NOSTR_COMPATABILITY.md:165` additionally claims plain `["EOSE", sub_id]`, which is the opposite of the implemented hint array.
- README links `IMPLEMENTATION.md`, `API_REFERENCE.md`, and `NOSTR.md`, none of which exist (`usockets:README.md:121-126`).

**`hot-reload`**

- README’s second NIP table lists 15 rows (12 NIP rows + 16/33 + `AC`) and still says “12 NIPs” (`hot-reload:README.md:154`, `:212-228`), while the dynamic NIP-11 list has 23 and omits 16/33 (`:173`).
- README’s tree section lists NIPs `01, 09, 11, 13, 17, 26, 28, 40, 42, 45, 62, 67` (`:34`), omitting the 11 added NIPs.
- README says “`server.c` owns the Mongoose event loop …” (`:232-238`), but `server.c` is deleted; the loop is `src/transport/server.c` and dispatch is `src/relay/relay.c`.
- README references `test_hotreload_integration.js`, `test_ws.js`, and `test_ws2.js` (`:103-105`), none of which exist in `tests/`.
- README links `QUICKSTART.md`, `API_REFERENCE.md`, `PLAN.md`, and `NOB_HOTRELOAD.md` (`:195-202`), none of which exist.
- `.gitignore` ignores `tests/` (`hot-reload:.gitignore:16`), so new tests are easy to lose.

A merge should not treat any of the three READMEs as an authoritative description of the other branches. The only reliable descriptions are the build tables and the source headers.

---

## 9. Decision inputs

**This section lists inputs only. It does not propose a merge order, a branch strategy, or a final architecture.**

### 9.1 What each branch uniquely contributes

`usockets`:

- A working epoll-based transport with no TLS dependency and a small vendored surface (`thirdparty/VENDOR.md`).
- A transport-neutral protocol core (`relay_conn_t`, `relay_core`) that is the only design in the tree that could host both a socket transport and a test harness without Mongoose.
- A sharded worker model with a single writer and a separate WAL checkpointer (`ngb_writer.h`).
- A streaming, bounded-memory query path with `out_more` (which directly supplies NIP-67 `more`).
- NIP-29 and NIP-43 implementations, NIP-50 FTS5 search, NIP-45 HLL, durable NIP-62 vanish, rate limits/bans/trusted proxies.
- A strict, table-driven config module with range checks.
- 13 C tests plus broad Python integration coverage.

`hot-reload`:

- A working, platform-portable module ABI (`NHR_ABI_VERSION 8`) with explicit lifecycle and rollback (`nhr.c:527-581`).
- A host/module split that keeps sockets, SQLite, sessions, subscriptions, and config in the host and reloads only policy (`nob_common.h:215-217`).
- A supervisor that rebuilds module-only, debounces, and restarts a crashed host (`nob_common.h:423-560`).
- A NIP surface that is already connection-ID-based at the module boundary (`nip_env.h:10-22`), which is a useful precedent for a transport-neutral ABI.
- 11 additional NIPs, including NIP-28 channels, NIP-51 lists, NIP-88 polls, and NIP-70 as a separate policy.
- Windows support and a single `nob -test` entry point for C + Node.
- A concrete hot-reload test that builds a real module and flips policy (`test_hotreload.c`).

### 9.2 What cannot coexist unchanged

1. **Two transport cores.** `relay.c`’s `struct mg_connection *` dispatch and `relay_core.c`’s `relay_conn_t` dispatch cannot both own the protocol path. One must be adapted or retired.
2. **Two NIP registries.** `nip_plugin_t` and `nip_capability_t` both claim to be the extension point. The delete/modify state of `nip_plugin.*` and the delete/modify state of `nip_event.*` make this a hard file-level conflict.
3. **Two storage contracts.** Streaming `send_records` and materialized `find_events` cannot both be the backend interface without a compatibility layer; the `storage.h` diff is +149/−28 vs +331/−100.
4. **Two config models.** `nostrogotho.conf` (strict key table) and `config.json` (nested scanner) cannot both define runtime options; the hot-reload keys exist only in the latter.
5. **Two NIP-11 claim sets.** The static curated usockets list and the dynamic hot capability list disagree on 16/33, 29/43/50, and the added social NIPs. A merged relay cannot advertise both without a rule for conditional claims.
6. **Two wire policies for the same NIP.** NIP-67 `finish` suppression, NIP-45 HLL, NIP-26 retention, and NIP-62 tombstone behavior are behavioral choices, not formatting.

### 9.3 Candidate reconciliation surfaces

These are the places where the code already exposes a seam that could be widened, without asserting that the work is small:

- **NIP ABI**: hot’s `uintptr_t connection_id` + `nip_env` shims is closer to usockets’ `relay_conn_t` than hot’s own `mg_connection` core. A merged NIP interface could keep the opaque-ID style and let the transport supply send/session/validate callbacks. Evidence: `hot-reload:src/nips/nip_env.h:10-22`; `usockets:src/relay_conn.h:4-60`.
- **Lifecycle**: hot’s six-symbol lifecycle (`abi_version`, `init`, `shutdown`, `pre_reload`, `post_reload`, `register_capabilities`) is independent of Mongoose except for the `Nhr_Host` service table (`nhr.h:164-180`, `:54-162`). The service table is where transport-specific calls enter.
- **Storage**: usockets’ `send_records` has an `out_more` flag and a callback boundary; hot’s NIPs need arrays. A merged interface could expose a scope-based `find_events` for NIP code and keep streaming for the core, but that duplicates query paths. Evidence: `usockets:src/storage.h:244-282`; `hot-reload:src/storage.h:250-284`.
- **Config**: usockets’ key table is extensible by adding rows; hot’s two keys (`hot_reload.enabled`, `hot_reload.module_path`) have no equivalent. If usockets’ config wins, those keys must be added; if hot’s JSON wins, the usockets keys need a migration. Evidence: `usockets:src/ng_config.c:89-120`; `hot-reload:src/relay/config_file.c:414-426`.
- **NIP-11**: hot’s registry-derived list is a mechanical function of registered capabilities; usockets’ list is curated and conditional. A merged relay could derive the list and apply usockets’ conditionals (29/43/50) as filters. Evidence: `hot-reload:src/nips/nip_capability.c:352-392`; `usockets:src/nips/nip11.c:71-76`.
- **Build**: hot’s `nob_common.h` and usockets’ per-target tables are both nob-based. A merged build could keep hot’s shared module/host split and add usockets’ sanitizer/PGO knobs, but the target matrix (Linux-only vs Windows) must be decided first.

### 9.4 Five unresolved questions

1. **What is the reloadable unit?** Hot’s module boundary excludes `relay.c`, `storage.c`, and the transport by design (`nob_common.h:215-217`). If the merged feature must hot-reload transport or storage changes, the boundary has to be redrawn; if only NIP policy reloads, the boundary can survive a transport port.
2. **Which transport is the product target?** `usockets` is Linux/POSIX-only and drops Mongoose (`PLATFORM.md:6-16`; `nob_win.c:14-18`). `hot-reload` supports Windows and depends on Mongoose (`nob_common.h:173-186`; `relay.c:1246`). Keeping both is a dual-backend design; keeping one invalidates the other branch’s platform claims.
3. **Which NIP ABI is authoritative?** `nip_plugin_t` is connection-pointer-based and has no shutdown/state transfer (`nip_plugin.h:77-147`); `nip_capability_t` is opaque-ID-based, typed, and has lifecycle/state (`nip_capability.h:63-148`). The choice determines whether existing NIP files compile unchanged.
4. **Does the merged relay need materialized query results?** Hot’s NIPs (NIP-05/10/18/25/28/32/38/51/70/88) are written against `find_events` arrays; usockets’ core is streaming with a byte budget (`storage.h:244-282`). Can those NIPs be ported to streaming without changing their observable behavior, or does the merged storage layer need both APIs?
5. **Which wire semantics are authoritative where the branches disagree?** NIP-67 `finish` suppression vs always-hinted, NIP-45 HLL vs exact-only, NIP-26 retained vs removed, NIP-62 tombstone vs delete-only. Each choice affects client-visible behavior and the NIP-11 claims; the branches cannot both be right.

---

## Appendix A — The 48 overlap paths

Legend: `U` = `usockets` status vs `main`; `H` = `hot-reload` status vs `main`. `M` = modified, `D` = deleted. No path is added by both branches.

| Path | U | H |
|---|---|---|
| `.gitignore` | M | M |
| `README.md` | M | M |
| `docs/creating_nip_plugin.md` | M | D |
| `INDEX.md` | M | D |
| `NOSTR_COMPATABILITY.md` | M | D |
| `QUICKSTART.md` | M | D |
| `src/crypto.c` | M | M |
| `src/crypto.h` | M | M |
| `src/json_util.c` | M | M |
| `src/json_util.h` | M | M |
| `src/main.c` | M | M |
| `src/nips/nip01.c` | M | M |
| `src/nips/nip01.h` | M | D |
| `src/nips/nip09.c` | M | M |
| `src/nips/nip11.c` | M | M |
| `src/nips/nip11.h` | M | D |
| `src/nips/nip13.c` | M | M |
| `src/nips/nip13.h` | D | D |
| `src/nips/nip17.c` | M | M |
| `src/nips/nip26.c` | D | M |
| `src/nips/nip26.h` | D | M |
| `src/nips/nip40.c` | M | M |
| `src/nips/nip42.c` | M | M |
| `src/nips/nip42.h` | M | M |
| `src/nips/nip45.c` | M | M |
| `src/nips/nip45.h` | M | D |
| `src/nips/nip62.c` | M | M |
| `src/nips/nip67.c` | D | M |
| `src/nips/nip67.h` | D | D |
| `src/nips/nip_event.c` | M | D |
| `src/nips/nip_event.h` | M | D |
| `src/nips/nip_plugin.c` | M | D |
| `src/nips/nip_plugin.h` | M | D |
| `src/nips/nip_template.c` | M | M |
| `src/nostrogotho.c` | M | M |
| `src/nostrogotho.h` | M | M |
| `src/server.c` | D | D |
| `src/server.h` | M | D |
| `src/storage.c` | D | M |
| `src/storage.h` | M | M |
| `src_build/nob_configed.c` | D | D |
| `src_build/nob_linux.c` | M | M |
| `src_build/nob_win.c` | M | M |
| `test_nip13.py` | M | D |
| `test_ws2.py` | D | D |
| `tests/test_crypto.c` | M | M |
| `tests/test_json_util.c` | M | M |
| `tests/test_storage.c` | M | M |

Note the delete/delete pair `src/server.c`: both branches remove it but replace it with different successors (`relay_core.c` vs `transport/server.c`). A textual merge would accept the deletion and silently leave whichever successor the merge target’s build expects.

---

## Appendix B — Verification notes

- Overlap counts and the table above were produced from `git diff --name-status` against `cd3dbbf`, excluding `thirdparty`.
- `usockets` is remote-only in the source repo; the analysis used the fetched `refs/heads/usockets` in the bare clone. Its commit count is `git rev-list --count cd3dbbf..usockets` = 117.
- `hot-reload` analysis used local `hot-reload-local` (`4386094`), not `origin/hot-reload` (`fda3c00`). The two differ; all hot citations are from `4386094`.
- Diffstats were produced by `git diff --shortstat` with and without `-- . ':!thirdparty'`.
- No source-repo refs, index entries, or working-tree files were changed. The only file written is this document.
