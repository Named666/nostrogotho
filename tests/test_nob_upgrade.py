#!/usr/bin/env python3
"""./nob upgrade (src_build/nob_upgrade.c): build, check against the running
relay's config and handover format, replace the binary atomically, live
restart, wait for the new image to report it is serving.

A  no status file / relay not running: refused with a reason, nothing touched
B  the running relay's config no longer loads with the new binary: refused
   before anything is replaced, clients kept
C  the new binary cannot read the running relay's handover format: refused,
   binary untouched, clients kept
D  the real thing (builds with ./nob): wss and ws clients under load across
   the upgrade, zero dropped, every OK'd event delivered once and stored once,
   the binary replaced by rename (new inode, previous kept as .prev), the
   restart counter and restored connections reported
Usage: RELAY_BIN=$PWD/build/main python tests/test_nob_upgrade.py [--no-build]"""
import os, shutil, signal, subprocess, sys, tempfile, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ngtest
from ngtest import ROOT, check, summary, until
import test_zdr_quiet_lib as q

if not q.have_openssl():
    print("SKIP: openssl not found"); sys.exit(0)
NOBUILD = "--no-build" in sys.argv
d = tempfile.mkdtemp(prefix="ngup-bin-")
exe = os.path.join(d, "relay"); shutil.copy(ngtest.BIN, exe); ngtest.BIN = exe
staged = str(ROOT / "build" / "main.upgrade")


def upgrade(r, *extra, timeout=900):
    p = subprocess.run(["./nob", "upgrade", "--db", r.db, *extra], cwd=str(ROOT), capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout + p.stderr


def stage():                       # a "new binary" without a build: the same code, for the refusal cases
    shutil.copy(ngtest.BIN if os.path.exists(ngtest.BIN) else exe, staged); os.chmod(staged, 0o755)

# -------------------------------------------------------------------- A ---
class Fake: db = os.path.join(d, "nothing.sqlite")
stage()
rc, out = upgrade(Fake, "--no-build")
check("A no status file: exit 1 with a reason", rc == 1 and "no status file" in out, out[-200:])

# -------------------------------------------------------------------- B ---
r = q.mk(); pid = r.p.pid; ino = os.stat(exe).st_ino
fl = q.Fleet(r); until(lambda: fl.n() > 20, 20)
open(r.conf, "a").write("tls_cert_file = /nonexistent/fullchain.pem\n")      # the config the new binary would load is broken
rc, out = upgrade(r, "--no-build")
check("B broken config: refused (exit 2) before anything is replaced", rc == 2 and "REFUSED" in out and "Nothing was changed" in out, out[-300:])
check("B the binary was not touched, same process, nothing frozen", os.stat(exe).st_ino == ino and not os.path.exists(exe + ".prev") and r.p.pid == pid and "restart: freezing" not in r.logtext())
fl.verify("B")
r.stop()

# -------------------------------------------------------------------- C ---
stage()
r = q.mk(env={"NG_TEST_HANDOVER_READS": "2-3"}); pid = r.p.pid
fl = q.Fleet(r); until(lambda: fl.n() > 20, 20)
rc, out = upgrade(r, "--no-build")
check("C format mismatch: refused (exit 2), reason names the formats", rc == 2 and "reads handover format 2-3" in out and "Nothing was changed" in out, out[-300:])
check("C binary untouched, clients kept", os.stat(exe).st_ino == ino and r.p.pid == pid and "restart: freezing" not in r.logtext())
fl.verify("C")
r.stop()

# -------------------------------------------------------------------- D ---
r = q.mk(); pid = r.p.pid
fl = q.Fleet(r, 6); until(lambda: fl.n() > 30, 20)
before = fl.n()
t0 = time.time()
rc, out = upgrade(r, *(["--no-build"] if NOBUILD else []))
dt = time.time() - t0
if NOBUILD: stage()
print(out[-1500:])
check("D ./nob upgrade: exit 0 and says UPGRADED", rc == 0 and "UPGRADED" in out, out[-300:])
st = q.status(r)
check("D same pid, restart counter 1, connections restored, serving", r.p.pid == pid and st.get("restarts") == "1" and int(st.get("restored", "0")) >= 8 and st.get("state") == "serving", str(st))
check("D the binary was replaced by rename (new inode), the previous one is kept", os.stat(exe).st_ino != ino and os.path.exists(exe + ".prev") and os.stat(exe + ".prev").st_ino == ino)
check("D traffic continued across the upgrade", fl.n() > before + 20, f"{fl.n() - before}")
check("D no loop closed a connection", q.closed_counts(r) and all(c == 0 for c in q.closed_counts(r)), str(q.closed_counts(r)))
fl.verify("D")
check("D new connections are served by the new image", q.wss(r.port).req("z", {"kinds": [1], "limit": 1})[1][0] == "EOSE")
print(f"upgrade wall time {dt:.1f}s (build included)")
r.stop()
sys.exit(summary())
