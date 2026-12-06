#!/usr/bin/env python3
"""Restarts and reloads that close nothing (docs/TLS.md "What can still close
a connection"). The relay stops accepting, keeps serving every established
connection while TLS handshakes and HTTP requests in flight finish, and only
then freezes, hands the sockets over and execs.

A  SIGUSR2 with TLS handshakes half done, a NIP-86 POST with half its body
   sent, and a burst of NIP-86 writes (replies waiting for the writer):
   nothing is closed, the in-flight work completes, publishing keeps being
   OK'd during the wait, every subscriber gets every event once
B  SIGHUP the same way, with a changed certificate: every connection kept,
   the handshake in flight finishes, new handshakes get the new certificate
C  a handshake that never finishes cannot hold the restart (bounded wait):
   the stalled client alone is closed, everybody else is kept
D  a new binary that cannot read the handover format (or does not report
   one, or does not start) is refused at the preflight: the relay keeps
   serving on the same process, no client is closed; the next good binary
   restarts it (also a binary replaced by rename while running)
E  the status file: restart counter, restored connections, refusals"""
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ngtest
from test_zdr_quiet_lib import *

# -------------------------------------------------------------------- A ---
r = mk()
pid = r.p.pid
until(lambda: status(r).get("state") == "serving", 15, step=0.01)
st = status(r)
check("E status file written at start: serving, restarts 0", st.get("state") == "serving" and st.get("restarts") == "0" and st.get("pid") == str(pid), str(st))
fl = Fleet(r)
until(lambda: fl.n() > 30, 20)
hs = [HalfTLS(r.port) for _ in range(3)]
K1, K2, K3 = Key().pk, Key().pk, Key().pk
body = nip86_body("banpubkey", [K1, "half"])
half = socket.create_connection(("127.0.0.1", r.port), timeout=10)
head = nip86_head(body)
half.sendall(head + body[:5])                                       # headers and part of the body
full = nip86_head(nip86_body("banpubkey", [K2, "dribbled"]))
dribble = socket.create_connection(("127.0.0.1", r.port), timeout=10)
dribble.sendall(full[:20])                                          # part of the request line/headers
time.sleep(0.3)
n0 = listens(r); acked0 = fl.n()
burst_res = []
def burst(i):
    for j in range(8):
        b = nip86_body("banpubkey", [Key().pk, f"b{i}-{j}"])
        s = socket.create_connection(("127.0.0.1", r.port), timeout=30)
        try:
            s.sendall(nip86_head(b) + b); d = read_http(s)
            burst_res.append(d.startswith(b"HTTP/1.1 200"))
        except OSError as e: burst_res.append(False)
        s.close()
bt = [threading.Thread(target=burst, args=(i,), daemon=True) for i in range(6)]
for t in bt: t.start()
os.kill(r.p.pid, signal.SIGUSR2)
until(lambda: "restart: SIGUSR2" in r.logtext(), 10, step=0.002)
time.sleep(0.5)                                                     # the handshakes and requests are still open
check("A the relay waits for the work in flight instead of freezing", "restart: freezing" not in r.logtext() and r.p.poll() is None)
check("A publishing is still served during the wait", until(lambda: fl.n() > acked0 + 20, 10, step=0.05), f"{fl.n() - acked0}")
fins = [h.finish() for h in hs]
half.sendall(body[5:])
dribble.sendall(full[20:])                                          # the dribbled request's rest (headers) ... and body below
dribble.sendall(nip86_body("banpubkey", [K2, "dribbled"]))
r_half = read_http(half); r_dr = read_http(dribble)
check("A the NIP-86 request mid-body completed with its reply", r_half.startswith(b"HTTP/1.1 200") and b'"result"' in r_half, str(r_half[:80]))
check("A the dribbled NIP-86 request completed with its reply", r_dr.startswith(b"HTTP/1.1 200") and b'"result"' in r_dr, str(r_dr[:80]))
check("A restarted (same pid)", restart_done(r, n0) and r.p.pid == pid)
for t in bt: t.join(60)
check("A every NIP-86 write in the burst got its 200 reply", len(burst_res) == 48 and all(burst_res), f"{sum(burst_res)}/{len(burst_res)}")
ok = []
for i, w in enumerate(fins):
    evs, t = w.req(f"h{i}", {"kinds": [1], "limit": 1})
    ok.append(bool(t and t[0] == "EOSE"))
