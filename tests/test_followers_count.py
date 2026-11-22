#!/usr/bin/env python3
"""NIP-45 follower counts from the follow_edge projection: COUNT and the
HLL COUNT of {"kinds":[3],"#p":[<pk>]} give exactly the generic (event
scan) answer: replaced and deleted contact lists drop out, a pubkey named
twice in one list counts once, a list naming an uppercase pubkey does not count; other
filter shapes take the generic path; the projection path is used only when
projections are on (fast_counts in the stop stats). Prints the latency of
both paths."""
import os, re, sqlite3, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary

X, Y = Key(), Key()
N = int(os.environ.get("NG_FOLLOWERS", "1200"))
now = int(time.time()) - 1000
r = Relay("projections = 1\nquery_cache_mb = 0\n")   # this test measures the projection path itself
ws = WS(r.port)
def pub_many(evs):
    for i in range(0, len(evs), 200):
        chunk = evs[i:i + 200]
        ws.send(*[["EVENT", e] for e in chunk])
        got = 0
        while got < len(chunk):
            m = ws.recv(10)
            assert m is not None, "timeout"
            if m[0] == "OK": assert m[2], m; got += 1

fol = [Key() for _ in range(N)]
evs = []
for i, k in enumerate(fol):
    tags = [["p", X.pk]] + ([["p", Y.pk]] if i % 3 == 0 else []) + ([["p", X.pk]] if i % 50 == 0 else [])
    evs.append(k.ev("", 3, tags, now))
odd = Key(); evs.append(odd.ev("", 3, [["p", X.pk.upper()]], now))          # uppercase: not #p X
pub_many(evs)
# replacements and deletions
pub_many([fol[1].ev("", 3, [["p", Y.pk]], now + 10)])                          # unfollows X
pub_many([fol[2].ev("", 5, [["e", evs[2]["id"]]], now + 10)])                   # deletes its list
want_x = N - 2
want_y = sum(1 for i in range(N) if i % 3 == 0 or i == 1) - (1 if 2 % 3 == 0 else 0)

def settle(secs=15):
    """until the projector applied everything queued"""
    t0 = time.monotonic()
    while time.monotonic() - t0 < secs:
        db = sqlite3.connect(f"file:{r.db}?mode=ro", uri=True, timeout=10)
        try:
            ck = db.execute("SELECT applied_seq FROM projection_checkpoint WHERE projection = 'social'").fetchall()
            mx = db.execute("SELECT max(seq) FROM projection_outbox").fetchone()[0]
        finally: db.close()
        if ck and mx is not None and ck[0][0] >= mx: return True
        time.sleep(0.05)
    return False
check("projection caught up", settle())

def count(w, flt, hll=False):
    _, m = w.req("c", flt, verb="COUNT", timeout=20)
    return (m[2]["count"], m[2].get("hll")) if m and m[0] == "COUNT" else (None, None)

cx, hx = count(ws, {"kinds": [3], "#p": [X.pk]})
cy, hy = count(ws, {"kinds": [3], "#p": [Y.pk]})
check("COUNT followers of X exact (replaced, deleted, duplicate, uppercase)", cx == want_x, (cx, want_x))
check("COUNT followers of Y exact", cy == want_y, (cy, want_y))
check("HLL present for the single-#p follower filter", hx is not None and len(hx) == 512, hx and len(hx))
c2, _ = count(ws, {"kinds": [3], "#p": [X.pk], "since": 1})
check("since -> generic path, same answer", c2 == want_x, c2)
c3, _ = count(ws, {"kinds": [3], "#p": [X.pk, Y.pk]})
check("two #p values -> generic path (events matching either)", c3 == N - 1 - (1 if 2 % 3 == 0 else 0) + 0, c3)
_, m4 = ws.req("u", {"kinds": [3], "#p": [X.pk.upper()]}, verb="COUNT")
check("uppercase #p value: CLOSED invalid (NIP-01 #p values are lowercase hex)", m4 and m4[0] == "CLOSED", m4)

nf = Key(); pub_many([nf.ev("", 3, [["p", X.pk]], now + 20)])
c5, _ = count(ws, {"kinds": [3], "#p": [X.pk]})
check("read-your-writes: a new follower counts right after its OK", c5 == want_x + 1, c5)
pub_many([nf.ev("", 3, [], now + 30)])
c6, _ = count(ws, {"kinds": [3], "#p": [X.pk]})
check("... and an unfollow right after its OK", c6 == want_x, c6)
settle()

def lat(w, flt, n=20):
    t0 = time.perf_counter()
    for _ in range(n): count(w, flt)
    return (time.perf_counter() - t0) / n * 1000
fast_ms = lat(ws, {"kinds": [3], "#p": [X.pk]})
ws.close(); r.stop()
m = re.search(r"fast_counts=(\d+)", r.logtext())
check("projection path used (fast_counts)", m and int(m.group(1)) >= 20 + 2, m and m.group(0))

# the same database with projections off: the generic path must agree
g = Relay("projections = 0\nquery_cache_mb = 0\n", db=r.db); w = WS(g.port)
gx, ghx = count(w, {"kinds": [3], "#p": [X.pk]})
gy, ghy = count(w, {"kinds": [3], "#p": [Y.pk]})
check("generic COUNT agrees (X, Y)", (gx, gy) == (cx, cy), ((gx, gy), (cx, cy)))
check("generic HLL agrees (X, Y)", (ghx, ghy) == (hx, hy))
slow_ms = lat(w, {"kinds": [3], "#p": [X.pk]})
w.close(); g.stop()
m = re.search(r"fast_counts=(\d+)", g.logtext())
check("projections off: no projection reads", not m or int(m.group(1)) == 0, m and m.group(0))
print(f"   COUNT followers ({want_x}): projection {fast_ms:.2f} ms, generic {slow_ms:.2f} ms per request")
sys.exit(summary())
