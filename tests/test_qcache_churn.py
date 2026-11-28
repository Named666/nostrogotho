#!/usr/bin/env python3
"""Cached-reply lifetime under churn (regression for the qcache hit-path
use-after-free, ad6e70f). The outbox batches the body references of queued
EVENT sends; a hit that dropped its entry reference first could free the
bodies of an entry that a concurrent publish had made stale (or the LRU had
evicted) before the references were taken, and the loop then framed freed
memory: short frames, another event's bytes. Here a 1 MiB cache, a steady
publisher (every write makes the kind-1 entries stale) and many readers
repeating the same few REQs keep entries being filled, hit and replaced at
once. Every EVENT a reader receives must parse, re-hash to its id and match
the filter; under ASan/TSan the freed-memory access itself is reported
(the gate runs this suite there). Plain builds see the corrupt frames."""
import hashlib, json, os, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary

DUR = float(os.environ.get("CHURN_SECS", "8"))
K = [Key() for _ in range(4)]
now = int(time.time())
r = Relay("query_cache_mb = 1\n")
seed = WS(r.port)
for i in range(60):
    e = K[i % 4].ev(f"seed {i} " + "x" * 1500, 1, [["t", "c"]], now - 5000 + i)
    m = seed.publish(e); assert m and m[2], m
stop = threading.Event()
bad = []; counts = {"reqs": 0, "events": 0, "pub": 0}; lock = threading.Lock()

def rehash(e):
    ser = json.dumps([0, e["pubkey"], e["created_at"], e["kind"], e["tags"], e["content"]], separators=(",", ":"), ensure_ascii=False)
    return hashlib.sha256(ser.encode()).hexdigest() == e["id"]

def publisher():
    w = WS(r.port); k = Key(); n = 0
    while not stop.is_set():
        m = w.publish(k.ev(f"live {n} " + "y" * 800, 1, [["t", "c"]], now - 1000 + n))
        n += 1
        if m and m[2]:
            with lock: counts["pub"] += 1
        time.sleep(0.003)
    w.close()

def reader(idx):
    try: w = WS(r.port)
    except OSError as ex: bad.append(("connect", str(ex))); return
    filters = [{"kinds": [1], "limit": 30}, {"kinds": [1], "authors": [K[idx % 4].pk], "limit": 12},
               {"kinds": [1], "#t": ["c"], "limit": 20}]
    n = 0
    while not stop.is_set():
        f = filters[n % 3]; sub = f"s{idx}.{n}"; n += 1
        try:
            evs, end = w.req(sub, f, timeout=15)
        except ValueError as ex:             # a frame that is not JSON
            bad.append(("corrupt frame", str(ex)[:80])); return
        try: w.send(["CLOSE", sub])
        except OSError: return
        if not end or end[0] != "EOSE": bad.append(("no EOSE", end)); return
        if len(evs) > f["limit"]: bad.append(("over limit", len(evs), f["limit"]))
        for e in evs:
            if not rehash(e): bad.append(("id does not re-hash", e.get("id"))); break
            if e["kind"] != 1 or ("authors" in f and e["pubkey"] not in f["authors"]):
                bad.append(("event does not match the filter", f)); break
        with lock: counts["reqs"] += 1; counts["events"] += len(evs)

ths = [threading.Thread(target=publisher)] + [threading.Thread(target=reader, args=(i,)) for i in range(16)]
for t in ths: t.start()
time.sleep(DUR); stop.set()
for t in ths: t.join(60)
check("readers ran many REQs while entries churned", counts["reqs"] > 500 and counts["pub"] > 100, counts)
check("every received event parses, re-hashes and matches its filter", not bad, bad[:5])
r.stop()
log = r.logtext()
import re
m = re.search(r"qcache: hits=(\d+) coalesced=(\d+) misses=(\d+) cold=(\d+) big=(\d+) stale=(\d+) bypass=(\d+) evictions=(\d+)", log)
check("the cache really hit and went stale during the run", m and int(m.group(1)) > 50 and int(m.group(6)) > 20, m and m.group(0))
check("no sanitizer report / crash in the relay log", "Sanitizer" not in log and "runtime error" not in log, log[-300:])
sys.exit(summary())