check("A the 3 handshakes that spanned the restart are connections of the new image", all(ok), str(ok))
check("A no connection was closed by any loop", closed_counts(r) and all(c == 0 for c in closed_counts(r)) and "will be closed" not in r.logtext(), str(closed_counts(r)))
fl.verify("A")
st = status(r)
check("E status after the restart: restarts 1, restored >= 8, serving", st.get("restarts") == "1" and int(st.get("restored", 0)) >= 8 and st.get("state") == "serving", str(st))
b = nip86_body("listbannedpubkeys", [])
s = socket.create_connection(("127.0.0.1", r.port), timeout=10); s.sendall(nip86_head(b) + b); lk = read_http(s)
check("A the NIP-86 writes survived (durable, exactly once)", K1.encode() in lk and K2.encode() in lk and lk.count(K1.encode()) == 1, str(lk[-120:]))

# -------------------------------------------------------------------- B ---
fl = Fleet(r)
until(lambda: fl.n() > 20, 20)
check("B before: certificate is ec", peer_cn(r.port) == "ec.localhost")
hs = [HalfTLS(r.port) for _ in range(2)]
half = socket.create_connection(("127.0.0.1", r.port), timeout=10)
b = nip86_body("banpubkey", [K3, "reload"]); half.sendall(nip86_head(b) + b[:4])
tls_conf(r.cdir, "ec2")                                              # the files change in place
open(r.conf, "a").write("relay_name = After Reload\n")
time.sleep(0.2)
os.kill(r.p.pid, signal.SIGHUP)
until(lambda: "reload" in r.logtext().lower(), 10, step=0.01)
time.sleep(0.3)
fins = [h.finish() for h in hs]
half.sendall(b[4:]); rh = read_http(half)
check("B the NIP-86 request mid-body spanning the reload completed", rh.startswith(b"HTTP/1.1 200"), str(rh[:60]))
check("B the fleet was publishing", fl.n() > 20, str(fl.n()))
check("B the handshakes in flight across the reload finished", all(w.req("x", {"kinds": [1], "limit": 1})[1][0] == "EOSE" for w in fins))
check("B new handshakes get the new certificate", until(lambda: peer_cn(r.port) == "ec2.localhost", 10), peer_cn(r.port))
check("B same process, no restart", r.p.pid == pid and "restart: exec" in r.logtext() and r.logtext().count("restart: exec") == 1)
fl.verify("B")
check("B the reload closed no connection", closed_counts(r) and all(c == 0 for c in closed_counts(r)))
r.stop()

# -------------------------------------------------------------------- C ---
r = mk(env={"NG_RESTART_WAIT_MS": "800"})
fl = Fleet(r); until(lambda: fl.n() > 20, 20)
stalled = socket.create_connection(("127.0.0.1", r.port), timeout=10)
stalled.sendall(b"\x16\x03\x01\x00\xc8\x01\x00")                      # a TLS record header that never completes
time.sleep(0.2); n0 = listens(r)
t0 = time.monotonic()
os.kill(r.p.pid, signal.SIGUSR2)
check("C the restart goes ahead after the bounded wait", restart_done(r, n0) and 0.7 < time.monotonic() - t0 < 15, f"{time.monotonic() - t0:.1f}s")
check("C the log names the stalled handshake", "still in flight after 800 ms" in r.logtext(), "")
check("C the stalled client alone was closed", until(lambda: stalled.recv(10) == b"", 10))
fl.verify("C")
r.stop()

