# impl-S5 — Hot-reload test hygiene: integration DB leak + test_hotreload_ws.js syntax fix

Spec: `specs/test-suite-refactor/spec.md` v6, S5 entry (lines 647–658).
Acceptance: AC-6 (lines 366–370). Deps: S2. No production changes, no race/polling redesign.

## Files changed

| File | Change |
|---|---|
| `tests/test_hotreload_integration.js` | Spawn the relay with `-database ./test_hotreload_integration_<port>.sqlite`; add `cleanupDb()` (unlink of `'', '-shm', '-wal', '-journal'`) invoked from the single existing `finally` next to `relay.kill()`, so it runs on success and failure. |
| `tests/test_hotreload_ws.js` | One-character-class syntax fix: `} finally` → `} finally {` (line 164). No other line touched; race/polling/timeouts untouched. |

### tests/test_hotreload_integration.js — edited region (lines 120–143, 164–167)

```js
  const port = await freePort();
  const dbPath = path.join(ROOT, `test_hotreload_integration_${port}.sqlite`);
  const cleanupDb = () => {
    for (const suffix of ['', '-shm', '-wal', '-journal']) {
      try {
        fs.unlinkSync(dbPath + suffix);
      } catch {
        /* ignore */
      }
    }
  };
  const relay = spawn(
    path.join(BUILD, 'main'),
    [
      '--hot-reload',
      '--module',
      path.join(BUILD, 'nostrogotho.so'),
      '-database',
      `./test_hotreload_integration_${port}.sqlite`,
      '-port',
      String(port),
    ],
    { cwd: ROOT, stdio: 'ignore' },
  );
  ...
  } finally {
    relay.kill();
    cleanupDb();
  }
```

Rationale for path form: spec AC-6 / S5 demand the literal
`-database ./test_hotreload_integration_<port>.sqlite` (relay runs with `cwd: ROOT`, so the
relative path resolves there); the unlink uses the absolute `path.join(ROOT, ...)` equivalent.
This follows spec AC-13's forbidden-leak list (`test_hotreload_integration_*.sqlite*`) — the
handoff's "follow tests/relay.js conventions" is satisfied via the identical
`['', '-shm', '-wal', '-journal']` unlink loop (relay.js:300–306), not via relay.js's
`test_nostrogotho_<port>` name (that name belongs to `Relay`-class users; this file spawns itself).

### tests/test_hotreload_ws.js — edited region (lines 161–171)

```js
  } catch (err) {
    failed = true;
    console.error(`FAIL: ${err.message}`);
  } finally {   // Cleanup DB first (while host may still hold locks, but best effort),
    // then kill host to ensure clean shutdown
    cleanupDb();
    host.kill();
    await new Promise(resolve => setTimeout(resolve, 500));
    // Final cleanup after host has exited
    cleanupDb();
  }
```

## RED evidence

Command (repo root, `C:\SAP\GitHub\nostrogotho`):

```
node tests/test_hotreload_ws.js; echo "EXIT:$LASTEXITCODE"
```

Verbatim output (exit 1):

```
file:///C:/SAP/GitHub/nostrogotho/tests/test_hotreload_ws.js:166
    cleanupDb();
    ^^^^^^^^^

SyntaxError: Unexpected identifier 'cleanupDb'
    at compileSourceTextModule (node:internal/modules/esm/utils:338:16)
    at ModuleLoader.moduleStrategy (node:internal/modules/esm/translators:102:18)
    at #translate (node:internal/modules/esm/loader:468:12)
    at ModuleLoader.loadAndTranslate (node:internal/modules/esm/loader:515:12)
    at async ModuleJob._link (node:internal/modules/esm/module_job:115:19)

Node.js v22.14.0
EXIT:1
```

Root cause (review): line 164 was `} finally     // Cleanup DB first ...` — the `finally`
keyword without its opening brace; everything after it parsed as a missing-identifier
expression. Minimal fix = add `{`.

Integration leak, RED by review (not executable on Windows — the file SKIPs before spawning;
see spec §5 "Windows cannot exercise test_hotreload_integration.js (SKIP)"):

- `tests/test_hotreload_integration.js:121-125` (pre-fix): relay spawned with args
  `['--hot-reload', '--module', ...so, '-port', String(port)]` — **no `-database`** — so the
  relay uses its default `./nostrogotho.sqlite` with `cwd: ROOT` (`src/relay/config.c:6`
  `DEFAULT_DATABASE_PATH`; spec §1 item 8, lines 53–55, quotes exactly this defect).
