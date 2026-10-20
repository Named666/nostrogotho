/**
 * Benchmark: publish / fanout / historical-query throughput.
 *
 * Standalone bench suite, intentionally isolated from `nob -test`:
 * run with `nob -bench` (or `node tests/test_bench.js [--quick] [...]`).
 *
 * - Spawns its own relays on fixed ports 7480+ (clear of the -test range).
 * - Every step is asserted; any functional failure exits nonzero.
 * - Perf numbers are report-only: they never fail the run, they are the
 *   "number to beat" for the future event-cache work. SQLite stays the
 *   durable store; no replay logic lives here.
 *
 * Usage:
 *   node tests/test_bench.js [--quick] [--events N] [--publishers N]
 *     [--per-publisher N] [--subs N] [--fanout-events N] [--preload N]
 *     [--latency-samples N] [--stress] [--soak-seconds N]
 *     [--max-publishers N] [--max-subs N] [--unpaced] [--durable] [--async]
 *
 *   --durable runs every relay with --durable-writes (ack EVENT only after
 *   its flush commits). Compare against a default run for the durability
 *   cost under identical single-threaded load.
 *   --async runs every relay with --no-durable-writes (ack after
 *   cache-append). Durable-at-ack is the default; --async recovers the
 *   fast path for comparison.
 *   --pipelined N[,M...] selects ingest pipeline depths (default 1,8,40).
 *
 *   --unpaced disables the 25 ev/s tick-rate pacing: publishers send socket
 *   bursts. Use `--stress --unpaced` to hunt the true server ceiling.
 *   --vworkers N / --fworkers N pass --validation-workers / --fanout-workers
 *   to every spawned relay (worker-pool A/B without editing config.json).
 *   --dup-ratio R adds a duplicate-heavy publish run (R of sends are repeats
 *   of already-seen IDs; each must be accepted AND flagged duplicate).
 *
 *   --stress runs the breaking-point suite instead of the standard suite:
 *   escalating publisher/subscriber ladders (fresh relay per rung) until a
 *   rung fails, then payload/churn/soak rungs. A rung failure is the MISSION
 *   (it maps the ceiling), so --stress exits 0 with a BREAKING POINT report
 *   as long as failures are captured per-rung. Only a harness crash exits
 *   nonzero.
 *
 *   --quick uses small counts for a fast smoke (<30s). Defaults target
 *   ~1-2 min on a dev box.
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import {
  Relay,
  Conn,
  signEvent,
  testSecretKey,
  randomSecretKey,
  sleep,
  assert,
  withRelay as withRelayBase,
} from './relay.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');

const PORT_PUBLISH = 7480;
const PORT_FANOUT = 7481;
const PORT_QUERY = 7482;

function parseArgs(argv) {
  const opts = {
    events: 1000,
    publishers: 4,
    perPublisher: 250,
    subs: 20,
    fanoutEvents: 200,
    preload: 2000,
    latencySamples: 100,
    stress: false,
    soakSeconds: 30,
    maxPublishers: 64,
    maxSubs: 800,
    soakPubs: 4,
    soakSubs: 20,
    quick: false,
    pipelined: null,   // --pipelined N[,M...]: ingest depths (default 1,8,40)
    unpaced: false,   // --unpaced: socket bursts, no tick-rate delay
    durable: false,   // --durable: relay acks EVENT only after flush commits
    async: false,      // --async: relay acks EVENT right after cache-append
    vworkers: 0,       // --vworkers N: relay --validation-workers N
    fworkers: 0,       // --fworkers 0|1: relay --fanout-workers N
    dupRatio: 0,       // --dup-ratio R: extra duplicate-heavy publish run
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--quick') {
      opts.quick = true;
    } else if (a === '--events' && i + 1 < argv.length) {
      opts.events = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--publishers' && i + 1 < argv.length) {
      opts.publishers = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--per-publisher' && i + 1 < argv.length) {
      opts.perPublisher = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--subs' && i + 1 < argv.length) {
      opts.subs = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--fanout-events' && i + 1 < argv.length) {
      opts.fanoutEvents = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--preload' && i + 1 < argv.length) {
      opts.preload = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--latency-samples' && i + 1 < argv.length) {
      opts.latencySamples = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--stress') {
      opts.stress = true;
    } else if (a === '--soak-seconds' && i + 1 < argv.length) {
      opts.soakSeconds = Math.max(5, parseInt(argv[++i], 10) || 30);
    } else if (a === '--max-publishers' && i + 1 < argv.length) {
      opts.maxPublishers = Math.max(1, parseInt(argv[++i], 10) || 64);
    } else if (a === '--max-subs' && i + 1 < argv.length) {
      opts.maxSubs = Math.max(1, parseInt(argv[++i], 10) || 800);
    } else if (a === '--soak-pubs' && i + 1 < argv.length) {
      opts.soakPubs = Math.max(1, parseInt(argv[++i], 10) || 4);
    } else if (a === '--soak-subs' && i + 1 < argv.length) {
      opts.soakSubs = Math.max(1, parseInt(argv[++i], 10) || 20);
    } else if (a === '--pipelined' && i + 1 < argv.length) {
      const depths = argv[++i].split(',').map((s) => Math.max(1, parseInt(s, 10) || 0)).filter((n) => n > 0);
      if (depths.length > 0) opts.pipelined = depths;
    } else if (a === '--unpaced') {
      opts.unpaced = true;
    } else if (a === '--durable') {
      opts.durable = true;
    } else if (a === '--async') {
      opts.async = true;
    } else if (a === '--vworkers' && i + 1 < argv.length) {
      opts.vworkers = Math.max(0, parseInt(argv[++i], 10) || 0);
    } else if (a === '--fworkers' && i + 1 < argv.length) {
      opts.fworkers = Math.max(0, parseInt(argv[++i], 10) || 0);
    } else if (a === '--dup-ratio' && i + 1 < argv.length) {
      opts.dupRatio = Math.min(0.95, Math.max(0, parseFloat(argv[++i]) || 0));
    }
  }
  if (opts.quick) {
    opts.events = 200;
    opts.publishers = 2;
    opts.perPublisher = 100;
    opts.subs = 5;
    opts.fanoutEvents = 50;
    opts.preload = 500;
    opts.latencySamples = 20;
  }
  return opts;
}

function percentile(sorted, p) {
  if (sorted.length === 0) return 0;
  const idx = Math.min(sorted.length - 1, Math.ceil((p / 100) * sorted.length) - 1);
  return sorted[Math.max(0, idx)];
}

/* fsync/s from the relay's flush log: post max_seq-fold, one `port=N flush`
 * line is exactly one COMMIT (one fsync). Snapshot the file size up front
 * (flush lines carry no timestamps), count this port's new lines after.
 * Returns null when the log is unreadable. Sync flushes for special kinds
 * don't log; ingest rungs publish kind-1 only, so the count is exact. */
