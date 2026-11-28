#!/usr/bin/env python3
"""T10 (spec section 13), DNS rebinding: a hinted relay whose public-looking
name (passes the URL policy) resolves to a loopback / private address is
refused after the connect, by the address actually connected to, and not
retried; acquire_hinted_private = 1 allows it (LANs, tests). Names are
pointed at 127.0.0.1 / ::1 with a private /etc/hosts in a user + mount
namespace (unshare -rm); skipped where that is not available."""
import os, shutil, socket, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ngtest
from ngtest import Key, WS, Relay, check, summary
from fakeup import Upstream, test_ca

D = tempfile.mkdtemp(prefix="ngrebind-")
hosts = os.path.join(D, "hosts")
open(hosts, "w").write("127.0.0.1 localhost\n::1 localhost\n::1 rebind6.example.org\n127.0.0.1 rebind4.example.org\n")
probe = subprocess.run(["unshare", "-rm", "sh", "-c", f"mount --bind {hosts} /etc/hosts && getent hosts rebind4.example.org"],
                       capture_output=True, text=True) if shutil.which("unshare") else None
tc = test_ca(D)
if not probe or probe.returncode != 0 or "127.0.0.1" not in probe.stdout or not tc:
    print("SKIP: no unshare -rm / openssl here"); sys.exit(0)
ctx, ca = tc
wrap = os.path.join(D, "relay.sh")
open(wrap, "w").write(f'#!/bin/sh\nmount --bind {hosts} /etc/hosts && exec {ngtest.BIN} "$@"\n')
os.chmod(wrap, 0o755)

class Counter:                                       # a plain IPv4 listener: counts connects
    def __init__(self):
        self.ls = socket.socket(); self.ls.bind(("127.0.0.1", 0)); self.ls.listen(8); self.n = 0
        self.port = self.ls.getsockname()[1]
        threading.Thread(target=self.run, daemon=True).start()
    def run(self):
        while True:
            try: c, _ = self.ls.accept()
            except OSError: return
            self.n += 1; c.close()

h6 = Upstream([], tls=ctx); v4 = Counter()
u1 = Upstream([])
R, X, Y = Key(), Key(), Key()
now = int(time.time())
url6 = f"wss://rebind6.example.org:{h6.port}"; url4 = f"wss://rebind4.example.org:{v4.port}"

def wait(cond, secs=15):
    t0 = time.monotonic()
    while time.monotonic() - t0 < secs:
        if cond(): return True
        time.sleep(0.2)
    return cond()

def run(extra):
    saved = ngtest.BIN; ngtest.BIN = "unshare"
    try:
        conf = (f"acquire = 1\nacquire_fetch_misses = 0\nacquire_relay = {u1.url}\nacquire_firehose = 0\nacquire_interest = {R.pk}\n"
                f"acquire_interest_refresh_secs = 1\nacquire_reconnect_min_ms = 100\nacquire_reconnect_max_ms = 400\n"
                f"acquire_hinted_relays = 4\nacquire_tls_ca_file = {ca}\n" + extra)
        r = Relay.__new__(Relay)
        orig = subprocess.Popen
        def popen(args, **kw):                       # unshare -rm <wrapper> <relay args>
            if args and args[0] == "unshare": args = ["unshare", "-rm", wrap] + list(args[1:])
            return orig(args, **kw)
        subprocess.Popen = popen
        try: Relay.__init__(r, conf)
        finally: subprocess.Popen = orig
    finally:
        ngtest.BIN = saved
    ws = WS(r.port)
    for e in (R.ev("", 3, [["p", X.pk], ["p", Y.pk]], now - 100),
              X.ev("", 10002, [["r", url6, "write"]], now - 100),
              Y.ev("", 10002, [["r", url4, "write"]], now - 100)):
        m = ws.publish(e); assert m and m[2], m
    return r, ws

r, ws = run("")
check("rebound IPv6 name refused after the connect (::1)",
      wait(lambda: f"hinted relay {url6} resolves to a local / private address: refused" in r.logtext()), r.logtext()[-400:])
check("rebound IPv4 name refused after the connect (127.0.0.1)",
      wait(lambda: f"hinted relay {url4} resolves to a local / private address: refused" in r.logtext()))
time.sleep(3)
check("no request reached the rebound relay", not h6.reqs(), h6.reqs()[:2])
c6, c4 = h6.conns, v4.n
time.sleep(3)
check("not retried (no reconnect storm)", h6.conns == c6 and v4.n == c4 and c6 <= 2 and c4 <= 2, (h6.conns, v4.n))
check("the names passed the URL policy (dialed, then refused by address)", c6 >= 1 and c4 >= 1, (c6, c4))
ws.close(); r.stop()

r, ws = run("acquire_hinted_private = 1\n")
# (the test certificate names localhost: the TLS handshake is reached, then fails verification)
check("acquire_hinted_private = 1: the private address is dialed through to TLS",
      wait(lambda: f"TLS handshake with {url6}" in r.logtext()) and "resolves to a local / private address" not in r.logtext(),
      r.logtext()[-300:])
ws.close(); r.stop()
shutil.rmtree(D, ignore_errors=True)
sys.exit(summary())
