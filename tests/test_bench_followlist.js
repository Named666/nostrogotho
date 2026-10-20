/**
 * Benchmark: NIP-02 follow lists (kind 3) at realistic follow volumes.
 *
 * Real users sometimes follow thousands of people; the functional suite
 * (test_nip02.js) pins protocol correctness at fixed modest sizes, while
 * this bench scales the SAME pipelines across a size ladder and reports
 * what every step costs:
 *
 *   1. reverse `#p` lookup + NIP-45 COUNT (follower discovery against a
 *      profile that F other follow lists point at),
 *   2. publish + author fetch {kinds:3, authors:[me]} with the full tag
 *      set intact at every rung,
 *   3. content discovery through the list: every followed key posts one
 *      note, then chunked {authors, kinds:[1]} REQ walks must return all
 *      of them (the canonical client pattern for >N-follow lists),
 *   4. same-author replace churn: re-publish the list R times (window
 *      mutation), asserting single-event replacement each round),
 *   5. the ceiling ladder: where the relay stops accepting a list, and
 *      whether it says so with an OK or goes silent,
 *   6. many users at once: U authors each with a giant list, a shared
 *      core followed by everyone and a private tail per author, so one
 *      reverse #p lookup must return every author's list and one
 *      author's replacement must not disturb another's,
 *   7. feed latency: the user opens their feed and must receive the
 *      content of ALL their follows within 100 ms.
 *
 * Perf numbers are REPORT-ONLY ("the number to beat"); the correctness
 * assertions are hard: a rejected publish, an inaccurate COUNT, a wrong
 * tag count, or missing content fails the run (nonzero exit). The feed
 * stage also asserts the 100 ms user-experience budget.
 *
 * Usage:
 *   node tests/test_bench_followlist.js [--quick] [--sizes 100,300,1000,3000]
 *     [--followers N] [--sample N] [--churn N] [--chunk N]
 *     [--users N] [--follow-size N] [--shared N]
 *     [--feed N] [--feed-chunk N]
 *
 *   --quick: 2 rungs (100, 300), small follower/content/churn knobs --
 *            a <30s smoke. Defaults take ~1-2 min on a dev box.
 *   --users/--follow-size/--shared: the multi-user stage (default 12
 *            users x 3000 follows, 25 shared keys).
 *   --feed/--feed-chunk: the feed-latency stage (default 2000 follows,
 *            256 authors per request).
 *
 * Ports 7485+ (clear of the -test range 7457-7477 and test_bench's
 * 7480-7482). Not part of `nob -test`; run via `nob -bench`.
 */
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import {
  Relay,
  signEvent,
  randomSecretKey,
  pubkeyOf,
  assert,
  withRelay,
} from './relay.js';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');

const PORT = 7485; // one fresh relay per rung, same port, wiped in between

/* Distinct 64-hex strings (same derivation as test_nip02.js -- identical
 * keys land identical behavior, which keeps the two suites comparable). */
function fakePubkey(i) {
  return BigInt(i * 0x9e3779b1).toString(16).padStart(64, '0');
}

/** Mixed NIP-02 tag shapes, offset seeds each window (see test_nip02.js). */
function buildFollowTags(count, offset = 0) {
  const tags = [];
  for (let i = 0; i < count; i++) {
    const j = offset + i;
    const key = fakePubkey(j + 1);
    const shape = j % 4;
    if (shape === 0) tags.push(['p', key, 'wss://relay.example.com/', `petname${j}`]);
    else if (shape === 1) tags.push(['p', key, '', `petname${j}`]);
    else if (shape === 2) tags.push(['p', key, 'ws://petname-relay.example/ws']);
    else tags.push(['p', key]);
  }
  return tags;
}

/** One p tag in the mixed shape of index j (same shapes as buildFollowTags). */
function pTag(key, j) {
  const shape = j % 4;
  if (shape === 0) return ['p', key, 'wss://relay.example.com/', `petname${j}`];
  if (shape === 1) return ['p', key, '', `petname${j}`];
  if (shape === 2) return ['p', key, 'ws://petname-relay.example/ws'];
  return ['p', key];
}

/* Events may carry created_at up to now+900s (config created_at_upper_limit)
 * and arbitrarily far down (created_at_lower_limit: 0). One hour back
 * leaves unique ascending stamps far from both bounds. */
const BASE_AT = () => Math.floor(Date.now() / 1000) - 3600;

function followEvent(sk, tags, createdAt) {
  return signEvent(sk, { kind: 3, tags, content: '', created_at: createdAt });
}

/* ---- protocol helpers (mirror test_nip02.js) ---- */

async function publish(conn, event, timeout = 30000) {
  conn.sendJson(['EVENT', event]);
  return conn.waitFor(
    (m) => m[0] === 'OK' && m[1] === event.id,
    timeout,
    `OK for ${event.id.slice(0, 16)}`,
  );
}

