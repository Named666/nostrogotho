#!/usr/bin/env python3
"""Wrong-case tests for the shortcuts in docs/ARCHITECTURE.md section 5. Each
block feeds the input most likely to make one shortcut give a different
answer from the plain path, and checks that the answer stays the same.

- batch pre-verify (ngb_workers.c): EVENTs with duplicate "sig" or "id" keys,
  pipelined so the batch path runs. The relay must give the same OK verdicts
  with NG_BATCH_VERIFY=0. Every event it stores must verify.
- id fast paths: uppercase or short hex in REQ "ids" / "authors" does not
  match lowercase events.
- qcache generations: a filter with no "kinds" must see writes of any kind,
  NIP-09 deletions, and NIP-62 vanish of its author."""
import hashlib, json, os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from coincurve import PublicKeyXOnly
from ngtest import Key, WS, Relay, check, frame, summary, until

now = int(time.time())


def valid(e):
    ser = json.dumps([0, e["pubkey"], e["created_at"], e["kind"], e["tags"], e["content"]],
                     separators=(",", ":"), ensure_ascii=False)
    if hashlib.sha256(ser.encode()).hexdigest() != e["id"]: return False
    return PublicKeyXOnly(bytes.fromhex(e["pubkey"])).verify(bytes.fromhex(e["sig"]), bytes.fromhex(e["id"]))


def raw_event(e, extra):
    """e as JSON text with extra '"key":value' pairs placed after the normal key."""
    parts = []
    for k in ("id", "pubkey", "created_at", "kind", "tags", "content", "sig"):
        parts.append(json.dumps(k) + ":" + json.dumps(e[k]))
        for (ek, ev) in extra.get(k, []): parts.append(json.dumps(ek) + ":" + json.dumps(ev))
    return "[\"EVENT\",{" + ",".join(parts) + "}]"


def oks(ws, n, timeout=8):
    got = {}
    t0 = time.monotonic()
    while len(got) < n and time.monotonic() - t0 < timeout:
        m = ws.recv(timeout=timeout)
        if not m: break
        if m[0] == "OK": got[m[1]] = m[2]
    return got


# --- batch pre-verify with duplicate keys -----------------------------------
K = Key()
zero = "00" * 64


def dup_batch():
    """Ten good events plus six with duplicate keys, interleaved, one write."""
    good = [K.ev(f"g{i}", 1, [], now - 100 + i) for i in range(10)]
    a, b, c, d, e2, f = (K.ev(f"d{i}", 1, [], now - 50 + i) for i in range(6))
    other = K.ev("other", 1, [], now - 10)
    msgs = [
        ("sig good,bad", a["id"], raw_event(a, {"sig": [("sig", zero)]})),
        ("sig bad,good", b["id"], raw_event(dict(b, sig=zero), {"sig": [("sig", b["sig"])]})),
        ("id good,other", c["id"], raw_event(c, {"id": [("id", other["id"])]})),
        ("id other,good", other["id"], raw_event(dict(c, id=other["id"]), {"id": [("id", c["id"])]})),
        ("pubkey good,other", d["id"], raw_event(d, {"pubkey": [("pubkey", Key().pk)]})),
        ("sig good,other-valid", e2["id"], raw_event(e2, {"sig": [("sig", other["sig"])]})),
    ]
    texts = []
    for i, g in enumerate(good):
        texts.append(("good", g["id"], json.dumps(["EVENT", g])))
        if i < len(msgs): texts.append(msgs[i])
    return texts


batch = dup_batch()
verdicts = {}
for bv in ("1", "0"):
    r = Relay("", env={"NG_BATCH_VERIFY": bv})
    ws = WS(r.port)
    ws.s.sendall(b"".join(frame(t) for _, _, t in batch))
    got_ok = oks(ws, len({i for _, i, _ in batch}))
    verdicts[bv] = {lab: got_ok.get(i) for lab, i, _ in batch if lab != "good"}
    check(f"NG_BATCH_VERIFY={bv}: all good events accepted", all(got_ok.get(i) for lab, i, _ in batch if lab == "good"))
    got, _ = ws.req("all", {"authors": [K.pk], "limit": 100})
    check(f"NG_BATCH_VERIFY={bv}: every stored event verifies", got and all(valid(e) for e in got),
          [e["id"][:8] for e in got if not valid(e)])
    check(f"NG_BATCH_VERIFY={bv}: relay alive after duplicate keys", WS(r.port).req("x", {"limit": 1}) is not None)
    r.stop()
