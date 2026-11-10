/**
 * Build-gate regression tests.
 *
 * Every test drives the real `nob` driver from the repository root, because
 * the gate's behavior is the product here: which suites run, which exit codes
 * come back, and which registry drives both. Run directly, for example:
 *
 *   node tests/test_build_gate.js build_gate:test_only_runs_named_suite
 *
 * An optional exact test name may be passed. Unknown names exit with code 2
 * so a typo never looks like a passing gate.
 */

import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const NOB = path.join(ROOT, process.platform === 'win32' ? 'nob.exe' : 'nob');

const EXPECTED_SUITES = [
  'tests/test_auth.js',
  'tests/test_nip02.js',
  'tests/test_nip13.js',
  'tests/test_integration.js',
  'tests/test_hotreload_integration.js',
  'tests/test_ws.js',
  'tests/test_ws2.js',
  'tests/test_hotreload_ws.js',
  'tests/test_nip28.js',
];
const ORPHAN_SUITE = 'tests/test_nips_10_12_18_20_25.js';

/**
 * Build the driver from source. `nob.exe` is not tracked, so a fresh checkout
 * has no driver to invoke; rebuilding here also makes sure the test exercises
 * the checked-in `nob.c` rather than an old binary.
 */
function rebuildDriver() {
  const compiler = process.platform === 'win32' ? 'gcc' : 'cc';
  const target = process.platform === 'win32' ? 'nob.exe' : 'nob';
  const result = spawnSync(compiler, ['-x', 'c', '-o', target, 'nob.c'], {
    cwd: ROOT,
    encoding: 'utf8',
    timeout: 180000,
  });
  if (result.error) {
    throw new Error(`could not run ${compiler}: ${result.error.message}`);
  }
  if (result.status !== 0) {
    throw new Error(
      `could not rebuild ${target} (exit ${result.status}):\n${result.stdout}${result.stderr}`,
    );
  }
}

function runNob(args) {
  return spawnSync(NOB, args, {
    cwd: ROOT,
    encoding: 'utf8',
    timeout: 600000,
    maxBuffer: 32 * 1024 * 1024,
  });
}

function outputOf(result) {
  return `${result.stdout ?? ''}${result.stderr ?? ''}`;
}

/** Collect the suite paths the driver announced it was running. */
function invokedJsSuites(output) {
  const suites = [];
  for (const line of output.split(/\r?\n/)) {
    const match = line.match(/TEST run: (tests\/[^\s]+\.js)\s*$/);
    if (match) suites.push(match[1]);
  }
  return suites;
}

function readRegistry() {
  const registryPath = path.join(ROOT, 'tests', 'suites.txt');
  const text = fs.readFileSync(registryPath, 'utf8');
  return text
    .split(/\r?\n/)
    .map((line) => line.trim())
    .filter((line) => line.length > 0 && !line.startsWith('#'));
}

function testOnlyRunsNamedSuite() {
  const named = runNob(['-test-only', 'test_auth']);
  assert.equal(
    named.status,
    0,
    `nob -test-only test_auth must exit 0:\n${outputOf(named)}`,
  );
  assert.deepEqual(
    invokedJsSuites(outputOf(named)),
    ['tests/test_auth.js'],
    'nob -test-only test_auth must invoke only tests/test_auth.js',
  );

  const cNamed = runNob(['-test-only', 'test_nip_composition']);
  assert.equal(
    cNamed.status,
    0,
    `nob -test-only test_nip_composition must exit 0:\n${outputOf(cNamed)}`,
  );
  assert.match(
    outputOf(cNamed),
    /TEST run: build[\\/]test_nip_composition(?:\.exe)?\s*$/m,
    'nob -test-only test_nip_composition must run only the C test binary',
  );
  assert.equal(
    (outputOf(cNamed).match(/TEST run: /g) ?? []).length,
    1,
    'nob -test-only test_nip_composition must run exactly one suite',
  );
  assert.deepEqual(
    invokedJsSuites(outputOf(cNamed)),
    [],
    'a C suite name must not invoke any JS suite',
  );

  const missing = runNob(['-test-only']);
  assert.equal(
    missing.status,
    2,
    `nob -test-only without a suite must exit 2:\n${outputOf(missing)}`,
  );

  const unknown = runNob(['-test-only', 'does_not_exist']);
  assert.equal(
    unknown.status,
    1,
    `nob -test-only does_not_exist must exit 1:\n${outputOf(unknown)}`,
  );

  const registry = readRegistry();
  assert.deepEqual(
    registry,
    EXPECTED_SUITES,
    'tests/suites.txt must list exactly the nine JS suites run by nob -test',
  );
  assert.ok(
    !registry.includes(ORPHAN_SUITE),
    `${ORPHAN_SUITE} is not wired yet and must stay out of tests/suites.txt`,
  );
}