/** Barrier: resolve only on SEQ_SYNCED (every accepted event flushed). */
async function waitDurable(conn, timeout = 30000) {
  conn.sendJson(['WAIT_FOR_SEQ']);
  const m = await conn.waitFor((x) => x[0] === 'SEQ_SYNCED', timeout, 'SEQ_SYNCED');
  assert(m[0] === 'SEQ_SYNCED', `WAIT_FOR_SEQ answered ${m[0]}`);
  return m;
}

/** REQ + collect until EOSE, skipping stray frames; CLOSED is an error. */
async function collectUntilEose(conn, subId, timeout = 30000) {
  const events = [];
  const step = (msg) => {
    if (msg[0] === 'EVENT' && msg[1] === subId) events.push(msg[2]);
    else if (msg[0] === 'EOSE' && msg[1] === subId) return true;
    else if (msg[0] === 'CLOSED' && msg[1] === subId) {
      throw new Error(`Subscription ${subId} closed: ${msg[3]}`);
    }
    return false;
  };
  while (conn.queue.length > 0) {
    if (step(conn.queue.shift())) return events;
  }
  const deadline = Date.now() + timeout;
  for (;;) {
    const remaining = deadline - Date.now();
    if (remaining <= 0) throw new Error(`Timeout waiting for EOSE ${subId}`);
    const msg = await conn.next(remaining);
    if (msg === null) throw new Error(`Connection closed waiting for EOSE ${subId}`);
    if (step(msg)) return events;
  }
}

/** queryOnce: REQ + collect + CLOSE; returns one-shot results. */
async function queryOnce(conn, subId, filter, timeout = 30000) {
  conn.sendJson(['REQ', subId, filter]);
  const evs = await collectUntilEose(conn, subId, timeout);
  conn.sendJson(['CLOSE', subId]);
  return evs;
}

/** NIP-45 COUNT one-shot: returns the numeric count. */
async function countOnce(conn, subId, filter, timeout = 30000) {
  conn.sendJson(['COUNT', subId, filter]);
  const deadline = Date.now() + timeout;
  for (;;) {
    const remaining = deadline - Date.now();
    if (remaining <= 0) throw new Error(`Timeout waiting for COUNT ${subId}`);
    const raw = await conn.next(remaining);
    if (raw === null) throw new Error(`Connection closed waiting for COUNT ${subId}`);
    if (raw[0] === 'COUNT' && raw[1] === subId) {
      assert(raw[2] && typeof raw[2].count === 'number', 'COUNT must carry a numeric count');
      return raw[2].count;
    }
    if (raw[0] === 'CLOSED' && raw[1] === subId) {
      throw new Error(`COUNT subscription ${subId} closed: ${raw[3]}`);
    }
    conn.queue.push(raw); // stray frame (AUTH refresh, other subs): stashed
  }
}

/** Send a burst of events on one conn; resolve after EVERY id is OK-true.
 * A rejected OK (msg[2] = false) is a functional failure: throw. */
async function publishBurst(conn, events, timeoutMs) {
  const pending = new Set(events.map((ev) => ev.id));
  for (const ev of events) conn.sendJson(['EVENT', ev]);
  const t0 = Date.now();
  const deadline = t0 + timeoutMs;
  while (pending.size > 0) {
    const remaining = deadline - Date.now();
    if (remaining <= 0) {
      throw new Error(`Timeout waiting for ${pending.size} OKs`);
    }
    const msg = await conn.next(remaining);
    if (msg === null) throw new Error('Connection closed while waiting for OKs');
    if (msg[0] === 'OK' && pending.has(msg[1])) {
      pending.delete(msg[1]);
      assert(msg[2] === true, `burst publish rejected ${msg[1].slice(0, 16)}: ${msg[3]}`);
    }
  }
  return Date.now() - t0;
}

/* ---- stages ---- */

/**
 * Follower lists pointing at `me`, then reverse `#p` lookup + COUNT.
 * Returns timing info after asserting exact results.
 */
async function stageReverseLookup(conn, me, followers) {
  /* Every follower publishes a small list containing me (+ one decoy key
   * so an over-broad `#p` match would double-count). */
  const lists = followers.map((sk, i) =>
    followEvent(
      sk,
      [
        ['p', me, '', `fan${i}`],
        ['p', fakePubkey(5_000_000 + i), 'wss://decoy.example/'],
      ],
      BASE_AT() + i,
    ),
  );
  const t0 = Date.now();
  await publishBurst(conn, lists, 60000);
  await waitDurable(conn);
  const reverseSetupMs = Date.now() - t0;

  const t1 = Date.now();
  const found = await queryOnce(conn, 'fl-rev', { kinds: [3], '#p': [me] });
  const reverseMs = Date.now() - t1;
  assert(found.length === followers.length,
    `reverse #p lookup returned ${found.length} lists, want ${followers.length}`);
  const wantIds = new Set(lists.map((ev) => ev.id));
  const gotIds = new Set(found.map((ev) => ev.id));
  assert(gotIds.size === followers.length, `duplicate ids in reverse lookup (${gotIds.size})`);
  for (const id of wantIds) assert(gotIds.has(id), `reverse #p lookup missed ${id.slice(0, 16)}`);

  const t2 = Date.now();
  const count = await countOnce(conn, 'fl-rev-cnt', { kinds: [3], '#p': [me] });
  const countMs = Date.now() - t2;
  assert(count === followers.length, `#p COUNT returned ${count}, want ${followers.length}`);

  return { followers: followers.length, reverse_ms: reverseMs, count_ms: countMs, reverse_setup_ms: reverseSetupMs };
}