function fsyncSnapshot() {
  const logPath = path.join(ROOT, 'build', 'event_timings.log');
  try {
    return { logPath, size: fs.statSync(logPath).size };
  } catch {
    return { logPath, size: -1 };
  }
}

function fsyncPerSec(snap, port, elapsedMs) {
  if (snap.size < 0 || !(elapsedMs > 0)) return null;
  let added = '';
  try {
    const fd = fs.openSync(snap.logPath, 'r');
    try {
      const end = fs.fstatSync(fd).size;
      if (end > snap.size) {
        const buf = Buffer.alloc(end - snap.size);
        fs.readSync(fd, buf, 0, buf.length, snap.size);
        added = buf.toString('utf8');
      }
    } finally {
      fs.closeSync(fd);
    }
  } catch {
    return null;
  }
  let flushes = 0;
  const prefix = `port=${port} flush batch=`;
  for (const line of added.split('\n')) {
    if (line.startsWith(prefix)) flushes++;
  }
  return Math.round((flushes / (elapsedMs / 1000)) * 10) / 10;
}

function summarize(name, elapsedMs, count, latencies) {
  const sorted = [...latencies].sort((a, b) => a - b);
  const perSec = elapsedMs > 0 ? (count / elapsedMs) * 1000 : 0;
  return {
    name,
    count,
    elapsed_ms: Math.round(elapsedMs),
    per_sec: Math.round(perSec * 10) / 10,
    p50_ms: Math.round(percentile(sorted, 50) * 10) / 10,
    p99_ms: Math.round(percentile(sorted, 99) * 10) / 10,
  };
}

/** Pre-sign N unique kind-1 events (unique ids via indexed content). */
function presignBatch(n, baseCreatedAt) {
  const sk = testSecretKey();
  const events = new Array(n);
  for (let i = 0; i < n; i++) {
    events[i] = signEvent(sk, {
      kind: 1,
      content: `bench payload ${i} ${'x'.repeat(32)}`,
      created_at: baseCreatedAt + i,
    });
  }
  return events;
}

/** Max publish rate per connection (game-tick updates: 25 events/sec).
 * All bench/stress publishers pace sends through pacedSend() so results
 * reflect sustained tick-rate load, not unpaced socket bursts. */
const MAX_EVENTS_PER_SEC = 25;

/* --unpaced: send bursts with no tick-rate delay. pacedSend() and the
 * latency-stage gap both honor this. Standard suite measures game-tick
 * realism by default; --stress --unpaced hunts the true ceiling. */
let UNPACED = false;

/** Send events evenly spaced at most ratePerSec (default tick rate). */
async function pacedSend(conn, events, ratePerSec = MAX_EVENTS_PER_SEC) {
  if (UNPACED) {
    for (const ev of events) conn.sendJson(['EVENT', ev]);
    return;
  }
  const gap = 1000 / ratePerSec;
  let next = Date.now();
  for (const ev of events) {
    conn.sendJson(['EVENT', ev]);
    next += gap;
    const wait = next - Date.now();
    if (wait > 0) await sleep(wait);
  }
}

/** Drain OKs for the given ids; returns arrival offsets (ms) from t0. */
async function collectOks(conn, ids, timeoutMs) {
  const pending = new Set(ids);
  const arrivals = [];
  const t0 = Date.now();
  const deadline = t0 + timeoutMs;
  let accepted = 0;
  let rejected = 0;
  const rejReasons = [];
  while (pending.size > 0) {
    const remaining = deadline - Date.now();
    if (remaining <= 0) {
      throw new Error(`Timeout waiting for ${pending.size} OKs`);
    }
    const msg = await conn.next(remaining);
    if (msg === null) throw new Error('Connection closed while waiting for OKs');
    if (msg[0] === 'OK' && pending.has(msg[1])) {
      pending.delete(msg[1]);
      arrivals.push(Date.now() - t0);
      if (msg[2] === true) accepted++;
      else {
        rejected++;
        if (rejReasons.length < 5) rejReasons.push(msg[3]);
      }
    }
    // Anything else (NOTICE/AUTH refresh) is ignored on a publish-only conn.
  }
  return { arrivals, accepted, rejected, elapsedMs: Date.now() - t0, rejReasons };
}

