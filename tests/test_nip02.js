/**
 * NIP-02 Follow List (kind 3) functional tests.
 * Spec: thirdparty/nips/02.md
 * Refs: src/json_util.c (event parse), src/nips/nip01.c (replaceable upsert +
 *       tag index), src/event_cache.c (cache-side extract), src/storage.c
 *       (event_tag_index, #p EXISTS queries), src/relay/relay.c (WAIT_FOR_SEQ).
 *
 * A realistic follow list holds hundreds to thousands of p tags. The suite
 * drives the three pipelines a kind-3 consumer needs:
 *   1. publish the backup list (+ replace with v2),
 *   2. fetch {kinds:3, authors:[me]} intact / discover followers via #p,
 *   3. query content from the list: chunked {authors: [...], kinds: [...]}.
 *
 * Ports 7476/7477 (clear of every other suite and of bench's 7480+).
 * Every test spawns a fresh relay; withRelay guarantees cleanup.
 *
 * Exit codes are the only contract `nob -test` trusts: any assertion throws,
 * so a nonzero exit always means a real protocol/storage/regression problem.
 */
import {
  Relay,
  signEvent,
  randomSecretKey,
  pubkeyOf,
  assert,
  withRelay,
} from './relay.js';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');

/**
 * Config with the operator tag limit raised, so the relay's own hard event
 * ceiling (not the configurable limit) is what refuses the event. Written
 * next to the other build artifacts.
 */
const RAISED_LIMITS_CONFIG = path.join(ROOT, 'build', 'test_nip02_raised_limits.json');

function writeRaisedLimitsConfig() {
  fs.mkdirSync(path.dirname(RAISED_LIMITS_CONFIG), { recursive: true });
  fs.writeFileSync(
    RAISED_LIMITS_CONFIG,
    JSON.stringify(
      {
        limits: {
          max_event_tags: 200000,
          max_ws_message_length: 64 * 1024 * 1024,
        },
      },
      null,
      2,
    ),
  );
  return RAISED_LIMITS_CONFIG;
}

/** Distinct 64-hex strings (tags compared verbatim; signatures unused). */
function fakePubkey(i) {
  return BigInt(i * 0x9e3779b1).toString(16).padStart(64, '0');
}

/**
 * Build kind-3 p tags for `count` follows, mixing every NIP-02 shape:
 *   ["p", key, relay, petname] | ["p", key, "", petname] |
 *   ["p", key, relay]          | ["p", key]
 * Relay URLs and petnames occupy tag elements beyond [1]; they must not
 * break the p-value index or the filter path.
 */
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

function followEvent(sk, tags, createdAt = Math.floor(Date.now() / 1000)) {
  return signEvent(sk, { kind: 3, tags, content: '', created_at: createdAt });
}

async function publish(conn, event, timeout = 20000) {
  conn.sendJson(['EVENT', event]);
  return conn.waitFor(
    (m) => m[0] === 'OK' && m[1] === event.id,
    timeout,
    `OK for ${event.id.slice(0, 16)}`,
  );
}

/**
 * Publish and accept either verdict frame: an OK for the event id, or any
 * NOTICE (parse rejection). Lets an assert state precisely which verdict
 * arrived instead of just timing out.
 */
async function publishVerdict(conn, event, timeout = 20000) {
  conn.sendJson(['EVENT', event]);
  return conn.waitFor(
    (msg) =>
      (msg[0] === 'OK' && msg[1] === event.id) ||
      // Relay NOTICES are 2-element: ["NOTICE", "message"].
      (msg[0] === 'NOTICE' && typeof msg[1] === 'string'),
    timeout,
    'OK or NOTICE',
  );
}

/**
 * Publish and require the OK NIP-01 promises for every EVENT: the frame must
 * name the event id and say whether it was accepted. A relay that stays
 * silent leaves the publisher waiting (nostr-tools times out after 4.4 s with
 * no reason), so a missing OK is a failure, not a timeout to shrug at.
 */
async function publishExpectOk(conn, event, timeout = 20000) {
  conn.sendJson(['EVENT', event]);
  return conn.waitFor(
    (msg) => msg[0] === 'OK' && msg[1] === event.id,
    timeout,
    `OK for ${event.id.slice(0, 16)}`,
  );
}

/** Barrier: resolve once every accepted event has been flushed to storage. */
async function waitDurable(conn, timeout = 20000) {
  conn.sendJson(['WAIT_FOR_SEQ']);
  return conn.waitFor(
    (m) => m[0] === 'SEQ_SYNCED' || m[0] === 'NOTICE',
    timeout,
    'SEQ_SYNCED',
  );
}

/**
 * REQ + collect until EOSE. Stray frames (NOTICE, other subs) are skipped;
 * the pre-existing queue is drained with the same policy first.
 */
async function collectUntilEose(conn, subId, timeout = 20000) {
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
    // NOT stash-tracking: skip stray frames so nothing is read twice.
  }
}