/**
 * Publish a size-N follow list from `me` (timed), fetch it back as a
 * reader, and assert every follow survived the round trip byte-intact.
 */
async function stagePublishFetch(conn, reader, me, size) {
  const tags = buildFollowTags(size);
  const list = followEvent(me.sk, tags, BASE_AT());
  const want = new Set(tags.map((t) => t[1]));

  const t0 = Date.now();
  const ok = await publish(conn, list, 60000);
  const publishMs = Date.now() - t0;
  assert(ok[2] === true, `follow list publish rejected: ${ok[3]}`);
  await waitDurable(conn);

  /* Reader POV: the author fetch must return exactly this one event with
   * all `size` follows intact (deduped tags, no truncation). */
  const t1 = Date.now();
  const got = await queryOnce(reader, 'fl-auth', { kinds: [3], authors: [me.pk] });
  const fetchMs = Date.now() - t1;
  assert(got.length === 1, `author fetch returned ${got.length} kind-3 events, want 1`);
  const gotTags = got[0].tags.filter((t) => t[0] === 'p');
  assert(gotTags.length === want.size,
    `fetch kept ${gotTags.length} p tags, want ${want.size}`);
  for (const t of gotTags) {
    assert(want.has(t[1]), `fetch tag ${t[1].slice(0, 12)} was not published`);
  }
  return {
    publish_ms: publishMs,
    fetch_ms: fetchMs,
    bytes: JSON.stringify(list).length,
  };
}

/**
 * Content discovery through the list: `sample` of the followed keys each
 * publish one note; a chunked {authors, kinds} walk must find all of
 * them, plus COUNT agrees. Returns timings after asserts.
 */
async function stageContentThroughList(conn, reader, me, size, opts) {
  /* Fetch the list as the reader sees it; walk follows from it. */
  const list = await queryOnce(reader, 'fl-walk-src', { kinds: [3], authors: [me.pk] });
  assert(list.length === 1, 'list fetch inside content stage returned no event');
  const keys = list[0].tags.filter((t) => t[0] === 'p').map((t) => t[1]);
  assert(keys.length === size, `follow list read back with ${keys.length} keys, want ${size}`);

  const sample = Math.min(opts.sample, keys.length);
  const authors = [];
  const notes = [];
  const base = BASE_AT();
  for (let i = 0; i < sample; i++) {
    const sk = randomSecretKey();
    authors.push({ sk, pk: pubkeyOf(sk) });
    notes.push(signEvent(sk, {
      kind: 1,
      content: `follow-list bench note ${i} of ${sample} (list of ${size}) ${'#'.repeat(64)}`,
      created_at: base + i,
    }));
  }
  const indexByPk = new Map(authors.map((a, i) => [a.pk, i]));

  const t0 = Date.now();
  await publishBurst(conn, notes, 180000 + sample * 200);
  await waitDurable(conn);
  const notesPublishMs = Date.now() - t0;

  /* Chunked walk: the canonical client pattern for big lists. */
  const expected = new Map(notes.map((ev, i) => [ev.id, i]));
  let walkQueries = 0;
  const t1 = Date.now();
  const chunk = opts.chunk;
  for (let off = 0; off < sample; off += chunk) {
    const authorsSlice = authors.slice(off, off + chunk);
    const evs = await queryOnce(reader, `fl-walk-${off}`,
      { authors: authorsSlice.map((a) => a.pk), kinds: [1] });
    walkQueries++;
    assert(evs.length === authorsSlice.length,
      `walk chunk at offset ${off}: got ${evs.length}, want ${authorsSlice.length}`);
    for (const ev of evs) {
      const noteIdx = expected.get(ev.id);
      assert(noteIdx !== undefined, `walk returned unknown note ${ev.id.slice(0, 16)}`);
      assert(ev.pubkey === authors[noteIdx].pk, `walk note ${noteIdx} has wrong author`);
    }
  }
  const walkMs = Date.now() - t1;

  /* Single wide query (still well under SQL param budget) + COUNT must
   * agree with the walk. */
  const t2 = Date.now();
  const oneShot = await queryOnce(reader, 'fl-walk-one',
    { authors: authors.map((a) => a.pk), kinds: [1] });
  const oneShotMs = Date.now() - t2;
  assert(oneShot.length === sample,
    `wide authors query returned ${oneShot.length}, want ${sample}`);
  const t3 = Date.now();
  const count = await countOnce(reader, 'fl-walk-cnt',
    { authors: authors.map((a) => a.pk), kinds: [1] });
  const countMs = Date.now() - t3;
  assert(count === sample, `COUNT for followed notes returned ${count}, want ${sample}`);

  return {
    sample,
    chunk,
    walkQueries,
    notes_publish_ms: notesPublishMs,
    walk_ms: walkMs,
    oneshot_ms: oneShotMs,
    count_ms: countMs,
  };
}

