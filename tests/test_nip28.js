/**
 * NIP-28 channel-event round trips and relay validation policy.
 * References: thirdparty/nips/28.md (kinds 40-44), 01.md (EVENT/REQ/EOSE),
 * 11.md (supported_nips), 42.md (AUTH and auth-required responses).
 * NIP-28 moderation is client-side. Required authentication and rejection
 * of a missing channel reference are this relay's configured policies.
 */

import { assert, testSecretKey, signEvent, withAuthConn, withRelay } from './relay.js';

const PORT = 7493;

/**
 * Read frames for one subscription in arrival order and stop at that
 * subscription's EOSE, returning the EVENT payloads seen before it. A
 * subscription closed before EOSE, a timeout, or a closed connection throws.
 */
async function collectEventsUntilEose(conn, subId, timeout = 5000) {
  const events = [];
  const deadline = Date.now() + timeout;
  for (;;) {
    const remaining = deadline - Date.now();
    if (remaining <= 0) {
      throw new Error(`Timeout waiting for EOSE of subscription "${subId}"`);
    }
    const msg = await conn.next(remaining);
    if (msg === null) {
      throw new Error(`Connection closed waiting for EOSE of subscription "${subId}"`);
    }
    if (msg[0] === 'EVENT' && msg[1] === subId) {
      events.push(msg[2]);
    } else if (msg[0] === 'EOSE' && msg[1] === subId) {
      return { events, eose: msg };
    } else if (msg[0] === 'CLOSED' && msg[1] === subId) {
      throw new Error(
        `Subscription "${subId}" closed before EOSE: ${JSON.stringify(msg[2])}`,
      );
    }
  }
}

/** Test: the relay information document lists supported_nips containing 28. */
async function testNip11Lists28() {
  console.log('\n=== Test: NIP-11 information document lists 28 ===');
  await withRelay(PORT, async (relay) => {
    const res = await fetch(`http://127.0.0.1:${PORT}/`, {
      headers: { Accept: 'application/nostr+json' },
      signal: AbortSignal.timeout(5000),
    });
    assert(res.status === 200, `HTTP status must be 200, got ${res.status}`);
    assert(
      res.headers.get('content-type') === 'application/nostr+json',
      `Content-Type must be application/nostr+json, got ${res.headers.get('content-type')}`,
    );
    const doc = await res.json();
    assert(
      Array.isArray(doc.supported_nips) && doc.supported_nips.includes(28),
      `supported_nips must contain 28, got ${JSON.stringify(doc.supported_nips)}`,
    );
    console.log(`  information document supported_nips: ${JSON.stringify(doc.supported_nips)}`);
  });
  console.log('PASS: test_nip28_js_nip11_lists_28');
}

/**
 * Test: an unauthenticated connection may not publish. The relay challenges
 * every new connection with NIP-42 AUTH, and the configured write gate answers
 * a kind-42 EVENT on that connection with OK(false) carrying an
 * "auth-required:" message. Regression guard: adding the NIP-28 kind handler
 * for channels must not weaken this gate. The gate also proves the rejected
 * event was never stored: the follow-up REQ for the same id and kind answers
 * EOSE only, with no EVENT frame for the rejected event.
 *
 * The wanted event itself is in NIP-28 shape for a channel message (root e
 * tag pointing at a channel id), so what is being exercised is exactly the
 * connection's authentication state, not the event's tag shape.
 */
