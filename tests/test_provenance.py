#!/usr/bin/env python3
"""T04 (spec section 13): three upstreams deliver the same event; the catcher
keeps exactly one event row, one event_source row per upstream, and live
subscribers see one EVENT (duplicates add provenance, never a dispatch).
Also: an event a local client already published, then seen on the
upstreams, is not dispatched again; history from three upstreams likewise."""
import os, sqlite3, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary

ups = [Relay("") for _ in range(3)]
k = Key(); now = int(time.time())

def db_q(relay, sql, args=()):
    db = sqlite3.connect(f"file:{relay.db}?mode=ro", uri=True, timeout=10)
    try: return db.execute(sql, args).fetchall()
    finally: db.close()

def until(fn, secs=20):
    t0 = time.monotonic()
    while time.monotonic() - t0 < secs:
        v = fn()
        if v: return v
        time.sleep(0.2)
    return fn()

def pub_all(e):
    for u in ups:
        w = WS(u.port); m = w.publish(e); w.close()
        assert m and m[2] is True, m

hist = k.ev("history on all three", 1, [], now - 600)
pub_all(hist)
conf = ("acquire = 1\nacquire_firehose = 1\nacquire_fetch_misses = 0\nacquire_relays = " +
        ",".join(u.url for u in ups) + "\nacquire_reconnect_min_ms = 100\nacquire_reconnect_max_ms = 1000\n")
cat = Relay(conf)
src_rows = lambda eid: db_q(cat, "SELECT count(*) FROM event_source WHERE event_id = ?", (bytes.fromhex(eid),))[0][0]
ev_rows = lambda eid: db_q(cat, "SELECT count(*) FROM event WHERE id = ?", (bytes.fromhex(eid),))[0][0]
check("history: one row, three provenance rows", until(lambda: src_rows(hist["id"]) == 3) and ev_rows(hist["id"]) == 1,
      (ev_rows(hist["id"]), src_rows(hist["id"])))
time.sleep(1)                                      # all three live streams are past EOSE

sub = WS(cat.port); old, eose = sub.req("live", {"authors": [k.pk]})
check("subscriber saw the history once", eose is not None and [x["id"] for x in old] == [hist["id"]], len(old))

def live_count(eid, secs=4):
    n = 0; t0 = time.monotonic()
    while time.monotonic() - t0 < secs:
        m = sub.recv(0.5)
        if m and m[0] == "EVENT" and m[1] == "live" and m[2]["id"] == eid: n += 1
    return n

e = k.ev("live on all three", 1, [])
pub_all(e)
n = live_count(e["id"])
check("live: the subscriber got exactly one EVENT", n == 1, n)
check("live: one event row", ev_rows(e["id"]) == 1)
check("live: one provenance row per upstream", until(lambda: src_rows(e["id"]) == 3), src_rows(e["id"]))

# a local client publishes first; the upstream copies only add provenance
e2 = k.ev("local first", 1, [])
w = WS(cat.port); m = w.publish(e2); w.close()
check("local publish accepted", m and m[2] is True, m)
pub_all(e2)
n = live_count(e2["id"])
check("local first: one EVENT despite three upstream copies", n == 1, n)
check("local first: upstream copies recorded as provenance", until(lambda: src_rows(e2["id"]) == 3), src_rows(e2["id"]))
check("local first: one event row", ev_rows(e2["id"]) == 1)
rows = db_q(cat, "SELECT count(*), count(DISTINCT id) FROM event")[0]
check("no duplicate rows anywhere", rows[0] == rows[1] == 3, rows)
sub.close(); cat.stop()
for u in ups: u.stop()
sys.exit(summary())