/**
 * Same-author replace churn: re-publish the size-N list R times, each
 * with a rotated tag window, and prove exactly one event remains per
 * author with the exact latest content (no stale tails at any size).
 */
async function stageChurn(conn, me, size, rounds) {
  const roundMs = [];
  const firstEventId = (await queryOnce(conn, 'fl-churn-pre', { kinds: [3], authors: [me.pk] }))[0].id;
  for (let r = 1; r <= rounds; r++) {
    const tags = buildFollowTags(size, r * size);
    const list = followEvent(me.sk, tags, BASE_AT() + r);

    const t0 = Date.now();
    const ok = await publish(conn, list, 60000);
    assert(ok[2] === true, `churn round ${r} publish rejected: ${ok[3]}`);
    await waitDurable(conn);
    const fetch = await queryOnce(conn, `fl-churn-${r}`, { kinds: [3], authors: [me.pk] });
    roundMs.push(Date.now() - t0);

    assert(fetch.length === 1,
      `churn round ${r}: ${fetch.length} kind-3 events from one author, want 1`);
    assert(fetch[0].id === list.id,
      `churn round ${r}: stale version ${fetch[0].id.slice(0, 16)} served`);
    assert(fetch[0].id !== firstEventId, 'original list version survived replacement');
    const gotKeys = fetch[0].tags.filter((t) => t[0] === 'p').map((t) => t[1]);
    const wantKeys = new Set(tags.map((t) => t[1]));
    assert(gotKeys.length === wantKeys.size,
      `churn round ${r}: kept ${gotKeys.length} p tags, want ${wantKeys.size}`);
    assert(gotKeys[0] === tags[0][1],
      `churn round ${r}: newest window's first follow missing in served list`);
    for (const t of fetch[0].tags.filter((x) => x[0] === 'p')) {
      assert(wantKeys.has(t[1]), `churn round ${r}: stale tag ${t[1].slice(0, 12)}`);
    }
  }
  return { rounds, round_ms_avg: Math.round(roundMs.reduce((a, b) => a + b, 0) / rounds) };
}

/**
 * The ceiling ladder: publish follow lists of increasing size and record the
 * verdict for each. The verdict (accepted, or refused with which limit) is
 * report-only -- the configured limits decide where the wall is. The
 * assertion is that EVERY publish is answered with an OK naming the event:
 * a relay that goes quiet on a refused event leaves the publisher waiting
 * (nostr-tools gives up after 4.4 s with no reason at all).
 */
async function stageCeiling(conn, me) {
  const ladder = [500, 5000, 5001, 11000];
  const verdicts = [];
  for (const size of ladder) {
    const list = followEvent(me.sk, buildFollowTags(size), BASE_AT());
    const t0 = Date.now();
    const ok = await publish(conn, list, 60000);
    assert(ok[0] === 'OK' && ok[1] === list.id,
      `ceiling publish (${size}) was not answered with an OK naming the event`);
    verdicts.push({
      size,
      accepted: ok[2] === true,
      reason: ok[3] ?? '',
      ms: Date.now() - t0,
    });
  }
  return verdicts;
}

/* ---- multi-user stage ---- */

/* Key index ranges: the shared core and the per-user tails must never
 * collide, or "unique" keys would silently be shared. */
const SHARED_KEY_BASE = 20_000_000;
const UNIQUE_KEY_BASE = 40_000_000;
const ROTATED_KEY_BASE = 900_000_000;

/**
 * Many users, each with a giant follow list.
 *
 * One giant list proves the ingest path; many of them prove the shared
 * machinery survives the load: the tag index must return EVERY author's
 * list for a key they all follow, COUNT must agree, one author's
 * replacement must not disturb another author's list, and the replaced
 * version's index rows must be gone.
 *
 * Every user's list holds a shared core (followed by everyone) plus a
 * private tail (followed by nobody else), so one reverse lookup answers
 * "how many of my users follow this key" and another answers "which one".
 */
