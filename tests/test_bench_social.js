/**
 * Benchmark: a realistic social graph at scale.
 *
 * The follow-list bench answers "one user with a giant list". This one asks
 * what the relay does when the WHOLE graph is large and every feed is deep:
 * thousands of users, each following thousands of others, each with ~100
 * posts of 200-2000 random characters.
 *
 * Stages:
 *
 *   1. ingest posts: U users x P notes (200-2000 random chars). Events are
 *      signed by a worker pool (pure-JS Schnorr would dominate the run on
 *      the main thread) and pipelined through authenticated connections.
 *   2. ingest follow lists: U kind-3 events with F `p` tags each.
 *   3. sampled feeds: each sampled user fetches their own list from the
 *      relay, then pipelines one REQ per 256-author chunk (the canonical
 *      client pattern for >256 follows). The merged newest `--page-limit`
 *      events are compared EXACTLY against the ground truth computed from
 *      the generated graph, and every single-user page must arrive inside
 *      the 100 ms user-experience budget.
 *   4. concurrent feeds: `--concurrent` users fetch pages in `--waves`
 *      waves; report p50/p95/p99/max and aggregate throughput.
 *   5. full feed walk: `--walk-users` users walk EVERY post of EVERY follow
 *      (until-paginated, all author chunks in parallel) and report what
 *      "all the content" costs when each follow has P posts.
 *
 * Usage:
 *   node tests/test_bench_social.js [--quick]
 *     [--users 2000] [--follows 1000] [--posts 100]
 *     [--page-limit 100] [--feed-chunk 256]
 *     [--sample 20] [--concurrent 200] [--waves 5] [--walk-users 1]
 *     [--sign-workers cores] [--publishers 4]
 *
 * Port 7486 (own relay, database wiped on start).
 */
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { Worker } from 'node:worker_threads';
import {
  Relay,
  randomSecretKey,
  pubkeyOf,
  assert,
  withRelay,
} from './relay.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const PORT = 7486;
const FEED_BUDGET_MS = 100;
const CONTENT_MIN = 200;
const CONTENT_MAX = 2000;

/* ---- deterministic graph ------------------------------------------------ */