/** Collect exactly `want` EVENT frames for subId; returns arrival offsets. */
async function collectEvents(conn, subId, want, timeoutMs) {
  const arrivals = [];
  const t0 = Date.now();
  const deadline = t0 + timeoutMs;
  for (;;) {
    if (arrivals.length >= want) break;
    const remaining = deadline - Date.now();
    if (remaining <= 0) {
      throw new Error(`Timeout waiting for EVENTs: got ${arrivals.length}/${want}`);
    }
    const msg = await conn.next(remaining);
    if (msg === null) throw new Error('Connection closed while waiting for EVENTs');
    if (msg[0] === 'EVENT' && msg[1] === subId) arrivals.push(Date.now() - t0);
    else if (msg[0] === 'CLOSED' && msg[1] === subId) {
      throw new Error(`Subscription closed mid-bench: ${msg[3]}`);
    } else if (msg[0] === 'EOSE' && msg[1] === subId) {
      // Live fanout subs get EOSE first, then live EVENTs; keep waiting.
    }
    // Other subs/frames on a shared conn are not expected here.
  }
  return { arrivals, elapsedMs: Date.now() - t0 };
}

async function collectUntilEose(conn, subId, timeoutMs = 30000) {
  let count = 0;
  const t0 = Date.now();
  const deadline = t0 + timeoutMs;
  for (;;) {
    const remaining = deadline - Date.now();
    if (remaining <= 0) throw new Error(`Timeout waiting for EOSE ${subId}`);
    const msg = await conn.next(remaining);
    if (msg === null) throw new Error(`Connection closed waiting for EOSE ${subId}`);
    if (msg[0] === 'EVENT' && msg[1] === subId) count++;
    else if (msg[0] === 'EOSE' && msg[1] === subId) {
      return { count, elapsedMs: Date.now() - t0 };
    } else if (msg[0] === 'CLOSED' && msg[1] === subId) {
      throw new Error(`Subscription ${subId} closed: ${msg[3]}`);
    } else {
      conn.queue.push(msg);
    }
  }
}

/** withRelay + readiness probe: under load the relay may accept its first
 * connection later than Relay.start's fixed 1s sleep. Poll until open. */
let relayExtraArgs = [];
/* Bench-local withRelay: every spawned relay gets main()'s extra args
 * (e.g. --durable-writes) so runs stay comparable by construction. */
async function withRelay(port, fn) {
  return withRelayBase(port, fn, relayExtraArgs);
}
async function withReadyRelay(port, fn, timeoutMs = 20000) {
  const relay = new Relay(port);
  await relay.start(relayExtraArgs);
  try {
    const deadline = Date.now() + timeoutMs;
    for (;;) {
      try {
        const probe = await Conn.open(relay.wsUrl, 2000);
        await probe.close();
        break;
      } catch (err) {
        if (Date.now() >= deadline) throw new Error(`relay not ready on :${port}: ${err.message}`);
        await sleep(500);
      }
    }
    return await fn(relay);
  } finally {
    await relay.stop();
  }
}

async function benchPublishLatency(port, samples) {
  console.log(`\n=== Bench: publish latency (sequential, ${samples} events) ===`);
  const results = await withRelay(port, async (relay) => {
    const { conn } = await relay.connectAndAuth(testSecretKey());
    try {
      const base = Math.floor(Date.now() / 1000) - samples - 10;
      const events = presignBatch(samples, base);
      const lat = [];
      const t0 = Date.now();
      for (const ev of events) {
        const send = Date.now();
        conn.sendJson(['EVENT', ev]);
        const ok = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === ev.id,
          15000,
          `OK for ${ev.id.slice(0, 8)}`,
        );
        // Tick-rate pacing per connection (game-tick updates; skipped --unpaced).
        if (!UNPACED) {
          const gap = 1000 / MAX_EVENTS_PER_SEC - (Date.now() - send);
          if (gap > 0) await sleep(gap);
        }
        assert(ok[2] === true, `Event rejected: ${ok[3]}`);
        lat.push(Date.now() - send);
      }
      return summarize('publish_latency_sequential', Date.now() - t0, samples, lat);
    } finally {
      await conn.close();
    }
  });
  console.log(`  ${JSON.stringify(results)}`);
  console.log('  PASS: publish latency');
  return results;
}

async function benchPublishThroughput(port, total) {
  console.log(`\n=== Bench: publish throughput (pipelined, ${total} events) ===`);
  const results = await withRelay(port, async (relay) => {
    const { conn } = await relay.connectAndAuth(testSecretKey());
    try {
      const base = Math.floor(Date.now() / 1000) - total - 10;
      const events = presignBatch(total, base);
      const t0 = Date.now();
      // Tick-rate pacing: one connection at MAX_EVENTS_PER_SEC.
      await pacedSend(conn, events);
      const { arrivals, accepted, rejected } = await collectOks(
        conn,
        events.map((e) => e.id),
        120000,
      );
      assert(rejected === 0, `${rejected} events rejected`);
      assert(accepted === total, `accepted ${accepted}, expected ${total}`);
      return summarize('publish_throughput_pipelined', Date.now() - t0, total, arrivals);
    } finally {
      await conn.close();
    }
  });
  console.log(`  ${JSON.stringify(results)}`);
  console.log('  PASS: publish throughput');
  return results;
}

/** Pipeline-depth ingest: at most `depth` in-flight events per connection.
 *  Measures how pipeline depth affects throughput (SpaceTimeDB uses ~40). */
