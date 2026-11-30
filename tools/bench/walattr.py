#!/usr/bin/env python3
"""walattr.py DB -> WAL frames per b-tree (table or index) and per event.

Run against a database whose WAL was never checkpointed (start the relay
with NG_CKPT_MIN_FRAMES=1000000000 NG_CKPT_IDLE_MS=1000000000, publish, then
SIGKILL it so the WAL stays). Each frame header names a page number; dbstat
(on a copy, through the WAL) maps a page to the b-tree that owns it now.
Pages that changed owner during the run are counted for the last owner, and
freed pages as "(free)".
Prints: name frames share frames/event, and the totals."""
import collections, os, shutil, sqlite3, struct, sys, tempfile

db = sys.argv[1]
wal = open(db + "-wal", "rb").read()
psz = struct.unpack(">I", wal[8:12])[0]
frames = []
off = 32
while off + 24 + psz <= len(wal):
    pg, commit = struct.unpack(">II", wal[off:off + 8])
    frames.append(pg); off += 24 + psz
d = tempfile.mkdtemp()
for suf in ("", "-wal"): shutil.copy(db + suf, os.path.join(d, "x.db" + suf))
c = sqlite3.connect(os.path.join(d, "x.db"))
owner = dict(c.execute("SELECT pageno, name FROM dbstat"))
nev = c.execute("SELECT count(*) FROM event").fetchone()[0]
cnt = collections.Counter(owner.get(p, "(free)") for p in frames)
print(f"page_size={psz} frames={len(frames)} events={nev} frames/event={len(frames) / max(nev, 1):.2f}")
for name, n in cnt.most_common():
    print(f"  {name:28s} {n:9d} {100 * n / len(frames):5.1f}% {n / max(nev, 1):6.3f}/ev")
shutil.rmtree(d)