# -------------------------------------------------------------------- D ---
d = tempfile.mkdtemp(prefix="ngq-bin-")
exe = os.path.join(d, "relay-under-test"); shutil.copy(ngtest.BIN, exe)
real = os.path.join(d, "real"); shutil.copy(ngtest.BIN, real)
ngtest.BIN = exe
r = mk(env={"NG_RESTART_WAIT_MS": "3000"}); pid = r.p.pid
fl = Fleet(r); until(lambda: fl.n() > 20, 20)
def replace_with(script):
    p = os.path.join(d, "new"); open(p, "w").write(script); os.chmod(p, 0o755); os.rename(p, exe)
def attempt(tag, why_text, script=None):
    if script is not None: replace_with(script)
    k0 = r.logtext().count("restart: refused")
    os.kill(pid, signal.SIGUSR2)
    refused = until(lambda: r.logtext().count("restart: refused") > k0, 20, step=0.02)
    time.sleep(0.3)
    check(f"D {tag}: refused at the preflight, the reason says so", refused and why_text in r.logtext().split("restart: refused")[-1], r.logtext().split("restart: refused")[-1][:200])
    check(f"D {tag}: same process still serving, nothing frozen or closed", r.p.poll() is None and r.p.pid == pid and "restart: freezing" not in r.logtext() and "restart: exec" not in r.logtext())
    probe = wss(r.port)
    check(f"D {tag}: new connections are served", probe.req("p", {"kinds": [1], "limit": 1})[1][0] == "EOSE"); probe.close()
attempt("a binary without a handover format (older)", "does not report a handover format",
        "#!/bin/sh\necho 'config ok' >&2\nexit 0\n")
attempt("a binary that does not start", "does not start", "#!/bin/sh\necho boom >&2\nexit 3\n")
os.rename(real, exe)                                                  # the real binary again, but one that reads only 2-3
s_ = status(r)
check("E status after refusals: refusals=2 with a reason, still serving", s_.get("refusals") == "2" and s_.get("state") == "serving" and len(s_.get("refusal", "")) > 10, str(s_))
r.stop()
r = mk(env={"NG_TEST_HANDOVER_READS": "2-3", "NG_RESTART_WAIT_MS": "3000"}); pid = r.p.pid
fl = Fleet(r); until(lambda: fl.n() > 20, 20)
attempt("a binary that reads handover format 2-3 (this one writes 1)", "reads handover format 2-3, this one writes 1")
fl.verify("D")
r.stop()
# a binary replaced by rename while running (the "(deleted)" exe) and then restarted into
shutil.copy(real if os.path.exists(real) else ngtest.BIN, os.path.join(d, "real2"))
r = mk(); pid = r.p.pid
fl = Fleet(r); until(lambda: fl.n() > 20, 20)
os.rename(os.path.join(d, "real2"), exe)                              # exe is now a different inode: "(deleted)"
n0 = listens(r)
os.kill(pid, signal.SIGUSR2)
check("D the binary replaced by rename while running: restarts into the new file, same pid", restart_done(r, n0) and r.p.pid == pid, r.logtext()[-300:])
fl.verify("D2")
r.stop()
# -------------------------------------------------------------------- F ---
# NIP-77 sessions are not carried (a snapshot of up to sync_max_items cannot ride the handover):
# the client's next NEG-MSG gets NEG-ERR "closed:", the connection stays, a new NEG-OPEN works.
r = mk("sync_enabled = 1\n"); n0 = listens(r)
w = wss(r.port)
w.send(["NEG-OPEN", "ns", {"kinds": [1]}, "61000000"])
m = w.recv(5)
check("F NEG session opened before the restart", m and m[0] == "NEG-MSG", str(m))
os.kill(r.p.pid, signal.SIGUSR2)
check("F restarted", restart_done(r, n0))
w.send(["NEG-MSG", "ns", "61000000"]); m = w.recv(5)
check("F the session did not cross: NEG-ERR closed:, connection kept", m and m[0] == "NEG-ERR" and m[2].startswith("closed:") and w.close_code is None, str(m))
w.send(["NEG-OPEN", "ns2", {"kinds": [1]}, "61000000"]); m = w.recv(5)
check("F a new NEG-OPEN on the same connection works", m and m[0] == "NEG-MSG" and m[1] == "ns2", str(m))
r.stop()
sys.exit(summary())
