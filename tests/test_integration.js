/**
 * Relay integration tests against thirdparty/nips/{01,09,40,42,45}.md.
 * Covers event lifecycle, filters, counts, expiry and access policy.
 * Subscription caps, future-time limits, durable mode and WAIT_FOR_SEQ are
 * implementation regressions, not additional requirements of those NIPs.
 * AUTH event validation and PoW live in test_auth.js and test_nip13.js.
 */
import {
  Relay,
  authEvent,
  signEvent,
  testSecretKey,
  randomSecretKey,
  pubkeyOf,
  sleep,
  assert,
  TEST_PUBKEY,
  withRelay,
  withAuthConn,
} from './relay.js';

function testEvent({ kind = 1, tags = [], content = 'hello world', created_at } = {}) {
  return signEvent(testSecretKey(), { kind, tags, content, created_at });
}

async function waitOkFor(conn, eventId, timeout = 5000) {
  return conn.waitFor(
    (m) => m[0] === 'OK' && m[1] === eventId,
    timeout,
    `OK for ${eventId.slice(0, 16)}`,
  );
}

async function publish(conn, event, timeout = 5000) {
  conn.sendJson(['EVENT', event]);
  return waitOkFor(conn, event.id, timeout);
}

/** Collect frames for `subId` until EOSE; returns { events, eose }. */
async function collectUntilEose(conn, subId, timeout = 5000) {
  const events = [];
  const unrelated = [];
  const deadline = Date.now() + timeout;
  try {
    for (;;) {
      const remaining = deadline - Date.now();
      if (remaining <= 0) throw new Error(`Timeout waiting for EOSE ${subId}`);
      const msg = await conn.next(remaining);
      if (msg === null) throw new Error(`Connection closed or timed out waiting for EOSE ${subId}`);
      if (msg[0] === 'EVENT' && msg[1] === subId) events.push(msg);
      else if (msg[0] === 'EOSE' && msg[1] === subId) return { events, eose: msg };
      else if (msg[0] === 'CLOSED' && msg[1] === subId) {
        throw new Error(`Subscription ${subId} closed: ${JSON.stringify(msg)}`);
      } else unrelated.push(msg);
    }
  } finally {
    // Restore only after reading this subscription; immediate requeueing spins
    // on the same frame and prevents new socket messages from being received.
    conn.queue.unshift(...unrelated);
  }
}

/** Validate the NIP-01 CLOSED shape and machine-readable reason. */
function assertClosed(frame, subId, prefix) {
  assert(frame.length === 3 &&
    frame[0] === 'CLOSED' && frame[1] === subId &&
    typeof frame[2] === 'string' &&
    frame[2].startsWith(`${prefix}:`),
  `Expected ["CLOSED", "${subId}", "${prefix}: ..."], got ${JSON.stringify(frame)}`);
}

async function testBasicPublishSubscribe() {
  console.log('\n=== Test: Basic Publish/Subscribe (NIP-01) ===');
  await withAuthConn(7457, async ({ conn }) => {
    const subId = 'test-sub-1';
    conn.sendJson(['REQ', subId, { kinds: [1] }]);
    await conn.waitFor(
      (m) => m[0] === 'EOSE' && m[1] === subId, 5000, 'EOSE',
    );
    console.log('  Subscription established');

    const event = testEvent({ kind: 1, content: 'hello world' });
    const ok = await publish(conn, event);
    assert(ok[2] === true, `Event rejected: ${ok[3]}`);
    console.log(`  Event published: ${ok[1]}`);

    const evt = await conn.waitFor(
      (m) => m[0] === 'EVENT' && m[1] === subId, 5000, 'EVENT',
    );
    assert(evt[2].id === ok[1], 'Delivered event ID mismatch');
    console.log(`  Event delivered live: ${evt[2].id}`);

    // Close the subscription. This relay (correctly per Nostr) sends no
    // acknowledgement for CLOSE, so verify the close behaviorally: a new
    // event must NOT be delivered to the closed subscription.
    conn.sendJson(['CLOSE', subId]);
    const probe = testEvent({ kind: 1, content: 'after close' });
    const probeOk = await publish(conn, probe);
    assert(probeOk[2] === true);
    {
      const deadline = Date.now() + 800;
      for (;;) {
        const remaining = deadline - Date.now();
        if (remaining <= 0) break;
        const frame = await conn.next(remaining);
        if (frame === null) break;
        assert(
          !(frame[0] === 'EVENT' && frame[1] === subId),
          'Closed subscription still received events',
        );
      }
    }
    console.log('  Subscription closed (no further delivery)');

    const subId2 = 'test-sub-2';
    conn.sendJson(['REQ', subId2, { kinds: [1] }]);
    const requery = await collectUntilEose(conn, subId2);
    assert(
      requery.events.some((e) => e[2].id === ok[1]),
      'Stored event not found',
    );
    console.log(`  Stored event queried: ${ok[1]} (EOSE received)`);

    console.log('  PASS: Basic publish/subscribe');
  });
}