function testRebuildsStaleHost() {
  // First, ensure the host exists by running a quick test
  const initial = runNob(['-test-only', 'test_auth']);
  assert.equal(
    initial.status,
    0,
    `initial nob -test-only test_auth must exit 0:\n${outputOf(initial)}`,
  );

  const hostPath = path.join(ROOT, 'build', process.platform === 'win32' ? 'main.exe' : 'main');
  assert.ok(fs.existsSync(hostPath), 'build/main.exe must exist after initial run');

  // Get the host's mtime
  const hostStatBefore = fs.statSync(hostPath);
  const hostMtimeBefore = hostStatBefore.mtimeMs;

  // Touch a relay source file to make it newer than the host
  // Use main.c as a core relay source file
  const mainCPath = path.join(ROOT, 'src', 'main.c');
  assert.ok(fs.existsSync(mainCPath), 'src/main.c must exist');
  const newMtime = Date.now() + 1000; // 1 second in the future
  fs.utimesSync(mainCPath, new Date(newMtime), new Date(newMtime));

  // Verify the source is now newer than the host
  const mainCStat = fs.statSync(mainCPath);
  assert.ok(
    mainCStat.mtimeMs > hostMtimeBefore,
    'src/main.c must be newer than build/main.exe after touch'
  );

  // Run a JS suite - this should trigger a rebuild of the stale host
  const result = runNob(['-test-only', 'test_integration']);
  const output = outputOf(result);

  assert.equal(
    result.status,
    0,
    `nob -test-only test_integration must exit 0:\n${output}`,
  );

  // Verify the host was rebuilt (look for rebuild log message)
  assert.match(
    output,
    /\[INFO\] Rebuilding stale host/,
    'output must contain "[INFO] Rebuilding stale host" indicating the host was rebuilt'
  );

  // Verify the host's mtime is now newer
  const hostStatAfter = fs.statSync(hostPath);
  assert.ok(
    hostStatAfter.mtimeMs > hostMtimeBefore,
    'build/main.exe mtime must be newer after rebuild'
  );

  // Verify the JS suite actually ran
  assert.match(
    output,
    /TEST run: tests\/test_integration\.js/,
    'test_integration.js must have been invoked after rebuild'
  );
}

function testSkipExitCodeIsReported() {
  const result = runNob(['-test-only', 'test_hotreload_ws']);
  const output = outputOf(result);

  // The hot-reload suite should exit 77 and be reported as a skip
  assert.equal(
    result.status,
    0,
    `nob -test-only test_hotreload_ws must exit 0 (skip is not a failure):\n${output}`,
  );

  // Runner should print SKIP line with reason
  assert.match(
    output,
    /SKIP test_hotreload_ws: /,
    'output must contain "SKIP test_hotreload_ws: <reason>"',
  );

  // Summary should count skipped separately
  assert.match(
    output,
    /skipped/,
    'summary must show skipped count',
  );

  // AC-3: The output must not claim "all suites passed" when any suite is skipped
  assert.doesNotMatch(
    output,
    /all suites passed/,
    'summary must not claim "all suites passed" when a suite was skipped',
  );
}

function testFullTestRunSkipsNotAllPassed() {
  // Run the full -test suite which will include skipped JS suites
  // (test_hotreload_integration skips on Windows, test_hotreload_ws skips without C compiler)
  const result = runNob(['-test']);
  const output = outputOf(result);

  // The run should exit 0 (skips are not failures)
  assert.equal(
    result.status,
    0,
    `nob -test must exit 0 when only skips present:\n${output}`,
  );

  // SKIP lines should appear for both skipped suites
  assert.match(
    output,
    /SKIP test_hotreload_integration: /,
    'output must contain "SKIP test_hotreload_integration: <reason>"',
  );
  assert.match(
    output,
    /SKIP test_hotreload_ws: /,
    'output must contain "SKIP test_hotreload_ws: <reason>"',
  );

  // Per-suite "TESTS: 1 skipped" lines should appear (consistency with C suites)
  const skippedLines = (output.match(/TESTS: 1 skipped/g) || []).length;
  assert.ok(
    skippedLines >= 2,
    `output must contain at least 2 "TESTS: 1 skipped" lines (one per skipped JS suite), found ${skippedLines}`,
  );

  // Summary must show total skip count
  assert.match(
    output,
    /TESTS: 2 suite\(s\) skipped/,
    'summary must show "TESTS: 2 suite(s) skipped"',
  );

  // AC-3: The output must not claim "all suites passed" when any suite is skipped
  assert.doesNotMatch(
    output,
    /all suites passed/,
    'summary must not claim "all suites passed" when suites were skipped',
  );

  // Summary must show correct passed/skipped/failed format
  assert.match(
    output,
    /TESTS: passed \(2 skipped, 0 failed\)/,
    'summary must show "TESTS: passed (2 skipped, 0 failed)"',
  );
}

const TESTS = new Map([
  ['build_gate:test_only_runs_named_suite', testOnlyRunsNamedSuite],
  ['build_gate:test_rebuilds_stale_host', testRebuildsStaleHost],
  ['build_gate:skip_exit_code_is_reported', testSkipExitCodeIsReported],
  ['build_gate:full_test_skips_not_all_passed', testFullTestRunSkipsNotAllPassed],
]);

const requested = process.argv[2];
if (requested !== undefined && !TESTS.has(requested)) {
  console.error(`unknown build-gate test: ${requested}`);
  process.exit(2);
}

rebuildDriver();

const selected = requested === undefined ? [...TESTS.keys()] : [requested];
try {
  for (const name of selected) {
    console.log(`TEST ${name}`);
    await TESTS.get(name)();
    console.log(`PASS ${name}`);
  }
} catch (error) {
  console.error(`FAIL ${selected.join(', ')}`);
  console.error(error instanceof Error ? error.message : String(error));
  process.exit(1);
}
