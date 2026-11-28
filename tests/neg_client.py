"""NIP-77 client helpers for tests and benches: a negentropy initiator
process (build/neg_harness or the hoytech/negentropy JS reference harness)
driven over a relay WebSocket (ngtest.WS)."""
import json, os, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
C = os.environ.get("NEG_C", os.path.join(ROOT, "build/neg_harness"))
REF = os.environ.get("NEG_REF_DIR", "/tmp/negentropy")
INITIATORS = {"c": [C]}
if os.path.exists(os.path.join(REF, "test/js/harness.js")):
    INITIATORS["js"] = ["node", os.path.join(REF, "test/js/harness.js")]

class Init:
    """A negentropy initiator process speaking the reference harness protocol."""
    def __init__(self, cmd, items, limit=0):
        env = dict(os.environ); env.pop("FRAMESIZELIMIT", None)
        if limit: env["FRAMESIZELIMIT"] = str(limit)
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, text=True, bufsize=1)
        self.p.stdin.write("".join(f"item,{ts},{i}\n" for ts, i in items) + "seal\n"); self.p.stdin.flush()
    def cmd(self, line):
        self.p.stdin.write(line + "\n"); self.p.stdin.flush()
        have, need = [], []
        while True:
            l = self.p.stdout.readline()
            if not l: raise RuntimeError("initiator died: " + self.p.stderr.read()[:300])
            l = l.strip()
            if l.startswith("have,"): have.append(l[5:])
            elif l.startswith("need,"): need.append(l[5:])
            elif l == "done": return None, have, need
            elif l.startswith("msg,"): return l[4:], have, need
    def close(self):
        try: self.p.stdin.close()
        except Exception: pass
        try: self.p.wait(timeout=30)
        except Exception: self.p.kill()

def recv_sub(w, sub, timeout=10):
    while True:
        m = w.recv(timeout)
        if m is None: return None
        if m[0] in ("NEG-MSG", "NEG-ERR") and m[1] == sub: return m
        if m[0] == "NOTICE": return m

def sync(w, sub, flt, items, who="c", limit=0):
    """-> (have, need, wire bytes both ways, rounds) or (None, err message)"""
    ini = Init(INITIATORS[who], items, limit)
    try:
        msg, _, _ = ini.cmd("initiate")
        out = ["NEG-OPEN", sub, flt, msg]
        have, need, nbytes, rounds = set(), set(), 0, 0
        while True:
            t = json.dumps(out); nbytes += len(t); w.send_raw(t)
            m = recv_sub(w, sub)
            if m is None or m[0] != "NEG-MSG": return None, m
            nbytes += len(json.dumps(m))
            msg, h, n = ini.cmd("msg," + m[2])
            have.update(h); need.update(n); rounds += 1
            if msg is None: break
            out = ["NEG-MSG", sub, msg]
            if rounds > 500: return None, "no convergence"
        w.send(["NEG-CLOSE", sub])
        return (have, need, nbytes, rounds), None
    finally:
        ini.close()

def items_of(evs): return [(e["created_at"], e["id"]) for e in evs]

def publish_all(w, evs):
    """pipelined in batches of 200 (the writer queue sheds bigger bursts)"""
    ok = 0
    for k in range(0, len(evs), 200):
        part = evs[k:k + 200]
        w.send(*[["EVENT", e] for e in part])
        want = {e["id"] for e in part}
        while want:
            m = w.recv(20)
            if m is None: break
            if m[0] == "OK" and m[1] in want: want.discard(m[1]); ok += bool(m[2])
    return ok

