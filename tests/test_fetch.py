#!/usr/bin/env python3
"""On-demand fetch of local misses (Phase D, acquire_fetch_misses): a REQ for
event ids, or for kinds 0 / 3 / 10002 of authors, that this relay does not
have asks eligible upstreams once (bounded, deduplicated); the reply's EOSE
then carries no NIP-67 "finish" (no false completeness), the fetched events
take the normal ingestion path and arrive on the still-open subscription,
and a later REQ finds them stored (EOSE "finish"). Not for big id lists
(> 64), not for other filter shapes, not with acquire_fetch_misses = 0."""
import os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary, until
from fakeup import Upstream

now = int(time.time())
A, P = Key(), Key()
E = A.ev("only upstream", 1, [], now - 100)
prof = P.ev('{"name":"p"}', 0, [], now - 100)
rl = P.ev("", 10002, [["r", "wss://x.example"]], now - 100)
other = A.ev("not asked for", 1, [], now - 90)
u = Upstream([E, prof, rl, other])

def relay(extra=""):
    return Relay(f"acquire = 1\nacquire_relay = {u.url}\nacquire_firehose = 0\nacquire_hinted_relays = 0\n"
                 f"acquire_reconnect_min_ms = 100\n{extra}")

def wait_open(r, secs=15):
    t0 = time.monotonic()
    while time.monotonic() - t0 < secs:
        if "acquire: connected to" in r.logtext(): return True
        time.sleep(0.05)
    return False

def live(ws, sub, secs=8):
    """events arriving on sub after its EOSE"""
    got = []; t0 = time.monotonic()
    while time.monotonic() - t0 < secs:
        m = ws.recv(0.5)
        if m and m[0] == "EVENT" and m[1] == sub: got.append(m[2]); break
    return got

r = relay()
check("upstream connected", wait_open(r))
ws = WS(r.port)
evs, eose = ws.req("a", {"ids": [E["id"]]})
check("missing id: no stored rows, EOSE without finish", evs == [] and eose and eose[0] == "EOSE" and eose[2:] in ([[]], []), eose)
got = live(ws, "a")
check("fetched event arrives on the open subscription", [e["id"] for e in got] == [E["id"]], got)
evs, eose = ws.req("b", {"ids": [E["id"]]})
check("now stored: stored row + EOSE finish", [e["id"] for e in evs] == [E["id"]] and eose[2:] == [["finish"]], eose)

evs, eose = ws.req("c", {"kinds": [0], "authors": [P.pk]})
check("missing profile: EOSE without finish", evs == [] and eose[2:] in ([[]], []), eose)
got = live(ws, "c")
check("profile fetched and delivered live", [e["id"] for e in got] == [prof["id"]], got)
polls = iter(range(1000))
def stored(f):                       # one REQ per poll, own sub id, closed again: a live copy
    sub = f"d{next(polls)}"          # sent to an earlier poll's sub is not counted twice
    evs, _ = ws.req(sub, f); ws.send(["CLOSE", sub]); return evs
evs = until(lambda: stored({"kinds": [10002], "authors": [P.pk]}), 10)
check("the same fetch brought the relay list (kinds 0, 3, 10002)", [e["id"] for e in evs] == [rl["id"]], evs)
evs, eose = ws.req("e", {"kinds": [1], "authors": [A.pk]})
check("other filter shapes do not fetch (kind 1 by author: stored only)", [e["id"] for e in evs] == [E["id"]] and eose[2:] == [["finish"]], (len(evs), eose))
ghost = "ab" * 32
evs, eose = ws.req("f", {"ids": [ghost]})
evs2, eose2 = ws.req("g", {"ids": [ghost]})
check("unknown id: asked once, still pending right after (no finish twice)", eose[2:] in ([[]], []) and eose2[2:] in ([[]], []), (eose, eose2))
big = [("%064x" % i) for i in range(65)]
evs, eose = ws.req("h", {"ids": big})
check("65 ids: over the bound, no fetch (finish)", eose[2:] == [["finish"]], eose)
ngf = until(lambda: [m for m in u.reqs() if m[1] == "ngf"], 10, ok=lambda v: len(v) >= 3)
check("upstream got fetch REQs: ids + authors/kinds 0,3,10002 (3 total)",
      len(ngf) == 3 and ngf[0][2] == {"ids": [E["id"]]} and ngf[1][2] == {"authors": [P.pk], "kinds": [0, 3, 10002]}, ngf)
