/**
 * NIP-42: "Signed Event Verification" and "Protocol flow" in
 * thirdparty/nips/42.md. Authentication is explicitly enabled by withRelay.
 * Each invalid event changes one field of an otherwise valid AUTH event.
 * The challenge remains valid for the connection until replaced.
 */
import { authEvent, testSecretKey, skFromHex, signEvent, assert, withRelay } from './relay.js';

const PORT = 7451;

async function expectAuth(conn, event, accepted, label) {
  conn.sendJson(['AUTH', event]);
  const ok = await conn.waitFor(
    (m) => m[0] === 'OK' && m[1] === event.id, 5000, `OK for ${label}`,
  );
  assert(ok.length === 4 && ok[2] === accepted && typeof ok[3] === 'string',
    `${label}: expected OK(${accepted}) for ${event.id}, got ${JSON.stringify(ok)}`);
  console.log(`PASS: ${label}`);
}

async function main() {
  await withRelay(PORT, async (relay) => {
    const conn = await relay.connect();
    try {
      // This relay sends its challenge at connection establishment. NIP-42
      // permits sending it later, as long as it precedes an auth-required reply.
      const challenge = await conn.waitFor('AUTH', 5000, 'AUTH challenge');
      assert(typeof challenge[1] === 'string' && challenge[1].length > 0,
        `expected a challenge string, got ${JSON.stringify(challenge)}`);
      const sk = testSecretKey();
      const valid = authEvent(sk, relay.wsUrl, challenge[1]);
      const cases = [
        ['wrong relay URL', { tags: [['relay', 'wss://wrong.example'], ['challenge', challenge[1]]] }],
        ['missing relay tag', { tags: [['challenge', challenge[1]]] }],
        ['missing challenge tag', { tags: [['relay', relay.wsUrl]] }],
        ['wrong challenge', { tags: [['relay', relay.wsUrl], ['challenge', `${challenge[1]}-wrong`]] }],
        ['wrong kind', { kind: 1 }],
      ];
      for (const [label, change] of cases) {
        const event = signEvent(sk, { ...valid, ...change });
        await expectAuth(conn, event, false, `AUTH rejects ${label}`);
      }
      await expectAuth(conn, valid, true, 'valid AUTH after rejected attempts');
      const secondKey = skFromHex('0'.repeat(63) + '2');
      await expectAuth(conn, authEvent(secondKey, relay.wsUrl, challenge[1]), true,
        'a second pubkey authenticates using the same connection challenge');
    } finally {
      await conn.close();
    }
  });
}

main().catch((err) => {
  console.error(`FAIL: ${err.message}`);
  process.exitCode = 1;
});
