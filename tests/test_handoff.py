#!/usr/bin/env python3
"""T05 (spec section 13): history and commits run concurrently; a REQ's
stored history and its live events meet at EOSE without a gap or an
overlap, and each filter of a multi-filter REQ keeps its own limit.
One publisher commits a stream of events (increasing created_at) while
subscribers open at staggered moments:
  "all": no limit (max_limit 500 applies to the history)
  "lim": [{A, limit 5}, {B, limit 7}] -> per author, history <= its limit
         and history + live is one contiguous newest-first run (no gap at
         the EOSE boundary). No event arrives in both
         the history and live (exactly once)."""
import os, random, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary

random.seed(5)
A, B = Key(), Key()
N = int(os.environ.get("HANDOFF_N", "3000"))
base = int(time.time()) - N - 100
evs = [(A if i % 2 == 0 else B).ev(f"handoff {i}", 1, [["t", "even" if i % 4 < 2 else "odd"]], base + i) for i in range(N)]
r = Relay(os.environ.get("HANDOFF_CONF", ""))
done = threading.Event()
accepted = []

def writer():
    w = WS(r.port)
    for i in range(0, N, 100):
        part = evs[i:i + 100]; w.send(*[["EVENT", e] for e in part]); want = {e["id"] for e in part}
        while want:
            m = w.recv(20)
            if m is None: break
            if m[0] == "OK" and m[1] in want:
                want.discard(m[1])
                if m[2]: accepted.append(m[1])
        time.sleep(0.02 + random.random() * 0.02)
    w.close(); done.set()

results = []

def subscriber(delay):
    time.sleep(delay)
    if done.is_set(): return
    w = WS(r.port)
    w.send(["REQ", "all", {"authors": [A.pk, B.pk]}], ["REQ", "lim", {"authors": [A.pk], "limit": 5}, {"authors": [B.pk], "limit": 7}],
           ["REQ", "tg", {"#t": ["even"]}])
    got = {"all": ([], []), "lim": ([], []), "tg": ([], [])}; eosed = set(); quiet = None
    while True:
        m = w.recv(0.5)
        if m is None:
            if done.is_set():
                if quiet is None: quiet = time.monotonic()
                elif time.monotonic() - quiet > 2: break
            continue
        quiet = None
        if m[0] == "EVENT" and m[1] in got: got[m[1]][1 if m[1] in eosed else 0].append(m[2])
        elif m[0] == "EOSE": eosed.add(m[1])
        elif m[0] in ("CLOSED", "NOTICE"): got.setdefault("err", m)
    w.close(); results.append((delay, got, eosed))

ths = [threading.Thread(target=writer)] + [threading.Thread(target=subscriber, args=(d,)) for d in
                                            sorted(random.random() * 1.2 for _ in range(24))]
for t in ths: t.start()
for t in ths: t.join(120)
check("publisher: every event accepted", len(accepted) == N, len(accepted))
check("subscribers opened while committing", len(results) >= 10, len(results))
by = {e["id"]: e for e in evs}
allids = set(accepted)
MAXLIM = 500                                       # max_limit: a REQ without limit gets the newest 500
bad = []; overlap = 0

def run_ok(tag, delay, hk, lk, lim, mine):
    """hk/lk: history/live events of one filter; mine: its committed events, oldest first"""
    global overlap
    hi, li = [e["id"] for e in hk], [e["id"] for e in lk]
    if len(hk) > lim: bad.append((tag, "over its limit", len(hk), lim))
    if len(hi) != len(set(hi)) or len(li) != len(set(li)): bad.append((tag, "duplicate within history or live", delay))
    overlap += len(set(hi) & set(li))              # exactly-once: no event in both the history and the live part
    got = set(hi) | set(li)
    want = {e["id"] for e in mine[-len(got):]} if got else set()
    if got != want: bad.append((tag, "gap at the EOSE boundary", delay, len(hk), len(lk), len(want - got)))
    if len(hk) < min(lim, len(mine) - len(lk)): bad.append((tag, "short history", delay, len(hk)))

for delay, got, eosed in results:
    if "err" in got: bad.append(("err", got["err"])); continue
    if eosed != {"all", "lim", "tg"}: bad.append(("no eose", eosed)); continue
    mine_all = sorted((by[i] for i in allids), key=lambda e: e["created_at"])
    run_ok("all", delay, got["all"][0], got["all"][1], MAXLIM, mine_all)
    run_ok("tag", delay, got["tg"][0], got["tg"][1], MAXLIM, [e for e in mine_all if e["tags"][0][1] == "even"])
    for k, lim in ((A, 5), (B, 7)):
        run_ok("lim/" + k.pk[:4], delay, [e for e in got["lim"][0] if e["pubkey"] == k.pk],
               [e for e in got["lim"][1] if e["pubkey"] == k.pk], lim, [e for e in mine_all if e["pubkey"] == k.pk])
check("history + live: no gap at EOSE, per-filter limits, each event at most once per side", not bad, bad[:5])
check("exactly-once: no event delivered in both history and live", overlap == 0, f"{overlap} duplicates over {len(results)} subscribers")
mid = [x for x in results if x[1]["all"][0] and x[1]["all"][1]]
check("some subscribers straddled the commit stream (history and live)", len(mid) >= 5, len(mid))
r.stop()
sys.exit(summary())
