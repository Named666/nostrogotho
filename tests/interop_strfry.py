"""NIP-77 wire interop with strfry (spec section 9), both directions:
  1. strfry as initiator: `strfry sync ws://<us> --dir both` against our relay
     (we are the responder); afterwards both hold the union, minus events our
     policy hides (a DM is never offered).
  2. strfry as responder: our negentropy client (neg_client.sync with the C
     initiator) against `strfry relay`: need/have are the exact differences.
Needs a strfry binary: STRFRY=/path/to/strfry (built from hoytech/strfry).
Usage: STRFRY=/tmp/strfry/strfry RELAY_BIN=$PWD/build/main python tests/interop_strfry.py"""
import json, os, subprocess, sys, tempfile, time, socket
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, Relay, WS, check, summary, free_port
from neg_client import sync, items_of, publish_all

SF = os.environ.get("STRFRY", "/tmp/strfry/strfry")
if not os.path.exists(SF):
    print("SKIP: no strfry binary (STRFRY)"); sys.exit(0)
SRC_CONF = os.path.join(os.path.dirname(SF), "strfry.conf")

def strfry_env(port):
    d = tempfile.mkdtemp(prefix="sfdb-")
    os.makedirs(os.path.join(d, "db"))
    conf = open(SRC_CONF).read().replace('db = "./strfry-db/"', f'db = "{d}/db/"') \
        .replace("port = 7777", f"port = {port}").replace("nofiles = 524288", "nofiles = 0")
    open(os.path.join(d, "strfry.conf"), "w").write(conf)
    return d

def sf(d, *args, inp=None):
    return subprocess.run([SF, "--config=" + os.path.join(d, "strfry.conf"), *args], input=inp,
                          capture_output=True, text=True, timeout=300)

def sf_ids(d):
    p = sf(d, "export")
    return {json.loads(l)["id"] for l in p.stdout.splitlines() if l.strip()}

def our_ids(w, flt):
    ids, until = set(), None
    while True:
        f = dict(flt, limit=500)
        if until: f["until"] = until
        evs, _ = w.req("all", f)
        ids |= {e["id"] for e in evs}
        if len(evs) < 500: return ids
        until = min(e["created_at"] for e in evs)

a, b = Key(), Key()
base = int(time.time()) - 30 * 86400 - 200000   # strfry rejects events older than 3 years
common = [a.ev(f"c{k}", 1, [], base + k * 11) for k in range(300)]
ours = [b.ev(f"o{k}", 1, [], base + 50 + k * 7) for k in range(100)]
theirs = [a.ev(f"s{k}", 1, [], base + 70 + k * 5) for k in range(80)]
same_ts = [b.ev(f"t{k}", 1, [], base + 99999) for k in range(40)]          # one shared timestamp
dm = b.ev("cipher", 4, [["p", a.pk]], base + 123)

# ---- 1. strfry initiates against us --------------------------------------
r = Relay("sync_enabled = 1\n")
w = WS(r.port)
check("our relay: events stored", publish_all(w, common + ours + same_ts[:20] + [dm]) == 421)
d = strfry_env(free_port())
p = sf(d, "import", inp="".join(json.dumps(e) + "\n" for e in common + theirs + same_ts[20:]))
check("strfry: events imported", len(sf_ids(d)) == 400, p.stderr[-300:])
p = sf(d, "sync", r.url, "--dir", "both", "--filter", "{}")
union = {e["id"] for e in common + ours + theirs + same_ts}
got_sf, got_us = sf_ids(d), our_ids(w, {"kinds": [1]})
check("strfry sync --dir both: rc 0", p.returncode == 0, p.stderr[-500:])
check("strfry now holds the union (our DM never offered)", got_sf == union and dm["id"] not in got_sf,
      (len(got_sf), len(union)))
check("we now hold the union (strfry uploaded its events)", got_us == union, (len(got_us), len(union)))
p = sf(d, "sync", r.url, "--dir", "none", "--print-missing", "--filter", "{}", "--frame-size-limit", "4096")
check("second sync (frame limit 4096): nothing missing", p.returncode == 0 and not [l for l in p.stdout.splitlines() if l.strip()],
      (p.returncode, p.stdout[:200], p.stderr[-300:]))
r.stop()

# ---- 2. we initiate against strfry ---------------------------------------
port = free_port()
d2 = strfry_env(port)
sf(d2, "import", inp="".join(json.dumps(e) + "\n" for e in common + theirs + same_ts))
relay = subprocess.Popen([SF, "--config=" + os.path.join(d2, "strfry.conf"), "relay"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    for _ in range(200):
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=.1): break
        except OSError: time.sleep(.05)
    ws = WS(port)
    mine = items_of(common + ours + same_ts[:10])
    for lim in (0, 4096, 60000):
        res, err = sync(ws, f"x{lim}", {}, mine, "c", lim)
        check(f"our initiator vs strfry (frame limit {lim}): exact difference",
              res and res[0] == {e["id"] for e in ours} and res[1] == {e["id"] for e in theirs + same_ts[10:]},
              (err, res and (len(res[0]), len(res[1]))))
    res, err = sync(ws, "f", {"authors": [b.pk]}, items_of(ours), "c")
    check("our initiator vs strfry, filter {authors:[b]}: needs only b's shared-timestamp events",
          res and not res[0] - {e["id"] for e in ours} and res[1] == {e["id"] for e in same_ts}, (err, res and (len(res[0]), len(res[1]))))
    ws.close()
finally:
    relay.terminate(); relay.wait(timeout=20)
sys.exit(summary())
