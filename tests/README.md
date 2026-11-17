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
| auth | `test_auth.js` | NIP-42 challenge and AUTH-event verification, including independent invalid fields and multiple authenticated pubkeys |
| nip02 | `test_nip02.js` | Kind-3 list round trips, replaceable-event ordering, `#p` queries, feed queries, and multi-author index behavior; numeric ceilings are relay policy |
| nip13 | `test_nip13.js` | Exact-work fixtures, including kind 3; minimum PoW and claimed-target enforcement are configured relay policy, not universal requirements |
| integration | `test_integration.js` | NIP-01 REQ/filter/CLOSED behavior, NIP-09 deletion, NIP-40 expiry, NIP-42 access policy, NIP-45 COUNT, plus relay-specific limits and persistence |
| hotreload_ws | `test_hotreload_ws.js` | Two module activations preserve an existing WebSocket and NIP-01 REQ/EOSE flow |
| nip28 | `test_nip28.js` | Signed channel events, round trips, and client hide/mute signals; distinguishes client recommendations from relay policy |

The registered JavaScript suites run through `nob -test` or
`npm --prefix tests run test:all`. The build-gate regression checks are separate
(`npm --prefix tests run test:build-gate`). Benchmarks, helpers, and the manual
smoke test are not part of the `-test` registry.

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
