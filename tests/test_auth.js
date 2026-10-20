/**
 * Test: NIP-42 AUTH challenge - happy path and negative cases
 * NIPs: NIP-42 (Authentication)
 * Spec sections: NIP-42 § "Authentication Flow", § "Challenge Format", § "AUTH Event"
 * PLAN.md sections: §1.5 (Protocol/Transport Boundary), §1.6 (Composable REQ filter -> SQL mapping)
 *
 * Tests the happy path and the negative cases that hold under the current relay:
 * - Wrong relay URL in AUTH event
 * - Missing "relay" tag
 * - Malformed AUTH event
 * Replay/TTL/single-use expectations arrive with the NIP-42 negative-case work.
 */

import {
  authEvent,
  testSecretKey,
  randomSecretKey,
  signEvent,
  sleep,
  assert,
  withRelay,
} from './relay.js';

const PORT = 7481;

/** Test: NIP-42 AUTH happy path */
async function testHappyPath() {
  console.log('\n=== Test: NIP-42 AUTH happy path ===');
  await withRelay(PORT, async (relay) => {
    const conn = await relay.connect();
    try {
      const first = await conn.next(5000);
      if (!first || first[0] !== 'AUTH') {
        throw new Error(`Expected AUTH challenge, got ${JSON.stringify(first)}`);
      }
      console.log(`  Received AUTH challenge: ${first[1]}`);

      // Send valid AUTH event
      const sk = testSecretKey();
      conn.sendJson(['AUTH', authEvent(sk, relay.wsUrl, first[1])]);
      const ok = await conn.waitFor(
        (m) => m[0] === 'OK',
        5000,
        'OK',
      );
      assert(ok[2] === true, `AUTH must succeed, got ${JSON.stringify(ok)}`);
      console.log('  Authentication successful');
    } finally {
      await conn.close();
    }
  });
  console.log('PASS: AUTH challenge happy path');
}

/** Test: NIP-42 Wrong relay URL in AUTH event */
async function testWrongRelayUrl() {
  console.log('\n=== Test: NIP-42 Wrong relay URL in AUTH event ===');
  await withRelay(PORT, async (relay) => {
    const conn = await relay.connect();
    try {
      const first = await conn.next(5000);
      if (!first || first[0] !== 'AUTH') {
        throw new Error(`Expected AUTH challenge, got ${JSON.stringify(first)}`);
      }
      const challenge = first[1];

      // Send AUTH with wrong relay URL
      const sk = testSecretKey();
      conn.sendJson([
        'AUTH',
        authEvent(sk, 'wss://evil.example.com/', challenge, 'wss://evil.example.com/'),
      ]);
      const ok = await conn.waitFor('OK', 5000, 'OK');
      assert(
        ok[0] === 'OK' && ok[2] === false,
        `Wrong-relay AUTH must fail, got ${JSON.stringify(ok)}`,
      );
      console.log('  Wrong-relay AUTH rejected');

      // Send AUTH without relay tag
      const bare = signEvent(sk, {
        kind: 22242,
        content: '',
        tags: [['challenge', challenge]],
      });
      conn.sendJson(['AUTH', bare]);
      const ok2 = await conn.waitFor('OK', 5000, 'OK');
      assert(
        ok2[0] === 'OK' && ok2[2] === false,
        `Missing-relay AUTH must fail, got ${JSON.stringify(ok2)}`,
      );
      console.log('  Missing-relay AUTH rejected');

      // Send correct AUTH event
      const good = authEvent(sk, relay.wsUrl, challenge);
      conn.sendJson(['AUTH', good]);
      const ok3 = await conn.waitFor('OK', 5000, 'OK');
      assert(
        ok3[0] === 'OK' && ok3[2] === true,
        `Correct AUTH must succeed, got ${JSON.stringify(ok3)}`,
      );
      console.log('  Correct AUTH accepted');

      // Second pubkey with same challenge must also succeed
      const sk2 = randomSecretKey();
      conn.sendJson([
        'AUTH',
        authEvent(sk2, relay.wsUrl, challenge),
      ]);
      const ok5 = await conn.waitFor('OK', 5000, 'OK');
      assert(
        ok5[0] === 'OK' && ok5[2] === true,
        `Second-pubkey AUTH must succeed, got ${JSON.stringify(ok5)}`,
      );
      console.log('  Second-pubkey AUTH accepted (multi-auth)');
    } finally {
      await conn.close();
    }
  });
  console.log('PASS: NIP-42 wrong relay URL tests');
}