async function benchPublishPipelined(port, total, depth) {
  console.log(`\n=== Bench: publish pipelined depth=${depth} (${total} events) ===`);
  const snap = fsyncSnapshot();
  const results = await withRelay(port, async (relay) => {
    const { conn } = await relay.connectAndAuth(testSecretKey());
    try {
      const base = Math.floor(Date.now() / 1000) - total - 10;
      const events = presignBatch(total, base);
      const t0 = Date.now();
      const inFlight = new Map();  // id -> send timestamp
      const arrivals = [];
      let sent = 0;
      let nextSendIdx = 0;

      async function sendNext() {
        while (nextSendIdx < events.length && inFlight.size < depth) {
          const ev = events[nextSendIdx++];
          inFlight.set(ev.id, Date.now());
          conn.sendJson(['EVENT', ev]);
          sent++;
        }
      }

      await sendNext();

      while (arrivals.length < total) {
        const msg = await conn.next(120000);
        if (msg === null) throw new Error('Connection closed');
        if (msg[0] === 'OK' && inFlight.has(msg[1])) {
          const sendTime = inFlight.get(msg[1]);
          inFlight.delete(msg[1]);
          arrivals.push(Date.now() - sendTime);
          assert(msg[2] === true, `Event rejected: ${msg[3]}`);
          await sendNext();
        }
        // Ignore other messages (NOTICE, etc.)
      }

      assert(arrivals.length === total, `collected ${arrivals.length}, expected ${total}`);
      const summary = summarize(`publish_pipelined_depth_${depth}`, Date.now() - t0, total, arrivals);
      const fsyncs = fsyncPerSec(snap, port, summary.elapsed_ms);
      if (fsyncs !== null) {
        summary.fsync_per_sec = fsyncs;
      }
      return summary;
    } finally {
      await conn.close();
    }
  });
  console.log(`  ${JSON.stringify(results)}`);
  console.log(`  PASS: publish pipelined depth=${depth}`);
  return results;
}

/** Duplicate-heavy publish: U unique events + D repeats of already-seen IDs.
 * Every repeat must be accepted AND flagged duplicate (server took the
 * validation-skip path, not a re-store). Runs only with --dup-ratio R. */
async function benchDuplicateHeavy(port, total, dupRatio) {
  const unique = Math.max(1, Math.round(total * (1 - dupRatio)));
  const dups = total - unique;
  console.log(`\n=== Bench: duplicate-heavy publish (${unique} unique + ${dups} repeats) ===`);
  const results = await withRelay(port, async (relay) => {
    const { conn } = await relay.connectAndAuth(testSecretKey());
    try {
      const base = Math.floor(Date.now() / 1000) - total - 10;
      const events = presignBatch(unique, base);
      const resends = [];
      for (let i = 0; i < dups; i++) resends.push(events[i % unique]);
      const t0 = Date.now();
      await pacedSend(conn, events);
      await pacedSend(conn, resends);
      const arrivals = [];
      let accepted = 0;
      let rejected = 0;
      let dupAcks = 0;
      const deadline = Date.now() + 120000;
      while (arrivals.length < total) {
        const remaining = deadline - Date.now();
        if (remaining <= 0) throw new Error(`Timeout waiting for OKs (${arrivals.length}/${total})`);
        const msg = await conn.next(remaining);
        if (msg === null) throw new Error('Connection closed while waiting for OKs');
        if (msg[0] === 'OK') {
          arrivals.push(Date.now() - t0);
          if (msg[2] === true) accepted++;
          else rejected++;
          if (typeof msg[3] === 'string' && msg[3].indexOf('duplicate') !== -1) dupAcks++;
        }
      }
      assert(rejected === 0, `${rejected} events rejected`);
      assert(accepted === total, `accepted ${accepted}, expected ${total}`);
      assert(dupAcks === dups, `duplicate-flagged ${dupAcks}, expected ${dups} repeats`);
      return { ...summarize('publish_dup_heavy', Date.now() - t0, total, arrivals), dup_acks: dupAcks };
    } finally {
      await conn.close();
    }
  });
  console.log(`  ${JSON.stringify(results)}`);
  console.log('  PASS: duplicate-heavy publish');
  return results;
}

async function benchConcurrentIngest(port, publishers, perPublisher) {
  const total = publishers * perPublisher;
  console.log(`\n=== Bench: concurrent ingest (${publishers}x${perPublisher} = ${total}) ===`);
  const results = await withRelay(port, async (relay) => {
    const conns = [];
    try {
      for (let i = 0; i < publishers; i++) {
        const { conn } = await relay.connectAndAuth(randomSecretKey());
        conns.push(conn);
      }
      const base = Math.floor(Date.now() / 1000) - total - 100;
      // Pre-sign before t0: JS signing (~4ms/event) is harness cost, not relay cost.
      const batches = conns.map((_, pi) => presignBatch(perPublisher, base + pi * perPublisher));
      const t0 = Date.now();
      const workers = conns.map(async (conn, pi) => {
        // Distinct created_at ranges per publisher keep ids unique.
        const events = batches[pi];
        // Tick-rate pacing per connection (game-tick updates).
        await pacedSend(conn, events);
        const res = await collectOks(
          conn,
          events.map((e) => e.id),
          120000,
        );
        assert(res.rejected === 0, `publisher ${pi}: ${res.rejected} rejected`);
        console.log(`    publisher ${pi}: ${events.length} OKs in ${res.elapsedMs}ms`);
        return res.arrivals;
      });
      const all = (await Promise.all(workers)).flat();
      assert(all.length === total, `collected ${all.length}, expected ${total}`);
      return summarize('concurrent_ingest', Date.now() - t0, total, all);
    } finally {
      for (const c of conns) {
        try {
          await c.close();
        } catch {
          /* ignore */
        }
      }
    }
  });
  console.log(`  ${JSON.stringify(results)}`);
  console.log('  PASS: concurrent ingest');
  return results;
}