async function stageMultiUser(conn, reader, opts) {
  const users = opts.users;
  const size = opts.followSize;
  const sharedCount = Math.min(opts.shared, size);
  /* The shared lookup returns EVERY author's list, so the stage is bounded
   * by the per-REQ event clamp (limits.max_query_limit, 500). */
  assert(users <= 500,
    `multi-user stage: ${users} users exceeds the 500-event REQ limit clamp`);

  const sharedKeys = Array.from({ length: sharedCount }, (_, i) =>
    fakePubkey(SHARED_KEY_BASE + i));
  /* Each user's tail gets its own index window, wide enough for the whole
   * tail so two users can never land on the same key. */
  const uniqueStride = size + 1;
  const uniqueKeys = Array.from({ length: users }, (_, u) =>
    Array.from({ length: size - sharedCount }, (_, i) =>
      fakePubkey(UNIQUE_KEY_BASE + u * uniqueStride + i)));

  const keys = Array.from({ length: users }, () => randomSecretKey());
  const pks = keys.map(pubkeyOf);
  const lists = keys.map((sk, u) => {
    const tags = [
      ...sharedKeys.map((k, i) => pTag(k, i)),
      ...uniqueKeys[u].map((k, i) => pTag(k, sharedCount + i)),
    ];
    return followEvent(sk, tags, BASE_AT() + u);
  });

  const t0 = Date.now();
  await publishBurst(conn, lists, 120000 + users * 500);
  const publishMs = Date.now() - t0;
  const t1 = Date.now();
  await waitDurable(conn, 120000);
  const flushMs = Date.now() - t1;

  /* Every author keeps its own list, with every follow intact. */
  let fetchMs = 0;
  for (let u = 0; u < users; u++) {
    const tf = Date.now();
    const got = await queryOnce(reader, `mu-fetch-${u}`, { kinds: [3], authors: [pks[u]] });
    fetchMs += Date.now() - tf;
    assert(got.length === 1,
      `author ${u} has ${got.length} kind-3 lists, want 1`);
    assert(got[0].id === lists[u].id, `author ${u} fetched a different list`);
    const pTags = got[0].tags.filter((t) => t[0] === 'p');
    assert(pTags.length === size,
      `author ${u} list kept ${pTags.length} p tags, want ${size}`);
    const want = new Set([...sharedKeys, ...uniqueKeys[u]]);
    for (const t of pTags) {
      assert(want.has(t[1]), `author ${u} list holds an unpublished follow`);
      want.delete(t[1]);
    }
    assert(want.size === 0, `author ${u} list lost ${want.size} follows`);
  }

  /* Reverse lookup on a shared key: every author must come back. */
  const t2 = Date.now();
  const sharedHits = await queryOnce(reader, 'mu-shared', { kinds: [3], '#p': [sharedKeys[0]] });
  const sharedMs = Date.now() - t2;
  assert(sharedHits.length === users,
    `shared #p lookup returned ${sharedHits.length} lists, want ${users}`);
  const wantIds = new Set(lists.map((e) => e.id));
  const gotIds = new Set(sharedHits.map((e) => e.id));
  assert(gotIds.size === users, `shared #p lookup returned ${gotIds.size} distinct lists`);
  for (const id of wantIds) {
    assert(gotIds.has(id), `shared #p lookup missed list ${id.slice(0, 16)}`);
  }

  const t3 = Date.now();
  const sharedCount_ = await countOnce(reader, 'mu-shared-cnt', { kinds: [3], '#p': [sharedKeys[0]] });
  const countMs = Date.now() - t3;
  assert(sharedCount_ === users, `shared #p COUNT returned ${sharedCount_}, want ${users}`);

  /* Reverse lookup on a private key: exactly one author follows it. */
  const t4 = Date.now();
  const uniqueHits = await queryOnce(reader, 'mu-unique', { kinds: [3], '#p': [uniqueKeys[0][0]] });
  const uniqueMs = Date.now() - t4;
  assert(uniqueHits.length === 1,
    `private #p lookup returned ${uniqueHits.length} lists, want 1`);
  assert(uniqueHits[0].id === lists[0].id, 'private #p lookup returned the wrong author');

  /* Replacement isolation: user 0 rotates its tail; nobody else moves. */
  const rotatedKeys = Array.from({ length: size - sharedCount }, (_, i) =>
    fakePubkey(ROTATED_KEY_BASE + i));
  const v2Tags = [
    ...sharedKeys.map((k, i) => pTag(k, i)),
    ...rotatedKeys.map((k, i) => pTag(k, sharedCount + i)),
  ];
  const v2 = followEvent(keys[0], v2Tags, BASE_AT() + users + 10);
  const t5 = Date.now();
  const okV2 = await publish(conn, v2, 60000);
  assert(okV2[2] === true, `replacement publish rejected: ${okV2[3]}`);
  await waitDurable(conn, 120000);
  const replaceMs = Date.now() - t5;

  const afterOwner = await queryOnce(reader, 'mu-owner', { kinds: [3], authors: [pks[0]] });
  assert(afterOwner.length === 1 && afterOwner[0].id === v2.id,
    'replacing author 0 did not leave exactly its new list');

  const staleHits = await queryOnce(reader, 'mu-stale', { kinds: [3], '#p': [uniqueKeys[0][0]] });
  assert(staleHits.length === 0,
    `stale version still matched #p (${staleHits.length} lists)`);

  const freshHits = await queryOnce(reader, 'mu-fresh', { kinds: [3], '#p': [rotatedKeys[0]] });
  assert(freshHits.length === 1 && freshHits[0].id === v2.id,
    'new follow of the replaced list is not searchable');

  /* The other authors are untouched by user 0's replacement. */
  for (let u = 1; u < users; u++) {
    const other = await queryOnce(reader, `mu-other-${u}`, { kinds: [3], authors: [pks[u]] });
    assert(other.length === 1 && other[0].id === lists[u].id,
      `author ${u} was disturbed by another author's replacement`);
    const otherHits = await queryOnce(reader, `mu-other-p-${u}`, { kinds: [3], '#p': [uniqueKeys[u][0]] });
    assert(otherHits.length === 1 && otherHits[0].id === lists[u].id,
      `author ${u}'s private follow stopped resolving`);
  }

  const sharedAfter = await countOnce(reader, 'mu-shared-cnt2', { kinds: [3], '#p': [sharedKeys[0]] });
  assert(sharedAfter === users,
    `shared #p COUNT after replacement returned ${sharedAfter}, want ${users}`);

  /* Disk cost: the tag index is the bulk of it (one row per follow). */
  let dbBytes = 0;
  for (const suffix of ['', '-wal', '-shm']) {
    try {
      dbBytes += fs.statSync(opts.dbPath + suffix).size;
    } catch {
      /* the file may not exist (nothing flushed yet) */
    }
  }

  return {
    users,
    follow_size: size,
    shared: sharedCount,
    index_rows: users * size,
    publish_ms: publishMs,
    publish_ms_per_list: Math.round(publishMs / users),
    flush_ms: flushMs,
    fetch_ms_total: fetchMs,
    shared_lookup_ms: sharedMs,
    unique_lookup_ms: uniqueMs,
    count_ms: countMs,
    replace_ms: replaceMs,
    db_bytes: dbBytes,
  };
}