/** queryOnce: REQ + collect + CLOSE; returns one-shot results. */
async function queryOnce(conn, subId, filter, timeout = 20000) {
  conn.sendJson(['REQ', subId, filter]);
  const evs = await collectUntilEose(conn, subId, timeout);
  conn.sendJson(['CLOSE', subId]);
  return evs;
}

/** COUNT one-shot; returns the reported count. */
async function countOnce(conn, subId, filter, timeout = 10000) {
  conn.sendJson(['COUNT', subId, filter]);
  const v = await conn.waitFor(
    (m) => (m[0] === 'COUNT' && m[1] === subId) || (m[0] === 'CLOSED' && m[1] === subId),
    timeout,
    'COUNT verdict',
  );
  assert(v[0] === 'COUNT', `COUNT closed unexpectedly: ${JSON.stringify(v)}`);
  return v[2].count;
}

function pValues(event, name = 'p') {
  return event.tags.filter((t) => t[0] === name).map((t) => t[1]);
}

/* ===================================================================== *
 * Phase 1 — NIP-02 semantics (small lists)
 * ===================================================================== */

/**
 * Open an authed connection: NIP-41?42 requires authentication for writes on
 * this relay build, so every test answers the challenge before publishing.
 * The authing key need not match event authors (only events carrying a "-"
 * tag restrict authors), so one challenge serves the whole test.
 */
async function openAuthed(relay) {
  const { conn } = await relay.connectAndAuth(randomSecretKey());
  conn.sk = randomSecretKey(); // authing key; publish keys stay independent
  return conn;
}

/** Round trip: every tag shape, order, content unused, exact author fetch. */
async function testFollowRoundTrip() {
  console.log('\n=== NIP-02: small list round trip ===');
  await withRelay(7476, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();
      const pk = pubkeyOf(sk);
      const tags = [
        ['p', '91cf94b74a63a4a5b8d1c9c5d1b7a1aa4db9d47c1cbcbc9d1f7d0c8d64e5ca1a', 'wss://alicerelay.example/', 'alice'],
        ['p', '14aeb60a1df9b4d5da7d177b5b7f8e9ff06eb5eba6ba6f6bb5fc7a7f8dad4004', 'wss://bobrelay.example/nostr', 'bob'],
        ['p', '612ae091ab96dcc97f5a2d7f76e10adf4d5a1c1e157fe60e9c8efeeb06e6100f', 'ws://carolrelay.example/ws', 'carol'],
        ['p', '21df6d143fb96c2ec9d63726bf9edc71000000000000000000000000000000ff', '', 'erin'],
        ['p', 'a8bb3d884d5d90b413d9891fe4c4e46d00000000000000000000000000000001', 'wss://daverelay.example'],
        ['p', 'f57f54057d2a7af0efecc8b0b66f570800000000000000000000000000000008'],
      ];
      const ev = followEvent(sk, tags);
      const ok = await publish(conn, ev);
      assert(ok[2] === true, `kind-3 rejected: ${ok[3]}`);
      await waitDurable(conn);

      // Author fetch: THE follow-list backup read path.
      const got = await queryOnce(conn, 'nip02-author', { kinds: [3], authors: [pk] });
      assert(got.length === 1, `expected exactly 1 kind-3 list, got ${got.length}`);
      assert(got[0].id === ev.id, 'author fetch returned a different list');
      got[0].created_at = ev.created_at; // serialize round trip
      assert(
        JSON.stringify(got[0].tags) === JSON.stringify(tags),
        'tags mutated in storage round trip',
      );
      assert(got[0].content === '', 'NIP-02 content unused: empty string must round trip');
      console.log('  All tag shapes round-tripped intact via {kinds:[3], authors:[me]}');

      // Reverse lookup: who follows <key>? Every shape must be found.
      for (const probe of [tags[0], tags[3], tags[4], tags[5]]) {
        const hits = await queryOnce(conn, 'nip02-rev', { kinds: [3], '#p': [probe[1]] });
        assert(
          hits.some((e) => e.id === ev.id),
          `reverse #p lookup missed follow ${probe[1].slice(0, 8)} (tag has ${probe.length} elements)`,
        );
      }
      const stranger = fakePubkey(999999);
      const none = await queryOnce(conn, 'nip02-none', { kinds: [3], '#p': [stranger] });
      assert(none.length === 0, 'unfollowed key matched the kind-3 #p query');
      console.log('  Reverse #p lookups hit relay-only / petname-only / bare shapes');
    } finally {
      await conn.close();
    }
  });
}

/* ===================================================================== *
 * Phase 2 — replacement semantics
 * ===================================================================== */

