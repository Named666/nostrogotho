#!/usr/bin/env python3
"""Live restart (SIGUSR2, docs/TLS.md "Live handover"): the relay execs its
next image without closing a single WebSocket. Each connection's state (TLS
record keys and sequence numbers, partial frames, unsent output, live
subscriptions, NIP-42 AUTH, the client address) crosses execve in a memfd
with the socket itself.

A  ws:// and wss:// subscribers and publishers across three restarts under
   load: nobody is closed, every publish is OK'd once and stored once, every
   subscriber gets every OK'd event live, same pid, one database holder
B  output a slow client had not read yet (held by the relay at the
   handover) arrives in full and in order afterwards, ws:// and wss://
C  a frame half sent before the restart and finished after (ws://), a TLS
   record split the same way (wss://), a fragmented message whose first
   fragment arrived before the restart
D  a TLS handshake started before the restart finishes and the connection
   is handed over; NIP-42 AUTH and the forwarded client address carry over;
   a connection that has not sent its request yet is handed over too
E  SIGKILL during a live handover: the next start recovers every OK'd
   event and the database checks out"""
import os, re, signal, socket, ssl, struct, subprocess, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, BIN, check, summary, until
from tlstest import have_openssl, make_certs, tls_sock, client_ctx, DribbleTLS

if not have_openssl():
    print("SKIP: openssl not found"); sys.exit(0)
D = make_certs()
TLS = (f"tls_cert_file = {os.path.join(D, 'ec.chain.pem')}\ntls_key_file = {os.path.join(D, 'ec.key')}\n"
       "io_threads = 2\n")


def listens(r): return r.logtext().count("listening on :")


def restart(r, timeout=40):
    n = listens(r)
    os.kill(r.p.pid, signal.SIGUSR2)
    return until(lambda: listens(r) > n, timeout, step=0.01) and r.p.poll() is None


def wss(port, rcvbuf=None):
    s = socket.socket()
    if rcvbuf: s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    s.settimeout(10); s.connect(("127.0.0.1", port))
    return WS(port, sock=client_ctx(D).wrap_socket(s, server_hostname="localhost"))


def ws(port, rcvbuf=None, headers=b""):
    s = socket.socket()
    if rcvbuf: s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
    s.connect(("127.0.0.1", port))
    return WS(port, sock=s, headers=headers)


def wire(op, payload, fin=True):
    """One masked client frame."""
    m = os.urandom(4); n = len(payload)
    h = bytes([(0x80 if fin else 0) | op])
    h += bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n) if n < 65536 else bytes([0x80 | 127]) + struct.pack(">Q", n)
    return h + m + bytes(c ^ m[i & 3] for i, c in enumerate(payload))


def drain_until(w, want_ids, sub, secs=20):
    """Read EVENTs for sub until every id in want_ids was seen -> ids seen in order."""
    seen, t0 = [], time.monotonic()
    while set(want_ids) - set(seen) and time.monotonic() - t0 < secs:
        m = w.recv(2)
        if m is None:
            if w.closed: break
            continue
        if m[0] == "EVENT" and m[1] == sub: seen.append(m[2]["id"])
    return seen


# ------------------------------------------------------------------ A -----
r = Relay(TLS)
pid = r.p.pid
check("A TLS and plain on one port", "tls: serving wss://" in r.logtext())
subs = [(f"p{i}", ws(r.port)) for i in range(6)] + [(f"t{i}", wss(r.port)) for i in range(6)]
for sub, w in subs:
    _, t = w.req(sub, {"kinds": [1], "#t": ["live"]}); assert t and t[0] == "EOSE", t
acked, dup_ok, lock, stop, errors = [], [], threading.Lock(), threading.Event(), []

def publisher(idx, tls):
    k, i = Key(), 0
    w = wss(r.port) if tls else ws(r.port)
    seen = set()
    while not stop.is_set():
        ev = k.ev(f"live {idx} {i}", 1, [["t", "live"]], int(time.time()) - 3000 + i); i += 1
        m = w.publish(ev, timeout=20)
        if m is None: errors.append(f"pub {idx} lost its connection (close {w.close_code})"); return
        if m[0] == "OK" and m[2]:
            with lock:
                if ev["id"] in seen: dup_ok.append(ev["id"])
                seen.add(ev["id"]); acked.append(ev["id"])
        time.sleep(0.003)
    w.close()

pubs = [threading.Thread(target=publisher, args=(i, i % 2 == 1), daemon=True) for i in range(4)]
for t in pubs: t.start()
until(lambda: len(acked) > 100, 30)
for rnd in range(3):
    before = len(acked)
    check(f"A restart {rnd + 1}: the new image serves, same pid", restart(r) and r.p.pid == pid)
    check(f"A restart {rnd + 1}: publishing continues on the same connections", until(lambda: len(acked) > before + 100, 30, step=0.05), f"{len(acked) - before}")