closes = until(lambda: sum(1 for m in u.msgs if m[0] == "CLOSE" and m[1] == "ngf"), 5, ok=lambda n: n >= 3)
check("fetch REQs closed after EOSE", closes and closes >= 3, closes)
r.stop()
m = re.search(r"fetch_asked=(\d+) fetch_reqs=(\d+) fetch_events=(\d+) fetch_timeouts=(\d+)", r.logtext())
check("stats: 3 asked, 3 REQs, 2+ events", m and m.group(1) == "3" and m.group(2) == "3" and int(m.group(3)) >= 3, m and m.group(0))

# source outage while a fetch is pending: local reads are never blocked
u2 = Upstream([E])
u2.mute.add("ngf")                                   # hangs on fetches
r = Relay(f"acquire = 1\nacquire_relay = {u2.url}\nacquire_firehose = 0\nacquire_hinted_relays = 0\n"
          "acquire_reconnect_min_ms = 100\nstats_log_secs = 1\n")
check("outage: upstream connected", wait_open(r))
ws = WS(r.port)
loc = A.ev("local note", 1, [], now - 50)
m = ws.publish(loc); assert m and m[2], m
for s in ("w1", "w2"): ws.req(s, {"kinds": [1], "limit": 5})       # second miss: cached
gone = "cd" * 32
t0 = time.monotonic(); evs, eose = ws.req("p", {"ids": [gone]}); tp = time.monotonic() - t0
check("hung source: the fetching REQ still gets its EOSE at once (no finish)", tp < 1.0 and eose[2:] in ([[]], []), (tp, eose))
check("the hung fetch was sent", until(lambda: any(m[1] == "ngf" for m in u2.reqs()), 10), u2.reqs())
t0 = time.monotonic(); evs, eose = ws.req("q", {"kinds": [1], "limit": 5}); tq = time.monotonic() - t0
check("while it is pending: the cached query answers at once", tq < 0.5 and [e["id"] for e in evs][:1] == [loc["id"]], (tq, len(evs)))
u2.stop(); u2.drop()                                 # the source goes away mid-fetch
t0 = time.monotonic()
while "acquire: disconnected from" not in r.logtext() and time.monotonic() - t0 < 5: time.sleep(0.05)
time.sleep(0.5)                                      # reconnect attempts now fail
t0 = time.monotonic(); evs, eose = ws.req("s", {"ids": [loc["id"]]}); ts = time.monotonic() - t0
check("source down: stored reads answer at once with finish", ts < 0.5 and [e["id"] for e in evs] == [loc["id"]] and eose[2:] == [["finish"]], (ts, eose))
t0 = time.monotonic(); evs, eose = ws.req("t", {"kinds": [1], "limit": 5}); tt = time.monotonic() - t0
check("source down: cached query answers at once", tt < 0.5 and [e["id"] for e in evs][:1] == [loc["id"]], tt)
evs, eose = ws.req("v", {"ids": ["ef" * 32]})
check("no open upstream: a miss is not fetched, local EOSE finish", eose[2:] == [["finish"]], eose)
fstats = lambda: re.findall(r"stats: .* fetch_asked=(\d+) fetch_reqs=(\d+)", r.logtext())
m = until(fstats, 10, ok=lambda v: v and v[-1] == ("1", "1"))
check("live stats line carries the fetch counters (1 asked, 1 REQ)", m and m[-1] == ("1", "1"), m[-1:])
r.stop()