async function benchFanout(port, subs, fanoutEvents) {
  console.log(`\n=== Bench: live fanout (${subs} subs x ${fanoutEvents} events) ===`);
  const results = await withReadyRelay(port, async (relay) => {
    const watchers = [];
    try {
      for (let i = 0; i < subs; i++) {
        const { conn } = await relay.connectAndAuth(randomSecretKey());
        watchers.push(conn);
        if ((i + 1) % 25 === 0) await sleep(200);
      }
      const subId = 'bench-fanout';
      for (const w of watchers) {
        w.sendJson(['REQ', subId, { kinds: [1] }]);
      }
      for (const w of watchers) {
        await w.waitFor((m) => m[0] === 'EOSE' && m[1] === subId, 15000, 'EOSE');
      }
      console.log(`  ${subs} subscribers ready`);

      const { conn: pub } = await relay.connectAndAuth(testSecretKey());
      watchers.push(pub);
      const base = Math.floor(Date.now() / 1000);
      const events = presignBatch(fanoutEvents, base);
      const collectors = watchers.slice(0, subs).map((w) => collectEvents(w, subId, fanoutEvents, 120000));
      const t0 = Date.now();
      // Tick-rate pacing per connection (game-tick updates).
      await pacedSend(pub, events);
      const pubOks = await collectOks(
        pub,
        events.map((e) => e.id),
        120000,
      );
      assert(pubOks.rejected === 0, `${pubOks.rejected} publishes rejected`);
      const settled = await Promise.all(collectors);
      const elapsedMs = Date.now() - t0;
      const delivered = subs * fanoutEvents;
      const all = settled.flatMap((s) => s.arrivals);
      return {
        ...summarize('live_fanout_delivered', elapsedMs, delivered, all),
        subs,
        fanout_events: fanoutEvents,
      };
    } finally {
      for (const c of watchers) {
        try {
          await c.close();
        } catch {
          /* ignore */
        }
      }
    }
  });
  console.log(`  ${JSON.stringify(results)}`);
  console.log('  PASS: live fanout');
  return results;
}

async function benchHistoricalQuery(port, preload) {
  console.log(`\n=== Bench: historical query (preload ${preload}) ===`);
  const results = await withRelay(port, async (relay) => {
    const { conn: pub } = await relay.connectAndAuth(testSecretKey());
    try {
      const base = Math.floor(Date.now() / 1000) - preload - 10;
      const events = presignBatch(preload, base);
      // Tick-rate pacing per connection (game-tick updates); preload is history.
      await pacedSend(pub, events);
      const pre = await collectOks(
        pub,
        events.map((e) => e.id),
        120000,
      );
      assert(pre.rejected === 0, `${pre.rejected} preload events rejected`);
      console.log(`  preloaded ${preload} in ${pre.elapsedMs}ms`);

      const { conn: reader } = await relay.connectAndAuth(randomSecretKey());
      try {
        const subId = 'bench-query';
        const t0 = Date.now();
        reader.sendJson(['REQ', subId, { kinds: [1], limit: preload }]);
        const { count, elapsedMs } = await collectUntilEose(reader, subId, 60000);
        void t0;
        // The relay clamps REQ page limits to max_query_limit (default 500),
        // so a single REQ returns one capped page; COUNT merges the DB page
        // with the unflushed cache and must see the full preload set.
        const pageCap = Math.min(preload, 500);
        assert(count >= pageCap, `expected >=${pageCap} events (capped page), got ${count}`);
        const summary = summarize('historical_query_eose', elapsedMs, count, [elapsedMs]);
        // COUNT over the same set. Note: the DB half of COUNT is page-capped
        // (filter limit parses to max 500), but the cache half is not, so a
        // fully unflushed preload correctly counts in full.
        const t1 = Date.now();
        reader.sendJson(['COUNT', 'bench-count', { kinds: [1], limit: preload }]);
        const verdict = await reader.waitFor(
          (m) =>
            (m[0] === 'COUNT' && m[1] === 'bench-count') ||
            (m[0] === 'CLOSED' && m[1] === 'bench-count'),
          30000,
          'COUNT verdict',
        );
        const countMs = Date.now() - t1;
        assert(verdict[0] === 'COUNT', `COUNT rejected: ${JSON.stringify(verdict)}`);
        // Read-your-writes: COUNT merges the DB page with unflushed cache
        // entries, so it must see the full preload set once every OK is in.
        assert(verdict[2].count >= preload, `COUNT saw ${verdict[2].count}, preloaded ${preload}`);
        return { ...summary, count_ms: countMs, count_value: verdict[2].count };
      } finally {
        await reader.close();
      }
    } finally {
      await pub.close();
    }
  });
  console.log(`  ${JSON.stringify(results)}`);
  console.log('  PASS: historical query');
  return results;
}

/* ============================================================================
 * STRESS SUITE (--stress): escalating ladders to find the ceiling.
 *
 * Every rung runs on a FRESH relay (clean DB) so a slow/broken rung cannot
 * poison the next. A rung failure is recorded as the breaking point, not a
 * harness failure. Goals: max concurrent publishers, max live subscribers,
 * max payload throughput, connection-churn survival, sustained mixed soak.
 * ============================================================================ */

