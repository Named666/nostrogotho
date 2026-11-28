"""T14 (spec section 13): a database from an older schema is migrated in
place with every event and index preserved, and an interrupted migration
rolls back (the next start redoes it; no half-built index survives).
Old schema: a current database rewound to the pre-search, pre-(pubkey, kind,
created_at) layout (no event_fts, the old (pubkey, kind) index, no meta),
optionally written by an old build given as OLD_RELAY_BIN (e.g. 1b877d5)."""
import os, sqlite3, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import BIN, Key, Relay, WS, check, summary

keys = [Key() for _ in range(5)]
now = int(time.time())
evs = [keys[i % 5].ev(f"word{i % 37} migration test {i}", 1, [["t", f"tag{i % 7}"]], now - 5000 + i) for i in range(1500)]

def publish(port):
    w = WS(port); n = 0
    for i in range(0, len(evs), 200):
        part = evs[i:i + 200]; w.send(*[["EVENT", e] for e in part]); want = {e["id"] for e in part}
        while want:
            m = w.recv(20)
            if m is None: break
            if m[0] == "OK" and m[1] in want: want.discard(m[1]); n += bool(m[2])
    w.close(); return n

def count(port, flt):
    w = WS(port); _, m = w.req("c", flt, verb="COUNT"); w.close()
    return m[2]["count"] if m and m[0] == "COUNT" else -1

def schema(db):
    c = sqlite3.connect(db); names = {r[0] for r in c.execute("SELECT name FROM sqlite_master")}; c.close(); return names

def verify(label, r):
    check(f"{label}: every event kept", count(r.port, {}) == 1500, count(r.port, {}))
    check(f"{label}: author index answers", count(r.port, {"authors": [keys[0].pk], "kinds": [1]}) == 300)
    check(f"{label}: tag queries answer", count(r.port, {"#t": ["tag3"]}) == len([e for e in evs if e["tags"][0][1] == "tag3"]))
    w = WS(r.port); got, _ = w.req("s", {"search": "word5", "limit": 500}); w.close()
    check(f"{label}: search index built over the old events", len(got) == len([e for e in evs if (int(e["content"].split()[-1]) % 37) == 5]), len(got))

# ---- build an "old" database ---------------------------------------------
old_bin = os.environ.get("OLD_RELAY_BIN")
if old_bin:
    import ngtest
    saved = ngtest.BIN; ngtest.BIN = old_bin
    r = Relay(); ngtest.BIN = saved
else:
    r = Relay()
check("old database: 1500 events", publish(r.port) == 1500)
r.stop()
db = r.db
c = sqlite3.connect(db)
c.executescript("DROP TRIGGER IF EXISTS event_fts_delete; DROP TABLE IF EXISTS event_fts;"
                "DROP INDEX IF EXISTS pubkindtimeidx; CREATE INDEX pubkindidx ON event(pubkey, kind);"
                "DELETE FROM meta;")
c.commit(); c.close()  # 1b877d5 already has both, so its layout is rewound too
before = schema(db)
check("old layout: no search table, the old author index", "event_fts" not in before and "pubkindidx" in before)

# ---- interrupted migration -------------------------------------------------
p = subprocess.run([BIN, "--port", "1", "--db", db], env=dict(os.environ, NG_TEST_MIGRATE_ABORT="fts"),
                   capture_output=True, text=True, timeout=120)
check("migration killed mid search-index build", p.returncode != 0 and "NG_TEST_MIGRATE_ABORT" in p.stderr, (p.returncode, p.stderr[-200:]))
mid = schema(db)
check("interrupted step rolled back: no half-built search table", "event_fts" not in mid, sorted(mid)[:8])
c = sqlite3.connect(db)
check("interrupted migration lost no event", c.execute("SELECT count(*) FROM event").fetchone()[0] == 1500)
check("integrity ok after the interruption", c.execute("PRAGMA integrity_check").fetchone()[0] == "ok")
c.close()

# ---- completed migration ---------------------------------------------------
r2 = Relay(db=db)
after = schema(db)
check("migrated layout: search table and (pubkey, kind, created_at) index, old index gone",
      "event_fts" in after and "pubkindtimeidx" in after and "pubkindidx" not in after)
verify("after migration", r2)
w = WS(r2.port); m = w.publish(keys[1].ev("after migration", 1, [])); w.close()
check("publishing after migration", m and m[2] is True)
r2.stop()
p = subprocess.run([BIN, "--db", db, "--check-db"], capture_output=True, text=True, timeout=120)
check("--check-db after migration", p.returncode == 0 and "1501 events" in p.stdout, p.stdout + p.stderr[-200:])
sys.exit(summary())
