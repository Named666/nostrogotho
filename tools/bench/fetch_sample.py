#!/usr/bin/env python3
"""Fetch a READ-ONLY sample of real events from public relays (REQ only, never
EVENT), to shape the realistic workload. Run once; the output is saved locally.
Usage: fetch_sample.py OUT.jsonl [target_events] [relay ...]"""
import json, os, socket, ssl, struct, sys, time
from urllib.parse import urlparse

def frame(text):
    b = text.encode(); m = os.urandom(4); n = len(b)
    h = bytes([0x81, 0x80 | n]) if n < 126 else bytes([0x81, 0xFE]) + struct.pack(">H", n)
    return h + m + bytes(c ^ m[i & 3] for i, c in enumerate(b))

class WSS:
    def __init__(self, url):
        u = urlparse(url); host = u.hostname
        raw = socket.create_connection((host, u.port or 443), timeout=20)
        self.s = ssl.create_default_context().wrap_socket(raw, server_hostname=host)
        self.s.sendall(f"GET {u.path or '/'} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                       "User-Agent: chord-bench-sampler\r\n\r\n".encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            d = self.s.recv(4096)
            if not d: raise IOError("closed in handshake")
            buf += d
        if b" 101 " not in buf.split(b"\r\n")[0]: raise IOError(buf.split(b"\r\n")[0])
        self.buf = buf.split(b"\r\n\r\n", 1)[1]
    def send(self, m): self.s.sendall(frame(json.dumps(m)))
    def recv(self):
        while True:
            b = self.buf
            if len(b) >= 2:
                n = b[1] & 127; o = 2
                if n == 126: n = struct.unpack(">H", b[2:4])[0] if len(b) >= 4 else -1; o = 4
                elif n == 127: n = struct.unpack(">Q", b[2:10])[0] if len(b) >= 10 else -1; o = 10
                if n >= 0 and len(b) >= o + n:
                    op = b[0] & 15; p = b[o:o + n]; self.buf = b[o + n:]
                    if op == 8: return None
                    if op == 9: continue
                    if op == 1: return json.loads(p)
                    continue
            d = self.s.recv(1 << 16)
            if not d: return None
            self.buf += d

def main():
    out = sys.argv[1]; target = int(sys.argv[2]) if len(sys.argv) > 2 else 20000
    relays = [a for a in sys.argv[3:] if a.startswith("wss://")] or ["wss://relay.damus.io", "wss://nos.lol"]
    kinds = os.environ.get("KINDS")   # e.g. KINDS=0,1,3,6,7 for a social-only sample
    seen, n = set(), 0
    with open(out, "w") as f:
        for url in relays:
            try: ws = WSS(url)
            except Exception as e: print(url, "connect failed:", e, file=sys.stderr); continue
            until = int(time.time()); got_here = 0
            while got_here < target // len(relays):
                flt = {"limit": 500, "until": until}
                if kinds: flt["kinds"] = [int(x) for x in kinds.split(",")]
                ws.send(["REQ", "s", flt])
                page, oldest = 0, until
                while True:
                    m = ws.recv()
                    if m is None or m[0] in ("EOSE", "CLOSED"): break
                    if m[0] == "EVENT":
                        ev = m[2]; oldest = min(oldest, ev.get("created_at", until))
                        if ev.get("id") not in seen:
                            seen.add(ev["id"]); f.write(json.dumps(ev, separators=(",", ":"), ensure_ascii=False) + "\n")
                            n += 1; got_here += 1; page += 1
                ws.send(["CLOSE", "s"])
                if m is None or page == 0: break
                until = oldest - 1 if oldest < until else until - 60
                time.sleep(0.5)
            print(url, got_here, file=sys.stderr)
    print("events:", n, file=sys.stderr)

main()