async function testMultipleFilters() {
  console.log('\n=== Test: Multiple Filters (NIP-01) ===');
  await withAuthConn(7458, async ({ conn }) => {
    for (const kind of [1, 3]) {
      const ok = await publish(conn, testEvent({ kind }));
      assert(ok[2] === true, `Publish kind ${kind} rejected: ${ok[3]}`);
    }

    // NIP-01: filters are separate REQ arguments and are OR'd together.
    conn.sendJson(['REQ', 'multi-filter', { kinds: [1] }, { kinds: [3] }]);
    const { events } = await collectUntilEose(conn, 'multi-filter');
    const received = new Set(events.map((evt) => evt[2].kind));
    assert(
      received.has(1) && received.has(3) && events.length === 2,
      `Expected kinds 1 and 3, got ${[...received]}`,
    );
    console.log('  PASS: Multiple filters');
  });
}

// NIP-01 permits relay limits; the numeric threshold is our configured policy.
async function testSubscriptionLimits() {
  console.log('\n=== Test: Configured subscription limit ===');
  const maxSubs = 3;
  await withRelay(7460, async (relay) => {
    const { conn, ok } = await relay.connectAndAuth(testSecretKey());
    assert(ok?.[2] === true, 'Authentication must succeed before testing limits');
    for (let i = 0; i < maxSubs; i++) {
      conn.sendJson(['REQ', `sub-${i}`, { kinds: [1] }]);
      await collectUntilEose(conn, `sub-${i}`);
    }

    conn.sendJson(['REQ', 'over-limit', { kinds: [1] }]);
    const closed = await conn.waitFor(
      (m) => m[0] === 'CLOSED' && m[1] === 'over-limit', 5000, 'CLOSED',
    );
    assertClosed(closed, 'over-limit', 'error');

    // Closing a subscription frees a slot on the same connection.
    conn.sendJson(['CLOSE', 'sub-0']);
    conn.sendJson(['REQ', 'replacement', { kinds: [1] }]);
    await collectUntilEose(conn, 'replacement');
    console.log('  PASS: configured cap and slot reuse');
  }, [], {}, { nip42: { enabled: true }, limits: { max_subscriptions_per_connection: maxSubs } });
}

async function testCountQuery() {
  console.log('\n=== Test: COUNT Queries (NIP-45) ===');
  await withAuthConn(7461, async ({ conn }) => {
    for (let i = 0; i < 3; i++) {
      const ok = await publish(conn, testEvent({ kind: 1, content: `test ${i}` }));
      assert(ok[2] === true, `Publish rejected: ${ok[3]}`);
    }

    // NIP-45 aggregates the union of NIP-01 filters, without counting an
    // event twice when it matches both filters.
    conn.sendJson(['COUNT', 'count-sub', { kinds: [1] }, { kinds: [1], authors: [TEST_PUBKEY] }]);
    const count = await conn.waitFor(
      (m) => m[0] === 'COUNT' && m[1] === 'count-sub', 5000, 'COUNT',
    );
    assert(count.length === 3 && count[2].count === 3,
      `Expected exact union count 3, got ${JSON.stringify(count)}`);
    console.log(`  PASS: COUNT returned ${count[2].count} events`);
  });
}