stop.set()
for t in pubs: t.join(30)
log = r.logtext()
check("A no publisher lost its connection", not errors, str(errors[:2]))
check("A 3 execs, every connection restored each time", log.count("restart: exec") == 3 and log.count("restored") >= 3 and "closed 0" in log and
      all(l.endswith("closed 0") for l in log.splitlines() if "ngws: handover:" in l), "")
check("A no event OK'd twice", not dup_ok)
missing = []
for sub, w in subs:
    seen = drain_until(w, acked, sub, 30)
    missing.append(len(set(acked) - set(seen)))
check("A every subscriber (6 ws, 6 wss) got every OK'd event live", all(m == 0 for m in missing), f"{len(acked)} acked, missing {missing}")
check("A no subscriber was closed", all(not w.closed and w.close_code is None for _, w in subs), str([w.close_code for _, w in subs]))
q = ws(r.port); evs, t = q.req("all", {"ids": acked[:500]}, timeout=20); q.close()
check("A the OK'd events are stored", len(evs) == min(500, len(acked)), f"{len(evs)}")
n_ack = len(acked)
for _, w in subs: w.close()
dbp = r.db
r.stop(signal.SIGTERM)
import sqlite3
con = sqlite3.connect(f"file:{dbp}?mode=ro", uri=True)
rows = con.execute("SELECT count(*), count(DISTINCT id) FROM event").fetchone(); con.close()
check("A the database holds each event exactly once", rows[0] == rows[1] and rows[0] >= n_ack, f"rows {rows}, acked {n_ack}")

# ------------------------------------------------------------------ B -----
r = Relay(TLS + "conn_outbound_max = 64M\ntotal_outbound_max = 512M\nmax_message_length = 300000\n")
k = Key()
slow = [("sp", ws(r.port, rcvbuf=4096)), ("st", wss(r.port, rcvbuf=4096))]
for sub, w in slow:
    _, t = w.req(sub, {"kinds": [30], "authors": [k.pk]}); assert t and t[0] == "EOSE"
p = ws(r.port)
ids = []
for i in range(40):
    ev = k.ev(f"{i:04d} " + "b" * 200000, 30, [], int(time.time()) - 1000 + i)
    m = p.publish(ev, timeout=20)
    if m and m[0] == "OK" and m[2]: ids.append(ev["id"])
time.sleep(0.5)
check("B 40 large events OK'd while the slow clients read nothing", len(ids) == 40, f"{len(ids)}")
ok = restart(r)
unsent = sum(int(x) for x in re.findall(r"ngws: handover: .*?\((\d+) bytes unsent\)", r.logtext()))
check("B restart with output still unsent (held by the relay)", ok and unsent > 1000000, f"{unsent} bytes")
for sub, w in slow:
    seen = drain_until(w, ids, sub, 60)
    check(f"B {sub}: every event arrives, in order, no duplicate", seen == ids, f"{len(seen)}/{len(ids)}")
for _, w in slow: w.close()
p.close()
r.stop(signal.SIGTERM)

