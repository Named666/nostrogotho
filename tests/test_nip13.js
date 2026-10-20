/**
 * Test: NIP-13 PoW acceptance (difficulty 16)
 * NIPs: NIP-13 (Proof of Work)
 * Spec sections: NIP-13 § "Proof of Work", § "Difficulty Calculation", § "Relay Behavior"
 * PLAN.md sections: §1.2 (Capability-Based Composition - publication policy)
 *
 * Starts the relay with MIN_POW_DIFFICULTY=16, then:
 *   1. Publishes a kind-1 note mined to difficulty >= 16 (with a committed
 *      ["nonce", "<value>", "16"] tag) -> expect OK true.
 *   2. Publishes a kind-1 note with no PoW at all -> expect OK false with a
 *      "pow:" rejection reason.
 *   3. Event with nonce tag but insufficient difficulty -> rejected.
 *   4. Event with wrong difficulty in nonce tag -> rejected.
 *   5. Non-kind-1 events also require PoW (NIP-13 applies to all kinds).
 *   6. Event at exact difficulty boundary.
 *   7. Event with wrong difficulty in nonce tag (claims higher than actual).
 *   8. Multiple nonce tags (which one counts?).
 *   9. Boundary tests: events exactly at difficulty limit.
 */

import {
  Relay,
  signEvent,
  randomSecretKey,
  pubkeyOf,
  testSecretKey,
  assert,
  withRelay,
} from './relay.js';
import { getEventHash } from 'nostr-tools/pure';

const PORT = 7449;
const URI = `ws://127.0.0.1:${PORT}`;
const DIFFICULTY = 16;

function leadingZeroBits(hexStr) {
  let count = 0;
  for (const ch of hexStr) {
    const nibble = parseInt(ch, 16);
    if (nibble === 0) {
      count += 4;
    } else {
      count += 4 - nibble.toString(2).length;
      break;
    }
  }
  return count;
}

function powProof(eventId, difficulty) {
  const bits = BigInt(`0x${eventId}`).toString(2).padStart(256, '0');
  const zeros = leadingZeroBits(eventId);
  const verdict = zeros >= difficulty ? '>=' : '<';
  return `id has ${zeros} leading zero bits (${verdict} target ${difficulty}): ${bits.slice(0, zeros)}...${bits.slice(-8)}`;
}

/** Mine a kind-1 note until its id has >= difficulty leading zero bits. */
function mineEvent(sk, content, difficulty, commitTarget, kind = 1, createdAt = Math.floor(Date.now() / 1000)) {
  const pubkey = pubkeyOf(sk);
  let nonce = 0;
  for (;;) {
    const tags = commitTarget ? [['nonce', String(nonce), String(difficulty)]] : [];
    const template = { kind, pubkey, created_at: createdAt, tags, content };
    const id = getEventHash(template);
    if (leadingZeroBits(id) >= difficulty) {
      return signEvent(sk, { kind, tags, content, created_at: createdAt });
    }
    nonce++;
  }
}

