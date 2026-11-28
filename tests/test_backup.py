"""T13 (spec section 13): backup/restore and a full database.
--backup takes a consistent online copy while the relay serves (VACUUM INTO,
integrity-checked); a relay started on the copy serves exactly the events
committed before it; --check-db verifies a database and catches corruption.
db_max_mb caps the database: past it an EVENT is OK false "error: storage
full", nothing partial is stored, reads and the connection keep working,
and after raising the cap (restart) publishing resumes with nothing lost.
The cache budgets never evict durable data: query_cache_mb churn leaves
every stored event readable."""
import os, shutil, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import BIN, Key, Relay, WS, check, summary

k = Key()
def pub_many(w, evs):
    ok = 0
    for i in range(0, len(evs), 200):
        part = evs[i:i + 200]; w.send(*[["EVENT", e] for e in part]); want = {e["id"] for e in part}
        while want:
            m = w.recv(20)
            if m is None: break
            if m[0] == "OK" and m[1] in want: want.discard(m[1]); ok += bool(m[2])
    return ok

def count(port, flt=None):
    w = WS(port); _, m = w.req("c", flt or {}, verb="COUNT"); w.close()
    return m[2]["count"] if m and m[0] == "COUNT" else -1

def tool(*args):
    return subprocess.run([BIN, *args], capture_output=True, text=True, timeout=120)

# ---- online backup + restore ------------------------------------------
r = Relay()
w = WS(r.port)
first = [k.ev(f"b{i}", 1, [["t", "bk"]], int(time.time()) - 1000 + i) for i in range(300)]
check("300 events stored", pub_many(w, first) == 300)
out = os.path.join(r.dir, "backup.sqlite")
p = tool("--db", r.db, "--backup", out)
check("--backup while serving: ok, 300 events, integrity ok", p.returncode == 0 and "300 events" in p.stdout, (p.stdout, p.stderr[-200:]))
later = [k.ev(f"l{i}", 1, [], int(time.time()) - 10 + i % 5) for i in range(50)]
check("more events after the backup", pub_many(w, later) == 50)
p = tool("--db", r.db, "--backup", out)
check("--backup refuses to overwrite an existing file", p.returncode != 0 and "exists" in p.stderr, p.stderr[-120:])
r.stop()
r2 = Relay(db=out)
check("relay on the restored copy serves exactly the backed-up events", count(r2.port) == 300 and count(r2.port, {"#t": ["bk"]}) == 300,
      count(r2.port))
w2 = WS(r2.port)
check("restored relay accepts new events", pub_many(w2, later[:5]) == 5)
r2.stop()
p = tool("--db", out, "--check-db")
check("--check-db on the restored database: ok", p.returncode == 0 and "305 events" in p.stdout, (p.stdout, p.stderr[-200:]))
bad = os.path.join(r.dir, "corrupt.sqlite")
shutil.copy(out, bad)
with open(bad, "r+b") as f:
    size = os.path.getsize(bad); f.seek(size // 2); f.write(os.urandom(8192))
p = tool("--db", bad, "--check-db")
check("--check-db detects a corrupted database", p.returncode != 0, (p.returncode, p.stdout[:120], p.stderr[-160:]))

# ---- full database (db_max_mb) ------------------------------------------
r = Relay("db_max_mb = 2\nquery_cache_mb = 1\n")
w = WS(r.port)
big = "x" * 60000
evs = [k.ev(big + str(i), 1, [], int(time.time()) - 500 + i) for i in range(80)]
res = []
for e in evs:
    m = w.publish(e, timeout=20); res.append(m)
    if m and m[2] is False: break
full = [m for m in res if m and m[2] is False]
stored_ok = sum(1 for m in res if m and m[2] is True)
check("past db_max_mb: OK false \"error: storage full\"", full and full[0][3] == "error: storage full", (stored_ok, full[:1]))
check("reads keep working when full (every acknowledged event readable)", count(r.port) == stored_ok, (count(r.port), stored_ok))
m = w.publish(k.ev("small after full", 1, []), timeout=20)
check("connection still answers after storage full", m is not None and m[0] == "OK", m)
for i in range(30):                        # cache churn: the response cache never evicts durable data
    WS(r.port).req("q%d" % i, {"limit": 5 + i})
check("cache churn leaves every stored event readable", count(r.port) >= stored_ok)
r.stop()
r.conf_text = None
open(r.conf, "w").write("db_max_mb = 0\n")
r.start()
w = WS(r.port)
check("after raising the cap: publishing resumes", pub_many(w, evs[stored_ok:stored_ok + 5]) == 5)
check("nothing acknowledged was lost", count(r.port) >= stored_ok + 5, (count(r.port), stored_ok))
p = tool("--db", r.db, "--check-db")
r.stop()
check("database intact after the full episode (integrity ok)", p.returncode == 0, p.stderr[-160:])
sys.exit(summary())