/** One concurrent-ingest rung with P publishers x K events. Throws on failure. */
async function stressIngestRung(port, publishers, perPublisher, timeoutMs = 240000) {
  return withReadyRelay(port, async (relay) => {
    const conns = [];
    try {
      for (let i = 0; i < publishers; i++) {
        const { conn } = await relay.connectAndAuth(randomSecretKey());
        conns.push(conn);
        if ((i + 1) % 16 === 0) await sleep(100);
      }
      const total = publishers * perPublisher;
      const base = Math.floor(Date.now() / 1000) - total - 1000;
      // Pre-sign before t0: JS signing (~4ms/event) is harness cost, not relay cost.
      const batches = conns.map((_, pi) => presignBatch(perPublisher, base + pi * perPublisher));
      const t0 = Date.now();
      const workers = conns.map(async (conn, pi) => {
        const events = batches[pi];
        // Tick-rate pacing per connection (game-tick updates).
        await pacedSend(conn, events);
        const res = await collectOks(conn, events.map((e) => e.id), timeoutMs);
        if (res.rejected !== 0) throw new Error(`publisher ${pi}: ${res.rejected} rejected e.g. ${JSON.stringify(res.rejReasons)}`);
        return res.arrivals;
      });
      const all = (await Promise.all(workers)).flat();
      if (all.length !== total) throw new Error(`collected ${all.length}/${total} OKs`);
      return summarize(`ingest_${publishers}x${perPublisher}`, Date.now() - t0, total, all);
    } finally {
      for (const c of conns) {
        try { await c.close(); } catch { /* ignore */ }
      }
    }
  });
}

/** One fanout rung with S subscribers and F events. Throws on failure. */
async function stressFanoutRung(port, subs, fanoutEvents, timeoutMs = 180000) {
  return withReadyRelay(port, async (relay) => {
    const watchers = [];
    try {
      for (let i = 0; i < subs; i++) {
        const { conn } = await relay.connectAndAuth(randomSecretKey());
        watchers.push(conn);
        if ((i + 1) % 25 === 0) await sleep(200);
      }
      const subId = 'stress-fanout';
      for (const w of watchers) w.sendJson(['REQ', subId, { kinds: [1] }]);
      for (const w of watchers) {
        await w.waitFor((m) => m[0] === 'EOSE' && m[1] === subId, 60000, 'EOSE');
      }
      const { conn: pub } = await relay.connectAndAuth(testSecretKey());
      watchers.push(pub);
      const base = Math.floor(Date.now() / 1000);
      const events = presignBatch(fanoutEvents, base);
      const collectors = watchers.slice(0, subs).map((w) => collectEvents(w, subId, fanoutEvents, timeoutMs));
      const t0 = Date.now();
      // Tick-rate pacing per connection (game-tick updates).
      await pacedSend(pub, events);
      const pubOks = await collectOks(pub, events.map((e) => e.id), timeoutMs);
      if (pubOks.rejected !== 0) throw new Error(`${pubOks.rejected} publishes rejected`);
      await Promise.all(collectors);
      const elapsedMs = Date.now() - t0;
      return {
        ...summarize(`fanout_${subs}x${fanoutEvents}`, elapsedMs, subs * fanoutEvents,
          [elapsedMs]),
        subs,
        fanout_events: fanoutEvents,
      };
    } finally {
      for (const c of watchers) {
        try { await c.close(); } catch { /* ignore */ }
      }
    }
  });
}

/** Liveness probe: fresh relay answers AUTH + REQ/EOSE. Throws when down. */
async function stressProbe(port) {
  await withReadyRelay(port, async (relay) => {
    const { conn } = await relay.connectAndAuth(testSecretKey());
    try {
      conn.sendJson(['REQ', 'probe', { kinds: [1], limit: 1 }]);
      await conn.waitFor((m) => m[0] === 'EOSE' && m[1] === 'probe', 15000, 'EOSE');
    } finally {
      await conn.close();
    }
  }, 10000);
}

async function stressPublishers(out, opts) {
  console.log('\n### STRESS: concurrent-publisher ladder (fresh relay per rung) ###');
  const ladder = [4, 8, 16, 32, 64, 128, 256, 512].filter((n) => n <= opts.maxPublishers);
  const perPublisher = 100;
  for (const p of ladder) {
    try {
      const r = await stressIngestRung(PORT_PUBLISH, p, perPublisher);
      console.log(`  rung publishers=${p}: ${JSON.stringify(r)}`);
      out.rungs.push({ ladder: 'publishers', publishers: p, status: 'ok', ...r });
    } catch (err) {
      console.log(`  rung publishers=${p}: BROKE: ${err.message}`);
      out.rungs.push({ ladder: 'publishers', publishers: p, status: 'broken', error: err.message });
      out.breakingPoints.publishers = p;
      break;
    }
  }
  if (out.breakingPoints.publishers === undefined) {
    console.log(`  ladder survived to maxPublishers=${opts.maxPublishers}: raise --max-publishers`);
  }
}

async function stressSubscribers(out, opts) {
  console.log('\n### STRESS: subscriber ladder (fresh relay per rung) ###');
  const ladder = [50, 100, 200, 400, 800, 1600, 3200, 6400].filter((n) => n <= opts.maxSubs);
  for (const s of ladder) {
    try {
      const r = await stressFanoutRung(PORT_FANOUT, s, 50);
      console.log(`  rung subs=${s}: ${JSON.stringify(r)}`);
      out.rungs.push({ ladder: 'subscribers', subs: s, status: 'ok', ...r });
    } catch (err) {
      console.log(`  rung subs=${s}: BROKE: ${err.message}`);
      out.rungs.push({ ladder: 'subscribers', subs: s, status: 'broken', error: err.message });
      out.breakingPoints.subscribers = s;
      break;
    }
  }
  if (out.breakingPoints.subscribers === undefined) {
    console.log(`  ladder survived to maxSubs=${opts.maxSubs}: raise --max-subs`);
  }
}

