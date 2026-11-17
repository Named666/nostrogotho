/**
 * Hot-reload infrastructure: two module publications must activate while
 * the same WebSocket continues to complete NIP-01 REQ/EOSE exchanges.
 * Activation is observed from the host's success log, not candidate files.
 * Missing build prerequisites exit 77; a failed build or reload fails.
 */
import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import net from 'node:net';
import path from 'node:path';
import { ROOT, sleep, withRelay } from './relay.js';

const BUILD = path.join(ROOT, 'build');
const IS_WIN = process.platform === 'win32';
const MODULE_FILE = path.join(BUILD, `nostrogotho${IS_WIN ? '.dll' : '.so'}`);
const NOB_CONFIGED = path.join(BUILD, IS_WIN ? 'nob_configed.exe' : 'nob_configed');
const HOT_HOST = path.join(BUILD, IS_WIN ? 'main.exe' : 'main');
const FILTER = { ids: ['f'.repeat(64)] };

function freePort() {
  return new Promise((resolve, reject) => {
    const server = net.createServer();
    server.once('error', reject);
    server.listen(0, '127.0.0.1', () => {
      const { port } = server.address();
      server.close(() => resolve(port));
    });
  });
}

function buildModule() {
  const result = spawnSync(NOB_CONFIGED, ['-module-only'], {
    cwd: ROOT, encoding: 'utf8', timeout: 180000,
  });
  if (result.error || result.status !== 0) {
    throw new Error(`module build failed: ${result.error?.message ?? result.stderr}`);
  }
}

async function query(conn, subId) {
  conn.sendJson(['REQ', subId, FILTER]);
  await conn.waitFor((m) => m[0] === 'EOSE' && m[1] === subId, 20000, `EOSE ${subId}`);
}

async function main() {
  for (const file of [NOB_CONFIGED, HOT_HOST]) {
    if (!fs.existsSync(file)) {
      console.log(`SKIP: ${file} missing; build with nob first`);
      process.exitCode = 77;
      return;
    }
  }
  buildModule();
  const port = await freePort();
  await withRelay(port, async (relay) => {
    let activations = 0;
    let pending = '';
    relay.proc.stdout.on('data', (chunk) => {
      pending += chunk.toString();
      const lines = pending.split('\n');
      pending = lines.pop();
      for (const line of lines) {
        if (line.includes('loaded new module generation')) activations++;
      }
    });
    const conn = await relay.connect();
    await query(conn, 'before');
    for (let i = 0; i < 2; i++) {
      const before = activations;
      buildModule();
      const deadline = Date.now() + 30000;
      while (activations === before) {
        if (relay.proc.exitCode !== null) throw new Error('hot host exited during reload');
        if (Date.now() >= deadline) throw new Error('host did not confirm module activation');
        await sleep(100);
      }
      await query(conn, `after-${i}`);
    }
    console.log('PASS: two module activations preserved the WebSocket and REQ/EOSE');
  }, ['--hot-reload', '--module', MODULE_FILE, '--debug'], {}, { nip42: { enabled: false } });
}

main().catch((err) => {
  console.error(`FAIL: ${err.message}`);
  process.exitCode = 1;
});
