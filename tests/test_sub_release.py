#!/usr/bin/env python3
"""T06 (spec section 13): CLOSE, a reused subscription id and a disconnect
suppress stale results and release upstream references.
Local: nothing arrives on a closed sub; a REQ reusing a sub id replaces it
(no event of the old filter after the new one starts, and live goes to the
new filter only); a disconnected subscriber costs nothing later.
Upstream: an on-demand fetch whose asking client CLOSEd, replaced its sub
or disconnected before the (slow) answer still stores the event but sends
it to nobody stale; the upstream fetch REQ is CLOSEd after its EOSE, and
after the fetch timeout when the source never answers."""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary
from fakeup import Upstream

A, B, C = Key(), Key(), Key()
now = int(time.time())

def drain(ws, secs=1.5):
    out = []; t0 = time.monotonic()
    while time.monotonic() - t0 < secs:
        m = ws.recv(0.3)
        if m: out.append(m)
    return out

def pub(port, evs):
    w = WS(port); w.send(*[["EVENT", e] for e in evs]); want = {e["id"] for e in evs}
    while want:
        m = w.recv(10)
        if m is None: break
        if m[0] == "OK": want.discard(m[1])
    w.close()

# ---- local -----------------------------------------------------------------
r = Relay("")
pub(r.port, [A.ev(f"a {i}", 1, [], now - 1000 + i) for i in range(400)] + [B.ev(f"b {i}", 1, [], now - 1000 + i) for i in range(3)])
ws = WS(r.port)
_, e = ws.req("c", {"authors": [A.pk], "limit": 1})
ws.send(["CLOSE", "c"])
pub(r.port, [A.ev("after close", 1, [])])
msgs = drain(ws)
check("CLOSE: nothing more on the closed sub", not [m for m in msgs if m[0] == "EVENT" and m[1] == "c"], msgs[:3])

ws.send(["REQ", "x", {"authors": [A.pk]}], ["REQ", "x", {"authors": [B.pk]}])   # replace before the first history is out
msgs = drain(ws)
ev = [m[2]["pubkey"] for m in msgs if m[0] == "EVENT" and m[1] == "x"]
first_b = ev.index(B.pk) if B.pk in ev else len(ev)
check("reused sub id: the new filter's history arrives", ev.count(B.pk) == 3, ev.count(B.pk))
check("reused sub id: no old-filter event once the new one started", A.pk not in ev[first_b:], (first_b, len(ev)))
pub(r.port, [A.ev("live a", 1, []), B.ev("live b", 1, [])])
msgs = drain(ws)
live = [m[2]["pubkey"] for m in msgs if m[0] == "EVENT" and m[1] == "x"]
check("reused sub id: live goes to the new filter only", live == [B.pk], live)

gone = [WS(r.port) for _ in range(50)]
for g in gone: g.send(["REQ", "s", {"authors": [A.pk], "limit": 1}])
time.sleep(0.5)
for g in gone: g.close()
time.sleep(0.5)
t0 = time.monotonic(); pub(r.port, [A.ev(f"after disconnect {i}", 1, []) for i in range(50)]); dt = time.monotonic() - t0
_, e = ws.req("p", {"limit": 1})
check("disconnected subscribers: relay serves on", e and e[0] == "EOSE" and dt < 5, dt)
ws.close(); r.stop()

# ---- upstream fetch --------------------------------------------------------
X1 = C.ev("fetched for a closed sub", 1, [], now - 50)
X2 = C.ev("fetched for a replaced sub", 1, [], now - 40)
X3 = C.ev("fetched for a gone client", 1, [], now - 30)
u = Upstream([X1, X2, X3]); u.delay["ngf"] = 1.0
cat = Relay(f"acquire = 1\nacquire_relay = {u.url}\nacquire_firehose = 0\nacquire_hinted_relays = 0\n"
            "acquire_reconnect_min_ms = 100\n")
t0 = time.monotonic()
while "acquire: connected to" not in cat.logtext() and time.monotonic() - t0 < 15: time.sleep(0.05)
w = WS(cat.port)
_, e = w.req("f1", {"ids": [X1["id"]]}); w.send(["CLOSE", "f1"])
time.sleep(1.6)                       # the next fetch waits for the upstream to answer the first
_, e = w.req("f2", {"ids": [X2["id"]]}); w.send(["REQ", "f2", {"authors": [B.pk]}])
g = WS(cat.port); g.req("f3", {"ids": [X3["id"]]}); g.close()
msgs = drain(w, 4)
stale = [m[2]["id"] for m in msgs if m[0] == "EVENT" and m[2]["id"] in (X1["id"], X2["id"], X3["id"])]
check("fetch answered after CLOSE / replace / disconnect: delivered to nobody stale", not stale, stale)
time.sleep(1.5)
have = [w.req("h", {"ids": [x["id"]]})[0] for x in (X1, X2, X3)]
check("the fetched events were still stored", all(len(h) == 1 for h in have), [len(h) for h in have])
nf = sum(1 for m in u.reqs() if m[1] == "ngf"); nc = sum(1 for m in u.msgs if m[0] == "CLOSE" and m[1] == "ngf")
check("every upstream fetch REQ closed after its EOSE (refs released)", nf >= 2 and nc >= nf, (nf, nc))
w.close(); cat.stop()

u2 = Upstream([X1]); u2.mute.add("ngf")
cat = Relay(f"acquire = 1\nacquire_relay = {u2.url}\nacquire_firehose = 0\nacquire_hinted_relays = 0\n"
            "acquire_reconnect_min_ms = 100\n")
t0 = time.monotonic()
while "acquire: connected to" not in cat.logtext() and time.monotonic() - t0 < 15: time.sleep(0.05)
w = WS(cat.port); w.req("m", {"ids": [X1["id"]]}); w.close()
t0 = time.monotonic()
while time.monotonic() - t0 < 25 and not any(m[0] == "CLOSE" and m[1] == "ngf" for m in u2.msgs): time.sleep(0.2)
check("a source that never answers: fetch REQ closed after the timeout", any(m[0] == "CLOSE" and m[1] == "ngf" for m in u2.msgs),
      round(time.monotonic() - t0, 1))
cat.stop()
check("stats: the timeout counted", re.search(r"fetch_timeouts=[1-9]", cat.logtext()) is not None)
sys.exit(summary())