/** Test: NIP-42 Missing "relay" tag */
async function testMissingRelayTag() {
  console.log('\n=== Test: NIP-42 Missing "relay" tag ===');
  await withRelay(PORT, async (relay) => {
    const conn = await relay.connect();
    try {
      const first = await conn.next(5000);
      if (!first || first[0] !== 'AUTH') {
        throw new Error(`Expected AUTH challenge, got ${JSON.stringify(first)}`);
      }
      // Send a genuinely tagless AUTH event (challenge tag only, no "relay" tag)
      const sk = testSecretKey();
      const tagless = signEvent(sk, {
        kind: 22242,
        content: '',
        tags: [['challenge', first[1]]],
      });
      conn.sendJson(['AUTH', tagless]);
      const ok = await conn.waitFor(
        (m) => m[0] === 'OK',
        5000,
        'OK',
      );
      // Relay should reject AUTH missing relay tag
      assert(ok[2] === false, `AUTH without relay tag should fail, got ${JSON.stringify(ok)}`);
      console.log('  AUTH missing relay tag correctly rejected');
    } finally {
      await conn.close();
    }
  });
  console.log('PASS: Missing relay tag rejection');
}

/** Test: NIP-42 Malformed AUTH event */
async function testMalformedAuth() {
  console.log('\n=== Test: NIP-42 Malformed AUTH event ===');
  await withRelay(PORT, async (relay) => {
    const conn = await relay.connect();
    try {
      const first = await conn.next(5000);
      if (!first || first[0] !== 'AUTH') {
        throw new Error(`Expected AUTH challenge, got ${JSON.stringify(first)}`);
      }

      // Malformed AUTH: missing required tags
      const sk = testSecretKey();
      const malformed = signEvent(sk, {
        kind: 22242,
        content: '',
        tags: [],  // No 'relay' or 'challenge' tags
      });
      conn.sendJson(['AUTH', malformed]);
      const ok = await conn.waitFor('OK', 5000, 'OK');
      assert(
        ok[2] === false,
        `Malformed AUTH must fail, got ${JSON.stringify(ok)}`,
      );
      console.log('  Malformed AUTH rejected');
    } finally {
      await conn.close();
    }
  });
  console.log('PASS: NIP-42 malformed AUTH tests');
}

async function testMalformedAuthEvent() {
  console.log('\n=== Test: NIP-42 Malformed AUTH event (bad kind) ===');
  await withRelay(PORT, async (relay) => {
    const conn = await relay.connect();
    try {
      const first = await conn.next(5000);
      if (!first || first[0] !== 'AUTH') {
        throw new Error(`Expected AUTH challenge, got ${JSON.stringify(first)}`);
      }
      const sk = testSecretKey();
      // Send malformed AUTH (missing tags entirely, wrong kind)
      conn.sendJson(['AUTH', signEvent(sk, { kind: 0, content: '' })]);
      const ok = await conn.waitFor(
        (m) => m[0] === 'OK',
        5000,
        'OK',
      );
      // Malformed AUTH should be rejected
      assert(ok[2] === false, `Malformed AUTH must fail, got ${JSON.stringify(ok)}`);
      console.log('  Malformed AUTH correctly rejected');
    } finally {
      await conn.close();
    }
  });
  console.log('PASS: Malformed AUTH rejection');
}

async function main() {
  await testHappyPath();
  await testWrongRelayUrl();
  await testMissingRelayTag();
  await testMalformedAuth();
  await testMalformedAuthEvent();

  console.log('\n=== All NIP-42 AUTH tests completed ===');
}

main().catch((err) => {
  console.error(`FAIL: ${err.message}`);
  process.exit(1);
});
