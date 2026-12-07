# impl-S3 — `tests/test_auth.js` runnable/green under current behavior (AC-4)

Date: 2026-10-17. Agent role: implementer for slice **S3** only.
Spec: `specs/test-suite-refactor/spec.md` v6 — S3 entry (AC-4), §1 item 6, §3.4.
Handoff: one slice, RED→GREEN, no production changes, no nested agents, no git operations.

## Files changed

| file | change |
|---|---|
| `tests/test_auth.js` | S3 edits only (details below) |
| `.context/impl-S3.md` | this evidence artifact |

No other file was created or modified. In particular: no production/relay sources, no C tests, no
other JS tests, no hot-reload files, no runner/package files, no git commands.

The file was already `M` in the dirty working tree before this slice (in-progress refactor); the
edits below are the S3 delta on top of that state.

## What changed in `tests/test_auth.js` (S3 requirements)

1. **Imports fixed.** Added `signEvent` and `sleep` to the `./relay.js` import list. Removed the
   now-unused `Relay`, `pubkeyOf`, and `withAuthConn` imports (the latter pre-authenticates the
   connection before the callback, so it cannot be used to exercise a fresh challenge).
2. **Single runner.** Deleted `runAllTests()` and its top-level invocation; only `main()` runs
   once at module load. `main().catch(...)` still exits 1 on failure.
3. **Every AUTH event uses `relay.wsUrl`** (`testHappyPath`, the valid/second-pubkey AUTHs in
   `testWrongRelayUrl`, and the fresh-AUTH cases). The intentionally wrong URL in the negative
   case stays `wss://evil.example.com/`.
4. **`testMissingRelayTag` fixed.** It now signs a genuinely tagless event:
   `signEvent(sk, {kind: 22242, content: '', tags: [['challenge', first[1]]]})`. The old call
   passed a nested array as `authEvent`'s `relayTag` argument, producing
   `['relay', [['challenge', ...]]]` instead of no relay tag.
5. **Replay-accepted expectation dropped.** Removed the block that re-sent the same AUTH and
   asserted `ok[2] === true` ("idempotent, challenge retained"). AC-21 flips this in S13.
6. **Second-pubkey-same-challenge assertion kept** (unchanged intent): a second key signing the
   same challenge still gets `OK true` under today's relay (matches AC-22 both before/after S13).
7. **No-assertion synthetic/replay tests dropped**:
   - `testExpiredChallenge` — slept 2 s and then accepted either outcome (only logging); real
     TTL assertions arrive in S12.
   - `testReplayedChallenge` — asserted replay rejection, which does **not** hold against
     today's relay (replay rejection is S11/S13 work); its "new challenge" half was conditional
     with no assertion on the miss path.
8. **Kept the real negative assertions that hold today**: `testMalformedAuth` (empty tags →
   `OK false`) and `testMalformedAuthEvent` (wrong kind, no tags → `OK false`). Nothing else was
   weakened.

Final function set and runner: `testHappyPath`, `testWrongRelayUrl`, `testMissingRelayTag`,
`testMalformedAuth`, `testMalformedAuthEvent`; single `main()`.

## RED evidence (before the edit)

Command (repo root):

```
cmd /c "node tests/test_auth.js > %TEMP%\s3-red-auth.log 2>&1"
```

Exit code: **1**. Log (`C:\Users\ruizx\AppData\Local\Temp\s3-red-auth.log`):

```
=== Test: NIP-42 AUTH happy path ===
Starting relay: C:\SAP\GitHub\nostrogotho\build\main.exe -database C:\SAP\GitHub\nostrogotho\test_nostrogotho_7481.sqlite -port 7481 -service-url ws://127.0.0.1:7481

=== Test: NIP-42 AUTH happy path ===
Starting relay: C:\SAP\GitHub\nostrogotho\build\main.exe -database C:\SAP\GitHub\nostrogotho\test_nostrogotho_7481.sqlite -port 7481 -service-url ws://127.0.0.1:7481
Relay started
Connected to ws://127.0.0.1:7481
  Received AUTH challenge: b2ea75a1bf0c39dc
  Authentication successful
Relay stopped
FAIL: relay exited immediately with code 1
```

