"""NIP-77 bytes vs full replay (spec section 9): a relay holding N events,
a client missing d% of them (0, 1, 10, 100). Full replay = the bytes a
client without NIP-77 downloads to be sure it has everything (every stored
event, paginated REQs); sync = NEG-OPEN/NEG-MSG wire bytes both ways plus
the REQ {"ids"} fetch of exactly the missing events. Usage:
  RELAY_BIN=$PWD/build/main python tools/bench/nip77_bytes.py [N] [frame_limit]"""
import json, os, random, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tests"))
from ngtest import Key, Relay, WS
from neg_client import sync, items_of, publish_all

N = int(sys.argv[1]) if len(sys.argv) > 1 else 10000
LIMIT = int(sys.argv[2]) if len(sys.argv) > 2 else 60000
rng = random.Random(1)
r = Relay(f"sync_enabled = 1\nsync_frame_limit = {LIMIT}\n")
w = WS(r.port)
keys = [Key() for _ in range(50)]
t0 = 1700000000
evs = [keys[k % 50].ev("x" * rng.randint(20, 400), 1, [["t", "bench"]], t0 + k * 3 + rng.randint(0, 2)) for k in range(N)]
stored = publish_all(w, evs)
assert stored == N, stored

def req_bytes(filters):
    """bytes of the EVENT messages a REQ returns (one page)"""
    w.send(["REQ", "r", *filters]); nb = 0; n = 0; last = None
    while True:
        m = w.recv(20)
        if m is None or (m[0] == "EOSE" and m[1] == "r"): break
        if m[0] == "EVENT": nb += len(json.dumps(m)); n += 1; last = m[2]["created_at"]
    w.send(["CLOSE", "r"])
    return nb, n, last

def full_replay():
    nb, until, total = 0, None, 0
    while True:
        f = {"limit": 500}
        if until is not None: f["until"] = until
        b, n, last = req_bytes([f])
        nb += b; total += n
        if n < 500: break
        until = last - 1            # timestamps unique enough at 3 s spacing
    return nb, total

def fetch_ids(ids):
    nb = 0
    ids = sorted(ids)
    for k in range(0, len(ids), 500):
        b, _, _ = req_bytes([{"ids": ids[k:k + 500]}]); nb += b
    return nb

full, got = full_replay()
print(f"N={N} events, frame limit {LIMIT}: full replay {full} bytes ({got} events)")
print("diff%  neg_bytes  rounds  fetch_bytes  sync_total  vs_full")
allit = items_of(evs)
for pct in (0, 1, 10, 100):
    miss = set(rng.sample(range(N), N * pct // 100))
    have = [x for k, x in enumerate(allit) if k not in miss]
    t = time.monotonic()
    res, err = sync(w, f"b{pct}", {}, have, "c", LIMIT)
    dt = time.monotonic() - t
    assert res, err
    assert len(res[1]) == len(miss), (len(res[1]), len(miss))
    fb = fetch_ids(res[1])
    tot = res[2] + fb
    print(f"{pct:>4}%  {res[2]:>9}  {res[3]:>6}  {fb:>11}  {tot:>10}  {tot / full:7.3f}  ({dt*1000:.0f} ms reconcile)")
r.stop()