async function testUnauthenticatedWriteRejected() {
  console.log('\n=== Test: unauthenticated kind-42 write is rejected (NIP-42 gate) ===');
  await withRelay(PORT, async (relay) => {
    const sk = testSecretKey();
    const ev = signEvent(sk, {
      kind: 42,
      content: 'hello from the unauthenticated write regression guard',
      tags: [['e', 'ab'.repeat(32), 'wss://relay.example', 'root']],
    });

    const conn = await relay.connect();
    try {
      const first = await conn.next(5000);
      assert(
        first && first[0] === 'AUTH',
        `first inbound frame must be the NIP-42 challenge, got ${JSON.stringify(first)}`,
      );
      console.log('  NIP-42 challenge received — deliberately never answered');

      conn.sendJson(['EVENT', ev]);
      const ok = await conn.waitFor('OK', 5000, 'OK frame for the rejected EVENT');
      assert(
        ok[0] === 'OK' && ok[1] === ev.id && ok[2] === false,
        `unauthenticated kind-42 publish must be rejected as ["OK", id, false, msg], got ${JSON.stringify(ok)}`,
      );
      assert(
        ok[3].startsWith('auth-required:'),
        `reject message must start with "auth-required:", got ${JSON.stringify(ok[3])}`,
      );
      console.log(`  unauthenticated EVENT rejected: ${JSON.stringify(ok)}`);

      conn.sendJson(['REQ', 'sub', { ids: [ev.id], kinds: [42] }]);
      const { events } = await collectEventsUntilEose(conn, 'sub');
      assert(events.length === 0, 'rejected event was returned before EOSE');
      console.log('  REQ by id and kind answered EOSE only — event was never stored');
    } finally {
      await conn.close();
    }
  });
  console.log('PASS: test_nip28_js_unauthenticated_write_rejected');
}

/**
 * Test: an authenticated publisher creates a public chat channel (kind 40)
 * whose content is a channel-metadata JSON object. The relay answers
 * OK(true), and a second connection that subscribed to kinds [40] before the
 * publish receives the event live. The content string is compared exactly,
 * so any rewriting of the inner JSON (or of its whitespace) fails the test.
 */
async function testCreateChannelRoundtrip() {
  console.log('\n=== Test: kind-40 channel create round-trips to a kind-40 subscriber ===');
  const content =
    '{"name": "Demo Channel", "about": "A test channel.", ' +
    '"picture": "https://placekitten.com/200/200", "relays": ["wss://relay.example"]}';
  const sk = testSecretKey();

  await withAuthConn(PORT, async ({ relay, conn }) => {
    const subscriber = await relay.connect();
    try {
      subscriber.sendJson(['REQ', 'channel-sub', { kinds: [40] }]);
      await subscriber.waitFor(
        (m) => m[0] === 'EOSE' && m[1] === 'channel-sub',
        5000,
        'EOSE for the kind-40 subscription',
      );
      console.log('  kind-40 subscription established (EOSE received)');

      const ev = signEvent(sk, { kind: 40, content, tags: [] });
      conn.sendJson(['EVENT', ev]);

      const ok = await conn.waitFor(
        (m) => m[0] === 'OK' && m[1] === ev.id,
        5000,
        'OK frame for the kind-40 EVENT',
      );
      assert(
        ok[2] === true,
        `kind-40 publish must be accepted, got ${JSON.stringify(ok)}`,
      );
      console.log(`  publisher accepted: ${JSON.stringify(ok)}`);

      const live = await subscriber.waitFor(
        (m) => m[0] === 'EVENT' && m[1] === 'channel-sub' && m[2] && m[2].id === ev.id,
        5000,
        'live EVENT for the kind-40 subscription',
      );
      assert(
        live[2].kind === 40,
        `live event must be the kind-40 create, got kind ${live[2].kind}`,
      );
      assert(
        live[2].pubkey === ev.pubkey,
        `live event must carry the publisher's pubkey, got ${live[2].pubkey}`,
      );
      assert(
        live[2].content === content,
        `content must round-trip byte-identical, got ${JSON.stringify(live[2].content)}`,
      );
      console.log(`  subscriber received event ${live[2].id} live with content unchanged`);
    } finally {
      await subscriber.close();
    }
  });
  console.log('PASS: test_nip28_js_create_channel_roundtrip');
}

/**
 * Test: an authenticated channel message (kind 42) whose tags are empty points
 * at no channel, so the NIP-28 kind handler rejects it on publish. The relay
 * answers OK(false) with a message beginning "error: NIP-28". The rejected
 * event is never stored: the follow-up REQ for the same id and kind answers
 * EOSE only, with no EVENT frame for it.
 */