/* ---- feed latency stage ---- */

/* The user experience budget: the whole follow feed (every follow's
 * content) must arrive within this many milliseconds. */
const FEED_BUDGET_MS = 100;

/**
 * Feed latency: how long does a user wait to receive the content of all
 * their follows?
 *
 * The user follows N people; each of them posted one note. The client
 * asks for the feed in chunks of `chunk` authors (the relay takes at most
 * 256 authors per filter) and pipelines the chunks -- a real client does
 * not wait for one chunk's EOSE before asking for the next.
 *
 * The budget is asserted: a feed that takes longer than 100 ms to arrive
 * fails the run. Completeness is asserted too -- a fast feed that dropped
 * content is not a win.
 */
async function stageFeedLatency(conn, reader, opts) {
  const size = opts.feedSize;
  const chunk = Math.min(opts.feedChunk, 256);

  const authors = [];
  const notes = [];
  /* Timestamps walk BACK in time: the relay rejects created_at more than
   * 900s in the future, so a forward walk would have the tail of a big
   * batch refused. */
  const base = Math.floor(Date.now() / 1000) - 3600 - size;
  for (let i = 0; i < size; i++) {
    const sk = randomSecretKey();
    authors.push(pubkeyOf(sk));
    notes.push(signEvent(sk, {
      kind: 1,
      tags: [],
      content: `feed note ${i} of ${size} ${'#'.repeat(64)}`,
      created_at: base + i,
    }));
  }

  const t0 = Date.now();
  await publishBurst(conn, notes, 180000 + size * 100);
  await waitDurable(conn, 120000);
  const publishMs = Date.now() - t0;

  /* The feed walk: one REQ per chunk, all of them in flight at once. */
  const subs = [];
  for (let off = 0; off < authors.length; off += chunk) {
    const sub = `feed-${off}`;
    subs.push(sub);
    reader.sendJson(['REQ', sub, {
      authors: authors.slice(off, off + chunk),
      kinds: [1],
      limit: 500,
    }]);
  }

  const seen = new Set();
  const tFeed = Date.now();
  const done = new Set();
  while (done.size < subs.length) {
    const msg = await reader.next(120000);
    if (msg === null) throw new Error('connection closed while reading the feed');
    if (msg[0] === 'EVENT' && msg[1].startsWith('feed-')) {
      seen.add(msg[2].id);
    } else if (msg[0] === 'EOSE' && msg[1].startsWith('feed-')) {
      done.add(msg[1]);
    } else if (msg[0] === 'CLOSED') {
      throw new Error(`feed subscription closed: ${msg[3]}`);
    }
  }
  const feedMs = Date.now() - tFeed;
  for (const sub of subs) reader.sendJson(['CLOSE', sub]);

  assert(seen.size === size,
    `feed delivered ${seen.size} of ${size} notes`);

  return {
    follows: size,
    chunk,
    requests: subs.length,
    publish_ms: publishMs,
    feed_ms: feedMs,
    per_follow_us: Math.round((feedMs * 1000) / size),
    budget_ms: FEED_BUDGET_MS,
    within_budget: feedMs < FEED_BUDGET_MS,
  };
}

/* ---- runner ---- */

