/**
 * NIP-13 (thirdparty/nips/13.md): difficulty is the number of leading zero
 * bits in the signed NIP-01 event id. Mining uses one key and a fixed
 * timestamp, with fixture assertions before anything is sent to the relay.
 *
 * The minimum PoW and enforcement of a claimed target above that minimum
 * are this relay's publication policy. NIP-13 does not require all relays
 * to demand PoW or specify how conflicting nonce tags must be handled.
 */
import { signEvent, pubkeyOf, testSecretKey, assert, withRelay } from './relay.js';
import { getEventHash } from 'nostr-tools/pure';

const PORT = 7449;
const DIFFICULTY = 8;

function leadingZeroBits(id) {
  let bits = 0;
  for (const digit of id) {
    const nibble = parseInt(digit, 16);
    if (nibble !== 0) return bits + Math.clz32(nibble) - 28;
    bits += 4;
  }
  return bits;
}

function fixture(sk, createdAt, { label, kind = 1, bits, target = null }) {
  const pubkey = pubkeyOf(sk);
  // A bounded search makes a fixture-generation bug fail instead of hanging.
  for (let nonce = 0; nonce < 1_000_000; nonce++) {
    const template = {
      kind, pubkey, created_at: createdAt,
      tags: target === null ? [] : [['nonce', String(nonce), String(target)]],
      content: `${label}:${nonce}`,
    };
    const id = getEventHash(template);
    if (leadingZeroBits(id) !== bits) continue;
    const event = signEvent(sk, template);
    assert(event.id === id && leadingZeroBits(event.id) === bits,
      `${label}: signed fixture must retain exactly ${bits} leading zero bits`);
    return event;
  }
  throw new Error(`could not mine fixture: ${label}`);
}

async function main() {
  const sk = testSecretKey();
  const createdAt = Math.floor(Date.now() / 1000);
  const cases = [
    { label: 'exact minimum accepted', bits: DIFFICULTY, target: DIFFICULTY, accepted: true },
    { label: 'work above minimum accepted', bits: DIFFICULTY + 1, target: DIFFICULTY, accepted: true },
    { label: 'one bit below minimum rejected', bits: DIFFICULTY - 1, target: DIFFICULTY, accepted: false },
    { label: 'unmined event without nonce rejected', bits: 0, accepted: false },
    // Actual work meets the relay minimum but not its advertised commitment.
    // This distinguishes the claimed-target policy from minimum-work rejection.
    { label: 'relay enforces a higher committed target', bits: DIFFICULTY, target: DIFFICULTY + 1, accepted: false },
    { label: 'kind 3 with enough work accepted', kind: 3, bits: DIFFICULTY, target: DIFFICULTY, accepted: true },
    { label: 'kind 3 below minimum rejected', kind: 3, bits: DIFFICULTY - 1, target: DIFFICULTY, accepted: false },
  ];
  const events = cases.map((test) => fixture(sk, createdAt, test));
  await withRelay(PORT, async (relay) => {
    const { conn, ok: authOk } = await relay.connectAndAuth(sk);
    try {
      assert(authOk?.[2] === true, `AUTH failed: ${JSON.stringify(authOk)}`);
      for (let i = 0; i < cases.length; i++) {
        const test = cases[i];
        const event = events[i];
        conn.sendJson(['EVENT', event]);
        const ok = await conn.waitFor(
          (m) => m[0] === 'OK' && m[1] === event.id, 5000, `OK for ${test.label}`,
        );
        assert(ok[2] === test.accepted,
          `${test.label}: expected OK(${test.accepted}), got ${JSON.stringify(ok)}`);
        if (!test.accepted) {
          assert(typeof ok[3] === 'string' && ok[3].startsWith('pow:'),
            `${test.label}: expected a pow: rejection, got ${JSON.stringify(ok)}`);
        }
        console.log(`PASS: ${test.label} (${test.bits} zero bits)`);
      }
    } finally {
      await conn.close();
    }
  }, ['-min-pow', String(DIFFICULTY)]);
}

main().catch((err) => {
  console.error(`FAIL: ${err.message}`);
  process.exitCode = 1;
});
