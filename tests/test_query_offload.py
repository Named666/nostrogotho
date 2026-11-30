#!/usr/bin/env python3
"""Wrong-case tests for the stored phase on the query threads
(docs/FAIRNESS.md): the shard worker registers the subscription as pending
and keeps serving other connections; the connection's later messages wait;
live matches are held until EOSE and those already in the stored answer
(seq <= its snapshot) are dropped.

NG_TEST_QUERY_SLEEP_MS makes REQs whose id starts with "ngtest-slow" sleep
half before and half inside their read snapshot, so live events, deletes,
CLOSE, a replacing REQ and a disconnect race the stored phase on purpose.
One worker (every connection on the same shard) and two query threads."""
import os, socket, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary, until

SLEEP = 1200
HELD = 100
r = Relay("workers = 1\nquery_threads = 2\n", env={"NG_TEST_QUERY_SLEEP_MS": str(SLEEP), "NG_TEST_HELD_MAX": str(HELD)})
k = Key()
now = int(time.time())
pubws = WS(r.port)


def pub(e):
    m = pubws.publish(e)
    assert m and m[0] == "OK" and m[2], m
    return e


def drain(ws, secs):
    out, t0 = [], time.monotonic()
    while time.monotonic() - t0 < secs:
        m = ws.recv(0.1)
        if m is not None: out.append(m)
    return out


base = [pub(k.ev(f"old{i}", 1, [["t", "off"]], now - 100 + i)) for i in range(5)]
# 1. exactly once, stored before EOSE before live: one event lands in the
#    pre-snapshot window (stored, its broadcast held and dropped), one inside
#    the snapshot (live after EOSE), one after the stored phase (live)
ws = WS(r.port)
ws.send(["REQ", "ngtest-slow-a", {"kinds": [1], "#t": ["off"]}])
time.sleep(SLEEP / 4000)
pre = pub(k.ev("pre", 1, [["t", "off"]], now - 50))
time.sleep(SLEEP / 2000)
mid = pub(k.ev("mid", 1, [["t", "off"]], now - 40))
msgs = []
end = until(lambda: (msgs.extend(drain(ws, 0.2)), any(m[0] == "EOSE" for m in msgs))[1], 10)
post = pub(k.ev("post", 1, [["t", "off"]], now - 30))
msgs += drain(ws, 0.8)
seq = [(m[0], m[2]["id"] if m[0] == "EVENT" else None) for m in msgs if m[1] == "ngtest-slow-a"]
ids = [i for t, i in seq if t == "EVENT"]
eose_at = [t for t, _ in seq].index("EOSE") if end else -1
stored, live = ids[:eose_at], [i for t, i in seq[eose_at + 1:] if t == "EVENT"]
check("pending sub: EOSE arrives", end)
check("pending sub: every event exactly once", sorted(ids) == sorted(e["id"] for e in base + [pre, mid, post]),
      (len(ids), len(set(ids))))
check("pending sub: pre-snapshot event is stored (before EOSE), not repeated live", pre["id"] in stored and pre["id"] not in live)
check("pending sub: event committed inside the snapshot comes live, after EOSE", mid["id"] in live and mid["id"] not in stored)
check("pending sub: later event comes live", post["id"] in live)
check("pending sub: stored part newest first", stored == [e["id"] for e in sorted(base + [pre], key=lambda e: (-e["created_at"], e["id"]))])
ws.close()

# 2. another connection on the same worker is not blocked by the slow REQ
slow = WS(r.port)
slow.send(["REQ", "ngtest-slow-b", {"kinds": [1]}])
time.sleep(0.1)
other = WS(r.port)
t0 = time.monotonic()
evs, e2 = other.req("fast", {"kinds": [1], "limit": 3})
dt = time.monotonic() - t0
check("same worker: a quick REQ is answered while a slow one runs", e2 and e2[0] == "EOSE" and len(evs) == 3 and dt < SLEEP / 2000, f"{dt * 1000:.0f} ms")
t0 = time.monotonic()
m = other.publish(k.ev("during", 1, [], now - 20))
dt = time.monotonic() - t0
check("same worker: an EVENT is acknowledged while a slow REQ runs", m and m[0] == "OK" and m[2] and dt < SLEEP / 2000, f"{dt * 1000:.0f} ms")
check("slow REQ still completes", any(x[0] == "EOSE" and x[1] == "ngtest-slow-b" for x in drain(slow, 2.5)))
slow.close(); other.close()