function parseArgs(argv) {
  const opts = {
    sizes: [100, 300, 1000, 3000],
    followers: 20,
    sample: 256,
    churn: 2,
    chunk: 64,
    users: 12,
    followSize: 3000,
    shared: 25,
    feedSize: 2000,
    feedChunk: 256,
    dbPath: path.join(ROOT, `test_nostrogotho_${PORT}.sqlite`),
    quick: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--quick') {
      opts.quick = true;
    } else if (a === '--sizes' && i + 1 < argv.length) {
      opts.sizes = argv[++i].split(',')
        .map((s) => Math.max(1, parseInt(s, 10) || 0))
        .filter((n) => n > 0);
      if (opts.sizes.length === 0) opts.sizes = [100];
    } else if (a === '--followers' && i + 1 < argv.length) {
      opts.followers = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--sample' && i + 1 < argv.length) {
      opts.sample = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--churn' && i + 1 < argv.length) {
      opts.churn = Math.max(0, parseInt(argv[++i], 10) || 0);
      if (opts.churn < 1) opts.churn = 1;
    } else if (a === '--chunk' && i + 1 < argv.length) {
      opts.chunk = Math.max(2, parseInt(argv[++i], 10) || 64);
    } else if (a === '--users' && i + 1 < argv.length) {
      opts.users = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--follow-size' && i + 1 < argv.length) {
      opts.followSize = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--shared' && i + 1 < argv.length) {
      opts.shared = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--feed' && i + 1 < argv.length) {
      opts.feedSize = Math.max(1, parseInt(argv[++i], 10) || 1);
    } else if (a === '--feed-chunk' && i + 1 < argv.length) {
      opts.feedChunk = Math.max(2, parseInt(argv[++i], 10) || 256);
    }
  }
  if (opts.quick) {
    opts.sizes = [100, 300];
    opts.followers = 8;
    opts.sample = 32;
    opts.churn = 1;
    opts.chunk = 32;
    opts.users = 3;
    opts.followSize = 300;
    opts.shared = 10;
    opts.feedSize = 300;
    opts.feedChunk = 128;
  }
  return opts;
}

function fmtMs(ms) {
  if (ms < 10) return `${ms.toFixed(2)}ms`;
  if (ms < 1000) return `${Math.round(ms)}ms`;
  return `${(ms / 1000).toFixed(2)}s`;
}