function mulberry32(a) {
  return function next() {
    a |= 0;
    a = (a + 0x6d2b79f5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function userSeed(u) {
  return (0x9e3779b9 ^ Math.imul(u + 1, 0x85ebca6b)) >>> 0;
}

/**
 * Deterministic follow set for user u: F distinct users drawn from the
 * whole network, never u itself. Regenerated on demand (publishing a list,
 * computing a feed's ground truth) instead of keeping U x F indices in
 * memory.
 */
function followsFor(u, users, follows) {
  const rand = mulberry32(userSeed(u));
  const pool = new Uint32Array(users);
  for (let i = 0; i < users; i++) pool[i] = i;
  const want = Math.min(follows, users - 1);
  const chosen = [];
  for (let k = 0; k < users && chosen.length < want; k++) {
    const j = k + ((rand() * (users - k)) | 0);
    const tmp = pool[k];
    pool[k] = pool[j];
    pool[j] = tmp;
    if (pool[k] !== u) chosen.push(pool[k]);
  }
  return chosen;
}

function sampleUsers(count, users, seed) {
  const rand = mulberry32(seed >>> 0);
  const arr = Array.from({ length: users }, (_, i) => i);
  const n = Math.min(count, users);
  for (let i = 0; i < n; i++) {
    const j = i + ((rand() * (users - i)) | 0);
    const tmp = arr[i];
    arr[i] = arr[j];
    arr[j] = tmp;
  }
  return arr.slice(0, n);
}

/* ---- signer pool --------------------------------------------------------- */

class SignerPool {
  constructor(count) {
    this.workers = [];
    this.idle = [];
    this.waiters = [];
    for (let i = 0; i < count; i++) {
      const worker = new Worker(new URL('./social_sign_worker.js', import.meta.url));
      this.workers.push(worker);
      this.idle.push(worker);
    }
  }

  async acquire() {
    if (this.idle.length > 0) return this.idle.pop();
    return await new Promise((resolve) => this.waiters.push(resolve));
  }

  release(worker) {
    const waiter = this.waiters.shift();
    if (waiter) waiter(worker);
    else this.idle.push(worker);
  }

  async run(request) {
    const worker = await this.acquire();
    return await new Promise((resolve, reject) => {
      let settled = false;
      const onMessage = (msg) => {
        if (settled) return;
        settled = true;
        worker.off('message', onMessage);
        worker.off('error', onError);
        this.release(worker);
        if (msg.type === 'error') reject(new Error(msg.error));
        else resolve(msg);
      };
      const onError = (err) => {
        if (settled) return;
        settled = true;
        worker.off('message', onMessage);
        reject(err);
      };
      worker.on('message', onMessage);
      worker.on('error', onError);
      worker.postMessage(request);
    });
  }

  async close() {
    await Promise.all(this.workers.map((worker) => worker.terminate()));
  }
}

/* ---- protocol helpers ---------------------------------------------------- */

let subCounter = 0;
function nextSub(tag) {
  subCounter++;
  return `s${subCounter}-${tag}`;
}

async function publishFrames(conn, items, timeoutMs = 180000) {
  const pending = new Set(items.map((item) => item.id));
  for (const item of items) conn.ws.send(item.frame);
  while (pending.size > 0) {
    const msg = await conn.next(timeoutMs);
    if (msg === null) {
      throw new Error(`connection closed with ${pending.size} OKs pending`);
    }
    if (msg[0] === 'OK' && pending.has(msg[1])) {
      pending.delete(msg[1]);
      if (msg[2] !== true) {
        throw new Error(`event rejected: ${msg[3]}`);
      }
    } else if (msg[0] === 'NOTICE') {
      throw new Error(`NOTICE while publishing: ${msg[1]}`);
    }
  }
}

async function waitDurable(conn, timeoutMs = 300000) {
  conn.sendJson(['WAIT_FOR_SEQ']);
  const msg = await conn.waitFor(
    (m) => m[0] === 'SEQ_SYNCED',
    timeoutMs,
    'SEQ_SYNCED',
  );
  assert(msg[0] === 'SEQ_SYNCED', `WAIT_FOR_SEQ answered ${msg[0]}`);
}

async function fetchFollowList(conn, pubkey) {
  const sub = nextSub('list');
  conn.sendJson(['REQ', sub, { kinds: [3], authors: [pubkey], limit: 1 }]);
  const events = [];
  for (;;) {
    const msg = await conn.next(60000);
    if (msg === null) throw new Error('connection closed fetching follow list');
    if (msg[0] === 'EVENT' && msg[1] === sub) events.push(msg[2]);
    else if (msg[0] === 'EOSE' && msg[1] === sub) break;
    else if (msg[0] === 'CLOSED' && msg[1] === sub) {
      throw new Error(`follow list subscription closed: ${msg[3]}`);
    }
  }
  conn.sendJson(['CLOSE', sub]);
  assert(events.length === 1,
    `author fetch returned ${events.length} kind-3 events, want 1`);
  const authors = events[0].tags
    .filter((tag) => tag[0] === 'p')
    .map((tag) => tag[1]);
  return { event: events[0], authors };
}

/**
 * Pipeline one {authors, kinds:[1], limit} REQ per author chunk and collect
 * the union until every chunk EOSEs. Timestamps are unique, so the union's
 * newest `limit` events must equal the feed's true newest `limit` events
 * (each chunk's newest `limit` contains its contribution to the global top).
 */
async function fetchPage(conn, tag, authors, opts) {
  const subs = [];
  const subSet = new Set();
  const t0 = Date.now();
  for (let off = 0; off < authors.length; off += opts.chunk) {
    const sub = nextSub(`${tag}-${off}`);
    subs.push(sub);
    subSet.add(sub);
    conn.sendJson(['REQ', sub, {
      authors: authors.slice(off, off + opts.chunk),
      kinds: [1],
      limit: opts.pageLimit,
    }]);
  }
  let firstEventMs = null;
  const events = [];
  const done = new Set();
  while (done.size < subs.length) {
    const msg = await conn.next(300000);
    if (msg === null) throw new Error('connection closed reading feed page');
    if (msg[0] === 'EVENT' && subSet.has(msg[1])) {
      if (firstEventMs === null) firstEventMs = Date.now() - t0;
      events.push({
        id: msg[2].id,
        created_at: msg[2].created_at,
        kind: msg[2].kind,
        len: msg[2].content.length,
      });
    } else if (msg[0] === 'EOSE' && subSet.has(msg[1])) {
      done.add(msg[1]);
    } else if (msg[0] === 'CLOSED' && subSet.has(msg[1])) {
      throw new Error(`feed subscription closed: ${msg[3]}`);
    }
  }
  const ms = Date.now() - t0;
  for (const sub of subs) conn.sendJson(['CLOSE', sub]);
  return { ms, firstEventMs, events, requests: subs.length };
}

function expectedPageIds(user, opts, ctx) {
  const follows = new Set(followsFor(user, opts.users, opts.follows));
  const want = Math.min(opts.pageLimit, opts.follows * opts.posts);
  const ids = [];
  for (let seq = opts.users * opts.posts - 1; seq >= 0 && ids.length < want; seq--) {
    if (!follows.has(seq % opts.users)) continue;
    const id = ctx.postIds[seq];
    assert(id, `missing post id at seq ${seq}`);
    ids.push(id);
  }
  assert(ids.length === want,
    `ground truth found ${ids.length} of ${want} newest events for user ${user}`);
  return ids;
}

function verifyPage(user, authors, page, expected, opts) {
  assert(authors.length === Math.min(opts.follows, opts.users - 1),
    `feed for user ${user} has ${authors.length} authors, want ${opts.follows}`);
  assert(page.requests === Math.ceil(authors.length / opts.chunk),
    `feed for user ${user} issued ${page.requests} REQs, want ${Math.ceil(authors.length / opts.chunk)}`);
  for (const ev of page.events) {
    assert(ev.kind === 1, `feed for user ${user} returned kind ${ev.kind}`);
    assert(ev.len >= CONTENT_MIN && ev.len <= CONTENT_MAX,
      `feed for user ${user} returned a ${ev.len}-char post`);
  }
  const sorted = page.events.slice().sort((a, b) => {
    if (b.created_at !== a.created_at) return b.created_at - a.created_at;
    return a.id < b.id ? -1 : 1;
  });
  const unique = new Set(sorted.map((ev) => ev.id));
  assert(unique.size === sorted.length,
    `feed for user ${user} contained duplicate events`);
  const top = sorted.slice(0, expected.length).map((ev) => ev.id);
  assert(top.length === expected.length,
    `feed for user ${user} delivered ${top.length} of ${expected.length} page events`);
  for (let i = 0; i < expected.length; i++) {
    assert(top[i] === expected[i],
      `feed for user ${user} page mismatch at position ${i}`);
  }
}

/* ---- ingest -------------------------------------------------------------- */

function postRequest(u, opts, ctx) {
  const posts = [];
  for (let j = 0; j < opts.posts; j++) {
    posts.push({
      seq: j * opts.users + u,
      created_at: ctx.baseTs + j * opts.users + u,
    });
  }
  return {
    type: 'posts',
    user: u,
    sk: ctx.skHex[u],
    seed: userSeed(u),
    kind: 1,
    posts,
  };
}

function listRequest(u, opts, ctx) {
  const follows = followsFor(u, opts.users, opts.follows);
  return {
    type: 'list',
    user: u,
    sk: ctx.skHex[u],
    authors: follows.map((idx) => ctx.pubkeys[idx]),
    created_at: ctx.baseTs - 1 - u,
  };
}

function userBatches(users, size) {
  const batches = [];
  for (let u = 0; u < users; u += size) {
    const batch = [];
    for (let v = u; v < Math.min(users, u + size); v++) batch.push(v);
    batches.push(batch);
  }
  return batches;
}

async function signBatches(pool, batches, makeRequest) {
  return await Promise.all(batches.map((u) => pool.run(makeRequest(u))));
}

async function ingestPosts(opts, ctx) {
  const batches = userBatches(opts.users, opts.signWorkers);
  const signBatch = (batch) =>
    signBatches(ctx.pool, batch, (u) => postRequest(u, opts, ctx));
  let pending = signBatch(batches[0]);
  const t0 = Date.now();
  for (let i = 0; i < batches.length; i++) {
    const signed = await pending;
    pending = i + 1 < batches.length ? signBatch(batches[i + 1]) : null;
    for (const result of signed) {
      for (const item of result.items) {
        ctx.postIds[item.seq] = item.id;
        ctx.postBytes += item.frame.length;
        ctx.contentBytes += item.len;
      }
      ctx.postsSigned++;
    }
    const buckets = ctx.publishers.map(() => []);
    signed.forEach((result, k) => {
      buckets[k % buckets.length].push(...result.items);
    });
    await Promise.all(buckets.map((items, k) =>
      items.length > 0
        ? publishFrames(ctx.publishers[k], items)
        : Promise.resolve()));
    ctx.postsPublished += signed.length * opts.posts;
    if ((i + 1) % 8 === 0 || i + 1 === batches.length) {
      const elapsed = Date.now() - t0;
      const rate = Math.round((ctx.postsPublished * 1000) / Math.max(1, elapsed));
      console.log(`     posts ${ctx.postsPublished}/${opts.users * opts.posts} (${fmtMs(elapsed)}, ${rate}/s)`);
    }
  }
  return Date.now() - t0;
}

async function ingestLists(opts, ctx) {
  const batches = userBatches(opts.users, opts.signWorkers);
  const signBatch = (batch) =>
    signBatches(ctx.pool, batch, (u) => listRequest(u, opts, ctx));
  let pending = signBatch(batches[0]);
  const t0 = Date.now();
  let debugLast = t0;
  let debugSign = 0;
  let debugPublish = 0;
  for (let i = 0; i < batches.length; i++) {
    const signed = await pending;
    pending = i + 1 < batches.length ? signBatch(batches[i + 1]) : null;
    for (const result of signed) ctx.listBytes += result.items[0].frame.length;
    const buckets = ctx.publishers.map(() => []);
    signed.forEach((result, k) => {
      buckets[k % buckets.length].push(...result.items);
    });
    const publishStart = Date.now();
    await Promise.all(buckets.map((items, k) =>
      items.length > 0
        ? publishFrames(ctx.publishers[k], items)
        : Promise.resolve()));
    debugPublish += Date.now() - publishStart;
    debugSign += signed.reduce((sum, result) => sum + result.ms, 0);
    ctx.listsPublished += signed.length;
    if ((i + 1) % 8 === 0 || i + 1 === batches.length) {
      const elapsed = Date.now() - t0;
      const rate = Math.round((ctx.listsPublished * 1000) / Math.max(1, elapsed));
      console.log(`     lists ${ctx.listsPublished}/${opts.users} (${fmtMs(elapsed)}, ${rate}/s)` +
        (process.env.SOCIAL_DEBUG
          ? ` [sign ${(debugSign / 8).toFixed(0)}ms/batch, publish ${(debugPublish / 8).toFixed(0)}ms/batch, wall ${(elapsed - (debugLast - t0))}ms/8]`
          : ''));
      debugSign = 0;
      debugPublish = 0;
      debugLast = Date.now();
    }
  }
  return Date.now() - t0;
}

/* ---- feed stages --------------------------------------------------------- */

async function warmupFeed(reader, user, opts, ctx) {
  const { authors } = await fetchFollowList(reader, ctx.pubkeys[user]);
  const expected = expectedPageIds(user, opts, ctx);
  const page = await fetchPage(reader, `warm-${user}`, authors, opts);
  verifyPage(user, authors, page, expected, opts);
  return page;
}

async function stageSamples(relay, opts, ctx) {
  const reader = await relay.connect();
  const users = sampleUsers(opts.sample, opts.users, 0x51ed270b);
  const warm = users[0] === 0 ? opts.users - 1 : 0;
  console.log('     warming SQLite/cache with one full feed fetch...');
  const warmPage = await warmupFeed(reader, warm, opts, ctx);
  console.log(`     warmup ${fmtMs(warmPage.ms)} (not measured)`);
  const rows = [];
  for (const user of users) {
    const listStart = Date.now();
    const { authors } = await fetchFollowList(reader, ctx.pubkeys[user]);
    const listMs = Date.now() - listStart;
    const expected = expectedPageIds(user, opts, ctx);
    const page = await fetchPage(reader, `sample-${user}`, authors, opts);
    verifyPage(user, authors, page, expected, opts);
    assert(page.ms < FEED_BUDGET_MS,
      `feed for user ${user} took ${page.ms}ms, over the ${FEED_BUDGET_MS}ms budget ` +
      `(${authors.length} follows, ${opts.posts} posts each, page ${opts.pageLimit})`);
    rows.push({
      user,
      list_ms: listMs,
      page_ms: page.ms,
      first_event_ms: page.firstEventMs,
      events: page.events.length,
      requests: page.requests,
    });
  }
  await reader.close();
  return rows;
}

async function stageConcurrent(relay, opts, ctx) {
  const users = sampleUsers(opts.concurrent, opts.users, 0xc0ffee11);
  console.log(`     opening ${users.length} reader connections...`);
  const clients = [];
  for (const user of users) {
    const conn = await relay.connect();
    const { authors } = await fetchFollowList(conn, ctx.pubkeys[user]);
    clients.push({
      user,
      conn,
      authors,
      expected: expectedPageIds(user, opts, ctx),
    });
  }

  const latencies = [];
  const waves = [];
  for (let wave = 0; wave < opts.waves; wave++) {
    const t0 = Date.now();
    await Promise.all(clients.map(async (client, i) => {
      const page = await fetchPage(
        client.conn,
        `conc-${wave}-${i}`,
        client.authors,
        opts,
      );
      verifyPage(client.user, client.authors, page, client.expected, opts);
      latencies.push(page.ms);
    }));
    const wallMs = Date.now() - t0;
    waves.push({ wave, wall_ms: wallMs, feeds: clients.length });
    console.log(`     wave ${wave + 1}/${opts.waves}: ${clients.length} feeds in ${fmtMs(wallMs)}`);
  }
  for (const client of clients) await client.conn.close();
  return {
    users: clients.length,
    waves,
    feeds: latencies.length,
    latency: stats(latencies),
  };
}

async function walkChunk(relay, tag, authors, opts, ctx) {
  const conn = await relay.connect();
  const sub = nextSub(tag);
  const t0 = Date.now();
  let until;
  let events = 0;
  let pages = 0;
  let badLen = 0;
  let contentBytes = 0;
  for (;;) {
    const filter = { authors, kinds: [1], limit: 500 };
    if (until !== undefined) filter.until = until;
    conn.sendJson(['REQ', sub, filter]);
    let pageCount = 0;
    let pageMin = Infinity;
    for (;;) {
      const msg = await conn.next(300000);
      if (msg === null) throw new Error(`connection closed during walk ${sub}`);
      if (msg[0] === 'EVENT' && msg[1] === sub) {
        pageCount++;
        events++;
        const content = msg[2].content;
        if (content.length < CONTENT_MIN || content.length > CONTENT_MAX) badLen++;
        contentBytes += content.length;
        if (msg[2].created_at < pageMin) pageMin = msg[2].created_at;
      } else if (msg[0] === 'EOSE' && msg[1] === sub) {
        break;
      } else if (msg[0] === 'CLOSED' && msg[1] === sub) {
        throw new Error(`walk subscription closed: ${msg[3]}`);
      }
    }
    conn.sendJson(['CLOSE', sub]);
    pages++;
    until = pageMin - 1;
    if (pageCount < 500) break;
  }
  const ms = Date.now() - t0;
  await conn.close();
  return {
    authors: authors.length,
    events,
    pages,
    ms,
    bad_len: badLen,
    content_bytes: contentBytes,
    approx_frame_bytes: events * ctx.avgFrameBytes,
  };
}

async function stageWalk(relay, opts, ctx) {
  const users = sampleUsers(opts.walkUsers, opts.users, 0xdeadbeef);
  const rows = [];
  for (const user of users) {
    const reader = await relay.connect();
    const { authors } = await fetchFollowList(reader, ctx.pubkeys[user]);
    await reader.close();
    const chunks = [];
    for (let off = 0; off < authors.length; off += opts.chunk) {
      chunks.push(authors.slice(off, off + opts.chunk));
    }
    console.log(`     user ${user}: ${authors.length} follows x ${opts.posts} posts` +
      ` = ${authors.length * opts.posts} events in ${chunks.length} chunks`);
    const t0 = Date.now();
    const results = await Promise.all(chunks.map((chunk, i) =>
      walkChunk(relay, `walk-${user}-${i}`, chunk, opts, ctx)));
    const ms = Date.now() - t0;
    const events = results.reduce((sum, r) => sum + r.events, 0);
    const badLen = results.reduce((sum, r) => sum + r.bad_len, 0);
    const expected = authors.length * opts.posts;
    assert(events === expected,
      `full feed walk for user ${user} delivered ${events} of ${expected} events`);
    assert(badLen === 0, `full feed walk saw ${badLen} posts outside 200-2000 chars`);
    rows.push({
      user,
      follows: authors.length,
      events,
      expected_events: expected,
      chunks: chunks.length,
      ms,
      events_per_s: Math.round((events * 1000) / Math.max(1, ms)),
      approx_mib: (events * ctx.avgFrameBytes) / 1048576,
      pages: results.reduce((sum, r) => sum + r.pages, 0),
    });
    console.log(`     walk delivered ${events} events in ${fmtMs(ms)} ` +
      `(${rows[rows.length - 1].events_per_s}/s, ~${rows[rows.length - 1].approx_mib.toFixed(0)} MiB)`);
  }
  return rows;
}

/* ---- reporting ----------------------------------------------------------- */

function percentile(sorted, p) {
  return sorted[Math.min(sorted.length - 1, Math.floor(p * sorted.length))];
}

function stats(values) {
  const sorted = values.slice().sort((a, b) => a - b);
  const sum = sorted.reduce((acc, v) => acc + v, 0);
  return {
    n: sorted.length,
    mean: sum / sorted.length,
    p50: percentile(sorted, 0.5),
    p95: percentile(sorted, 0.95),
    p99: percentile(sorted, 0.99),
    max: sorted[sorted.length - 1],
    min: sorted[0],
  };
}

function fmtMs(ms) {
  if (ms < 10) return `${ms.toFixed(2)}ms`;
  if (ms < 1000) return `${Math.round(ms)}ms`;
  return `${(ms / 1000).toFixed(2)}s`;
}

function dbBytes(dbPath) {
  let total = 0;
  for (const suffix of ['', '-wal', '-shm']) {
    try {
      total += fs.statSync(dbPath + suffix).size;
    } catch {
      /* missing sidecar */
    }
  }
  return total;
}

function parseArgs(argv) {
  const opts = {
    users: 2000,
    follows: 1000,
    posts: 100,
    pageLimit: 100,
    chunk: 256,
    sample: 20,
    concurrent: 200,
    waves: 5,
    walkUsers: 1,
    signWorkers: Math.max(2, Math.min(16, os.cpus().length)),
    publishers: 4,
    quick: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--quick') opts.quick = true;
    else if (a === '--users' && i + 1 < argv.length) {
      opts.users = Math.max(2, parseInt(argv[++i], 10) || 2);
    } else if (a === '--follows' && i + 1 < argv.length) {
      opts.follows = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--posts' && i + 1 < argv.length) {
      opts.posts = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--page-limit' && i + 1 < argv.length) {
      opts.pageLimit = Math.max(1, Math.min(500, parseInt(argv[++i], 10) || 1));
    } else if (a === '--feed-chunk' && i + 1 < argv.length) {
      opts.chunk = Math.max(2, Math.min(256, parseInt(argv[++i], 10) || 256));
    } else if (a === '--sample' && i + 1 < argv.length) {
      opts.sample = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--concurrent' && i + 1 < argv.length) {
      opts.concurrent = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--waves' && i + 1 < argv.length) {
      opts.waves = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--walk-users' && i + 1 < argv.length) {
      opts.walkUsers = Math.max(0, parseInt(argv[++i], 10) || 0);
    } else if (a === '--sign-workers' && i + 1 < argv.length) {
      opts.signWorkers = Math.max(1, Math.min(32, parseInt(argv[++i], 10) || 1));
    } else if (a === '--publishers' && i + 1 < argv.length) {
      opts.publishers = Math.max(1, parseInt(argv[++i], 10) || 1);
    }
  }
  if (opts.quick) {
    opts.users = 200;
    opts.follows = 200;
    opts.posts = 10;
    opts.pageLimit = 50;
    opts.chunk = 64;
    opts.sample = 5;
    opts.concurrent = 20;
    opts.waves = 2;
    opts.walkUsers = 1;
    opts.signWorkers = Math.max(2, Math.min(4, os.cpus().length));
    opts.publishers = 2;
  }
  opts.follows = Math.min(opts.follows, opts.users - 1);
  opts.sample = Math.min(opts.sample, opts.users);
  opts.concurrent = Math.min(opts.concurrent, opts.users);
  opts.walkUsers = Math.min(opts.walkUsers, opts.users);
  assert(opts.chunk * opts.posts >= opts.pageLimit,
    `chunk (${opts.chunk}) x posts (${opts.posts}) must be at least page-limit (${opts.pageLimit})`);
  return opts;
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const out = {
    started_at: new Date().toISOString(),
    config: {
      users: opts.users,
      follows: opts.follows,
      posts_per_user: opts.posts,
      content_chars: [CONTENT_MIN, CONTENT_MAX],
      page_limit: opts.pageLimit,
      feed_chunk: opts.chunk,
      sample: opts.sample,
      concurrent: opts.concurrent,
      waves: opts.waves,
      walk_users: opts.walkUsers,
      sign_workers: opts.signWorkers,
      publishers: opts.publishers,
      quick: opts.quick,
    },
    ingest: {},
    samples: {},
    concurrent: {},
    walk: [],
  };

  console.log('='.repeat(64));
  console.log('NOSTROGOTHO SOCIAL GRAPH BENCH');
  console.log(`  ${opts.users} users x ${opts.follows} follows x ${opts.posts} posts ` +
    `(content ${CONTENT_MIN}-${CONTENT_MAX} chars)`);
  console.log(`  events: ${opts.users * opts.posts} posts + ${opts.users} lists; ` +
    `tag rows: ${opts.users * opts.follows}`);
  console.log(`  feed page ${opts.pageLimit} events, ${opts.chunk}-author chunks`);
  console.log('='.repeat(64));
  try {
    Relay.checkBinary();
  } catch (err) {
    console.error(`FAIL: ${err.message}`);
    process.exit(1);
  }

  const ctx = {
    baseTs: Math.floor(Date.now() / 1000) - 3 * 86400 - 600,
    sks: [],
    skHex: [],
    pubkeys: [],
    postIds: new Array(opts.users * opts.posts),
    postBytes: 0,
    contentBytes: 0,
    listBytes: 0,
    postsSigned: 0,
    postsPublished: 0,
    listsPublished: 0,
    avgFrameBytes: 0,
    publishers: [],
    pool: null,
  };

  console.log(`Generating ${opts.users} user keys...`);
  for (let u = 0; u < opts.users; u++) {
    const sk = randomSecretKey();
    ctx.sks.push(sk);
    ctx.skHex.push(Buffer.from(sk).toString('hex'));
    ctx.pubkeys.push(pubkeyOf(sk));
  }

  const pool = new SignerPool(opts.signWorkers);
  ctx.pool = pool;
  const stageStart = Date.now();
  try {
    await withRelay(PORT, async (relay) => {
      for (let i = 0; i < opts.publishers; i++) {
        const { conn } = await relay.connectAndAuth(randomSecretKey());
        ctx.publishers.push(conn);
      }

      console.log(`\n=== ingest: ${opts.users * opts.posts} posts ` +
        `(${opts.signWorkers} signing workers, ${opts.publishers} publishers) ===`);
      const postMs = await ingestPosts(opts, ctx);
      ctx.avgFrameBytes = ctx.postBytes / (opts.users * opts.posts);
      out.ingest.post_ms = postMs;
      out.ingest.post_events_per_s = Math.round(
        (opts.users * opts.posts * 1000) / Math.max(1, postMs));
      out.ingest.post_mib_per_s =
        (ctx.postBytes / 1048576) / (postMs / 1000);
      out.ingest.avg_post_bytes = Math.round(ctx.avgFrameBytes);
      out.ingest.avg_content_chars = Math.round(
        ctx.contentBytes / (opts.users * opts.posts));
      console.log(`     ${opts.users * opts.posts} posts in ${fmtMs(postMs)} ` +
        `(${out.ingest.post_events_per_s}/s, ${out.ingest.post_mib_per_s.toFixed(1)} MiB/s, ` +
        `avg ${out.ingest.avg_post_bytes}B / ${out.ingest.avg_content_chars} chars)`);

      console.log(`\n=== ingest: ${opts.users} follow lists x ${opts.follows} follows ===`);
      const listMs = await ingestLists(opts, ctx);
      out.ingest.list_ms = listMs;
      out.ingest.list_events_per_s = Math.round(
        (opts.users * 1000) / Math.max(1, listMs));
      out.ingest.list_mib_per_s =
        (ctx.listBytes / 1048576) / (listMs / 1000);
      console.log(`     ${opts.users} lists in ${fmtMs(listMs)} ` +
        `(${out.ingest.list_events_per_s}/s, ${out.ingest.list_mib_per_s.toFixed(1)} MiB/s)`);

      const flushStart = Date.now();
      await waitDurable(ctx.publishers[0]);
      out.ingest.flush_ms = Date.now() - flushStart;
      out.ingest.db_bytes = dbBytes(relay.dbPath);
      out.ingest.tag_rows = opts.users * opts.follows;
      console.log(`     flush ${fmtMs(out.ingest.flush_ms)}, ` +
        `db ${(out.ingest.db_bytes / 1048576).toFixed(1)} MiB ` +
        `for ${out.ingest.tag_rows} tag rows`);

      console.log(`\n=== sampled feeds: ${opts.sample} users, ` +
        `page ${opts.pageLimit}, ${opts.chunk}-author chunks ===`);
      const samples = await stageSamples(relay, opts, ctx);
      const pageMs = stats(samples.map((row) => row.page_ms));
      const firstMs = stats(samples.map((row) => row.first_event_ms ?? 0));
      const listMsStats = stats(samples.map((row) => row.list_ms));
      out.samples = {
        users: samples.length,
        requests_per_feed: samples[0].requests,
        events_per_feed: samples[0].events,
        page_ms: pageMs,
        first_event_ms: firstMs,
        list_ms: listMsStats,
        budget_ms: FEED_BUDGET_MS,
        worst_ms: pageMs.max,
        within_budget: pageMs.max < FEED_BUDGET_MS,
      };
      console.log(`     page: p50 ${fmtMs(pageMs.p50)} p95 ${fmtMs(pageMs.p95)} ` +
        `max ${fmtMs(pageMs.max)} (budget ${FEED_BUDGET_MS}ms: ` +
        `${out.samples.within_budget ? 'MET' : 'MISSED'})`);
      console.log(`     first event: p50 ${fmtMs(firstMs.p50)} max ${fmtMs(firstMs.max)}; ` +
        `list fetch: p50 ${fmtMs(listMsStats.p50)} max ${fmtMs(listMsStats.max)}`);
      assertBudget(out.samples);

      console.log(`\n=== concurrent feeds: ${opts.concurrent} users x ${opts.waves} waves ===`);
      out.concurrent = await stageConcurrent(relay, opts, ctx);
      const c = out.concurrent.latency;
      out.concurrent.feeds_per_s = Math.round(
        (out.concurrent.feeds * 1000) /
        Math.max(1, out.concurrent.waves.reduce((sum, w) => sum + w.wall_ms, 0)));
      console.log(`     ${out.concurrent.feeds} feeds: p50 ${fmtMs(c.p50)} ` +
        `p95 ${fmtMs(c.p95)} p99 ${fmtMs(c.p99)} max ${fmtMs(c.max)}`);

      if (opts.walkUsers > 0) {
        console.log(`\n=== full feed walk: ${opts.walkUsers} users, every post of every follow ===`);
        out.walk = await stageWalk(relay, opts, ctx);
      }

      out.finished_at = new Date().toISOString();
    });
  } catch (err) {
    console.error(`FAIL (social): ${err.message}`);
    await persist(out);
    await pool.close();
    process.exit(1);
  }
  await pool.close();

  console.log(`\ntotal run: ${fmtMs(Date.now() - stageStart)}`);
  const json = JSON.stringify(out, null, 2);
  console.log(`\n${'='.repeat(64)}`);
  console.log('SOCIAL BENCH RESULTS (json):');
  console.log(json);
  await persist(out);
  console.log('BENCH-SOCIAL: all stages passed');
}

function assertBudget(samples) {
  assert(samples.within_budget,
    `single-user feed page max ${samples.worst_ms}ms exceeds the ` +
    `${samples.budget_ms}ms budget`);
}

async function persist(out) {
  try {
    const outPath = path.join(ROOT, 'build', 'bench_social_results.json');
    fs.mkdirSync(path.dirname(outPath), { recursive: true });
    fs.writeFileSync(outPath, JSON.stringify(out, null, 2));
    console.log(`wrote ${outPath}`);
  } catch (err) {
    console.log(`note: could not write build/bench_social_results.json: ${err.message}`);
  }
}

main();
