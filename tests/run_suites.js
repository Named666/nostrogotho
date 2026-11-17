/** Run the same JS registry as nob, including its exit-77 skip convention. */
import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const suites = fs.readFileSync(path.join(root, 'tests/suites.txt'), 'utf8')
  .split(/\r?\n/).map((line) => line.trim())
  .filter((line) => line && !line.startsWith('#'));
let passed = 0;
let skipped = 0;
let failed = 0;
if (suites.length === 0) throw new Error('tests/suites.txt is empty');
for (const suite of suites) {
  console.log(`TEST run: ${suite}`);
  const result = spawnSync(process.execPath, [suite], { cwd: root, stdio: 'inherit' });
  if (result.status === 0) passed++;
  else if (result.status === 77) skipped++;
  else {
    failed++;
    console.error(`FAIL: ${suite}: ${result.error?.message ?? `exit ${result.status}, signal ${result.signal}`}`);
  }
}
console.log(`JS TESTS: ${passed} passed, ${skipped} skipped, ${failed} failed`);
process.exitCode = failed ? 1 : 0;