async function testNip09Deletion() {
  console.log('\n=== Test: Event Deletion (NIP-09) ===');
  await withAuthConn(7462, async ({ conn }) => {
    const ok = await publish(conn, testEvent({ kind: 1, content: 'to be deleted' }));
    assert(ok[2] === true);
    const eventId = ok[1];
    console.log(`  Published event: ${eventId}`);

    conn.sendJson(['REQ', 'check-1', { ids: [eventId] }]);
    await conn.waitFor(
      (m) => m[0] === 'EVENT' && m[1] === 'check-1', 5000, 'EVENT',
    );
    await conn.waitFor(
      (m) => m[0] === 'EOSE' && m[1] === 'check-1', 5000, 'EOSE',
    );
    console.log('  Event found in storage');

    const delEvent = testEvent({
      kind: 5,
      tags: [['e', eventId], ['k', '1']],
      content: '',
      created_at: Math.floor(Date.now() / 1000) + 1,
    });
    const delOk = await publish(conn, delEvent);
    assert(delOk[2] === true, `Deletion request rejected: ${JSON.stringify(delOk)}`);

    // NIP-09: stop serving the target but retain the deletion request.
    conn.sendJson(['REQ', 'after-delete', { ids: [eventId], kinds: [1] }]);
    const deleted = await collectUntilEose(conn, 'after-delete');
    assert(deleted.events.length === 0, 'Deleted event is still queryable');
    conn.sendJson(['REQ', 'deletion-request', { ids: [delEvent.id], kinds: [5] }]);
    const retained = await collectUntilEose(conn, 'deletion-request');
    assert(retained.events.length === 1 && retained.events[0][2].id === delEvent.id,
      'Deletion request must remain queryable');

    console.log('  PASS: target removed and deletion request retained');
  });
}

async function testNip40Expiry() {
  console.log('\n=== Test: Event Expiry (NIP-40) ===');
  await withAuthConn(7463, async ({ conn }) => {
    const now = Math.floor(Date.now() / 1000);
    // Unexpired event (expiration in the future): accepted and queryable.
    const fresh = testEvent({
      kind: 1,
      content: 'fresh',
      tags: [['expiration', String(now + 3600)]],
      created_at: now,
    });
    const freshOk = await publish(conn, fresh);
    assert(freshOk[2] === true, `Fresh publish rejected: ${freshOk[3]}`);
    console.log(`  Published unexpired event: ${freshOk[1]}`);

    // NIP-40 Relay Behavior: SHOULD drop already-expired publications.
    const stale = testEvent({
      kind: 1,
      content: 'expired',
      created_at: now - 1000,
      tags: [['expiration', String(now - 100)]],
    });
    const staleOk = await publish(conn, stale);
    assert(staleOk[2] === false, 'Relay expiration policy should drop expired publications');
    assert(/expir/.test(String(staleOk[3]).toLowerCase()), `Wrong reason: ${staleOk[3]}`);
    console.log(`  Expired publish dropped: ${staleOk[3]}`);

    // This checks admission and query visibility, not expiration maintenance
    // or events that expire after storage.
    conn.sendJson(['REQ', 'expired-query', { kinds: [1] }]);
    const { events } = await collectUntilEose(conn, 'expired-query');
    assert(events.some((e) => e[2].id === freshOk[1]), 'Fresh event missing from query');
    assert(!events.some((e) => e[2].id === staleOk[1]), 'Expired event must not be returned');
    console.log('  PASS: Expired events dropped on publish and omitted from queries');
  });
}

