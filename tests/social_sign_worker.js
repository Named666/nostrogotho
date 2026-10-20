/**
 * Signing worker for test_bench_social.js.
 *
 * The social bench generates hundreds of thousands of events with random
 * 200-2000 character content. Pure-JS Schnorr signing costs ~4ms/event on a
 * dev box, so signing all of them on the main thread would dominate the run.
 * Each worker owns a slice of the graph: it generates the content, signs the
 * event, and returns the complete `["EVENT", event]` frame as a string. The
 * main thread only moves bytes to the socket and matches OK ids.
 *
 * Determinism: content comes from a seeded PRNG, so a run with the same
 * --users/--posts arguments produces the same graph (ids/signatures still
 * differ per run because keys are random).
 */
import { parentPort } from 'node:worker_threads';
import { finalizeEvent } from 'nostr-tools/pure';

const ALPHABET =
  'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
const CONTENT_MIN = 200;
const CONTENT_MAX = 2000;

function mulberry32(a) {
  return function next() {
    a |= 0;
    a = (a + 0x6d2b79f5) | 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function skFromHex(hex) {
  return Uint8Array.from(Buffer.from(hex, 'hex'));
}

function randomContent(rand) {
  const len = CONTENT_MIN + ((rand() * (CONTENT_MAX - CONTENT_MIN + 1)) | 0);
  let out = '';
  for (let i = 0; i < len; i++) {
    out += ALPHABET[(rand() * ALPHABET.length) | 0];
  }
  return out;
}

function signPosts(msg) {
  const sk = skFromHex(msg.sk);
  const rand = mulberry32(msg.seed >>> 0);
  const items = [];
  for (const post of msg.posts) {
    const content = randomContent(rand);
    const event = finalizeEvent(
      {
        kind: msg.kind,
        tags: [],
        content,
        created_at: post.created_at,
      },
      sk,
    );
    items.push({
      seq: post.seq,
      id: event.id,
      len: content.length,
      frame: JSON.stringify(['EVENT', event]),
    });
  }
  return items;
}

function signList(msg) {
  const sk = skFromHex(msg.sk);
  const event = finalizeEvent(
    {
      kind: 3,
      tags: msg.authors.map((pk) => ['p', pk]),
      content: '',
      created_at: msg.created_at,
    },
    sk,
  );
  return [
    {
      id: event.id,
      len: 0,
      frame: JSON.stringify(['EVENT', event]),
    },
  ];
}

parentPort.on('message', (msg) => {
  const started = performance.now();
  try {
    const items = msg.type === 'posts' ? signPosts(msg) : signList(msg);
    parentPort.postMessage({
      type: msg.type,
      user: msg.user,
      items,
      ms: performance.now() - started,
    });
  } catch (err) {
    parentPort.postMessage({
      type: 'error',
      user: msg.user,
      error: err && err.stack ? err.stack : String(err),
    });
  }
});
