# S4 — Make `test_nip13.js` green (AC-5)

Spec: `specs/test-suite-refactor/spec.md` §6 S4 — files: `tests/test_nip13.js` only.
AC covered: **AC-5** (`node tests/test_nip13.js` exits 0). S14 boundary cases (AC-25…AC-33) deliberately NOT added; no renames.

## Files changed

- `tests/test_nip13.js` (only file touched; no production code, no runner files, no other tests).

## Changes

1. **Every block launches the relay with `-min-pow 16`** — all 12 `withRelay(PORT, fn, ['-min-pow', String(DIFFICULTY)])` call sites (spec S4 wording verbatim). Spawn line now shows `-min-pow 16`.
2. **Every block authenticates before publishing** — 12 × `const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());` + `assert(authOk && authOk[2] === true, ...)` instead of `relay.connect()` (spec: "authenticate via `relay.connectAndAuth(...)` (assert the OK)"). `testSecretKey` added to the `./relay.js` import; the previously unused `assert` import is now used.
3. **Determinism for the below-threshold fixtures** — spec §5 "Mining boundaries": cases asserting *below* difficulty must not be mined with "≥ candidate". `mineEvent(..., DIFFICULTY - 1, true)` returns a `>= 15`-bit id, which has ≥16 bits half the time → required `max(15,16)=16` → wrongly accepted. Test 3's bounded retry loop (`retry < 5`, residual ≈1/64 flake) and test 10b (no retry at all, 50% flake) now re-mine while `leadingZeroBits(id) >= DIFFICULTY`. Assertions unchanged.
4. **Kind-0 fixture content made NIP-05-compliant** — current relay policy (`src/nips/nip05.c:73-164`, wired into `build/main.exe`) vetoes any kind-0 event whose content lacks a `"nip05"` field. The mined kind-0 fixture now carries `{"name":"nip13","nip05":"nip13@example.com"}` (deterministic-valid value: contains `"nip05"` with `@`, local-part lowercase per the policy). The check itself is unchanged: mined kind-0 → `OK true`.

No assertion was weakened; no existing check renamed; no S14 case added.

## RED evidence

Command: `node tests/test_nip13.js` (working-tree file as handed over: per-block `withRelay` + `relay.connect()`, no `-min-pow`).

Selected key lines (full run: 11 of 12 checks failed):

```
Starting relay: ...\build\main.exe -database ...\test_nostrogotho_7449.sqlite -port 7449 -service-url ws://127.0.0.1:7449
[test 1] FAIL: relay said ["OK","0000ea564c3ce78c31af8f4b651ad794bcab6128f4c9aff3e06a3d9bf4495c22",false,"auth-required: authentication required for event writes"]
[test 3] low pow id=00010780af070b702bad17a80c831a9188c7b39e79a3c3093bedbe7997937400 (15 zero bits, target 16)
[test 3] FAIL: relay said ["OK","00010780...",false,"auth-required: authentication required for event writes"]
...
=== Summary ===
FAILED: mined note accepted, unmined note rejected with pow reason, insufficient difficulty rejected, wrong difficulty in nonce tag rejected, non-kind-1 mined accepted, non-kind-1 unmined rejected, boundary difficulty accepted, kind-0 mined accepted, wrong difficulty in nonce tag rejected, boundary difficulty accepted (>=), below boundary rejected
EXITCODE=1
```

Intermediate red after changes 1–3 (auth + `-min-pow` in place; exposed the NIP-05 policy):

```
[test 8] FAIL: relay said ["OK","000043e3a7ba5468ea56b06a858be3d7773c4ad0d292d23e7455c63ed83331eb",false,"NIP-05: kind:0 event content must contain 'nip05' field"]
=== Summary ===
FAILED: kind-0 mined accepted
EXITCODE=1
```

## GREEN evidence

Command: `node tests/test_nip13.js`

```
Starting relay: ...\build\main.exe -database ...\test_nostrogotho_7449.sqlite -port 7449 -service-url ws://127.0.0.1:7449 -min-pow 16
Connected to ws://127.0.0.1:7449
  Received AUTH challenge: ebbca45f3a313d0c
  Authentication successful
[test 1] PASS: relay said ["OK","0000b201e2c7848d58ff3f05d3e00fbf72c90b568f1eab56234e4957af69df4c",true,""]
...
[test 8] PASS: relay said ["OK","00009d6edcf689dd09c2f0c03d3cf4f040ba9b038e51d4261fe34d7849bd2985",true,""]
...
[test 10b] PASS: relay said ["OK","00014fae403d271899c362182eec4ad523bff036f43bdea5a0de632ba6d68cda",false,"pow: difficulty 15 is less than required 16"]

=== Summary ===
ALL TESTS PASSED
EXITCODE=0
```

Stability: two further runs — `RUN2_EXIT=0 RUN3_EXIT=0`, both `ALL TESTS PASSED` (3/3 consecutive green).

## DB hygiene

- `Get-ChildItem -Recurse -Filter *.sqlite* -File` after the runs shows **no `test_nostrogotho_7449*`** — each `withRelay` block cleaned its DB and sidecars.
- Pre-existing/concurrent strays left untouched: `nostrogotho.sqlite`, `test_nostrogotho_7486/7487/7490/7491/7496.sqlite*` (present before this slice), and `test_nostrogotho_7481.sqlite*` (appeared mid-session from another session's `test_auth.js`-port run; not created by any S4 command — S4 uses only port 7449).
- Temp logs written outside the repo (`%TEMP%\opencode\s4_run2.log`, `s4_run3.log`).

## Notes / risks

- **Deviation from the spec's minimal fix** (item 3 + 4 above): with only auth + `-min-pow`, the file is red on test 8 under the current relay (NIP-05 policy) and ~50% flaky on 10b (plus ~1.6% on test 3). Both were fixed inside the slice's test file under "make it green under CURRENT production behavior" (AC-5: "all existing checks pass"); §5's "Mining boundaries" rule authorizes the deterministic mining loops. If spec/code contract were considered contradicted, the contradicting fact is the extra publication policy (nip05) — flagging it here rather than silently editing the spec.
- Test 8's fixture passes with or without the NIP-05 policy (valid metadata is harmless), so it is robust to the concurrent refactor.
- Residual pre-existing flake (not introduced here): tests 2/4/7/9 sign an id that is only probabilistically below threshold (≈2⁻¹⁶ or less); test 4's mining loop computes ids for a different pubkey than it signs. S14 rewrites these as exact-bit cases; not touched in S4.
- No git operations performed; no files outside `tests/test_nip13.js` modified.
