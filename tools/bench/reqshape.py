#!/usr/bin/env python3
"""reqshape.py PORT SCENARIO [BROWSE] [N] (env SHAPE=text: only those shapes): replay startup REQs one at a time
(no concurrency) against a running relay and report the service time per
filter shape: count, events, KB, p50 / p90 / sum ms. The sum column is how
much of a startup storm each shape costs; the storm itself adds queueing.
Shape = sorted filter keys, kinds count, authors bucket (1, 2-10, 11-100,
101+), limit or not."""
import json, os, socket, statistics, struct, sys, time, collections
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../tests"))
from ngtest import WS

port = int(sys.argv[1]); scen = sys.argv[2]
N = int(sys.argv[4]) if len(sys.argv) > 4 else 10**9
def bucket(n): return "1" if n == 1 else "2-10" if n <= 10 else "11-100" if n <= 100 else "101+"
def shape(f):
    parts = []
    for k in sorted(f):
        if k == "authors": parts.append(f"authors[{bucket(len(f[k]))}]")
        elif k == "limit": parts.append("limit")
        elif k == "kinds": parts.append(f"kinds{len(f[k])}")
        else: parts.append(k)
    return " ".join(parts)
reqs = []
for l in open(scen):
    for m in l.rstrip("\n").split("\t")[1:]:
        try: reqs.append(json.loads(m))
        except ValueError: pass
only = os.environ.get("SHAPE")             # replay only shapes containing this text
if only: reqs = [m for m in reqs if only in shape(m[2])]
reqs = reqs[:N]
ws = WS(port); ws.s.settimeout(60); ws.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)   # else Nagle + delayed ACK add 40 ms per REQ
st = collections.defaultdict(lambda: [0, 0, 0, []])
t_all = time.monotonic()
for i, m in enumerate(reqs):
    sub = f"s{i}"; f = m[2]
    t0 = time.perf_counter()
    ws.send(["REQ", sub] + m[2:])
    n = by = 0
    while True:
        r = ws.recv(timeout=60)
        if r is None: break
        if r[0] == "EVENT" and r[1] == sub: n += 1; by += len(json.dumps(r[2])); continue
        if r[0] in ("EOSE", "CLOSED") and r[1] == sub: break
    dt = (time.perf_counter() - t0) * 1000
    ws.send(["CLOSE", sub])
    s = st[shape(f)]; s[0] += 1; s[1] += n; s[2] += by; s[3].append(dt)
tot = sum(sum(v[3]) for v in st.values())
print(f"{len(reqs)} REQs sequential in {time.monotonic() - t_all:.1f} s; service sum {tot:.0f} ms")
print(f"{'shape':44s} {'n':>5s} {'ev/req':>7s} {'KB/req':>7s} {'p50':>7s} {'p90':>7s} {'sum ms':>8s} {'share':>6s}")
for k, v in sorted(st.items(), key=lambda kv: -sum(kv[1][3])):
    d = sorted(v[3])
    print(f"{k:44s} {v[0]:5d} {v[1]/v[0]:7.1f} {v[2]/v[0]/1024:7.1f} {d[len(d)//2]:7.2f} {d[int(len(d)*.9)]:7.2f} {sum(d):8.0f} {100*sum(d)/tot:5.1f}%")