# 3. the connection's later messages wait for its query, in order: CLOSE of
#    the pending sub (no live events after its EOSE), an EVENT (its OK after
#    the EOSE), then a quick REQ
ws = WS(r.port)
ev = k.ev("own", 1, [["t", "own"]], now - 10)
ws.send(["REQ", "ngtest-slow-c", {"kinds": [1], "#t": ["own"]}], ["CLOSE", "ngtest-slow-c"], ["EVENT", ev],
        ["REQ", "q", {"ids": [ev["id"]]}])
msgs = drain(ws, SLEEP / 1000 + 1.5)
kinds = [(m[0], m[1]) for m in msgs]
check("order: EOSE of the slow REQ first", kinds and kinds[0] == ("EOSE", "ngtest-slow-c"), kinds[:4])
check("order: CLOSE honoured (no live event for the closed sub)", ("EVENT", "ngtest-slow-c") not in kinds)
check("order: OK after the EOSE", ("OK", ev["id"]) in kinds and kinds.index(("OK", ev["id"])) > 0)
check("order: the next REQ gets the event (stored, or live once committed)", ("EVENT", "q") in kinds and ("EOSE", "q") in kinds)
ws.close()

# 4. the same id again while pending: the second REQ replaces the first
ws = WS(r.port)
ws.send(["REQ", "ngtest-slow-d", {"kinds": [1], "#t": ["off"]}], ["REQ", "ngtest-slow-d", {"kinds": [7]}])
msgs = drain(ws, SLEEP / 500 + 1)
eoses = [m for m in msgs if m[0] == "EOSE" and m[1] == "ngtest-slow-d"]
pub(k.ev("+", 7, [], now - 5)); pub(k.ev("t1", 1, [["t", "off"]], now - 4))
live = [m[2]["kind"] for m in drain(ws, 0.8) if m[0] == "EVENT" and m[1] == "ngtest-slow-d"]
check("replace while pending: both answered with EOSE", len(eoses) == 2, len(eoses))
check("replace while pending: live follows the second filter only", live == [7], live)
ws.close()

# 5. a delete committed inside the snapshot: the stored answer is the
#    snapshot's (the event, once); the next REQ no longer returns it
#    (deletions are not fanned out live, with or without query threads)
victim = pub(k.ev("victim", 1, [["t", "del"]], now - 3))
ws = WS(r.port)
ws.send(["REQ", "ngtest-slow-e", {"#t": ["del"]}])
time.sleep(SLEEP * 0.75 / 1000)
d = pub(k.ev("", 5, [["e", victim["id"]]], now - 2))
msgs = drain(ws, SLEEP / 1000 + 1)
seq = [(m[0], "victim" if m[0] == "EVENT" and m[2]["id"] == victim["id"] else None) for m in msgs if m[1] == "ngtest-slow-e"]
check("delete inside the snapshot: the snapshot's answer (event once, then EOSE)", seq == [("EVENT", "victim"), ("EOSE", None)], seq)
evs, _ = WS(r.port).req("after", {"#t": ["del"]})
check("delete: gone for the next REQ", not evs)
ws.close()

# 6. COUNT goes through the query threads too
_, c = WS(r.port).req("c", {"kinds": [1], "#t": ["off"]}, verb="COUNT")
check("COUNT answered", c and c[0] == "COUNT" and c[2]["count"] == 9, c)

# 6b. a burst across the snapshot boundary, with a limit: what arrives is a
#     gap-free newest suffix of the burst, no event twice, the stored part
#     newest first (at most `limit`), the live part in commit order
N, LIM = 60, 3
burst = [k.ev(f"b{i}", 1, [["t", "burst"]], now + i) for i in range(N)]
ws = WS(r.port)
ws.send(["REQ", "ngtest-slow-burst", {"kinds": [1], "#t": ["burst"], "limit": LIM}])
t0 = time.monotonic()
for e in burst:            # spread over the whole stored phase (before, inside, after)
    pub(e)
    time.sleep(max(0, (SLEEP * 1.4 / 1000) / N - 0.001))