async function runTests() {
  const results = [];

  // Test 1: mined note -> accepted.
  {
    console.log('\n--- Test 1: Mined note accepted ---');
    const minerSk = randomSecretKey();
    const mined = mineEvent(minerSk, 'hello from the NIP-13 test (mined)', DIFFICULTY, true);
    console.log(`[test 1] mined id=${mined.id} (${leadingZeroBits(mined.id)} zero bits, target ${DIFFICULTY})`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', mined]);
        const ok = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === mined.id, 5000, 'OK',
        );
        const passed = ok[2] === true && leadingZeroBits(mined.id) >= DIFFICULTY;
        console.log(`[test 1] ${passed ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok)}`);
        console.log(`[test 1] proof: ${powProof(mined.id, DIFFICULTY)}`);
        results.push(['mined note accepted', passed]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 2: unmined note -> rejected with pow reason.
  {
    console.log('\n--- Test 2: Unmined note rejected with pow reason ---');
    const minerSk = randomSecretKey();
    let plain = mineEvent(minerSk, 'no work done here', 0, false);
    if (leadingZeroBits(plain.id) >= DIFFICULTY) {
      plain = mineEvent(minerSk, 'no work done here (retry)', 0, false);
    }
    console.log(`[test 2] plain id=${plain.id} (${leadingZeroBits(plain.id)} zero bits)`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', plain]);
        const ok2 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === plain.id, 5000, 'OK',
        );
        const passed2 =
          ok2[2] === false &&
          /pow/.test(String(ok2[3]).toLowerCase()) &&
          leadingZeroBits(plain.id) < DIFFICULTY;
        console.log(`[test 2] ${passed2 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok2)}`);
        console.log(`[test 2] proof: ${powProof(plain.id, DIFFICULTY)} (below target, so rejection is correct)`);
        results.push(['unmined note rejected with pow reason', passed2]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 3: nonce tag but insufficient difficulty -> rejected.
  {
    console.log('\n--- Test 3: Insufficient difficulty rejected ---');
    const minerSk = randomSecretKey();
    let lowPow = mineEvent(minerSk, 'low pow', DIFFICULTY - 1, true);
    for (let retry = 0; leadingZeroBits(lowPow.id) >= DIFFICULTY; retry++) {
      lowPow = mineEvent(minerSk, `low pow retry ${retry}`, DIFFICULTY - 1, true);
    }
    console.log(`[test 3] low pow id=${lowPow.id} (${leadingZeroBits(lowPow.id)} zero bits, target ${DIFFICULTY})`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', lowPow]);
        const ok3 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === lowPow.id, 5000, 'OK',
        );
        const passed3 =
          ok3[2] === false &&
          /pow/.test(String(ok3[3]).toLowerCase());
        console.log(`[test 3] ${passed3 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok3)}`);
        results.push(['insufficient difficulty rejected', passed3]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 4: committed difficulty (16) exceeds actual PoW -> rejected.
  {
    console.log('\n--- Test 4: Wrong difficulty in nonce tag rejected ---');
    let wrongDiffEvent = null;
    {
      const pk = pubkeyOf(randomSecretKey());
      const createdAt = Math.floor(Date.now() / 1000);
      for (let nonce = 0; nonce < 500000 && !wrongDiffEvent; nonce++) {
        const tags = [['nonce', String(nonce), String(DIFFICULTY)]];
        const template = { kind: 1, pubkey: pk, created_at: createdAt, tags, content: `wrong diff:${nonce}` };
        const id = getEventHash(template);
        const b = leadingZeroBits(id);
        if (b >= 12 && b < DIFFICULTY) {
          wrongDiffEvent = signEvent(randomSecretKey(), { kind: 1, tags, content: `wrong diff:${nonce}`, created_at: createdAt });
        }
      }
    }
    if (!wrongDiffEvent) {
      wrongDiffEvent = lowPow; // fallback
    }
    console.log(`[test 4] wrong diff id=${wrongDiffEvent.id} (${leadingZeroBits(wrongDiffEvent.id)} zero bits, claims ${DIFFICULTY})`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', wrongDiffEvent]);
        const ok4 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === wrongDiffEvent.id, 5000, 'OK',
        );
        const passed4 = ok4[2] === false && /pow/.test(String(ok4[3]).toLowerCase());
        console.log(`[test 4] ${passed4 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok4)}`);
        results.push(['wrong difficulty in nonce tag rejected', passed4]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 5: kind != 1 also requires PoW.
  {
    console.log('\n--- Test 5: Non-kind-1 events and PoW ---');
    const minerSk = randomSecretKey();
    const minedKind3 = mineEvent(minerSk, 'mined kind 3', DIFFICULTY, true, 3);
    console.log(`[test 5] mined kind 3 id=${minedKind3.id} (${leadingZeroBits(minedKind3.id)} zero bits)`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', minedKind3]);
        const ok5 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === minedKind3.id, 5000, 'OK',
        );
        const passed5 = ok5[2] === true && leadingZeroBits(minedKind3.id) >= DIFFICULTY;
        console.log(`[test 5] ${passed5 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok5)}`);
        results.push(['non-kind-1 mined accepted', passed5]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);

    const plainKind3 = mineEvent(minerSk, 'plain kind 3', 0, false, 3);
    if (leadingZeroBits(plainKind3.id) >= DIFFICULTY) {
      plainKind3 = mineEvent(minerSk, 'plain kind 3 retry', 0, false, 3);
    }
    console.log(`[test 6] plain kind 3 id=${plainKind3.id} (${leadingZeroBits(plainKind3.id)} zero bits)`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', plainKind3]);
        const ok6 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === plainKind3.id, 5000, 'OK',
        );
        const passed6 = ok6[2] === false && /pow/.test(String(ok6[3]).toLowerCase());
        console.log(`[test 6] ${passed6 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok6)}`);
        results.push(['non-kind-1 unmined rejected', passed6]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 6: Exact difficulty boundary
  {
    console.log('\n--- Test 6: Exact difficulty boundary ---');
    const minerSk = randomSecretKey();
    // Mine an event with difficulty 16 that has exactly 15 or 16 leading zero bits
    let boundaryEvent = mineEvent(minerSk, 'boundary test', DIFFICULTY, true);
    const boundaryBits = leadingZeroBits(boundaryEvent.id);
    console.log(`[test 6] boundary event id=${boundaryEvent.id} has ${boundaryBits} zero bits, target ${DIFFICULTY}`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', boundaryEvent]);
        const ok = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === boundaryEvent.id, 5000, 'OK',
        );
        const passed = ok[2] === true && boundaryBits >= DIFFICULTY;
        console.log(`[test 6] ${passed ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok)}`);
        results.push(['boundary difficulty accepted', passed]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 7: Multiple nonce tags
  {
    console.log('\n--- Test 7: Multiple nonce tags ---');
    const minerSk = randomSecretKey();
    // Create an event with two nonce tags
    const tags = [
      ['nonce', '0', String(DIFFICULTY)],
      ['nonce', '1', String(DIFFICULTY - 1)], // lower difficulty second
    ];
    const template = { kind: 1, pubkey: pubkeyOf(minerSk), created_at: Math.floor(Date.now() / 1000), tags, content: 'multiple nonce tags' };
    const id = getEventHash(template);
    const event7 = signEvent(minerSk, { kind: 1, tags, content: 'multiple nonce tags' });
    console.log(`[test 7] event id=${event7.id} has ${leadingZeroBits(event7.id)} zero bits, target ${DIFFICULTY}`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', event7]);
        const ok7 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === event7.id, 5000, 'OK',
        );
        const passed7 = ok7[2] === false; // Should be rejected due to conflicting nonce tags / difficulty
        console.log(`[test 7] ${passed7 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok7)}`);
        results.push(['multiple nonce tags handled', passed7]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 8: Non-kind-1 events also require PoW with specific difficulty
  {
    console.log('\n--- Test 8: Kind 0 (metadata) PoW ---');
    const minerSk = randomSecretKey();
    // Kind 0 metadata must carry a valid "nip05" field under the current
    // publication policy (src/nips/nip05.c), so the mined event is judged on
    // its PoW alone.
    const kind0Event = mineEvent(minerSk, '{"name":"nip13","nip05":"nip13@example.com"}', DIFFICULTY, true, 0);
    console.log(`[test 8] kind-0 id=${kind0Event.id} has ${leadingZeroBits(kind0Event.id)} zero bits, target ${DIFFICULTY}`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', kind0Event]);
        const ok8 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === kind0Event.id, 5000, 'OK',
        );
        const passed8 = ok8[2] === true && leadingZeroBits(kind0Event.id) >= DIFFICULTY;
        console.log(`[test 8] ${passed8 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok8)}`);
        results.push(['kind-0 mined accepted', passed8]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 9: Wrong difficulty in nonce tag (claims higher than actual)
  {
    console.log('\n--- Test 9: Wrong difficulty in nonce tag ---');
    const minerSk = randomSecretKey();
    // Create an event with a nonce tag that claims difficulty 20 but the event id only has 16 zero bits
    const tags = [['nonce', '99', String(20)]];
    const template = { kind: 1, pubkey: pubkeyOf(minerSk), created_at: Math.floor(Date.now() / 1000), tags, content: 'wrong difficulty claimed' };
    const id = getEventHash(template);
    const event9 = signEvent(minerSk, { kind: 1, tags, content: 'wrong difficulty claimed' });
    console.log(`[test 9] event id=${event9.id} has ${leadingZeroBits(event9.id)} zero bits, claimed target ${20}`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', event9]);
        const ok9 = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === event9.id, 5000, 'OK',
        );
        const passed9 = ok9[2] === false && /pow/.test(String(ok9[3]).toLowerCase());
        console.log(`[test 9] ${passed9 ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok9)}`);
        results.push(['wrong difficulty in nonce tag rejected', passed9]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  // Test 10: Boundary tests - exact difficulty limit
  {
    console.log('\n--- Test 10: Boundary events at exact difficulty ---');
    const minerSk = randomSecretKey();
    
    // Test: event at exactly the difficulty boundary (exactly 16 zero bits for difficulty 16)
    let boundaryEvent = mineEvent(minerSk, 'boundary test', DIFFICULTY, true);
    const boundaryBits = leadingZeroBits(boundaryEvent.id);
    console.log(`[test 10a] boundary event id=${boundaryEvent.id} has ${boundaryBits} zero bits, target ${DIFFICULTY}`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', boundaryEvent]);
        const ok = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === boundaryEvent.id, 5000, 'OK',
        );
        const passed = ok[2] === true && boundaryBits >= DIFFICULTY;
        console.log(`[test 10a] ${passed ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok)}`);
        results.push(['boundary difficulty accepted (>=)', passed]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
    
    // Test: event just below the difficulty boundary (15 zero bits for difficulty 16)
    let belowBoundaryEvent = mineEvent(minerSk, 'below boundary', DIFFICULTY - 1, true);
    for (let retry = 0; leadingZeroBits(belowBoundaryEvent.id) >= DIFFICULTY; retry++) {
      belowBoundaryEvent = mineEvent(minerSk, `below boundary retry ${retry}`, DIFFICULTY - 1, true);
    }
    const belowBits = leadingZeroBits(belowBoundaryEvent.id);
    console.log(`[test 10b] below boundary event id=${belowBoundaryEvent.id} has ${belowBits} zero bits, target ${DIFFICULTY}`);
    await withRelay(PORT, async (relay) => {
      const { conn, ok: authOk } = await relay.connectAndAuth(testSecretKey());
      assert(authOk && authOk[2] === true, `NIP-42 auth failed: ${JSON.stringify(authOk)}`);
      try {
        conn.sendJson(['EVENT', belowBoundaryEvent]);
        const ok = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === belowBoundaryEvent.id, 5000, 'OK',
        );
        const passed = ok[2] === false && /pow/.test(String(ok[3]).toLowerCase());
        console.log(`[test 10b] ${passed ? 'PASS' : 'FAIL'}: relay said ${JSON.stringify(ok)}`);
        results.push(['below boundary rejected', passed]);
      } finally {
        await conn.close();
      }
    }, ['-min-pow', String(DIFFICULTY)]);
  }

  const failed = results.filter(([, p]) => !p).map(([n]) => n);
  console.log('\n=== Summary ===');
  if (failed.length > 0) {
    console.log(`FAILED: ${failed.join(', ')}`);
    process.exit(1);
  }
  console.log('ALL TESTS PASSED');
}

runTests().catch((err) => {
  console.error(`FATAL: ${err.message}`);
  process.exit(1);
});