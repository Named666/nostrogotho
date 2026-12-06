"""Helpers shared by test_zdr_quiet.py and test_nob_upgrade.py."""
import json, os, re, shutil, signal, socket, ssl, subprocess, sys, tempfile, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ngtest
from ngtest import Key, WS, Relay, check, summary, until
from tlstest import have_openssl, make_certs, client_ctx
from test_nip86 import auth_header, ADMIN, URL, CT

if not have_openssl():
    print("SKIP: openssl not found"); sys.exit(0)
D = make_certs()
BASE = f"nip86_url = {URL}\nnip86_admins = {ADMIN.pk}\nio_threads = 2\n"


def tls_conf(d, name="ec"):
    cert, key = os.path.join(d, "cert.pem"), os.path.join(d, "key.pem")
    shutil.copy(os.path.join(D, f"{name}.chain.pem"), cert); shutil.copy(os.path.join(D, f"{name}.key"), key)
    return f"tls_cert_file = {cert}\ntls_key_file = {key}\n"


def mk(extra="", env=None):
    d = tempfile.mkdtemp(prefix="ngq-")
    r = Relay(BASE + tls_conf(d) + extra, env=env)
    r.cdir = d
    return r


def listens(r): return r.logtext().count("listening on :")
def wss(port):
    s = socket.socket(); s.settimeout(10); s.connect(("127.0.0.1", port))
    return WS(port, sock=client_ctx(D).wrap_socket(s, server_hostname="localhost"))
def ws(port):
    s = socket.socket(); s.connect(("127.0.0.1", port)); return WS(port, sock=s)


class HalfTLS:
    """A TLS client stopped in the middle of its handshake (after the server's flight)."""
    def __init__(self, port):
        self.raw = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.inb, self.outb = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.obj = client_ctx(D).wrap_bio(self.inb, self.outb, server_hostname="localhost")
        try: self.obj.do_handshake()
        except ssl.SSLWantReadError: pass
        self.raw.sendall(self.outb.read())
        self.inb.write(self.raw.recv(65536))
    def finish(self):
        while True:
            try: self.obj.do_handshake(); break
            except ssl.SSLWantReadError:
                self.raw.sendall(self.outb.read())
                x = self.raw.recv(65536)
                if not x: raise ConnectionError("closed")
                self.inb.write(x)
        self.raw.sendall(self.outb.read())
        return WS(0, sock=self)
    def settimeout(self, t): self.raw.settimeout(t)
    def sendall(self, b): self.obj.write(b); self.raw.sendall(self.outb.read())
    def recv(self, n):
        while True:
            try: return self.obj.read(n)
            except ssl.SSLWantReadError:
                x = self.raw.recv(65536)
                if not x: return b""
                self.inb.write(x)
            except ssl.SSLZeroReturnError: return b""
    def close(self): self.raw.close()


def peer_cn(port):
    s = client_ctx(D).wrap_socket(socket.create_connection(("127.0.0.1", port), timeout=10), server_hostname="localhost")
    cn = dict(x[0] for x in s.getpeercert()["subject"])["commonName"]; s.close(); return cn


def nip86_body(method, params):
    return json.dumps({"method": method, "params": params}).encode()


def nip86_head(body):
    return (f"POST / HTTP/1.1\r\nHost: x\r\nContent-Type: {CT}\r\nContent-Length: {len(body)}\r\n"
            f"Authorization: {auth_header(body)}\r\nX-Forwarded-For: 127.0.0.1\r\n\r\n").encode()


def read_http(s):
    data = b""
    while b"\r\n\r\n" not in data or not data.split(b"\r\n\r\n", 1)[1].endswith(b"}"):
        d = s.recv(65536)
        if not d: break
        data += d
    return data


def closed_counts(r):
    return [int(m) for m in re.findall(r"ngws: handover: loop \d+ saved \d+ .* closed (\d+)", r.logtext())]


def status(r):
    try: return dict(l.split("=", 1) for l in open(r.db + ".status").read().splitlines())
    except OSError: return {}


class Fleet:
    """Established subscribers + a steady publisher, to see that nothing is lost or closed."""
    def __init__(self, r, n=4):
        self.r = r; self.subs = [(f"s{i}", (wss if i % 2 else ws)(r.port)) for i in range(n)]
        for sub, w in self.subs:
            _, t = w.req(sub, {"kinds": [1], "#t": ["q"]}); assert t and t[0] == "EOSE", t
        self.acked, self.errors, self.stop, self.lock = [], [], threading.Event(), threading.Lock()
        self.pubs = [threading.Thread(target=self.pub, args=(i,), daemon=True) for i in range(2)]
        for t in self.pubs: t.start()
    def pub(self, idx):
        k, i = Key(), 0
        w = wss(self.r.port) if idx else ws(self.r.port)
        while not self.stop.is_set():
            ev = k.ev(f"q {idx} {i}", 1, [["t", "q"]], int(time.time()) - 3000 + i); i += 1
            m = w.publish(ev, timeout=20)
            if m is None: self.errors.append(f"publisher {idx} lost (close {w.close_code})"); return
            if m[0] == "OK" and m[2]:
                with self.lock: self.acked.append(ev["id"])
            time.sleep(0.004)
        w.close()
    def n(self):
        with self.lock: return len(self.acked)
    def verify(self, tag):
        self.stop.set()
        for t in self.pubs: t.join(30)
        want = set(self.acked); got = []
        for sub, w in self.subs:
            seen = []; t0 = time.monotonic()
            while want - set(seen) and time.monotonic() - t0 < 20:
                m = w.recv(2)
                if m is None:
                    if w.closed: break
                    continue
                if m[0] == "EVENT" and m[1] == sub: seen.append(m[2]["id"])
            got.append((len(seen), len(set(seen)), len(want - set(seen)), w.close_code))
        check(f"{tag}: no publisher lost its connection", not self.errors, str(self.errors))
        check(f"{tag}: every subscriber got every OK'd event, once, and none was closed ({len(want)} events)",
              all(g[1] == g[0] and g[2] == 0 and g[3] is None for g in got), str(got))


def restart_done(r, n, timeout=40):
    return until(lambda: listens(r) > n, timeout, step=0.01) and r.p.poll() is None