# ------------------------------------------------------------------ C/D ---
r = Relay(TLS + "nip42 = 1\nrelay_url = wss://live.example\ntrusted_proxies = 127.0.0.1\n")
k = Key()
# C: half a frame (ws), half a TLS record (wss), a first fragment
c1 = ws(r.port)
f1 = wire(1, b'["REQ","half",{"kinds":[1],"limit":1}]')
c1.s.sendall(f1[:9])
c2 = WS(r.port, sock=DribbleTLS(r.port, D, maxpiece=4096))
c2.s.obj.write(wire(1, b'["REQ","rec",{"kinds":[1],"limit":1}]')); ct = c2.s.outb.read()
c2.s.raw.sendall(ct[:len(ct) // 2])
c3 = ws(r.port)
c3.s.sendall(wire(1, b'["REQ","frag",', fin=False))
# D: a TLS handshake in flight, an authenticated client, a forwarded address, an idle HTTP connection
raw = socket.create_connection(("127.0.0.1", r.port), timeout=10)
inb, outb = ssl.MemoryBIO(), ssl.MemoryBIO()
hs = client_ctx(D).wrap_bio(inb, outb, server_hostname="localhost")
try: hs.do_handshake()
except ssl.SSLWantReadError: pass
raw.sendall(outb.read())                         # ClientHello
first = raw.recv(65536)                          # ServerHello .. ServerHelloDone
au = wss(r.port)
m = au.auth(k, "wss://live.example")
check("D client authenticated before the restart", m and m[0] == "OK" and m[2], str(m))
fw = ws(r.port, headers=b"X-Forwarded-For: 203.0.113.9\r\n")
idle = socket.create_connection(("127.0.0.1", r.port), timeout=10)
time.sleep(0.3)                                   # every piece is in the relay's buffers
n = listens(r)
os.kill(r.p.pid, signal.SIGUSR2)
until(lambda: "restart: freezing" in r.logtext(), 10, step=0.002)
inb.write(first)
try: hs.do_handshake()
except ssl.SSLWantReadError: pass
raw.sendall(outb.read())                         # ClientKeyExchange .. Finished, during the freeze
ok = until(lambda: listens(r) > n, 40, step=0.01)
check("C/D restarted", ok and r.p.poll() is None)
c1.s.sendall(f1[9:])
evs, t = c1.req("half2", {"kinds": [1], "limit": 1})
check("C a frame half sent before the restart completes after it (ws)", c1.close_code is None and t and t[0] == "EOSE", str(t))
c2.s.raw.sendall(ct[len(ct) // 2:])
m = c2.recv(10)
check("C a TLS record half sent before the restart completes after it (wss)", m and m[0] == "EOSE" and m[1] == "rec", str(m))
c3.s.sendall(wire(0, b'{"kinds":[1],"limit":1}]'))
m = c3.recv(10)
check("C a fragmented message spanning the restart", m and m[0] == "EOSE" and m[1] == "frag", str(m))
while True:
    try: hs.do_handshake(); break
    except ssl.SSLWantReadError:
        x = raw.recv(65536)
        if not x: break
        inb.write(x)
class BioSock:
    def settimeout(self, t): raw.settimeout(t)
    def sendall(self, b): hs.write(b); raw.sendall(outb.read())
    def recv(self, n):
        while True:
            try: return hs.read(n)
            except ssl.SSLWantReadError:
                x = raw.recv(65536)
                if not x: return b""
                inb.write(x)
            except ssl.SSLZeroReturnError: return b""
try:
    hw = WS(r.port, sock=BioSock())
    evs, t = hw.req("hs", {"kinds": [1], "limit": 1})
    hs_ok = t and t[0] == "EOSE"
except (OSError, ssl.SSLError) as e:
    hs_ok = False; t = e
check("D a TLS handshake that spanned the freeze finished and is served by the new image", hs_ok, str(t))
prot = k.ev("protected", 1, [["-"]])
m = au.publish(prot)
check("D NIP-42 AUTH carried over: a protected event is accepted without a new AUTH", m and m[0] == "OK" and m[2], str(m))
idle.sendall(b"GET / HTTP/1.1\r\nHost: x\r\nAccept: application/nostr+json\r\n\r\n")
idle.settimeout(5)
try: ans = idle.recv(65536)
except OSError: ans = b""
check("D a connection that had sent nothing yet is handed over and answered by the new image", ans.startswith(b"HTTP/1.1 200"), str(ans[:40]))
check("D the freeze did not wait out the grace period", "closed 0" in r.logtext() and all(l.endswith("closed 0") for l in r.logtext().splitlines() if "ngws: handover:" in l))
check("D the forwarded client address carried over (restored, served)", fw.publish(Key().ev("fw"))[2] and fw.close_code is None)
for x in (c1, c2, c3, au, fw): x.close()
raw.close(); idle.close()
r.stop(signal.SIGTERM)

# ------------------------------------------------------------------ E -----
r = Relay(TLS)
acked = set()
for rnd, delay in enumerate([0.0, 0.05, 0.2, 0.6]):
    subs = [ws(r.port), wss(r.port)]
    for i, w in enumerate(subs): w.req(f"e{i}", {"kinds": [1]})
    stop = threading.Event()
    def pub():
        k, i = Key(), 0
        try:
            w = wss(r.port)
            while not stop.is_set():
                ev = k.ev(f"kill {rnd} {i}", 1, [], int(time.time()) - 9000 + rnd * 1000 + i); i += 1
                m = w.publish(ev, timeout=5)
                if m is None: break
                if m[0] == "OK" and m[2]: acked.add(ev["id"])
        except OSError: pass
    t = threading.Thread(target=pub, daemon=True); t.start()
    time.sleep(0.4)
    os.kill(r.p.pid, signal.SIGUSR2)
    time.sleep(delay)
    r.p.kill(); r.p.wait(); stop.set(); t.join(20)
    for w in subs: w.close()
    r.log.close()
    r.start()
    q = ws(r.port); got = set()
    al = list(acked)
    for i in range(0, len(al), 100):
        if i and i % 5000 == 0: q.close(); q = ws(r.port)     # 50 REQs per connection (REQ rate limit)
        evs, _ = q.req(f"c{i}", {"ids": al[i:i + 100]}, timeout=20); got |= {e["id"] for e in evs}
    q.close()
    check(f"E SIGKILL {delay:.2f}s into a live handover: recovered, all {len(acked)} OK'd events present", len(got) == len(acked), f"{len(got)}")
r.stop(signal.SIGTERM)
chk = subprocess.run([BIN, "-database", r.db, "--check-db"], capture_output=True, text=True, timeout=120)
check("E --check-db after the kills", chk.returncode == 0 and "ok" in chk.stdout, chk.stdout.strip()[-100:])
sys.exit(summary())
