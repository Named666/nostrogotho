# Test Suite

The unit and integration suites run under one command, with each outcome
verified:

```
nob -test            # Windows and Linux (auto-detects)
nob win -test        # force target
```

`nob -test` builds the relay, builds and runs the registered C suites, then
runs the Node.js suites listed in `tests/suites.txt`. It fails if any suite
exits nonzero. No network or pre-running relay is needed; a C compiler and
Node.js 18+ must be on PATH. Missing `node_modules` is installed via
`npm --prefix tests install`.

The benchmark suites use `nob -bench`; `test_build_gate.js` is run separately
with `npm --prefix tests run test:build-gate`. The interactive
`hotreload_live_smoke.js` is intentionally not automated.

For a clean, zero-database-leak run across the full suite, use the OS wrapper:

```sh
bash scripts/run-tests.sh       # Linux/macOS
scripts\run-tests.cmd           # Windows
```

The wrappers bootstrap `nob` when needed, remove stale test databases, rebuild
the relay, run `nob -test`, and fail if any SQLite database appears during the run.

`nob -bench` builds the relay if needed and runs the two standalone benchmark
programs. These report throughput and latency; `test_bench_followlist.js` also
checks data integrity and relay-specific resource-limit behavior. Its 100 ms
feed timing is a benchmark target, not a NIP requirement. The social graph
benchmark is available separately with `npm --prefix tests run bench:social`.

```sh
nob -bench
nob -bench --quick
```

The hot-reload suite uses an ephemeral port and the `withRelay` helper. The
interactive `hotreload_live_smoke.js` remains manual.

## Suite coverage

The JavaScript suites are the protocol contract. They create and sign every
client event with `nostr-tools/pure`, then exercise the wire messages users
actually depend on: `EVENT` publication, `REQ`/`CLOSE` subscriptions, and the
relay responses `EVENT`, `EOSE`, `OK`, and `CLOSED`. NIP names below identify
the behavior under test; a numeric limit or admission rule is called out as
relay policy and must not be read as a NIP requirement.

### C (compiled to `build/test_<name>(.exe)`)

| Suite | File | Scope |
|---|---|---|
| crypto | `test_crypto.c` | SHA-256 vectors (including one million `a` bytes), canonical NIP-01 event serialization, Schnorr verification, NIP-26 delegation, and NIP-13 difficulty calculation |
| json_fuzz | `test_json_fuzz.c` | Deterministic structured robustness checks for JSON array, event, and filter parsing; not a complete NIP conformance suite |
| composition | `test_nip_composition.c` | Internal capability-composition rules with conflicting mock providers |
| nip28 | `test_nip28.c` | Kind-handler registration and relay-specific validation policy; NIP-28 itself adds no relay requirements |
| hotreload | `test_hotreload.c` + `hr_test_policy.c` | Module loading, ABI validation, policy swap, and loader failure cases |
| storage | `test_storage.c` | File-backed query, deletion, count, timestamp cutoff, and tag lookup behavior |
| json_util | `test_json_util.c` | JSON parser/builder boundary and regression cases |
| runtime | `test_runtime.c` | Event copying, validation/fanout workers, and runtime concurrency |
| crash | `test_crash.c` + `crash_fixtures.c` | Crash handlers and stack traces in isolated child processes |
| nip09 | `test_nip09.c` | Kind-5 deletion handler behavior against fake storage, including canonical address coordinates and timestamp cutoff |
| nip42_config | `test_nip42_config.c` | NIP-42 configuration parsing; wire authentication is covered in JS |

### JavaScript relay clients

All tests that act as Nostr clients build and sign events through `nostr-tools`
(`nostr-tools/pure`) in `tests/relay.js` or the signing worker. Do not hand-build
signed events or use another signing implementation for protocol client tests.

| Suite | File | Scope |
|---|---|---|
| auth | `test_auth.js` | NIP-42 challenge flow and AUTH-event field checks; signature validity is exercised by the relay's normal event verification path |
| nip02 | `test_nip02.js` | Kind-3 list round trips, replaceable-event ordering, `#p` queries, feed queries, and multi-author index behavior; numeric ceilings are relay policy |
| nip13 | `test_nip13.js` | Exact-work fixtures, including kind 3; minimum PoW and claimed-target enforcement are configured relay policy, not universal requirements |
| integration | `test_integration.js` | NIP-01 `EVENT`/`REQ`/`CLOSE`/`EOSE`/`CLOSED` flow, NIP-09 deletion, NIP-40 expiry, NIP-42 access policy, NIP-45 COUNT, plus relay-specific limits and persistence |
| hotreload_ws | `test_hotreload_ws.js` | Two module activations preserve an existing WebSocket and NIP-01 REQ/EOSE flow |
| nip28 | `test_nip28.js` | Signed channel events, round trips, and client hide/mute signals; authentication-gate coverage lives in `test_auth.js` and `test_integration.js` |

The registered JavaScript suites run through `nob -test` or
`npm --prefix tests run test:all`. The build-gate regression checks are separate
(`npm --prefix tests run test:build-gate`). Benchmarks, helpers, and the manual
smoke test are not part of the `-test` registry.

The registry is intentionally small. A test belongs here only when it proves a
client-visible event, request, subscription, or response defined by a NIP. C
tests may remain for internal helpers and policy modules, but they do not count
as client conformance coverage. NIP-02's large-list and resource-cap cases,
NIP-13's minimum-work checks, and NIP-28's channel admission checks are relay
policy tests; they supplement the NIP-01 wire flow rather than redefine it.

## Conventions for new tests

- One file per unit under test, `PASS:`/`FAIL:` lines, summary count,
  nonzero exit on any failure. `nob -test` trusts exit codes only.
- Nostr client simulations must use JavaScript `nostr-tools` or
  `@nostr/tools` to construct and sign events. Keep independent known-answer
  vectors for low-level crypto tests; do not verify an implementation only
  against itself.
- Fuzz targets stay deterministic (fixed seed) and fast (<60s default);
  print the failing input on violation.
- Mock policies over real composition functions, not re-implementations.
- Keep any fixed test ports clear of the other suites, and always stop
  spawned relays in a `finally` block.