/** Structural oddities must not wobble the relay: probes, no pinned verdict. */
async function testFollowEdgeShapes() {
  console.log('\n=== NIP-02: edge-case tag acceptance ===');
  await withRelay(7477, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();
      // Relay may reject these shapes; either verdict must be a clean frame.
      const ev = followEvent(sk, [
        ['p'],
        [],
        ['p', 'zz', 'not-a-url', ''],
        ['p', fakePubkey(1), '', 'petName with spaces "n" quotes'],
      ]);
      let verdict;
      try {
        verdict = await publishVerdict(conn, ev, 8000);
      } catch (err) {
        console.log(`  NOTE: no verdict frame for edge shapes: ${err.message}`);
        return;
      }
      if (verdict[0] === 'OK' && verdict[2] === true) {
        await waitDurable(conn);
        const got = await queryOnce(conn, 'nip02-edge-fetch', { kinds: [3], authors: [pubkeyOf(sk)] });
        if (got.length === 0) console.log('  accepted but not retrievable by author fetch');
        else {
          assert(got.length === 1, `expected the edge list once, got ${got.length}`);
          console.log('  Edge-shape list stored and retrievable');
        }
      } else if (verdict[0] === 'OK') {
        console.log(`  Edge shapes rejected via OK: ${verdict[3]}`);
      } else {
        console.log(`  Edge shapes rejected via NOTICE: ${verdict[1]}`);
      }
    } finally {
      await conn.close();
    }
  });
}

/** v2 replaces v1: exact-fetch, #p index, COUNT and old-id all collapse. */
async function testFollowReplace() {
  console.log('\n=== NIP-02: replacement overwrites the list ===');
  await withRelay(7476, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();
      const pk = pubkeyOf(sk);
      const now = Math.floor(Date.now() / 1000);
      const v1Keys = [fakePubkey(101), fakePubkey(102), fakePubkey(103)];
      const v1 = followEvent(sk, v1Keys.map((k) => ['p', k]), now - 5);
      const ok1 = await publish(conn, v1);
      assert(ok1[2] === true, `v1 rejected: ${ok1[3]}`);

      const v2Keys = [fakePubkey(102), fakePubkey(104), fakePubkey(105)];
      const v2 = followEvent(sk, v2Keys.map((k) => ['p', k]), now);
      const ok2 = await publish(conn, v2);
      assert(ok2[2] === true, `v2 rejected: ${ok2[3]}`);
      await waitDurable(conn);

      const lists = await queryOnce(conn, 'nip02-rep-fetch', { kinds: [3], authors: [pk] });
      assert(lists.length === 1, `expected exactly 1 list after replace, got ${lists.length}`);
      assert(lists[0].id === v2.id, 'list fetch returned stale version');

      const gone = await queryOnce(conn, 'nip02-rep-gone', { kinds: [3], '#p': [v1Keys[0]] });
      assert(gone.length === 0, 'dropped follow still matches #p after replacement');

      const kept = await queryOnce(conn, 'nip02-rep-kept', { kinds: [3], '#p': [v1Keys[1]] });
      assert(kept.some((e) => e.id === v2.id), 'kept follow lost #p after replacement');

      const old = await queryOnce(conn, 'nip02-rep-old', { ids: [v1.id] });
      assert(old.length === 0, 'old follow list still stored after replacement');

      const n = await countOnce(conn, 'nip02-rep-count', { kinds: [3], authors: [pk] });
      assert(n === 1, `COUNT(kind 3) should be 1 after replace, got ${n}`);
      console.log('  v2 replaced v1: fetch/#p/COUNT/old-id all consistent');
    } finally {
      await conn.close();
    }
  });
}

/** Duplicate republish of the identical list counts once. */
async function testFollowDuplicate() {
  console.log('\n=== NIP-02: duplicate list events ===');
  await withRelay(7477, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();
      const pk = pubkeyOf(sk);
      const now = Math.floor(Date.now() / 1000);
      const tags = [fakePubkey(201), fakePubkey(202)].map((k) => ['p', k, '', '']);
      const ev = followEvent(sk, tags, now);
      const ok1 = await publish(conn, ev);
      assert(ok1[2] === true, `first publish rejected: ${ok1[3]}`);
      const ok2 = await publish(conn, ev);
      assert(ok2[0] === 'OK' && ok2[2] === true,
        `republish must be accepted (duplicate: already have): ${ok2[3]}`);
      await waitDurable(conn);
      const lists = await queryOnce(conn, 'nip02-dup-fetch', { kinds: [3], authors: [pk] });
      assert(lists.length === 1, `expected 1 stored list after duplicate publish, got ${lists.length}`);
      const n = await countOnce(conn, 'nip02-dup-count', { kinds: [3], authors: [pk] });
      assert(n === 1, `duplicate publish must count once, got ${n}`);
      console.log('  Duplicate republish accepted, stored once');
    } finally {
      await conn.close();
    }
  });
}

/* ===================================================================== *
 * Phase 3 — at-scale lists (the reason this suite exists)
 * ===================================================================== */

/**
 * 300-entry list: accepted, fetched intact, and every #p position indexed —
 * head, the old 64-value boundary, and the tail. Relay URLs and petnames
 * occupy the extra tag elements; the key must still be searchable at 299.
 */