async function testStoredVsLiveDelivery() {
  console.log('\n=== Test: Stored vs Live Delivery Equivalence (NIP-01) ===');
  await withAuthConn(7464, async ({ conn }) => {
    conn.sendJson(['REQ', 'live-sub', { kinds: [1], '#p': [TEST_PUBKEY] }]);
    await conn.waitFor(
      (m) => m[0] === 'EOSE' && m[1] === 'live-sub', 5000, 'EOSE',
    );

    const ok1 = await publish(
      conn,
      testEvent({ kind: 1, tags: [['p', TEST_PUBKEY]] }),
    );
    assert(ok1[2] === true, `Matching event rejected: ${JSON.stringify(ok1)}`);
    const live = await conn.waitFor(
      (m) => m[0] === 'EVENT' && m[1] === 'live-sub', 5000, 'EVENT',
    );
    assert(live[2].id === ok1[1]);
    console.log(`  Live delivery: ${ok1[1]}`);

    const ok2 = await publish(
      conn,
      testEvent({ kind: 1, tags: [['p', 'b'.repeat(64)]] }),
    );
    assert(ok2[2] === true);
    await sleep(300);
    // Drain anything that arrived; none of it may be for live-sub.
    let leaked = false;
    let frame;
    while ((frame = conn.queue.shift()) !== undefined) {
      if (frame[0] === 'EVENT' && frame[1] === 'live-sub') leaked = true;
    }
    assert(!leaked, 'Non-matching event was delivered');
    console.log('  Non-matching event correctly not delivered');

    conn.sendJson(['REQ', 'stored-sub', { kinds: [1], '#p': [TEST_PUBKEY] }]);
    const { events } = await collectUntilEose(conn, 'stored-sub');
    assert(events.length === 1 && events[0][2].id === ok1[1],
      `Stored tag filter must return only the matching event: ${JSON.stringify(events)}`);
    assert(JSON.stringify(events[0][2]) === JSON.stringify(live[2]),
      'Stored and live event payloads differ');

    console.log('  PASS: Stored and live tag filtering return the same event');
  });
}

async function testInvalidEventRejection() {
  console.log('\n=== Test: Signature validation and configured future-time policy ===');
  await withAuthConn(7465, async ({ conn }) => {
    const bad = testEvent({ kind: 1, content: 'bad sig' });
    bad.sig = '0'.repeat(128);
    const ok = await publish(conn, bad);
    assert(ok[2] === false, 'Should reject invalid signature');
    assert(/invalid|signature/.test(String(ok[3]).toLowerCase()));
    console.log(`  Rejected invalid signature: ${ok[3]}`);

    // NIP-01 allows relay admission policy; this offset is a relay limit,
    // not a universally invalid Nostr event.
    const future = testEvent({
      kind: 1,
      content: 'future',
      created_at: Math.floor(Date.now() / 1000) + 2000,
    });
    const ok2 = await publish(conn, future);
    assert(ok2[2] === false, 'Should reject future timestamp');
    assert(/out of range|future|invalid/.test(String(ok2[3]).toLowerCase()));
    console.log(`  Rejected future timestamp: ${ok2[3]}`);

    console.log('  PASS: Invalid events properly rejected');
  });
}

async function testMalformedMessages() {
  // NIP-01 deliberately leaves NOTICE behavior unspecified. These are
  // regressions for our diagnostics and connection recovery.
  console.log('\n=== Test: Malformed-message diagnostics (relay policy) ===');
  await withAuthConn(7466, async ({ conn }) => {
    conn.ws.send('not json');
    const notice = await conn.waitFor('NOTICE', 5000, 'NOTICE');
    assert(/error|invalid/.test(String(notice[1]).toLowerCase()));
    console.log(`  Handled invalid JSON: ${notice[1]}`);

    conn.sendJson(['INVALID_CMD']);
    const notice2 = await conn.waitFor('NOTICE', 5000, 'NOTICE');
    assert(String(notice2[1]).toLowerCase().includes('invalid'));
    console.log(`  Handled invalid command: ${notice2[1]}`);

    conn.sendJson(['REQ']);
    const notice3 = await conn.waitFor('NOTICE', 5000, 'NOTICE');
    assert(typeof notice3[1] === 'string' && notice3[1].length > 0,
      `Malformed REQ should return a diagnostic: ${JSON.stringify(notice3)}`);
    console.log(`  Handled malformed REQ: ${notice3[1]}`);

    conn.sendJson(['REQ', 'after-malformed', { kinds: [1] }]);
    await collectUntilEose(conn, 'after-malformed');

    console.log('  PASS: Malformed messages handled gracefully');
  });
}