msgs = drain(ws, 1.0)
seq = [(m[0], m[2]["id"] if m[0] == "EVENT" else None) for m in msgs if m[1] == "ngtest-slow-burst"]
kinds = [t for t, _ in seq]
ok_eose = kinds.count("EOSE") == 1
ei = kinds.index("EOSE") if ok_eose else len(seq)
stored = [i for t, i in seq[:ei] if t == "EVENT"]
live = [i for t, i in seq[ei + 1:] if t == "EVENT"]
pos = {e["id"]: n for n, e in enumerate(burst)}
got = sorted(pos[i] for i in stored + live)
check("burst: one EOSE", ok_eose, kinds[:8])
check("burst: no event twice", len(got) == len(set(got)), got)
check("burst: what arrived is a gap-free newest suffix", got == list(range(N - len(got), N)) and len(got) >= N - 30, got)
check("burst: stored part newest first, at most limit", len(stored) <= LIM and [pos[i] for i in stored] == sorted((pos[i] for i in stored), reverse=True), [pos[i] for i in stored])
check("burst: live part in commit order, all after the stored ones",
      [pos[i] for i in live] == sorted(pos[i] for i in live) and (not stored or not live or min(pos[i] for i in live) > max(pos[i] for i in stored)), [pos[i] for i in live])
check("burst: some events came live and some were held across EOSE", live and stored, (len(stored), len(live)))
ws.close()

# 6c. more live matches than a pending subscription may hold: the
#     subscription is closed with a reason (never a silent gap); the
#     connection keeps working
over = [k.ev(f"o{i}", 1, [["t", "over"]], now + i) for i in range(HELD + 20)]
ws = WS(r.port)
ws.send(["REQ", "ngtest-slow-over", {"kinds": [1], "#t": ["over"], "limit": 1}])
time.sleep(SLEEP / 2000 + 0.1)          # inside the snapshot: all of these are held
for e in over: pubws.send(["EVENT", e])
oks, t0 = 0, time.monotonic()
while oks < len(over) and time.monotonic() - t0 < 10:
    oks += sum(1 for m in drain(pubws, 0.1) if m[0] == "OK")
msgs = drain(ws, SLEEP / 1000 + 0.5)
mine = [m for m in msgs if m[1] == "ngtest-slow-over"]
closed = [m for m in mine if m[0] == "CLOSED"]
check("held overflow: CLOSED with a reason", closed and "subscribe again" in closed[0][2], [m[0] for m in mine][-3:])
check("held overflow: nothing delivered live after it", not closed or mine.index(closed[0]) == len(mine) - 1)
evs, e = ws.req("after-over", {"kinds": [1], "#t": ["over"], "limit": 5})
check("held overflow: the connection still serves", e and e[0] == "EOSE" and len(evs) == 5)
ws.close()

# 7. disconnect while the query runs (and with messages parked behind it)
for i in range(5):
    s = WS(r.port)
    s.send(["REQ", f"ngtest-slow-x{i}", {"kinds": [1]}], ["REQ", "y", {"kinds": [1]}], ["CLOSE", "y"])
    s.s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\x01\x00\x00\x00\x00\x00\x00\x00")
    s.close()
time.sleep(SLEEP / 1000 + 0.5)
evs, e = WS(r.port).req("alive", {"kinds": [1], "limit": 1})
check("disconnects mid-query: relay still serves", e and e[0] == "EOSE" and len(evs) == 1)
r.stop()
check("clean shutdown", r.p.returncode == 0, r.p.returncode)
# the same cases with every connection demoted to the heavy pool after its
# first query (heavy threads, nice 10, work-conserving fallback)
if not os.environ.get("NG_TEST_QUERY_HEAVY_US"):
    import subprocess
    p = subprocess.run([sys.executable, __file__], env=dict(os.environ, NG_TEST_QUERY_HEAVY_US="0"),
                       capture_output=True, text=True, timeout=300)
    last = (p.stdout.strip().splitlines() or [""])[-1]
    check("all-heavy rerun: every case passes", p.returncode == 0, last)
sys.exit(summary())