The two identical "AUTH happy path" banners with two simultaneous relay spawns on port 7481 are
the double-runner race (`runAllTests()` + `main()`); one relay loses the port bind and
`main().catch` exits 1. Behind that, the file also still had the unimported `signEvent`/`sleep`
uses, `withAuthConn` pre-authenticating before manual-challenge callbacks, the nested-array
"missing relay tag" event, and the contradictory replay expectations described in spec §1 item 6.

## GREEN evidence (after the edit)

Command (same as S3 verification):

```
cmd /c "node tests/test_auth.js > %TEMP%\s3-green-auth.log 2>&1"
```

Exit code: **0**. Key output (log `C:\Users\ruizx\AppData\Local\Temp\s3-green-auth.log`):

```
PASS: AUTH challenge happy path
PASS: NIP-42 wrong relay URL tests
PASS: NIP-42 missing relay tag rejection
PASS: NIP-42 malformed AUTH tests
PASS: Malformed AUTH rejection

=== All NIP-42 AUTH tests completed ===
```

Per-check output:

```
  Received AUTH challenge: d946e439fe11eef5
  Authentication successful
  Wrong-relay AUTH rejected
  Missing-relay AUTH rejected
  Correct AUTH accepted
  Second-pubkey AUTH accepted (multi-auth)
  AUTH missing relay tag correctly rejected
  Malformed AUTH rejected
  Malformed AUTH correctly rejected
```

Second consecutive run (`s3-green-auth-2.log`): exit **0**, same five `PASS:` lines.

## DB hygiene

- RED run left the `test_nostrogotho_7481` trio behind because `main().catch` called
  `process.exit(1)` while `withRelay` cleanup was still in flight. The GREEN run's normal
  `Relay.stop()` removed it; the post-GREEN recursive `*.sqlite*` listing shows **no**
  `test_nostrogotho_7481*` files.
- Pre-existing strays left untouched: `nostrogotho.sqlite`, `test_nostrogotho_7490*`,
  `test_nostrogotho_7491*`, `test_nostrogotho_7496*` (all predate this slice; 7490/7491/7496
  show pre-run mtimes).
- No new DB artifacts from this slice.

## AC mapping

- **AC-4 — `test_auth.js` green under current relay behavior: PASS.** One runner; imports fixed;
  every AUTH for the spawned relay uses `relay.wsUrl`; all remaining assertions hold today; no
  replay-refusal expectation.
- Incidental coverage (formally AC-14/15/20/22 in S11, matched but not claimed as closed here):
  wrong relay URL rejected without consuming the challenge, missing relay tag rejected, happy
  path `OK true`, different-pubkey AUTH over one challenge accepted.
- **AC-21 (replay rejection) intentionally not implemented** — S13's production change; the
  replay-accepted assertion was removed rather than inverted.

## Notes

- `sleep` is imported because S3's import-fix instruction names it, but the sleep-based synthetic
  expiry test was dropped, so it is currently unused. Removing the import is safe if a later
  slice prefers a lint-clean list.
- No broader command was required by S3 acceptance; `node tests/test_auth.js` is the verification.
  `nob -test` remains overall red at this position because S4–S10 are pending (expected).
- `withAuthConn` was deliberately not used: `relay.js` authenticates inside the helper before the
  callback, so tests that need to read the fresh `AUTH` challenge and retry failures must use
  `withRelay` + `relay.connect()` (or `connectAndAuth`, which is what the helper wraps).

## Risks

- S11 will restructure this file's function set; the two kept malformed-event tests
  (`testMalformedAuth`, `testMalformedAuthEvent`) are expected to be folded into
  `testAuthBadKind` / `testAuthMissingChallengeTag` then.
- Low: unused `sleep` import (see Notes).