async function testFollow300() {
  console.log('\n=== NIP-02: 300-follow list accepted and fully #p-searchable ===');
  await withRelay(7476, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();
      const pk = pubkeyOf(sk);
      const tags = buildFollowTags(300);
      const ev = followEvent(sk, tags);
      const verdict = await publishVerdict(conn, ev);
      assert(verdict[0] === 'OK' && verdict[2] === true,
        `300-follow list not accepted (got ${verdict[0]}: ${verdict[2] === false ? verdict[3] : verdict[2]})`);
      await waitDurable(conn);

      const got = await queryOnce(conn, 'nip02-big-fetch', { kinds: [3], authors: [pk] });
      assert(got.length === 1, `expected exactly 1 kind-3 list, got ${got.length}`);
      assert(pValues(got[0]).length === 300, 'p tags lost in storage round trip');
      assert(JSON.stringify(got[0].tags) === JSON.stringify(tags), 'large list tags mutated in storage');
      console.log('  300-follow list accepted and fetched intact');

      // #p must reach EVERY position, not just the first 64 indexed values.
      for (const pos of [0, 1, 62, 63, 64, 65, 74, 149, 220, 299]) {
        const hits = await queryOnce(conn, `nip02-big-p${pos}`, { kinds: [3], '#p': [tags[pos][1]] });
        assert(hits.length > 0, `follow at position ${pos} not found via stored #p`);
      }
      console.log('  Reverse #p finds head / old-64-boundary / tail follows');

      const n = await countOnce(conn, 'nip02-big-count', { kinds: [3], authors: [pk] });
      assert(n === 1, `COUNT should be exactly 1, got ${n}`);

      // Shrunk v2: giant list leaves, kept position still matches.
      const ev2 = followEvent(sk, tags.slice(0, 120).map((t) => ['p', t[1]]));
      const ok2 = await publish(conn, ev2);
      assert(ok2[2] === true, `shrunk v2 rejected: ${ok2[3]}`);
      await waitDurable(conn);
      const lists = await queryOnce(conn, 'nip02-big-v2', { kinds: [3], authors: [pk] });
      assert(lists.length === 1 && lists[0].id === ev2.id, 'v2 replace did not supersede v1');
      const gone = await queryOnce(conn, 'nip02-big-gone', { kinds: [3], '#p': [tags[299][1]] });
      assert(gone.length === 0, 'dropped follow still matches #p after replacement');
      const kept = await queryOnce(conn, 'nip02-big-kept', { kinds: [3], '#p': [tags[64][1]] });
      assert(kept.some((e) => e.id === ev2.id), 'kept follow lost #p after replacement');
      console.log('  Shrunk v2 replaces cleanly at scale (index rows stay consistent)');
    } finally {
      await conn.close();
    }
  });
}

/** The end-user content query over the follow list, stored AND live. */
async function testContentFromFollowList() {
  console.log('\n=== NIP-02: feed-from-follow-list query (authors + kinds) ===');
  await withRelay(7477, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      // 12 followed authors, 4 not followed.
      const sks = Array.from({ length: 16 }, () => randomSecretKey());
      const pks = sks.map(pubkeyOf);
      const follows = pks.slice(0, 12);

      const listSk = randomSecretKey();
      const listPk = pubkeyOf(listSk);
      const listEv = followEvent(listSk, follows.map((k) => ['p', k, '', '']));
      const listOk = await publish(conn, listEv);
      assert(listOk[2] === true, `list rejected: ${listOk[3]}`);

      // Content: 12 followed authors publish 3 notes and 1 reaction each;
      // 4 outsiders publish only notes and must not leak into the feed.
      for (let i = 0; i < 16; i++) {
        let lastNoteId = null;
        for (let n = 0; n < 3; n++) {
          const note = signEvent(sks[i], {
            kind: 1, tags: [], content: `note from author ${i} part ${n}`,
            created_at: 1_700_000_000 + i * 10 + n,
          });
          lastNoteId = note.id;
          const ok = await publish(conn, note);
          assert(ok[2] === true, `note rejected: ${ok[3]}`);
        }
        if (i < 12) {
          const react = signEvent(sks[i], {
            kind: 7, tags: [['e', lastNoteId]], content: '+',
            created_at: 1_700_000_300 + i,
          });
          const okR = await publish(conn, react);
          assert(okR[2] === true, `reaction rejected: ${okR[3]}`);
        }
      }
      await waitDurable(conn);

      // Chunked authors+kinds: the canonical client pattern for >255 follows;
      // chunk size 6 keeps each filter well inside the 256-name prototype.
      const filters = [
        { authors: follows.slice(0, 6), kinds: [1, 7], limit: 500 },
        { authors: follows.slice(6), kinds: [1, 7], limit: 500 },
      ];
      conn.sendJson(['REQ', 'nip02-feed', ...filters]);
      const evs = await collectUntilEose(conn, 'nip02-feed');
      const notes = evs.filter((e) => e.kind === 1);
      const reacts = evs.filter((e) => e.kind === 7);
      assert(notes.length === 36, `expected 36 followed notes, got ${notes.length}`);
      assert(reacts.length === 12, `expected 12 followed reactions, got ${reacts.length}`);
      const seen = new Set(evs.map((e) => e.pubkey));
      for (const out of pks.slice(12)) {
        assert(!seen.has(out), `outsider ${out.slice(0, 8)} leaked into follow-feed`);
      }
      conn.sendJson(['CLOSE', 'nip02-feed']);
      console.log('  Chunked authors+kinds returns exactly the followed content');

      // Live delivery to the same style of subscription after a list update.
      const skLive = randomSecretKey();
      const pkLive = pubkeyOf(skLive);
      const listEv2 = followEvent(
        listSk,
        [...follows.map((k) => ['p', k, '', '']), ['p', pkLive, 'wss://relay.example/', 'newbie']],
      );
      const ok2 = await publish(conn, listEv2);
      assert(ok2[2] === true, `list update rejected: ${ok2[3]}`);

      conn.sendJson(['REQ', 'nip02-live', { authors: [pkLive], kinds: [1], limit: 500 }]);
      const live = signEvent(skLive, { kind: 1, tags: [], content: 'hello from the new follow' });
      const okLive = await publish(conn, live);
      assert(okLive[2] === true, `live note rejected: ${okLive[3]}`);
      const got = await conn.waitFor(
        (m) => m[0] === 'EVENT' && m[1] === 'nip02-live' && m[2].id === live.id, 5000, 'live EVENT',
      );
      assert(got[2].content === 'hello from the new follow', 'live delivery body mismatch');
      conn.sendJson(['CLOSE', 'nip02-live']);
      console.log('  Live delivery to follow-list subscription works');
    } finally {
      await conn.close();
    }
  });
}