async function testConcurrentConnections() {
  console.log('\n=== Test: Concurrent Connections (NIP-01) ===');
  await withRelay(7467, async (relay) => {
    const { conn: c1 } = await relay.connectAndAuth(testSecretKey());
    const { conn: c2 } = await relay.connectAndAuth(testSecretKey());

    // NIP-01 subscription IDs are scoped to each WebSocket connection.
    c1.sendJson(['REQ', 'shared-sub', { kinds: [1] }]);
    await collectUntilEose(c1, 'shared-sub');
    c2.sendJson(['REQ', 'shared-sub', { kinds: [1] }]);
    await collectUntilEose(c2, 'shared-sub');
    console.log('  Both connections subscribed');

    const ok = await publish(c1, testEvent({ kind: 1, content: 'concurrent test' }));
    assert(ok[2] === true, `Concurrent publish rejected: ${JSON.stringify(ok)}`);
    const evt1 = await c1.waitFor(
      (m) => m[0] === 'EVENT' && m[1] === 'shared-sub', 5000, 'EVENT',
    );
    const evt2 = await c2.waitFor(
      (m) => m[0] === 'EVENT' && m[1] === 'shared-sub', 5000, 'EVENT',
    );
    assert(evt1[2].id === ok[1] && evt2[2].id === ok[1]);
    console.log(`  Both received: ${ok[1]}`);

    await c1.close();
    await c2.close();
    console.log('  PASS: Concurrent connections');
  });
}

async function testDuplicateEvent() {
  console.log('\n=== Test: Duplicate Event Handling (NIP-01) ===');
  await withAuthConn(7468, async ({ conn }) => {
    const event = testEvent({ kind: 1, content: 'duplicate test' });
    const ok1 = await publish(conn, event);
    assert(ok1[2] === true);
    console.log(`  First publish: ${ok1[1]}`);

    const ok2 = await publish(conn, event);
    assert(ok2[2] === true);
    assert(String(ok2[3]).toLowerCase().includes('duplicate'));
    console.log(`  Duplicate handled: ${ok2[3]}`);

    console.log('  PASS: Duplicate events handled correctly');
  });
}

async function testDurableModeReadback() {
  console.log('\n=== Test: Readback with durable writes enabled (relay option) ===');
  await withAuthConn(7474, async ({ conn }) => {
    const event = testEvent({ kind: 1, content: 'durable write' });
    const t0 = Date.now();
    conn.sendJson(['EVENT', event]);
    // Durable OK waits for the flush containing this event (flush_ms=50,
    // so ~50ms plus scheduling margin; 15s timeout stays robust on a
    // loaded shared box without asserting anything about timing).
    const ok = await waitOkFor(conn, event.id, 15000);
    const okMs = Date.now() - t0;
    assert(ok[2] === true, `Event rejected: ${ok[3]}`);
    console.log(`  Durable OK in ${okMs}ms: ${ok[1]}`);

    // Readback verifies query visibility with this option enabled. The cache
    // can answer this query, so this is not proof of disk durability.
    const subId = 'durable-verify';
    conn.sendJson(['REQ', subId, { ids: [event.id] }]);
    const { events } = await collectUntilEose(conn, subId);
    assert(events.length === 1 && events[0][2].id === event.id,
      'Acknowledged event is not queryable in durable mode');
    console.log('  PASS: acknowledged event is queryable in durable mode');
  }, testSecretKey(), ['--durable-writes']);
}