check("duplicate keys: same OK verdicts with and without batch pre-verify",
      verdicts["1"] == verdicts["0"], (verdicts["1"], verdicts["0"]))

# --- id fast paths: case and length ------------------------------------------
r = Relay("query_cache_mb = 16\n")   # the qcache wrong cases below need the cache on (default off)
ws = WS(r.port)
e = K.ev("case", 1, [], now)
assert ws.publish(e)[2]
for name, f in [("uppercase id", {"ids": [e["id"].upper()]}),
                ("uppercase author", {"authors": [K.pk.upper()]}),
                ("63-char id", {"ids": [e["id"][:63]]}),
                ("id with a non-hex char", {"ids": [e["id"][:63] + "g"]})]:
    got, tail = ws.req("c", f)
    check(f"{name}: no match", not any(g["id"] == e["id"] for g in got), (len(got), tail))
got, _ = ws.req("c", {"ids": [e["id"]]})
check("lowercase id still matches", [g["id"] for g in got] == [e["id"]])

# --- qcache: filter with no kinds ---------------------------------------------
_n = [0]
def q(f):
    """REQ under a fresh sub id, then CLOSE it, so live events of earlier
    subscriptions never mix into the answer. Returns the events; a duplicate
    id in one answer is a failure."""
    _n[0] += 1; sub = f"q{_n[0]}"
    got, _ = ws.req(sub, f)
    ws.send(["CLOSE", sub])
    ids = [g["id"] for g in got]
    check(f"{sub}: no duplicate ids in one answer", len(ids) == len(set(ids)), ids)
    return got

P = Key()
first = P.ev("p1", 1, [], now - 30)
assert ws.publish(first)[2]
F = {"authors": [P.pk]}
for _ in range(3): got = q(F)                  # second miss admits, third hits
check("no-kinds filter answered", [g["id"] for g in got] == [first["id"]])
react = P.ev("+", 7, [["e", first["id"]]], now - 20)
assert ws.publish(react)[2]
got = q(F)
check("no-kinds filter sees a write of another kind", {g["id"] for g in got} == {first["id"], react["id"]})
for _ in range(2): q(F)
dele = P.ev("", 5, [["e", react["id"]]], now - 10)
assert ws.publish(dele)[2]
got = q(F)
check("no-kinds filter drops a NIP-09 deleted event", react["id"] not in {g["id"] for g in got})
for _ in range(2): q(F)
m = ws.publish(P.ev("bye", 62, [["relay", "ALL_RELAYS"]], now - 5))
check("vanish accepted", m and m[2] is True, m)
got = until(lambda: q(F), ok=lambda g: not any(x["kind"] != 62 for x in g))
check("no-kinds filter after NIP-62 vanish: nothing of the author's old events", not any(x["kind"] != 62 for x in got),
      [(x["kind"], x["id"][:8]) for x in got])
got = q({"authors": [P.pk], "kinds": [1]})
check("kinds filter after NIP-62 vanish: empty", got == [], len(got))
r.stop()

# --- the two JSON escapers --------------------------------------------------
# crypto.c escapes for the id hash (must equal NIP-01 / JSON.stringify),
# json_util for what the relay sends back (must decode to the same string).
# Every control character, quote, backslash, slash, U+2028/2029, astral.
r = Relay("")
ws = WS(r.port)
nasty = "".join(chr(c) for c in range(1, 32)) + '"\\/ \u2028\u2029 \U0001F600 \u00e9 end'
evs = [K.ev(nasty + f" #{i}", 1, [["t", nasty]], now - i) for i in range(3)]
oks_ = [ws.publish(e) for e in evs]
check("escapers: events with every control char accepted (id hash agrees)", all(m and m[2] for m in oks_), oks_)
got, _ = ws.req("esc", {"ids": [e["id"] for e in evs]})
by = {g["id"]: g for g in got}
check("escapers: content and tags come back byte-identical and verify",
      len(by) == 3 and all(by[e["id"]]["content"] == e["content"] and by[e["id"]]["tags"] == e["tags"] and valid(by[e["id"]]) for e in evs))
r.stop()
sys.exit(summary())