async function testRelayPolicyRequiresChannelReference() {
  console.log('\n=== Relay policy: kind-42 message without an e tag is rejected ===');
  await withAuthConn(PORT, async ({ conn }) => {
    const ev = signEvent(testSecretKey(), {
      kind: 42,
      content: 'a channel message that points at no channel',
      tags: [],
    });

    conn.sendJson(['EVENT', ev]);
    const ok = await conn.waitFor('OK', 5000, 'OK frame for the tagless kind-42 EVENT');
    assert(
      ok[0] === 'OK' && ok[1] === ev.id && ok[2] === false,
      `tagless kind-42 publish must be rejected as ["OK", id, false, msg], got ${JSON.stringify(ok)}`,
    );
    assert(
      ok[3].startsWith('error: NIP-28'),
      `reject message must start with "error: NIP-28", got ${JSON.stringify(ok[3])}`,
    );
    console.log(`  tagless kind-42 EVENT rejected: ${JSON.stringify(ok)}`);

    conn.sendJson(['REQ', 'sub', { ids: [ev.id], kinds: [42] }]);
    const { events } = await collectEventsUntilEose(conn, 'sub');
    assert(events.length === 0, 'rejected event was returned before EOSE');
    console.log('  REQ by id and kind answered EOSE only — event was never stored');
  });
  console.log('PASS: test_nip28_js_policy_requires_channel_reference');
}

/**
 * Test: an authenticated publisher sends a channel message (kind 42) whose
 * marked root e tag points at the channel id. A second connection subscribed
 * to kinds [42] before the publish receives the event live on its own
 * subscription id. The delivered event must carry the published id, kind 42,
 * and the exact tag list that was signed.
 */
async function testMessageBroadcastToKind42Subscriber() {
  console.log('\n=== Test: kind-42 message is broadcast to a kinds-[42] subscriber ===');
  const channelId = 'cd'.repeat(32);
  const tags = [['e', channelId, 'wss://relay.example', 'root']];
  const sk = testSecretKey();

  await withAuthConn(PORT, async ({ relay, conn }) => {
    const subscriber = await relay.connect();
    try {
      subscriber.sendJson(['REQ', 'chat-sub', { kinds: [42] }]);
      await subscriber.waitFor(
        (m) => m[0] === 'EOSE' && m[1] === 'chat-sub',
        5000,
        'EOSE for the kinds-[42] subscription',
      );
      console.log('  kinds-[42] subscription established (EOSE received)');

      const ev = signEvent(sk, {
        kind: 42,
        content: 'hello from the channel',
        tags,
      });
      conn.sendJson(['EVENT', ev]);

      const ok = await conn.waitFor(
        (m) => m[0] === 'OK' && m[1] === ev.id,
        5000,
        'OK frame for the kind-42 EVENT',
      );
      assert(
        ok[2] === true,
        `kind-42 publish must be accepted, got ${JSON.stringify(ok)}`,
      );
      console.log(`  publisher accepted: ${JSON.stringify(ok)}`);

      const live = await subscriber.waitFor(
        (m) => m[0] === 'EVENT' && m[1] === 'chat-sub' && m[2] && m[2].id === ev.id,
        5000,
        'live kind-42 EVENT for the kinds-[42] subscription',
      );
      assert(
        live[1] === 'chat-sub',
        `live EVENT must be bound to subscription "chat-sub", got ${JSON.stringify(live[1])}`,
      );
      assert(
        live[2].id === ev.id,
        `live EVENT id must match the published event, got ${JSON.stringify(live[2].id)}`,
      );
      assert(
        live[2].kind === 42,
        `live event must be the kind-42 message, got kind ${live[2].kind}`,
      );
      assert(
        JSON.stringify(live[2].tags) === JSON.stringify(tags),
        `live event tags must match the published tags, got ${JSON.stringify(live[2].tags)}`,
      );
      console.log(`  subscriber received event ${live[2].id} live with tags unchanged`);
    } finally {
      await subscriber.close();
    }
  });
  console.log('PASS: test_nip28_js_message_broadcast_to_kind42_subscriber');
}