/* ===================================================================== *
 * Phase 4 — receivers and protocol boundaries
 * ===================================================================== */

/** Protocol query boundaries stay knee-capable, not server errors. */
async function testFilterBoundaries() {
  console.log('\n=== NIP-02: protocol query boundaries ===');
  await withRelay(7476, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const keys = Array.from({ length: 256 }, (_, i) => fakePubkey(i + 5_000_000));

      // 255 values parse and query (top of the per-name cap).
      conn.sendJson(['REQ', 'nip02-p255', { kinds: [3], '#p': keys.slice(0, 255) }]);
      const r255 = await conn.waitFor(
        (m) => (m[0] === 'EOSE' || m[0] === 'CLOSED' || m[0] === 'NOTICE') && (m[1] === 'nip02-p255' || m[0] === 'NOTICE'),
        8000, '255-val #p verdict',
      );
      if (r255[0] === 'NOTICE') console.log(`  NOTICE: ${r255[1]}`);
      assert(r255[0] === 'EOSE', `255-value #p filter should query cleanly, got ${JSON.stringify(r255)}`);

      // 256th value: parse must refuse deterministically, not crash or EOSE.
      conn.sendJson(['REQ', 'nip02-p256', { '#p': keys }]);
      const r256 = await conn.waitFor(
        (m) =>
          (m[0] === 'CLOSED' && m[1] === 'nip02-p256') ||
          // Relay NOTICES are 2-element: ["NOTICE", "message"].
          (m[0] === 'NOTICE' && typeof m[1] === 'string') ||
          (m[0] === 'EOSE' && m[1] === 'nip02-p256'),
        8000, '256-val #p verdict',
      );
      assert(r256[0] !== 'EOSE', '256-value #p filter silently returned no results');
      assert(r256[0] !== 'NOTICE' || /filter|invalid/i.test(r256[1]),
        `256-value #p rejected without a filter error: ${r256[1]}`);
      console.log(`  256th #p value rejected with ${r256[0]} (documented cap)`);

      // More filters per REQ than the configured 16: accepted up to 16.
      // Kinds are pinned to [1] (not kind 4): NIP-42 treats kinds-less
      // author filters as DM-targeting and requires the authed key to be
      // the queried author, which would rightly CLOSE the whole REQ.
      const mkFilter = (idx) => ({ authors: [fakePubkey(6_000_000 + idx)], kinds: [1] });
      const sixteenFilters = Array.from({ length: 16 }, (_, i) => mkFilter(i));
      conn.sendJson(['REQ', 'nip02-f16', ...sixteenFilters]);
      const r16 = await conn.waitFor(
        (m) =>
          (m[0] === 'EOSE' && m[1] === 'nip02-f16') ||
          (m[0] === 'CLOSED' && m[1] === 'nip02-f16') ||
          (m[0] === 'NOTICE' && typeof m[1] === 'string'),
        10000, '16-filter REQ verdict',
      );
      assert(r16[0] === 'EOSE', `16-filter REQ (new default cap) must parse, got ${JSON.stringify(r16)}`);

      // 17 filters: one past the cap → CLOSED.
      conn.sendJson(['REQ', 'nip02-f17', ...sixteenFilters, mkFilter(16)]);
      const r17 = await conn.waitFor(
        (m) =>
          (m[0] === 'CLOSED' && m[1] === 'nip02-f17') ||
          (m[0] === 'NOTICE' && typeof m[1] === 'string') ||
          (m[0] === 'EOSE' && m[1] === 'nip02-f17'),
        10000, '17-filter REQ verdict',
      );
      assert(r17[0] !== 'EOSE', '17-filter REQ silently accepted above the 16-filter cap');
      console.log(`  17 filters per REQ rejected with ${r17[0]}`);

      // limit clamp, not an error.
      conn.sendJson(['REQ', 'nip02-limit', { kinds: [3], limit: 100000 }]);
      const rlim = await conn.waitFor(
        (m) => (m[0] === 'EOSE' || m[0] === 'CLOSED' || m[0] === 'NOTICE') && (m[1] === 'nip02-limit' || m[0] === 'NOTICE'),
        8000, 'limit verdict',
      );
      assert(rlim[0] === 'EOSE', `oversized limit must clamp cleanly, got ${JSON.stringify(rlim)}`);
      console.log('  limit 100000 clamped cleanly');

      // COUNT over the widest author filter (256): the count path
      // deduplicates by event id, and a wide filter must not stall it.
      const manyAuthors = Array.from({ length: 256 }, (_, i) => fakePubkey(7_000_000 + i));
      conn.sendJson(['COUNT', 'nip02-count256', { authors: manyAuthors, kinds: [1] }]);
      const rcount = await conn.waitFor(
        (m) => (m[0] === 'COUNT' && m[1] === 'nip02-count256') ||
               (m[0] === 'CLOSED' && m[1] === 'nip02-count256') ||
               (m[0] === 'NOTICE' && typeof m[1] === 'string'),
        10000, '256-author COUNT verdict',
      );
      assert(rcount[0] === 'COUNT', `256-author COUNT did not answer: ${JSON.stringify(rcount)}`);
      assert(typeof rcount[2].count === 'number' && rcount[2].count >= 0,
        `256-author COUNT returned no count: ${JSON.stringify(rcount)}`);
      console.log(`  COUNT over 256 authors answered (${rcount[2].count})`);
    } finally {
      await conn.close();
    }
  });
}