async function testWaitForSeq() {
  console.log('\n=== Test: WAIT_FOR_SEQ responses (relay extension) ===');
  // Burst more than one flush batch and check reported sequence numbers.
  // Scheduling may flush before WAIT_FOR_SEQ; this cannot prove that the
  // waiter path ran, nor independently verify on-disk persistence.
  await withAuthConn(7475, async ({ conn }) => {
    const total = 600;
    const base = Math.floor(Date.now() / 1000) - total - 10;
    const sk = testSecretKey();
    const ids = [];
    for (let i = 0; i < total; i++) {
      const ev = signEvent(sk, { kind: 1, content: `barrier ${i}`, created_at: base + i });
      ids.push(ev.id);
      conn.sendJson(['EVENT', ev]);
    }
    const pending = new Set(ids);
    const deadline = Date.now() + 60000;
    while (pending.size > 0) {
      const remaining = deadline - Date.now();
      if (remaining <= 0) throw new Error(`Timeout waiting for ${pending.size} OKs`);
      const msg = await conn.next(remaining);
      if (msg === null) throw new Error('Connection closed waiting for OKs');
      if (msg[0] === 'OK' && pending.has(msg[1])) {
        if (msg[2] !== true) throw new Error(`Event rejected: ${msg[3]}`);
        pending.delete(msg[1]);
      }
    }
    console.log(`  ${total} events acked (async, unpersisted or not)`);

    // Bare barrier syncs to the tip: exactly 600 on a fresh relay DB.
    conn.sendJson(['WAIT_FOR_SEQ']);
    const synced = await conn.waitFor(
      (m) => m[0] === 'SEQ_SYNCED', 30000, 'SEQ_SYNCED',
    );
    assert(synced[1] === total, `barrier synced to ${synced[1]}, expected ${total}`);
    console.log(`  Barrier reached seq ${synced[1]}`);

    // Explicit already-persisted seq replies (immediate path).
    conn.sendJson(['WAIT_FOR_SEQ', 1]);
    const synced1 = await conn.waitFor(
      (m) => m[0] === 'SEQ_SYNCED' && m[1] === 1, 30000, 'SEQ_SYNCED 1',
    );
    assert(synced1[1] === 1);
    console.log('  Explicit previously synced seq acknowledged');

    // Beyond-tip seq fails fast instead of hanging.
    conn.sendJson(['WAIT_FOR_SEQ', 999999999]);
    const err = await conn.waitFor(
      (m) => m[0] === 'NOTICE', 30000, 'NOTICE for unknown seq',
    );
    assert(/unknown seq/.test(err[1]), `unexpected reply: ${JSON.stringify(err)}`);
    console.log('  Beyond-tip seq rejected without hanging');
    console.log('  PASS: wait_for_seq barrier');
  }, testSecretKey(), ['--no-durable-writes']);
}

