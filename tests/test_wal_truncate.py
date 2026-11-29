#!/usr/bin/env python3
"""The WAL a burst leaves behind is truncated once writes go idle, and
everything acknowledged before stays readable after a restart."""
import os, sys, threading, time
sys.path.insert(0, os.path.dirname(__file__))
from ngtest import Key, WS, Relay, check, summary

r = Relay(env={"NG_CKPT_IDLE_MS": "1500"})
wal = r.db + "-wal"
keys = [Key() for _ in range(4)]
acked = []; lock = threading.Lock()

def pub(k, n0):
    w = WS(r.port)
    for b in range(0, 1500, 50):
        batch = [k.ev(f"w{n0 + b + i} " + "x" * 200, 1, [["t", "walt"]]) for i in range(50)]
        w.send(*[["EVENT", e] for e in batch])
        for _ in batch:
            m = w.recv(30)
            if m and m[0] == "OK" and m[2]:
                with lock: acked.append(m[1])

peak = 0
ts = [threading.Thread(target=pub, args=(k, i * 100000)) for i, k in enumerate(keys)]
for t in ts: t.start()
while any(t.is_alive() for t in ts):
    if os.path.exists(wal): peak = max(peak, os.path.getsize(wal))
    time.sleep(0.05)
for t in ts: t.join()
if os.path.exists(wal): peak = max(peak, os.path.getsize(wal))
check("burst acknowledged", len(acked) == 6000, len(acked))
check("burst grew the WAL past 4 MiB", peak > 4 << 20, peak)

deadline = time.monotonic() + 20; size = None
while time.monotonic() < deadline:
    size = os.path.getsize(wal) if os.path.exists(wal) else 0
    if size == 0: break
    time.sleep(0.25)
check("WAL truncated to 0 bytes after going idle", size == 0, size)

w = WS(r.port); k = Key()
m = w.publish(k.ev("after idle", 1, [["t", "walt"]]))
check("a publish after the truncate is acknowledged", m and m[0] == "OK" and m[2], m)
evs, end = w.req("c", {"#t": ["walt"]}, verb="COUNT")
check("every event readable after the truncate", end and end[0] == "COUNT" and end[2]["count"] == 6001, end)
r.stop(); r.start()
w = WS(r.port)
evs, end = w.req("c2", {"#t": ["walt"]}, verb="COUNT")
check("every event readable after a restart", end and end[0] == "COUNT" and end[2]["count"] == 6001, end)
r.stop()
check("no SQL errors logged", "SQL error" not in r.logtext(), r.logtext()[-300:])
summary()