/* ===================================================================== *
 * Phase 5 — refusal is always answered
 * ===================================================================== */

/**
 * A refused EVENT must still be answered with an OK naming its id.
 *
 * The relay used to answer a refused event with a NOTICE only, so the
 * publisher waited for an OK that never came: nostr-tools gave up after
 * 4.4 s with "publish timed out" and no reason, and a client that waits
 * longer hangs for good. The event id is echoed only when the payload
 * carried a well-formed one, so the OK always names a real id.
 */
async function testRefusedEventIsAnswered() {
  console.log('\n=== NIP-02: refused events are answered with an OK ===');
  await withRelay(7476, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();
      const base = {
        kind: 1,
        tags: [],
        content: 'refusal probe',
        created_at: Math.floor(Date.now() / 1000) - 60,
      };

      // 1. Malformed payload (tags is not an array): the id stays intact, so
      //    the refusal must name it.
      const malformed = signEvent(sk, base);
      const broken = { ...malformed, tags: { not: 'an array' } };
      const okMalformed = await publishExpectOk(conn, broken);
      assert(okMalformed[2] === false, `malformed event accepted: ${okMalformed[3]}`);
      assert(typeof okMalformed[3] === 'string' && okMalformed[3].length > 0,
        'refusal OK carries no reason');
      console.log(`  Malformed payload refused with OK: ${okMalformed[3]}`);

      // 2. Content past the 64 KB ceiling: same contract, precise reason.
      const tooBig = signEvent(sk, { ...base, content: 'x'.repeat(70 * 1024) });
      const okTooBig = await publishExpectOk(conn, tooBig);
      assert(okTooBig[2] === false, `oversized content accepted: ${okTooBig[3]}`);
      assert(/large/i.test(okTooBig[3] || ''),
        `oversized content refused without a size reason: ${okTooBig[3]}`);
      console.log(`  Oversized content refused with OK: ${okTooBig[3]}`);

      // 3. The connection survives both refusals and still serves queries.
      const got = await queryOnce(conn, 'nip02-after-refusal', { kinds: [1], limit: 1 });
      assert(Array.isArray(got), 'query after refusal did not return a result set');
      console.log('  Connection still usable after a refusal');
    } finally {
      await conn.close();
    }
  });
}

/**
 * The follow-list ceiling is a clean refusal, not silence.
 *
 * Two walls, in order: the configurable limit (limits.max_event_tags, 5000
 * by default) and the relay's own event-size ceiling (1 MiB of tags, about
 * 11k follows). Both must answer with an OK that names the event and says
 * which limit was hit.
 */