/**
 * Store all five channel kinds. NIP-28 hide/mute events are client signals:
 * the relay must still return the referenced message alongside those signals.
 */
async function testChannelEventsStoredAndQueryable() {
  console.log('\n=== Test: channel events are stored and queryable by kind ===');
  const channelContent =
    '{"name": "Query Channel", "about": "Stored and queryable.", ' +
    '"picture": "https://placekitten.com/300/300", "relays": ["wss://relay.example"]}';
  const sk = testSecretKey();

  await withAuthConn(PORT, async ({ conn }) => {
    const kind40 = signEvent(sk, { kind: 40, content: channelContent, tags: [] });
    const kind41 = signEvent(sk, {
      kind: 41,
      content: '{"name": "Query Channel Renamed"}',
      tags: [['e', kind40.id, 'wss://relay.example', 'root'], ['t', 'queries']],
    });
    const kind42 = signEvent(sk, {
      kind: 42,
      content: 'A message hidden and muted by client signals below',
      tags: [['e', kind40.id, 'wss://relay.example', 'root']],
    });
    const kind43 = signEvent(sk, {
      kind: 43,
      content: '{"reason": "off topic"}',
      tags: [['e', kind42.id]],
    });
    const kind44 = signEvent(sk, {
      kind: 44,
      content: '{"reason": "spam"}',
      tags: [['p', kind42.pubkey]],
    });
    const published = [kind40, kind41, kind42, kind43, kind44];

    for (const ev of published) {
      conn.sendJson(['EVENT', ev]);
      const ok = await conn.waitFor(
        (m) => m[0] === 'OK' && m[1] === ev.id,
        5000,
        `OK frame for the kind-${ev.kind} EVENT`,
      );
      assert(
        ok[2] === true,
        `kind-${ev.kind} publish must be accepted, got ${JSON.stringify(ok)}`,
      );
    }
    console.log(`  published kinds ${published.map((ev) => ev.kind).join(', ')}`);

    conn.sendJson(['REQ', 'channel-query', { kinds: [40, 41, 42, 43, 44] }]);
    const { events: returned, eose } = await collectEventsUntilEose(conn, 'channel-query');
    assert(
      eose[0] === 'EOSE' && eose[1] === 'channel-query',
      `query must end in EOSE for subscription "channel-query", got ${JSON.stringify(eose)}`,
    );
    assert(
      returned.length === published.length,
      `query must return ${published.length} events before EOSE, got ${returned.length}: ${JSON.stringify(returned.map((ev) => ev.id))}`,
    );

    const returnedById = new Map(returned.map((ev) => [ev.id, ev]));
    for (const sent of published) {
      const got = returnedById.get(sent.id);
      assert(
        got,
        `query must return the published kind-${sent.kind} event ${sent.id}, got ids ${JSON.stringify([...returnedById.keys()])}`,
      );
      assert(
        got.id === sent.id,
        `returned id must match the published kind-${sent.kind} event, got ${JSON.stringify(got.id)}`,
      );
      assert(got.content === sent.content, `content changed for kind ${sent.kind}`);
      assert(
        got.kind === sent.kind,
        `returned kind must be ${sent.kind}, got ${got.kind}`,
      );
      assert(
        JSON.stringify(got.tags) === JSON.stringify(sent.tags),
        `returned tags must match the published kind-${sent.kind} tags, got ${JSON.stringify(got.tags)}`,
      );
    }
    console.log('  query returned all five events, including the hidden/muted message');
  });
  console.log('PASS: test_nip28_js_channel_events_stored_and_queryable');
}

async function main() {
  await testNip11Lists28();
  await testUnauthenticatedWriteRejected();
  await testCreateChannelRoundtrip();
  await testRelayPolicyRequiresChannelReference();
  await testMessageBroadcastToKind42Subscriber();
  await testChannelEventsStoredAndQueryable();

  console.log('\n=== All NIP-28 tests completed ===');
}

main().catch((err) => {
  console.error(`FAIL: ${err.message}`);
  process.exit(1);
});
