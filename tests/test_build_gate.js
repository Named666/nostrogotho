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
  assert.ok(registry.length > 0, 'suite registry must not be empty');
  assert.equal(new Set(registry).size, registry.length, 'registry must not repeat suites');
  for (const suite of registry) {
    assert.match(suite, /^tests\/test_[a-z0-9_]+\.js$/);
    assert.ok(fs.existsSync(path.join(ROOT, suite)), `registered suite exists: ${suite}`);
  }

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
  const original = fs.statSync(mainCPath);
  try {
    // Choose an older host timestamp so the source can be restored without
    // leaving a future timestamp that forces subsequent builds.
    fs.utimesSync(hostPath, hostStatBefore.atime, new Date(original.mtimeMs - 2000));
    const result = runNob(['-test-only', 'test_auth']);
    const output = outputOf(result);
    assert.equal(result.status, 0, `stale host rebuild must succeed:\n${output}`);
    assert.match(output, /\[INFO\] Rebuilding stale host/);
    assert.ok(fs.statSync(hostPath).mtimeMs > original.mtimeMs - 2000,
      'host timestamp must advance after rebuild');
    assert.deepEqual(invokedJsSuites(output), ['tests/test_auth.js']);
  } finally {
    // If building failed, restore the old host timestamp as well.
    if (fs.statSync(hostPath).mtimeMs < hostMtimeBefore) {
      fs.utimesSync(hostPath, hostStatBefore.atime, hostStatBefore.mtime);
    }
  }

}

function unusedNipSendJsonWrappersRemoved() {
  const nipsDir = path.join(ROOT, 'src', 'nips');
  // NIP sources define one send-json wrapper per numbered file when the
  // wrapper is generated from the template and never wired into a hook.
  const definition = /^\s*(?:static\s+)?[A-Za-z_][A-Za-z0-9_]*\s+\**\s*(nip\d+_send_json)\s*\(/;
  const matches = [];
  for (const entry of fs.readdirSync(nipsDir, { withFileTypes: true })) {
    if (!entry.isFile() || !entry.name.endsWith('.c')) continue;
    // The template's placeholder is scaffolding, not a shipped wrapper.
    if (entry.name === 'nip_template.c') continue;
    const lines = fs.readFileSync(path.join(nipsDir, entry.name), 'utf8').split(/\r?\n/);
    lines.forEach((line, index) => {
      const match = line.match(definition);
      if (match) matches.push(`src/nips/${entry.name}:${index + 1} ${match[1]}`);
    });
  }
  assert.deepEqual(
    matches,
    [],
    `unused NIP send-json wrapper definitions remain:\n${matches.join('\n')}`,
  );
}

function okBatchSubsystemRemoved() {
  const files = [
    path.join(ROOT, 'src', 'relay', 'connection_session.c'),
    path.join(ROOT, 'src', 'relay', 'connection_session.h'),
    path.join(ROOT, 'src', 'transport', 'server.c'),
  ];
  // The coalescing subsystem had three entry points and five per-session
  // fields. A remaining reference means the dead path is still wired in.
  const removedNames = [
    'connection_session_enqueue_ok',
    'connection_session_flush_ok_batch',
    'connection_session_flush_expired_ok_batches',
    'ok_batch_ids',
    'ok_batch_accepted',
    'ok_batch_msgs',
    'ok_batch_count',
    'ok_batch_deadline_us',
  ];
  const matches = [];
  for (const file of files) {
    const relative = path.relative(ROOT, file).split(path.sep).join('/');
    const lines = fs.readFileSync(file, 'utf8').split(/\r?\n/);
    lines.forEach((line, index) => {
      for (const name of removedNames) {
        if (line.includes(name)) {
          matches.push(`${relative}:${index + 1} ${name}`);
        }
      }
    });
  }
  assert.deepEqual(
    matches,
    [],
    `OK-batch subsystem references remain:\n${matches.join('\n')}`,
  );
}

function protocolMessageFreeSingleImplementation() {
  const sourceFiles = [];
  for (const root of ['src', 'tests']) {
    const visit = (directory) => {
      for (const entry of fs.readdirSync(directory, { withFileTypes: true })) {
        const fullPath = path.join(directory, entry.name);
        if (entry.isDirectory()) visit(fullPath);
        else if (/\.(c|h|js)$/.test(entry.name)) sourceFiles.push(fullPath);
      }
    };
    visit(path.join(ROOT, root));
  }

  const oldName = 'protocol_' + 'free_message';
  const canonicalName = 'protocol_message_free';
  const oldDefinitions = [];
  const oldCallers = [];
  for (const file of sourceFiles) {
    if (file.endsWith(path.join('tests', 'test_build_gate.js'))) continue;
    const text = fs.readFileSync(file, 'utf8');
    const relative = path.relative(ROOT, file).split(path.sep).join('/');
    if (new RegExp(`\\b${oldName}\\s*\\([^;]*\\)\\s*\\{`).test(text)) {
      oldDefinitions.push(relative);
    }
    if (new RegExp(`\\b${oldName}\\s*\\(`).test(text)) oldCallers.push(relative);
  }
  assert.deepEqual(
    oldDefinitions,
    [],
    `expected one free-function definition, but found ${oldDefinitions.length + 1}: ` +
      `${oldDefinitions.length} old and 1 canonical (${oldDefinitions.join(', ')})`,
  );
  assert.deepEqual(oldCallers, [], `old free-function callers remain: ${oldCallers.join(', ')}`);

  const protocolHeader = fs.readFileSync(path.join(ROOT, 'src/protocol/protocol.h'), 'utf8');
  const protocolSource = fs.readFileSync(path.join(ROOT, 'src/protocol/protocol.c'), 'utf8');
  assert.equal((protocolHeader.match(new RegExp(`\\bvoid\\s+${canonicalName}\\s*\\(\\s*protocol_message_t\\s*\\*`, 'g')) ?? []).length, 1,
    'canonical free function must have one declaration');
  assert.equal((protocolSource.match(new RegExp(`\\bvoid\\s+${canonicalName}\\s*\\(\\s*protocol_message_t\\s*\\*[^)]*\\)\\s*\\{`, 'g')) ?? []).length, 1,
    'canonical free function must have one definition');

  const runtimeTest = fs.readFileSync(path.join(ROOT, 'tests/test_runtime.c'), 'utf8');
  assert.match(runtimeTest, /test_characterise_protocol_message_free[\s\S]*?protocol_message_free\s*\(/,
    'AC-5 characterization must call the canonical free function');
}

const TESTS = new Map([
  ['build_gate:test_only_runs_named_suite', testOnlyRunsNamedSuite],
  ['build_gate:test_rebuilds_stale_host', testRebuildsStaleHost],
  ['dead_code:unused_nip_send_json_wrappers_removed', unusedNipSendJsonWrappersRemoved],
  ['dead_code:ok_batch_subsystem_removed', okBatchSubsystemRemoved],
  ['consolidation:protocol_message_free_single_implementation', protocolMessageFreeSingleImplementation],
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