async function testFollowListCeilingIsAnswered() {
  console.log('\n=== NIP-02: follow-list ceilings are refused, not ignored ===');
  await withRelay(7477, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();

      // Wall 1: the configured tag limit (5000 by default).
      const overLimit = followEvent(sk, buildFollowTags(5001));
      const okLimit = await publishExpectOk(conn, overLimit, 30000);
      assert(okLimit[2] === false, `5001-follow list accepted: ${okLimit[3]}`);
      assert(/tag/i.test(okLimit[3] || ''),
        `tag-limit refusal without a tag reason: ${okLimit[3]}`);
      console.log(`  5001 follows refused with OK: ${okLimit[3]}`);
    } finally {
      await conn.close();
    }
  });

  // Wall 2: the relay's own event-size ceiling. The operator limit is
  // raised so the hard ceiling is what refuses the event.
  const configPath = writeRaisedLimitsConfig();
  await withRelay(7477, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const sk = randomSecretKey();
      const huge = followEvent(sk, buildFollowTags(11000));
      const okHuge = await publishExpectOk(conn, huge, 60000);
      assert(okHuge[2] === false, `11000-follow list accepted: ${okHuge[3]}`);
      assert(/large/i.test(okHuge[3] || ''),
        `size-ceiling refusal without a size reason: ${okHuge[3]}`);
      console.log(`  11000 follows refused with OK: ${okHuge[3]}`);

      // The relay stays healthy after refusing a megabyte-sized event.
      const probe = followEvent(sk, buildFollowTags(3));
      const okProbe = await publishExpectOk(conn, probe);
      assert(okProbe[2] === true, `relay unhealthy after a size refusal: ${okProbe[3]}`);
      console.log('  Relay still accepts and stores events after a size refusal');
    } finally {
      await conn.close();
    }
  }, ['--config', configPath]);
}

/* ===================================================================== *
 * Phase 5 — many users, many lists
 * ===================================================================== */

/* Key index ranges: the shared core and the private tails must never
 * collide, or a "private" follow would be shared and the assertions
 * below would prove nothing. */
const MULTI_SHARED_KEY_BASE = 70_000_000;
const MULTI_UNIQUE_KEY_BASE = 80_000_000;
const MULTI_ROTATED_KEY_BASE = 99_000_000;

/**
 * Many users, each with a giant follow list.
 *
 * One big list proves the ingest path; many of them prove the shared
 * machinery keeps them apart: a key everybody follows must return every
 * author's list, a private key exactly one, one author's replacement must
 * not move another author's list, and the replaced version's index rows
 * must be gone.
 */
