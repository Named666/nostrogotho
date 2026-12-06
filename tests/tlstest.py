"""Shared helpers for the relay's own TLS (tests/test_tls.py, test_zdr_live.py):
a test CA and certificates made by openssl, and TLS clients (Python ssl).
DribbleTLS is a socket-like TLS client over a MemoryBIO that writes its
ciphertext in tiny random pieces (records split across reads)."""
import os, random, socket, ssl, subprocess, tempfile, time

def have_openssl():
    from shutil import which
    return which("openssl") is not None

def make_certs(d=None):
    """CA + EC and RSA server certificates for localhost / 127.0.0.1 in d."""
    d = d or tempfile.mkdtemp(prefix="ngtlscert-")
    def sh(*a): subprocess.run(a, cwd=d, check=True, capture_output=True)
    sh("openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
       "-keyout", "ca.key", "-out", "ca.pem", "-days", "2", "-subj", "/CN=ngtest-ca",
       "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign")
    open(os.path.join(d, "ext.cnf"), "w").write("subjectAltName=DNS:localhost,IP:127.0.0.1\nextendedKeyUsage=serverAuth\n"
                                                "keyUsage=critical,digitalSignature,keyEncipherment\n")
    for name, new in (("ec", ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256"]),
                      ("ec2", ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-384"]),
                      ("rsa", ["-newkey", "rsa:2048"])):
        sh("openssl", "req", *new, "-nodes", "-keyout", f"{name}.key", "-out", f"{name}.csr", "-subj", f"/CN={name}.localhost")
        sh("openssl", "x509", "-req", "-in", f"{name}.csr", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial",
           "-out", f"{name}.crt", "-days", "2", "-extfile", "ext.cnf")
        open(os.path.join(d, f"{name}.chain.pem"), "w").write(open(os.path.join(d, f"{name}.crt")).read() +
                                                             open(os.path.join(d, "ca.pem")).read())
    return d

def client_ctx(d, ciphers=None, minv=None, maxv=None):
    ctx = ssl.create_default_context(cafile=os.path.join(d, "ca.pem"))
    if ciphers: ctx.set_ciphers(ciphers)
    if minv: ctx.minimum_version = minv
    if maxv: ctx.maximum_version = maxv
    return ctx

def tls_sock(port, d, **kw):
    s = client_ctx(d, **kw).wrap_socket(socket.create_connection(("127.0.0.1", port), timeout=10), server_hostname="localhost")
    return s

def https_get(port, d, path="/", headers=b""):
    s = tls_sock(port, d)
    s.sendall(b"GET " + path.encode() + b" HTTP/1.1\r\nHost: localhost\r\n" + headers + b"\r\n")
    b = b""
    while True:
        try: x = s.recv(65536)
        except (ssl.SSLError, OSError): break
        if not x: break
        b += x
    s.close()
    return b

class DribbleTLS:
    """TLS client whose ciphertext goes out in pieces of 1..maxpiece bytes."""
    def __init__(self, port, d, maxpiece=7, seed=1):
        self.raw = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.inb, self.outb = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.obj = client_ctx(d).wrap_bio(self.inb, self.outb, server_hostname="localhost")
        self.rnd = random.Random(seed); self.maxpiece = maxpiece
        while True:
            try: self.obj.do_handshake(); break
            except ssl.SSLWantReadError: self._pump(); self._fill()
        self._pump()
    def _pump(self):
        data = self.outb.read()
        i = 0
        while i < len(data):
            k = self.rnd.randint(1, self.maxpiece)
            self.raw.sendall(data[i:i + k]); i += k
    def _fill(self):
        x = self.raw.recv(65536)
        if not x: raise ConnectionError("closed")
        self.inb.write(x)
    def settimeout(self, t): self.raw.settimeout(t)
    def sendall(self, b): self.obj.write(b); self._pump()
    def recv(self, n):
        while True:
            try: return self.obj.read(n)
            except ssl.SSLWantReadError:
                try: self._fill()
                except ConnectionError: return b""
            except ssl.SSLZeroReturnError: return b""
    def close(self): self.raw.close()