async function main() {
  const opts = parseArgs(process.argv.slice(2));
  const out = { started_at: new Date().toISOString(), quick: opts.quick, rungs: [] };

  console.log('='.repeat(64));
  console.log(`NOSTROGOTHO FOLLOW-LIST BENCH (quick=${opts.quick} sizes=${opts.sizes.join(',')})`);
  console.log('='.repeat(64));
  try {
    Relay.checkBinary();
  } catch (err) {
    console.error(`FAIL: ${err.message}`);
    process.exit(1);
  }

  for (const size of opts.sizes) {
    console.log(`\n=== rung: ${size} follows ===`);
    const rung = { size };
    try {
      await withRelay(PORT, async (relay) => {
        const me = { sk: randomSecretKey() };
        me.pk = pubkeyOf(me.sk);
        /* Writer conn: NIP-42-gated. Reader conn: plain read-only noop
         * (no auth needed for kinds 1/3 queries in this relay). */
        const { conn } = await relay.connectAndAuth(me.sk);
        const reader = await relay.connect();

        /* 1. reverse #p + COUNT (follower discovery) */
        console.log('  -- reverse #p lookup + COUNT --');
        rung.reverse = await stageReverseLookup(conn, me.pk,
          Array.from({ length: opts.followers }, () => randomSecretKey()));
        console.log(`     ${opts.followers} followers -> lookup ${fmtMs(rung.reverse.reverse_ms)}, count ${fmtMs(rung.reverse.count_ms)} (setup ${fmtMs(rung.reverse.reverse_setup_ms)})`);

        /* 2. publish + author fetch with full tag integrity */
        console.log(`  -- publish + author fetch (${size} follows) --`);
        rung.publish = await stagePublishFetch(conn, reader, me, size);
        console.log(`     publish OK ${fmtMs(rung.publish.publish_ms)}, fetch intact ${fmtMs(rung.publish.fetch_ms)}, event ${(rung.publish.bytes / 1024).toFixed(0)}KB`);

        /* 3. content through the list */
        console.log(`  -- content walk (sample=${opts.sample}, chunk=${opts.chunk}) --`);
        rung.content = await stageContentThroughList(conn, reader, me, size, opts);
        const c = rung.content;
        console.log(`     ${c.sample} notes published ${fmtMs(c.notes_publish_ms)} -> ${c.walkQueries} chunk queries ${fmtMs(c.walk_ms)}, wide query ${fmtMs(c.oneshot_ms)}, COUNT ${fmtMs(c.count_ms)}`);

        /* 4. replace churn */
        console.log(`  -- replace churn (${opts.churn} rounds) --`);
        rung.churn = await stageChurn(conn, me, size, opts.churn);
        console.log(`     ${rung.churn.rounds} rounds, avg ${fmtMs(rung.churn.round_ms_avg)}`);
      });
    } catch (err) {
      console.error(`FAIL (rung ${size}): ${err.message}`);
      out.rungs.push(rung);
      const json = JSON.stringify(out, null, 2);
      try {
        const outPath = path.join(ROOT, 'build', 'bench_followlist_results.json');
        fs.mkdirSync(path.dirname(outPath), { recursive: true });
        fs.writeFileSync(outPath, json);
      } catch (writeErr) {
        console.log(`note: could not persist partial results: ${writeErr.message}`);
      }
      process.exit(1);
    }
    out.rungs.push(rung);
  }

  /* Ceiling ladder: where the relay stops accepting, and does it say so? */
  console.log('\n=== ceiling ladder ===');
  try {
    await withRelay(PORT, async (relay) => {
      const me = { sk: randomSecretKey() };
      me.pk = pubkeyOf(me.sk);
      const { conn } = await relay.connectAndAuth(me.sk);
      out.ceiling = await stageCeiling(conn, me);
      for (const v of out.ceiling) {
        console.log(
          `     ${String(v.size).padStart(6)} follows -> ` +
          (v.accepted ? 'accepted' : `refused (${v.reason})`) +
          ` in ${fmtMs(v.ms)}`,
        );
      }
    });
  } catch (err) {
    console.error(`FAIL (ceiling ladder): ${err.message}`);
    const json = JSON.stringify(out, null, 2);
    try {
      const outPath = path.join(ROOT, 'build', 'bench_followlist_results.json');
      fs.mkdirSync(path.dirname(outPath), { recursive: true });
      fs.writeFileSync(outPath, json);
    } catch (writeErr) {
      console.log(`note: could not persist partial results: ${writeErr.message}`);
    }
    process.exit(1);
  }

  /* Many users, each with a giant follow list. */
  console.log(`\n=== multi-user: ${opts.users} users x ${opts.followSize} follows ===`);
  try {
    await withRelay(PORT, async (relay) => {
      const { conn } = await relay.connectAndAuth(randomSecretKey());
      const reader = await relay.connect();
      out.multi_user = await stageMultiUser(conn, reader, opts);
      const m = out.multi_user;
      console.log(`     ${m.users} lists of ${m.follow_size} follows (${m.index_rows} index rows)`);
      console.log(`     publish ${fmtMs(m.publish_ms)} (${fmtMs(m.publish_ms_per_list)}/list), flush ${fmtMs(m.flush_ms)}`);
      console.log(`     shared #p -> ${m.users} lists in ${fmtMs(m.shared_lookup_ms)}, private #p in ${fmtMs(m.unique_lookup_ms)}, COUNT in ${fmtMs(m.count_ms)}`);
      console.log(`     author fetches ${fmtMs(m.fetch_ms_total)}, replacement ${fmtMs(m.replace_ms)}`);
      console.log(`     on-disk ${(m.db_bytes / 1048576).toFixed(1)} MiB for ${m.index_rows} index rows`);
    });
  } catch (err) {
    console.error(`FAIL (multi-user): ${err.message}`);
    const json = JSON.stringify(out, null, 2);
    try {
      const outPath = path.join(ROOT, 'build', 'bench_followlist_results.json');
      fs.mkdirSync(path.dirname(outPath), { recursive: true });
      fs.writeFileSync(outPath, json);
    } catch (writeErr) {
      console.log(`note: could not persist partial results: ${writeErr.message}`);
    }
    process.exit(1);
  }

  /* Feed latency: the user experience budget. */
  console.log(`\n=== feed latency: ${opts.feedSize} follows ===`);
  try {
    await withRelay(PORT, async (relay) => {
      const { conn } = await relay.connectAndAuth(randomSecretKey());
      const reader = await relay.connect();
      out.feed = await stageFeedLatency(conn, reader, opts);
      const f = out.feed;
      console.log(`     ${f.follows} follows in ${f.requests} REQs: feed arrived in ${fmtMs(f.feed_ms)} (${f.per_follow_us}us per follow)`);
      console.log(`     budget ${f.budget_ms}ms: ${f.within_budget ? 'MET' : 'MISSED'}`);
      if (!f.within_budget) {
        throw new Error(
          `feed latency ${f.feed_ms}ms exceeds the ${f.budget_ms}ms budget ` +
          `(${f.follows} follows, ${f.per_follow_us}us per follow)`);
      }
    });
  } catch (err) {
    console.error(`FAIL (feed latency): ${err.message}`);
    const json = JSON.stringify(out, null, 2);
    try {
      const outPath = path.join(ROOT, 'build', 'bench_followlist_results.json');
      fs.mkdirSync(path.dirname(outPath), { recursive: true });
      fs.writeFileSync(outPath, json);
    } catch (writeErr) {
      console.log(`note: could not persist partial results: ${writeErr.message}`);
    }
    process.exit(1);
  }

  out.finished_at = new Date().toISOString();
  const json = JSON.stringify(out, null, 2);
  console.log(`\n${'='.repeat(64)}`);
  console.log('FOLLOW-LIST BENCH RESULTS (json):');
  console.log(json);
  try {
    const outPath = path.join(ROOT, 'build', 'bench_followlist_results.json');
    fs.mkdirSync(path.dirname(outPath), { recursive: true });
    fs.writeFileSync(outPath, json);
    console.log(`wrote ${outPath}`);
  } catch (err) {
    console.log(`note: could not write build/bench_followlist_results.json: ${err.message}`);
  }
  console.log('BENCH-FOLLOWLIST: all rungs passed');
}

main();