async function stressBigPayload(out) {
  console.log('\n### STRESS: max-payload ingest (60KB content x 200, pipelined) ###');
  try {
    const r = await withReadyRelay(PORT_QUERY, async (relay) => {
      const { conn } = await relay.connectAndAuth(testSecretKey());
      try {
        const sk = testSecretKey();
        const base = Math.floor(Date.now() / 1000) - 1000;
        const big = 'B'.repeat(60 * 1024);
        const events = [];
        for (let i = 0; i < 200; i++) {
          events.push(signEvent(sk, { kind: 1, content: `${big}${i}`, created_at: base + i }));
        }
        const t0 = Date.now();
        // Tick-rate pacing (game-tick updates).
        await pacedSend(conn, events);
        const res = await collectOks(conn, events.map((e) => e.id), 240000);
        if (res.rejected !== 0) throw new Error(`${res.rejected} rejected`);
        const bytes = events.reduce((a, e) => a + JSON.stringify(e).length, 0);
        const s = summarize('big_payload_60KBx200', Date.now() - t0, 200, res.arrivals);
        return { ...s, bytes_total: bytes, mb_per_sec: Math.round((bytes / (s.elapsed_ms / 1000) / 1048576) * 10) / 10 };
      } finally {
        await conn.close();
      }
    });
    console.log(`  ${JSON.stringify(r)}`);
    out.rungs.push({ ladder: 'payload', status: 'ok', ...r });
  } catch (err) {
    console.log(`  BROKE: ${err.message}`);
    out.rungs.push({ ladder: 'payload', status: 'broken', error: err.message });
    out.breakingPoints.payload = true;
  }
}

async function stressChurn(out, workers = 8, cycles = 50) {
  console.log(`\n### STRESS: connection churn (${workers} workers x ${cycles} connect/auth/req/close) ###`);
  try {
    const r = await withReadyRelay(PORT_QUERY, async (relay) => {
      const t0 = Date.now();
      let ok = 0;
      let fail = 0;
      const lat = [];
      await Promise.all(Array.from({ length: workers }, async () => {
        for (let i = 0; i < cycles; i++) {
          const t1 = Date.now();
          try {
            const { conn } = await relay.connectAndAuth(randomSecretKey());
            try {
              conn.sendJson(['REQ', 'churn', { kinds: [1], limit: 1 }]);
              await conn.waitFor((m) => m[0] === 'EOSE' && m[1] === 'churn', 15000, 'EOSE');
            } finally {
              await conn.close();
            }
            ok++;
            lat.push(Date.now() - t1);
          } catch {
            fail++;
          }
        }
      }));
      const s = summarize('churn_connect_cycles', Date.now() - t0, ok, lat);
      if (fail > 0) throw new Error(`${fail}/${ok + fail} churn cycles failed`);
      return s;
    });
    console.log(`  ${JSON.stringify(r)}`);
    out.rungs.push({ ladder: 'churn', status: 'ok', ...r });
  } catch (err) {
    console.log(`  BROKE: ${err.message}`);
    out.rungs.push({ ladder: 'churn', status: 'broken', error: err.message });
    out.breakingPoints.churn = true;
  }
}

async function stressSoak(out, opts) {
  const soakPubs = opts.soakPubs || 4;
  const soakSubs = opts.soakSubs || 20;
  console.log(`\n### STRESS: mixed soak (${opts.soakSeconds}s: ${soakPubs} publishers + ${soakSubs} subscribers) ###`);
  try {
    const r = await withReadyRelay(PORT_FANOUT, async (relay) => {
      const subs = [];
      for (let i = 0; i < soakSubs; i++) {
        const { conn } = await relay.connectAndAuth(randomSecretKey());
        subs.push(conn);
      }
      const subId = 'soak';
      for (const s of subs) s.sendJson(['REQ', subId, { kinds: [1] }]);
      for (const s of subs) {
        await s.waitFor((m) => m[0] === 'EOSE' && m[1] === subId, 30000, 'EOSE');
      }
      const pubs = [];
      for (let i = 0; i < soakPubs; i++) {
        const { conn } = await relay.connectAndAuth(randomSecretKey());
        pubs.push(conn);
      }
      // Subscribers drain continuously; count deliveries.
      let delivered = 0;
      let subErrors = 0;
      const deadline = Date.now() + opts.soakSeconds * 1000;
      const drainers = subs.map(async (s) => {
        while (Date.now() < deadline) {
          try {
            const msg = await s.next(5000);
            if (msg === null) break;
            if (msg[0] === 'EVENT' && msg[1] === subId) delivered++;
          } catch {
            subErrors++;
            break;
          }
        }
      });
      // Publishers loop batches until the deadline.
      let sent = 0;
      let acked = 0;
      let pubErrors = 0;
      const sk = testSecretKey();
      let seq = 0;
      const t0 = Date.now();
      await Promise.all(pubs.map(async (conn) => {
        while (Date.now() < deadline) {
          const batchStart = Date.now();
          const batch = [];
          const now = Math.floor(Date.now() / 1000);
          for (let i = 0; i < 25; i++) {
            batch.push(signEvent(sk, { kind: 1, content: `soak ${seq++}`, created_at: now }));
          }
          try {
            for (const ev of batch) conn.sendJson(['EVENT', ev]);
            sent += batch.length;
            const res = await collectOks(conn, batch.map((e) => e.id), 60000);
            acked += res.accepted;
            pubErrors += res.rejected;
          } catch {
            pubErrors += batch.length;
          }
          // Tick-rate pacing: at most 25 events/sec per connection (skipped --unpaced).
          if (!UNPACED) {
            const wait = 1000 - (Date.now() - batchStart);
            if (wait > 0) await sleep(wait);
          }
        }
      }));
      await Promise.all(drainers);
      const elapsedMs = Date.now() - t0;
      for (const c of [...subs, ...pubs]) {
        try { await c.close(); } catch { /* ignore */ }
      }
      return {
        name: 'mixed_soak',
        soak_seconds: opts.soakSeconds,
        elapsed_ms: elapsedMs,
        published_per_sec: Math.round((acked / elapsedMs) * 1000 * 10) / 10,
        delivered_per_sec: Math.round((delivered / elapsedMs) * 1000 * 10) / 10,
        sent, acked, pub_errors: pubErrors, delivered, sub_errors: subErrors,
      };
    });
    console.log(`  ${JSON.stringify(r)}`);
    out.rungs.push({ ladder: 'soak', status: 'ok', ...r });
  } catch (err) {
    console.log(`  BROKE: ${err.message}`);
    out.rungs.push({ ladder: 'soak', status: 'broken', error: err.message });
    out.breakingPoints.soak = true;
  }
}