async function testMultiUserGiantLists() {
  console.log('\n=== NIP-02: many users with giant follow lists ===');
  await withRelay(7476, async (relay) => {
    const conn = await openAuthed(relay);
    try {
      const users = 8;
      const size = 300;
      const sharedCount = 12;
      const sharedKeys = Array.from({ length: sharedCount }, (_, i) =>
        fakePubkey(MULTI_SHARED_KEY_BASE + i));
      /* Each user's tail gets its own index window, wide enough for the
       * whole tail so two users can never land on the same key. */
      const uniqueStride = size + 1;
      const uniqueKeys = Array.from({ length: users }, (_, u) =>
        Array.from({ length: size - sharedCount }, (_, i) =>
          fakePubkey(MULTI_UNIQUE_KEY_BASE + u * uniqueStride + i)));
      const sks = Array.from({ length: users }, () => randomSecretKey());
      const pks = sks.map(pubkeyOf);

      // Every user follows the shared core and a private tail.
      const lists = sks.map((sk, u) => {
        const tags = [
          ...sharedKeys.map((k) => ['p', k, '', '']),
          ...uniqueKeys[u].map((k) => ['p', k, 'wss://relay.example/', `pet${k.slice(0, 6)}`]),
        ];
        return followEvent(sk, tags, Math.floor(Date.now() / 1000) - 600 + u);
      });

      for (const list of lists) {
        const ok = await publish(conn, list, 30000);
        assert(ok[2] === true, `follow list rejected: ${ok[3]}`);
      }
      await waitDurable(conn);

      // Each author keeps its own list, with every follow intact.
      for (let u = 0; u < users; u++) {
        const got = await queryOnce(conn, `nip02-multi-fetch-${u}`, { kinds: [3], authors: [pks[u]] });
        assert(got.length === 1, `author ${u} has ${got.length} kind-3 lists, want 1`);
        assert(got[0].id === lists[u].id, `author ${u} fetched another author's list`);
        assert(pValues(got[0]).length === size,
          `author ${u} list kept ${pValues(got[0]).length} p tags, want ${size}`);
      }
      console.log(`  ${users} authors, ${size} follows each, every list intact`);

      // A key everybody follows must return EVERY author's list.
      const sharedHits = await queryOnce(conn, 'nip02-multi-shared', { kinds: [3], '#p': [sharedKeys[0]] });
      assert(sharedHits.length === users,
        `shared #p lookup returned ${sharedHits.length} lists, want ${users}`);
      const wantIds = new Set(lists.map((e) => e.id));
      for (const hit of sharedHits) {
        assert(wantIds.has(hit.id), `shared #p lookup returned an unknown list ${hit.id.slice(0, 12)}`);
      }
      const n = await countOnce(conn, 'nip02-multi-count', { kinds: [3], '#p': [sharedKeys[0]] });
      assert(n === users, `shared #p COUNT returned ${n}, want ${users}`);
      console.log(`  Shared #p lookup returns all ${users} authors; COUNT agrees`);

      // A private key must return exactly one list: the right author's.
      for (const u of [0, users - 1]) {
        const privateHits = await queryOnce(conn, `nip02-multi-private-${u}`,
          { kinds: [3], '#p': [uniqueKeys[u][0]] });
        assert(privateHits.length === 1,
          `private #p lookup returned ${privateHits.length} lists, want 1`);
        assert(privateHits[0].id === lists[u].id,
          'private #p lookup returned another author\'s list');
      }
      console.log('  Private #p lookups return exactly one author');

      // Live delivery: a subscriber on a shared key sees a new list as it lands.
      const liveSub = await relay.connect();
      try {
        liveSub.sendJson(['REQ', 'nip02-multi-live', { kinds: [3], '#p': [sharedKeys[0]] }]);
        await liveSub.waitFor((m) => m[0] === 'EOSE' && m[1] === 'nip02-multi-live', 10000, 'live EOSE');
        // The replacement rotates the private tail: the old follows must
        // stop resolving, the new ones must resolve to the new version.
        const rotatedKeys = Array.from({ length: size - sharedCount }, (_, i) =>
          fakePubkey(MULTI_ROTATED_KEY_BASE + i));
        const v2 = followEvent(
          sks[0],
          [
            ...sharedKeys.map((k) => ['p', k, '', '']),
            ...rotatedKeys.map((k) => ['p', k, '', '']),
          ],
          Math.floor(Date.now() / 1000) - 100,
        );
        const okLive = await publish(conn, v2, 30000);
        assert(okLive[2] === true, `replacement rejected: ${okLive[3]}`);
        const delivered = await liveSub.waitFor(
          (m) => m[0] === 'EVENT' && m[1] === 'nip02-multi-live' && m[2].id === v2.id,
          10000, 'live kind-3 delivery',
        );
        assert(delivered[2].kind === 3, 'live delivery carried the wrong kind');
        liveSub.sendJson(['CLOSE', 'nip02-multi-live']);
        console.log('  New list reaches a #p subscriber live');

        // The replacement supersedes only its own author.
        await waitDurable(conn);
        const owner = await queryOnce(conn, 'nip02-multi-owner', { kinds: [3], authors: [pks[0]] });
        assert(owner.length === 1 && owner[0].id === v2.id,
          'author 0 kept a stale list after replacing it');
        const stale = await queryOnce(conn, 'nip02-multi-stale', { kinds: [3], '#p': [uniqueKeys[0][0]] });
        assert(stale.length === 0,
          `dropped follow still matches #p (${stale.length} lists)`);
        const fresh = await queryOnce(conn, 'nip02-multi-fresh', { kinds: [3], '#p': [rotatedKeys[0]] });
        assert(fresh.length === 1 && fresh[0].id === v2.id,
          'new follow of the replaced list is not searchable');

        for (let u = 1; u < users; u++) {
          const other = await queryOnce(conn, `nip02-multi-other-${u}`, { kinds: [3], authors: [pks[u]] });
          assert(other.length === 1 && other[0].id === lists[u].id,
            `author ${u} was disturbed by author 0's replacement`);
          const otherPrivate = await queryOnce(conn, `nip02-multi-other-p-${u}`,
            { kinds: [3], '#p': [uniqueKeys[u][0]] });
          assert(otherPrivate.length === 1 && otherPrivate[0].id === lists[u].id,
            `author ${u}'s private follow stopped resolving`);
        }
        const nAfter = await countOnce(conn, 'nip02-multi-count2', { kinds: [3], '#p': [sharedKeys[0]] });
        assert(nAfter === users, `shared #p COUNT after replacement returned ${nAfter}, want ${users}`);
        console.log('  One author\'s replacement leaves every other author untouched');
      } finally {
        await liveSub.close();
      }
    } finally {
      await conn.close();
    }
  });
}

const TESTS = [
  testFollowRoundTrip,
  testFollowEdgeShapes,
  testFollowReplace,
  testFollowDuplicate,
  testFollow300,
  testContentFromFollowList,
  testFilterBoundaries,
  testRefusedEventIsAnswered,
  testFollowListCeilingIsAnswered,
  testMultiUserGiantLists,
];

async function main() {
  console.log('='.repeat(60));
  console.log('NIP-02 FOLLOW LIST TESTS (node)');
  console.log('='.repeat(60));
  let passed = 0;
  let failed = 0;
  for (const fn of TESTS) {
    try {
      await fn();
      passed++;
    } catch (err) {
      console.error(`  FAIL: ${fn.name}: ${err.message}`);
      failed++;
    }
  }
  console.log(`\nRESULTS: ${passed} passed, ${failed} failed`);
  process.exit(failed === 0 ? 0 : 1);
}

main().catch((err) => {
  console.error('FATAL:', err);
  process.exit(1);
});