- `tests/test_hotreload_integration.js:146-148` (pre-fix): `finally { relay.kill(); }` — no DB
  removal anywhere in the file (spec §2.5 "No cleanup of any database files anywhere in this
  file", per `.context/explore-tests.md` §2).
- Corroborating physical artifact: repo-root `nostrogotho.sqlite` exists (pre-existing stray;
  its deletion is S9, not touched here).

## GREEN evidence

```
node tests/test_hotreload_ws.js; echo "EXIT:$LASTEXITCODE"
Building policy module (gen 1)...
SKIP: module build failed -- no working C compiler?
EXIT:0
```

Runs to completion, no parse error, exit 0 (acceptance allows pass/skip). The SKIP reason
string is misleading: `gcc` IS on PATH (`C:\SAP\Temple\w64devkit\bin\gcc.exe`); the real cause
is a **pre-existing tree state from the concurrent in-flight refactor** — verified by running
the exact build step the test runs:

```
build\nob_configed.exe -module-only; echo "EXIT:$LASTEXITCODE"
...
ld.exe: .../src/relay/connection_session.c:57: undefined reference to `vpool_inbox_init'
ld.exe: .../src/relay/connection_session.c:68: undefined reference to `vpool_inbox_clear'
ld.exe: .../src/subscriptions/subscription_manager.c:195: undefined reference to `event_cache_scan_matches'
ld.exe: .../src/subscriptions/subscription_manager.c:257: undefined reference to `event_cache_scan_matches'
collect2.exe: error: ld returned 1 exit status
EXIT:1
```

Not caused by this slice (only `tests/` files were edited; those symbols live in the other
session's in-flight `src/` edits).

```
node --check tests/test_hotreload_ws.js        -> CHECK-WS:0
node --check tests/test_hotreload_integration.js -> CHECK-INT:0
```

```
node tests/test_hotreload_integration.js; echo "EXIT:$LASTEXITCODE"
SKIP: this integration test requires the Linux builder
EXIT:0
```

Windows SKIP path unchanged, verified by execution. The AC-6 DB behavior (`-database` arg +
removal of DB and sidecars on success and failure) is verified **by code review** of the
edited region above only — not executed, because the file SKIPs on this platform before any
spawn (spec §5, S5: "Windows cannot exercise ... verified on Linux builders only").

`nob -test` as the spec's additional Windows check was **not run**, deliberately and with
evidence of interference risk: a sibling session is actively building/testing in the same
checkout right now — `build/nob_configed.exe` mtime `17:41:34` (checked at `17:42:18`),
`test_nostrogotho_7472/7473.sqlite*` written `17:38` during this session. A full `nob -test`
would rewrite shared `build/*.exe` artifacts and contend on fixed ports 7449/7457–7491 while
that run is live. What `nob -test`'s JS phase would execute for these two files is exactly
`{"node", <file>}` from the repo root (`src_build/nob_common.h:640-643`) — both commands were
executed above with identical argv. The end-state `nob -test` / run-script check remains at
S16/S17.

## DB-artifact hygiene (my runs)

Full-tree scan for `*.sqlite*` before and after all runs: **no new files**. My runs created no
`test_hotreload_*` artifacts (integration SKIPs pre-spawn; ws test SKIPs before `freePort()`).
`build/nostrogotho.next.dll` does not exist (failed link left no output). Pre-existing strays
left untouched: `nostrogotho.sqlite` (S9 target), `test_nostrogotho_{7472,7473,7481,7486,7487,7490,7491,7496}.sqlite*`
(concurrent/other-session), `build/nhr_*_3.dll` (pre-existing).

## AC coverage

- **AC-6** — spawn uses `-database ./test_hotreload_integration_<port>.sqlite`; DB + all three
  sidecars removed via one cleanup path in the `finally` that covers success and failure;
  Windows SKIP unchanged (executed: SKIP, exit 0). Linux execution and `*.sqlite*`-free
  assertion pending a Linux host, per spec.

## Notes

- No hot-reload race/polling semantics, timeouts, or production files were touched; both
  diffs are confined to spawn/cleanup plus the missing `{`.
- `tests/test_hotreload_ws.js`'s own DB handling (`-database test_hotreload_ws_<port>.sqlite`,
  double `cleanupDb()` around `host.kill()`) was already correct and is untouched.
- Git: no commits/staging performed.