async function testNip42Kind4DmGating() {
  // NIP-42 Motivation permits participant-only DM access; the choice of
  // restricted filters and mandatory authentication is this relay's policy.
  console.log('\n=== Test: Participant-only DM policy using NIP-42 ===');
  await withRelay(7471, async (relay) => {
    const victimSk = randomSecretKey();
    const victimPubkey = pubkeyOf(victimSk);
    const recipientSk = randomSecretKey();
    const recipientPubkey = pubkeyOf(recipientSk);
    const attackerSk = randomSecretKey();

    const { conn: publisher } = await relay.connectAndAuth(testSecretKey());
    const victimDm = signEvent(victimSk, {
      kind: 4,
      content: 'secret dm',
      tags: [['p', recipientPubkey]],
    });
    const pubOk = await publish(publisher, victimDm);
    assert(pubOk[2] === true, `DM publish failed: ${JSON.stringify(pubOk)}`);
    const victimDmId = pubOk[1];
    console.log(`  Published victim DM: ${victimDmId}`);

    // Fresh unauthenticated connection: kind-less victim filter rejected.
    const anon = await relay.connect();
    try {
      const ch = await anon.waitFor('AUTH', 5000, 'AUTH challenge');
      assert(ch[0] === 'AUTH');
      anon.sendJson(['REQ', 'anon-kindless', { authors: [victimPubkey] }]);
      // Relay policy resends the outstanding challenge before CLOSED.
      const closed = await anon.waitFor(
        (m) => m[0] === 'CLOSED' && m[1] === 'anon-kindless', 5000, 'CLOSED',
      );
      assertClosed(closed, 'anon-kindless', 'auth-required');
      const refreshedChallenge = await anon.waitFor('AUTH', 5000, 'AUTH challenge');
      assert(
        refreshedChallenge[1] === ch[1],
        `Protected query must preserve the outstanding challenge, got ${JSON.stringify(refreshedChallenge)}`,
      );
      anon.sendJson(['AUTH', authEvent(testSecretKey(), relay.wsUrl, ch[1])]);
      const authOk = await anon.waitFor('OK', 5000, 'AUTH OK');
      assert(authOk[2] === true, `Initial challenge must remain valid, got ${JSON.stringify(authOk)}`);
      console.log('  Kind-less query rejected; original challenge remains valid');
    } finally {
      await anon.close();
    }

    // An unrelated key is neither sender nor recipient of the target DM.
    const { conn: attacker, ok: attackerAuth } = await relay.connectAndAuth(attackerSk);
    assert(attackerAuth?.[2] === true, 'Attacker must authenticate before testing authorization');

    // Paired-filter bypass attempt -> restricted, no EVENT leak.
    attacker.sendJson([
      'REQ',
      'paired-bypass',
      { kinds: [1] }, { kinds: [4], authors: [victimPubkey] },
    ]);
    let gotEvent = false;
    let gotClosed = null;
    {
      const deadline = Date.now() + 5000;
      for (;;) {
        const remaining = deadline - Date.now();
        if (remaining <= 0) break;
        const frame = await attacker.next(remaining);
        if (frame === null) break;
        if (frame[0] === 'EVENT' && frame[1] === 'paired-bypass') {
          if (frame[2].id === victimDmId) gotEvent = true;
        } else if (frame[0] === 'CLOSED' && frame[1] === 'paired-bypass') {
          gotClosed = frame;
          break;
        } else if (frame[0] === 'EOSE' && frame[1] === 'paired-bypass') {
          break;
        }
      }
    }
    assert(!gotEvent, 'Victim DM leaked via paired filters');
    assert(gotClosed !== null, 'Paired bypass must receive CLOSED');
    assertClosed(gotClosed, 'paired-bypass', 'restricted');
    console.log('  Paired-filter bypass rejected (restricted, no leak)');

    // COUNT over victim DMs discloses nothing.
    attacker.sendJson(['COUNT', 'count-victim', { kinds: [4], authors: [victimPubkey] }]);
    const verdict = await attacker.waitFor(
      (m) =>
        (m[0] === 'COUNT' && m[1] === 'count-victim') ||
        (m[0] === 'CLOSED' && m[1] === 'count-victim'),
      5000,
      'COUNT verdict',
    );
    if (verdict[0] === 'COUNT') {
      assert(verdict[2].count === 0, `COUNT leaked victim DMs: ${JSON.stringify(verdict)}`);
      console.log('  COUNT disclosed 0 victim DMs');
    } else {
      assertClosed(verdict, 'count-victim', 'restricted');
      console.log('  COUNT rejected (restricted, no leak)');
    }

    // Positive control: the intended recipient actually receives the DM.
    const { conn: recipient, ok: recipientAuth } = await relay.connectAndAuth(recipientSk);
    assert(recipientAuth?.[2] === true, 'Recipient authentication must succeed');
    recipient.sendJson(['REQ', 'own-dm', { kinds: [4], '#p': [recipientPubkey] }]);
    const visible = await collectUntilEose(recipient, 'own-dm');
    assert(visible.events.length === 1 && visible.events[0][2].id === victimDmId,
      'Recipient must receive the published DM');
    console.log('  Recipient DM query returns the message');

    await recipient.close();
    await attacker.close();
    await publisher.close();
    console.log('  PASS: NIP-42 kind-4 DM gating');
  });
}

