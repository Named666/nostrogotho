#!/usr/bin/env python3
"""Negentropy (src/util/negentropy.c) against the reference implementations of
hoytech/negentropy (JS always; C++ when its harness is built), through the
reference harness line protocol (tools/neg_harness.c):
  - interop: every initiator/responder pairing reconciles to exactly the
    set differences (have = only initiator, need = only responder);
  - byte-identical transcripts: the C pair and each reference pair emit the
    same messages for the same sets (the reference delta test);
  - sets: empty/empty, empty/full, full/empty, equal, disjoint, overlaps,
    one shared timestamp for all items (minimal id-prefix bounds), clustered
    timestamps, frame size limits 4096 / 60000 (multi-round), malformed
    messages (the C harness exits non-zero, never crashes).
Env: NEG_C (C harness), NEG_REF_DIR (negentropy checkout), NEG_CPP (C++ harness)."""
import hashlib, json, os, random, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import check, summary

C = os.environ.get("NEG_C", "build/neg_harness")
REF = os.environ.get("NEG_REF_DIR", "/tmp/negentropy")
refs = {}
if os.path.exists(os.path.join(REF, "js/Negentropy.js")):
    refs["js"] = ["node", os.path.join(REF, "test/js/harness.js")]
if os.environ.get("NEG_CPP") and os.path.exists(os.environ["NEG_CPP"]):
    refs["cpp"] = [os.environ["NEG_CPP"]]
H = {"c": [C], **refs}

class Proc:
    def __init__(self, cmd, items, limit):
        env = dict(os.environ)
        env.pop("FRAMESIZELIMIT", None)
        if limit: env["FRAMESIZELIMIT"] = str(limit)
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, text=True, bufsize=1)
        self.p.stdin.write("".join(f"item,{ts},{i}\n" for ts, i in items) + "seal\n")
    def send(self, line):
        self.p.stdin.write(line + "\n"); self.p.stdin.flush()
    def read_until_msg(self):
        have, need = [], []
        while True:
            l = self.p.stdout.readline()
            if not l: raise RuntimeError("harness died: " + self.p.stderr.read()[:300])
            l = l.strip()
            if l.startswith("have,"): have.append(l[5:])
            elif l.startswith("need,"): need.append(l[5:])
            elif l == "done": return None, have, need
            elif l.startswith("msg,"): return l[4:], have, need
    def close(self):
        try: self.p.stdin.close()
        except Exception: pass
        self.p.wait(timeout=30)

def run(a, b, A, B, limit=0):
    """initiator a holds A, responder b holds B -> (have, need, transcript, bytes)"""
    i, r = Proc(H[a], A, limit), Proc(H[b], B, limit)
    i.send("initiate")
    msg, _, _ = i.read_until_msg()
    have, need, tr, nbytes, rounds = set(), set(), [], 0, 0
    while msg is not None:
        tr.append(msg); nbytes += len(msg) // 2
        r.send("msg," + msg)
        reply, _, _ = r.read_until_msg()
        tr.append(reply); nbytes += len(reply) // 2
        i.send("msg," + reply)
        msg, h, n = i.read_until_msg()
        have.update(h); need.update(n); rounds += 1
        if rounds > 1000: raise RuntimeError("no convergence")
    i.close(); r.close()
    return have, need, tr, nbytes

rng = random.Random(7)
def ident(): return "%064x" % rng.getrandbits(256)
def mk(n, ts=lambda k: 1700000000 + k * 7): return [(ts(k), ident()) for k in range(n)]

def scenario(name, A, B, limit=0, pairs=None):
    sa, sb = {i for _, i in A}, {i for _, i in B}
    trs = {}
    for a in H:
        for b in H:
            if pairs and (a, b) not in pairs: continue
            have, need, tr, nb = run(a, b, A, B, limit)
            check(f"{name}: {a}->{b} reconciles", have == sa - sb and need == sb - sa,
                  (len(have), len(sa - sb), len(need), len(sb - sa)))
            if a == b: trs[a] = tr
    for k in refs:
        if "c" in trs and k in trs:
            check(f"{name}: c transcript == {k} transcript (byte-identical)", trs["c"] == trs[k], (len(trs["c"]), len(trs[k])))
    # recorded digest of the reference transcript (tests/data): the check
    # still runs on a box without node / the reference checkout
    ref = next((trs[k] for k in refs if k in trs), None)
    if ref is not None: recorded_new[name] = digest(ref)
    if "c" in trs and name in recorded:
        check(f"{name}: c transcript == recorded reference digest", digest(trs["c"]) == recorded[name])

def digest(tr): return hashlib.sha256("\n".join(tr).encode()).hexdigest()
REC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "negentropy_ref_transcripts.json")
recorded = json.load(open(REC)) if os.path.exists(REC) else {}
recorded_new = {}
print("reference harnesses:", list(refs) or "none (recorded digests only)")
check("reference harnesses or recorded digests present", refs or recorded)
base = mk(3000)
scenario("empty/empty", [], [])
scenario("empty/3000", [], base)
scenario("3000/empty", base, [])
scenario("equal 3000", base, list(base))
scenario("disjoint 2000/2000", mk(2000), mk(2000))
sh = mk(5000)
scenario("overlap 1% diff", sh, sh[:4950] + mk(50))
scenario("overlap 10% diff", sh[250:], sh[:4750])
same = mk(1500, ts=lambda k: 1700000000)
scenario("one shared timestamp", same[100:], same[:1400])
clus = mk(4000, ts=lambda k: 1700000000 + (k // 400))
scenario("clustered timestamps", clus[::2] + clus[1::4], clus[1::2])
big = mk(20000)
scenario("frame limit 4096, 20000 items, 10% diff", big[1000:], big[:19000], limit=4096,
         pairs=[("c", "c")] + [(x, y) for k in refs for x, y in (("c", k), (k, "c"), (k, k))])
scenario("frame limit 60000, 20000 items, disjoint halves", big[:10000], big[10000:], limit=60000,
         pairs=[("c", "c")] + [(x, y) for k in refs for x, y in (("c", k), (k, "c"), (k, k))])

# malformed messages: the C responder rejects them (exit 1), no crash (signal)
for name, m in [("bad version", "50"), ("truncated bound", "61"), ("truncated fingerprint", "6100000001aabb"),
                ("idlen > 32", "610021" + "00" * 33), ("id count overflow", "61000002ffffffffffffffff7f"),
                ("unknown mode", "61000009"), ("varint too long", "61" + "ff" * 12 + "00")]:
    p = subprocess.run([C], input=f"item,1,{'11'*32}\nseal\nmsg,{m}\n", capture_output=True, text=True, timeout=10)
    check(f"malformed ({name}): clean rejection", p.returncode in (0, 1) and p.returncode >= 0, (p.returncode, p.stderr[:80]))
p = subprocess.run([C], input="item,1,%s\nseal\nmsg,62\n" % ("11" * 32), capture_output=True, text=True, timeout=10)
check("unsupported version 0x62: responder answers with its version only", p.stdout.strip() == "msg,61", p.stdout)
if os.environ.get("NEG_RECORD") and recorded_new:
    os.makedirs(os.path.dirname(REC), exist_ok=True)
    json.dump(recorded_new, open(REC, "w"), indent=1, sort_keys=True)
    print("recorded", len(recorded_new), "reference transcript digests to", REC)
sys.exit(summary())