async function runStress(opts) {
  const out = {
    started_at: new Date().toISOString(),
    opts,
    rungs: [],
    breakingPoints: {},
  };
  await stressPublishers(out, opts);
  await stressSubscribers(out, opts);
  await stressBigPayload(out);
  await stressChurn(out);
  await stressSoak(out, opts);
  try {
    await stressProbe(PORT_PUBLISH);
    out.relay_alive_afterwards = true;
  } catch (err) {
    out.relay_alive_afterwards = false;
    out.relay_probe_error = err.message;
  }
  out.finished_at = new Date().toISOString();
  return out;
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  UNPACED = !!opts.unpaced;
  relayExtraArgs = opts.async ? ['--no-durable-writes'] : (opts.durable ? ['--durable-writes'] : []);
  if (opts.vworkers > 0) relayExtraArgs.push('--validation-workers', String(opts.vworkers));
  if (opts.fworkers > 0) relayExtraArgs.push('--fanout-workers', String(opts.fworkers));
  if (opts.stress) {
    console.log('='.repeat(60));
    console.log(`NOSTROGOTHO STRESS (breaking-point suite, unpaced=${UNPACED} mode=${opts.async ? 'async' : 'durable'})`);
    console.log('='.repeat(60));
    try {
      Relay.checkBinary();
    } catch (err) {
      console.error(`FAIL: ${err.message}`);
      process.exit(1);
    }
    let out;
    try {
      out = await runStress(opts);
    } catch (err) {
      console.error(`FAIL (harness crash): ${err.message}`);
      process.exit(1);
    }
    const json = JSON.stringify(out, null, 2);
    console.log(`\n${'='.repeat(60)}`);
    console.log('STRESS RESULTS (json):');
    console.log(json);
    console.log('BREAKING POINTS:', JSON.stringify(out.breakingPoints));
    try {
      const outPath = path.join(ROOT, 'build', 'bench_stress.json');
      fs.mkdirSync(path.dirname(outPath), { recursive: true });
      fs.writeFileSync(outPath, json);
      console.log(`wrote ${outPath}`);
    } catch (err) {
      console.log(`note: could not write build/bench_stress.json: ${err.message}`);
    }
    console.log('STRESS: suite complete');
    return;
  }
  console.log('='.repeat(60));
  console.log(`NOSTROGOTHO BENCH (quick=${opts.quick} unpaced=${UNPACED} mode=${opts.async ? 'async' : 'durable'})`);
  console.log('='.repeat(60));
  try {
    Relay.checkBinary();
  } catch (err) {
    console.error(`FAIL: ${err.message}`);
    process.exit(1);
  }
  const out = { started_at: new Date().toISOString(), opts, results: {} };
  try {
    /* Ingest at pipeline depths 1, 8, 40 (per plan) unless --pipelined
     * selects depths. Record before claiming a ceiling. */
    const pipelineDepths = opts.pipelined || [1, 8, 40];
    out.results.publish_pipeline = {};
    for (const depth of pipelineDepths) {
      console.log(`\n=== Baseline: pipeline depth ${depth} ===`);
      out.results.publish_pipeline[depth] = await benchPublishPipelined(PORT_PUBLISH, opts.events, depth);
    }

    out.results.publish_latency = await benchPublishLatency(PORT_PUBLISH, opts.latencySamples);
    out.results.publish_throughput = await benchPublishThroughput(PORT_PUBLISH, opts.events);
    if (opts.dupRatio > 0) {
      out.results.publish_dup_heavy =
        await benchDuplicateHeavy(PORT_PUBLISH, opts.events, opts.dupRatio);
    }
    out.results.concurrent_ingest = await benchConcurrentIngest(PORT_PUBLISH, opts.publishers, opts.perPublisher);
    out.results.live_fanout = await benchFanout(PORT_FANOUT, opts.subs, opts.fanoutEvents);
    out.results.historical_query = await benchHistoricalQuery(PORT_QUERY, opts.preload);
  } catch (err) {
    console.error(`FAIL: ${err.message}`);
    process.exit(1);
  }
  out.finished_at = new Date().toISOString();
  const json = JSON.stringify(out, null, 2);
  console.log(`\n${'='.repeat(60)}`);
  console.log('BENCH RESULTS (json):');
  console.log(json);
  try {
    const outPath = path.join(ROOT, 'build', 'bench_results.json');
    fs.mkdirSync(path.dirname(outPath), { recursive: true });
    fs.writeFileSync(outPath, json);
    console.log(`wrote ${outPath}`);
  } catch (err) {
    console.log(`note: could not write build/bench_results.json: ${err.message}`);
  }
  console.log('BENCH: all workloads passed');
}

main();