async function testNip42OptionalMode() {
  console.log('\n=== Test: NIP-42 Optional Mode ===');
  await withRelay(7472, async (relay) => {
    const metadataResponse = await fetch(`http://127.0.0.1:${relay.port}/`, {
      headers: { Accept: 'application/nostr+json' },
      signal: AbortSignal.timeout(5000),
    });
    const metadata = await metadataResponse.json();
    assert(metadata.limitation.auth_required === false &&
      metadata.limitation.restricted_writes === false,
      `NIP-11 auth metadata should reflect disabled general auth: ${JSON.stringify(metadata)}`);

    const conn = await relay.connect();
    try {
      const greeting = await conn.next(250);
      assert(greeting === null, `Disabled NIP-42 must not challenge on connect, got ${JSON.stringify(greeting)}`);

      const event = testEvent({ content: 'unauthenticated publish with NIP-42 disabled' });
      const ok = await publish(conn, event);
      assert(ok[2] === true, `Ordinary unauthenticated publish should pass: ${JSON.stringify(ok)}`);

      conn.sendJson(['REQ', 'unrestricted-without-auth', { kinds: [1], limit: 1 }]);
      await conn.waitFor((msg) => msg[0] === 'EOSE' && msg[1] === 'unrestricted-without-auth',
        5000, 'EOSE for unrestricted query');

      conn.sendJson(['REQ', 'dm-still-protected', { kinds: [4] }]);
      const closed = await conn.waitFor(
        (msg) => msg[0] === 'CLOSED' && msg[1] === 'dm-still-protected',
        5000,
        'CLOSED for unauthenticated DM query',
      );
      assertClosed(closed, 'dm-still-protected', 'auth-required');
      const challenge = await conn.waitFor('AUTH', 5000, 'AUTH challenge for protected query');
      assert(challenge[1], 'Protected DM query should receive an AUTH challenge');
    } finally {
      await conn.close();
    }
  }, [], {}, { nip42: { enabled: false } });
  console.log('  PASS: NIP-42 optional mode');
}

const TESTS = [
  testBasicPublishSubscribe,
  testMultipleFilters,
  testSubscriptionLimits,
  testCountQuery,
  testNip09Deletion,
  testNip40Expiry,
  testStoredVsLiveDelivery,
  testInvalidEventRejection,
  testMalformedMessages,
  testConcurrentConnections,
  testDuplicateEvent,
  testDurableModeReadback,
  testWaitForSeq,
  testNip42Kind4DmGating,
  testNip42OptionalMode,
];

async function main() {
  console.log('='.repeat(60));
  console.log('NOSTROGOTHO INTEGRATION TESTS (node)');
  console.log('='.repeat(60));
  try {
    Relay.checkBinary();
  } catch (err) {
    console.error(err.message);
    process.exit(1);
  }
  let passed = 0;
  let failed = 0;
  const only = process.argv[2];
  if (only && !TESTS.some((testFn) => testFn.name.toLowerCase().includes(only.toLowerCase()))) {
    console.error(`No integration tests match ${JSON.stringify(only)}`);
    process.exit(1);
  }
  for (const testFn of TESTS) {
    if (only && !testFn.name.toLowerCase().includes(only.toLowerCase())) continue;
    try {
      await testFn();
      passed++;
    } catch (err) {
      console.error(`  FAIL: ${testFn.name}: ${err.message}`);
      failed++;
    }
  }
  console.log(`\n${'='.repeat(60)}`);
  console.log(`RESULTS: ${passed} passed, ${failed} failed`);
  console.log('='.repeat(60));
  process.exit(failed === 0 ? 0 : 1);
}

main();
