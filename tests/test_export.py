#!/usr/bin/env python3
"""--export / --import: every stored event as JSONL (strfry import format), oldest
first, byte-faithful content (quotes, backslashes, newlines, control
characters, non-ASCII), ids that re-hash, and only what is stored
(replaced / deleted versions are not exported). Works while serving.
--import file ingests such a file while serving through the normal
admission path: bad signatures and garbage lines are rejected, a replaced
version stays replaced, a re-import is all duplicates."""
import hashlib, json, os, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tempfile
from ngtest import Key, WS, Relay, check, summary

BIN = os.environ.get("RELAY_BIN") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build", "main")
r = Relay("")
k = Key(); now = int(time.time())
w = WS(r.port)
evs = [k.ev('quote " backslash \\ newline\n tab\t cr\r', 1, [["t", "x"]], now - 50),
       k.ev("control \x01\x1f bell \x07 unicode é 日本 🎉", 1, [["e", "00" * 32, "wss://r.example", "reply"]], now - 40),
       k.ev("", 1, [], now - 30)]
for e in evs: w.publish(e)
old = k.ev("v1", 0, [], now - 100); new = k.ev("v2", 0, [], now - 20)
w.publish(old); w.publish(new)
gone = k.ev("to delete", 1, [], now - 60); w.publish(gone)
w.publish(k.ev("", 5, [["e", gone["id"]]], now - 10))
p = subprocess.run([BIN, "--db", r.db, "--export"], capture_output=True, timeout=60)   # relay still serving
check("exit 0", p.returncode == 0, p.stderr[-300:])
lines = p.stdout.decode().splitlines()
got = [json.loads(l) for l in lines]
ids = [g["id"] for g in got]
check("stderr reports the count", f"export: {len(got)} events".encode() in p.stderr, p.stderr)
want = {e["id"] for e in evs} | {new["id"]}
check("stored events exported, replaced / deleted ones not", want <= set(ids) and old["id"] not in ids and gone["id"] not in ids, ids)
byid = {g["id"]: g for g in got}
check("byte-faithful round trip of every published field", all(byid[e["id"]] == e for e in evs + [new]))
def rehash(g):
    ser = json.dumps([0, g["pubkey"], g["created_at"], g["kind"], g["tags"], g["content"]], separators=(",", ":"), ensure_ascii=False)
    return hashlib.sha256(ser.encode()).hexdigest() == g["id"]
check("every exported id re-hashes", all(rehash(g) for g in got))
check("oldest first", [g["created_at"] for g in got] == sorted(g["created_at"] for g in got))
check("one compact object per line", all(l.startswith('{"id":') and l.endswith("}") for l in lines))
w.close(); r.stop()

class ArgRelay(Relay):
    def __init__(self, args, **kw):
        self.args = args; super().__init__(**kw)
    def start(self):
        self.log = open(os.path.join(self.dir, "relay.log"), "ab")
        self.p = subprocess.Popen([BIN, "--port", str(self.port), "--db", self.db, "--config", self.conf] + self.args,
                                  cwd=self.dir, env=self.env, stdout=self.log, stderr=subprocess.STDOUT)
        import socket
        deadline = time.monotonic() + 60
        while True:
            if self.p.poll() is not None: raise RuntimeError("relay exited: " + self.logtext())
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=.1): break
            except OSError:
                if time.monotonic() > deadline: raise RuntimeError("relay did not listen")
                time.sleep(.02)
    def wait_import(self):
        t0 = time.monotonic()
        while time.monotonic() - t0 < 30:
            for l in self.logtext().splitlines():
                if l.startswith("import: imported") or l.startswith("import: import stopped"): return l
            time.sleep(.05)
        return ""

tmp = tempfile.mkdtemp(prefix="ngexport-")
f = os.path.join(tmp, "in.jsonl")
bad = dict(evs[0]); bad["content"] = "tampered"
with open(f, "wb") as o:
    o.write(p.stdout)
    o.write(b"\n   \r\n")                                  # blank lines skipped
    o.write(json.dumps(old).encode() + b"\n")               # superseded by new: refused
    o.write(json.dumps(bad).encode() + b"\n")               # id mismatch: refused
    o.write(b"not json\n")                                  # refused
    o.write(json.dumps(gone).encode())                       # its kind-5 deletion is earlier in the file: refused
r2 = ArgRelay(["--import", f])
line = r2.wait_import()
check("import finishes and logs counts", line.startswith("import: imported"), line)
check("counts: 5 imported, 4 rejected (old, bad, garbage, deleted)", "imported=5 " in line and "rejected=4" in line, line)
w2 = WS(r2.port)
got2, _ = w2.req("a", {"limit": 100})
check("imported store equals the exported one", sorted(g["id"] for g in got2) == sorted(ids), [g["id"] for g in got2])
check("imported events byte-identical", all(byid[g["id"]] == g for g in got2))
w2.close(); r2.stop()
r3 = ArgRelay(["--import", f], db=r2.db)
line = r3.wait_import()
check("re-import: all duplicates", "imported=0 " in line and "duplicate=5" in line, line)
r3.stop()
summary()
