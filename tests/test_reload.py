#!/usr/bin/env python3
"""Config hot reload: a changed file (or SIGHUP) applies live settings without
dropping connections or subscriptions; startup-only keys keep their running
value; an invalid file is rejected whole and the running config stays."""
import json, os, signal, sys, time
sys.path.insert(0, os.path.dirname(__file__))
from ngtest import Key, Relay, WS, check, summary


def info(r):
    return json.loads(r.http("/", {"Accept": "application/nostr+json"})[1])


def write(r, text):
    with open(r.conf + ".tmp", "w") as f: f.write(text)
    os.replace(r.conf + ".tmp", r.conf)      # like an editor's atomic save


def wait_for(cond, timeout=10):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        if cond(): return True
        time.sleep(.1)
    return False


def live(a, b, k, sub):
    """b publishes; a receives it on its existing subscription sub."""
    ev = k.ev(f"live {time.monotonic()}")
    ok = b.publish(ev)
    m = a.recv(5)
    return bool(ok and ok[0] == "OK" and ok[2] and m and m[0] == "EVENT" and m[1] == sub and m[2]["id"] == ev["id"])


k = Key()
base = "relay_name = one\nmax_limit = 500\n"
r = Relay(base)
a, b = WS(r.port), WS(r.port)
for i in range(5): b.publish(k.ev(f"stored {i}"))
evs, end = a.req("live", {"kinds": [1], "since": int(time.time()) + 1})
check("subscription open", end and end[0] == "EOSE")
i0 = info(r)
check("startup values", i0["name"] == "one" and i0["limitation"]["max_limit"] == 500, i0.get("name"))
mml = i0["limitation"]["max_message_length"]

# 1. live keys apply, the connection and its subscription survive
write(r, "relay_name = two\nmax_limit = 2\nmax_message_length = 1048576\n")
check("file change reloaded", wait_for(lambda: info(r)["name"] == "two"), r.logtext()[-300:])
i1 = info(r)
check("live key applied (max_limit)", i1["limitation"]["max_limit"] == 2, i1["limitation"])
check("startup-only key keeps its running value", i1["limitation"]["max_message_length"] == mml, i1["limitation"])
check("reload says which keys need a restart", "next start" in r.logtext(), r.logtext()[-200:])
check("connection kept, subscription delivers", live(a, b, k, "live"))
evs, end = a.req("q1", {"kinds": [1], "limit": 100})
check("new REQ uses the reloaded max_limit", len(evs) == 2 and end[0] == "EOSE", len(evs))
a.send(["CLOSE", "q1"])

# 2. a plugin setting (NIP-13 PoW) applies live
write(r, "relay_name = two\nmax_limit = 2\nmin_pow_difficulty = 30\n")
check("min_pow reloaded", wait_for(lambda: info(r)["limitation"].get("min_pow_difficulty") == 30))
ok = b.publish(k.ev("no pow"))
check("NIP-13 plugin enforces the reloaded difficulty", ok and ok[0] == "OK" and not ok[2] and "pow" in ok[3], ok)

# 3. an invalid file is rejected whole: the running config stays
n_rej = r.logtext().count("rejected")
write(r, "relay_name = three\nmax_limit = banana\n")
check("invalid config rejected", wait_for(lambda: r.logtext().count("rejected") > n_rej), r.logtext()[-300:])
i2 = info(r)
check("running config kept after a rejected reload", i2["name"] == "two" and i2["limitation"]["max_limit"] == 2, i2.get("name"))
write(r, "relay_name = two\nmax_limit = 2\n")
check("valid again reloads", wait_for(lambda: info(r)["limitation"].get("min_pow_difficulty", 0) == 0))
check("connection survived every reload", live(a, b, k, "live") and not a.closed and not b.closed)
a.close(); b.close(); r.stop()

# 4. config_reload = 0: the file is not watched, SIGHUP still reloads
r = Relay("config_reload = 0\nrelay_name = one\n")
a, b = WS(r.port), WS(r.port)
a.req("live", {"kinds": [1], "since": int(time.time()) + 1})
write(r, "config_reload = 0\nrelay_name = hup\n")
time.sleep(2.5)
check("config_reload = 0: a file change alone does not reload", info(r)["name"] == "one")
r.p.send_signal(signal.SIGHUP)
check("SIGHUP reloads", wait_for(lambda: info(r)["name"] == "hup"))
check("SIGHUP keeps connections and subscriptions", live(a, b, k, "live"))
a.close(); b.close(); r.stop()
check("relay exited cleanly", r.p.returncode == 0, r.p.returncode)
sys.exit(summary())