r = relay("acquire_fetch_misses = 0\n")
wait_open(r)
ws = WS(r.port)
evs, eose = ws.req("a", {"ids": [other["id"]]})
got = live(ws, "a", 2)
check("acquire_fetch_misses = 0: EOSE finish, nothing fetched", eose[2:] == [["finish"]] and got == [], (eose, got))
r.stop()
# Inspect the actual subscriptions on three independently selected relays.
# The unknown author in each round gives every seed a positive barrier.
peers = [Upstream([]) for _ in range(3)]
x, y, z = peers
routes = Relay("acquire = 1\nacquire_firehose = 0\nacquire_hinted_relays = 0\n"
               "projections = 0\nquery_cache_mb = 4\n" +
               "".join(f"acquire_relay = {peer.url}\n" for peer in peers))
check("all discovery relays connected", until(lambda: routes.logtext().count("acquire: connected to") == len(peers)))
client = WS(routes.port)
alice, bob, empty, offline, malformed, long_list = [Key() for _ in range(6)]

def publish_list(key, tags, stamp):
    event = key.ev("", 10002, tags, stamp)
    reply = client.publish(event)
    assert reply and reply[2], reply
    return event

def round_trip(label, keys, expected, *extra_filters, kinds=(0,)):
    marker = Key().pk
    starts = [len(peer.reqs()) for peer in peers]
    client.req("route", {"kinds": list(kinds), "authors": [k.pk for k in keys] + [marker]}, *extra_filters)
    def captured():
        return [[f for m in peer.reqs()[start:] if m[1] == "ngf" for f in m[2:]]
                for peer, start in zip(peers, starts)]
    filters = until(captured, 5, ok=lambda batches: all(any(marker in f.get("authors", []) for f in fs) for fs in batches))
    authors = [[pk for f in fs for pk in f.get("authors", [])] for fs in filters]
    check(label, [sorted(a) for a in authors] ==
          [sorted([k.pk for k in allowed] + [marker]) for allowed in expected], authors)
    return filters

publish_list(alice, [["r", x.url + "/", "write"], ["r", y.url, "read"]], now - 50)
publish_list(bob, [["r", x.url, "future"], ["r", y.url]], now - 50)
publish_list(empty, [], now - 50)
publish_list(offline, [["r", "wss://offline.example", "write"], ["r", z.url, "read"]], now - 50)
publish_list(malformed, [["r", z.url, "invalid"], ["r", x.url, "read"]], now - 50)
publish_list(long_list, [["r", f"wss://relay{i}.example"] for i in range(35)] +
             [["r", z.url, "read"], ["r", z.url, "write"]], now - 50)
qualified = "12" * 32
filters = round_trip("mixed signed lists, empty outboxes and a long list", [alice, bob, empty, offline, malformed, long_list], [[alice], [bob], [long_list]],
                     {"ids": [qualified], "authors": [alice.pk]})
check("an author-qualified id is never widened to a bare id", all("ids" not in f for fs in filters for f in fs), filters)
round_trip("unchanged signed revision stays deduplicated", [alice], [[], [], []])
publish_list(alice, [["r", y.url]], now - 40)
round_trip("replacement reroutes inside the negative-cache window", [alice], [[], [alice], []], kinds=(0, 10002))
publish_list(alice, [], now - 30)
round_trip("withdrawing the last outbox takes effect immediately", [alice], [[], [], []])

# The lowest id wins an equal-time replacement in NIP-01 mode.
ties = [(alice.ev("", 10002, [["r", peer.url, "write"]], now - 20), i) for i, peer in enumerate(peers[:2])]
(winner, dest), (loser, _) = sorted(ties, key=lambda pair: pair[0]["id"])
assert client.publish(loser)[2]
assert client.publish(winner)[2]
expected = [[], [], []]; expected[dest].append(alice)
round_trip("equal-time winner supplies the routes", [alice], expected)
client.close(); routes.stop()
for peer in peers: peer.stop()
sys.exit(summary())
