#!/usr/bin/env python3
"""NIPs nostr-rs-relay lists (02, 03, 12, 15 EOSE, 16, 20, 22 created_at
limits, 28, 33, 91): observable behavior against a live relay, one relay per
section. Run in both tag index modes (nip_compat, nip_compat_sqlite).
Usage: tests/test_nip_compat.py [section ...]"""
import json, sys, time
sys.path.insert(0, __import__("os").path.dirname(__file__))
from ngtest import Key, WS, Relay, check, summary

SECTIONS = {}
def section(fn): SECTIONS[fn.__name__] = fn; return fn
def ids(evs): return [e["id"] for e in evs]
def idset(evs): return {e["id"] for e in evs}


@section
def nip91():
    """NIP-91 AND tag filters (PR #2252): &t, &t + #t, #t&, limits, COUNT, live."""
    r = Relay(); w = WS(r.port); k = Key()
    now = int(time.time())
    mc = k.ev("meme cat", 1, [["t", "meme"], ["t", "cat"]], ca=now - 50)
    mcb = k.ev("meme cat black", 1, [["t", "meme"], ["t", "cat"], ["t", "black"]], ca=now - 40)
    mcw = k.ev("meme cat white", 1, [["t", "meme"], ["t", "cat"], ["t", "white"]], ca=now - 30)
    m_only = k.ev("meme", 1, [["t", "meme"]], ca=now - 20)
    c_only = k.ev("cat", 1, [["t", "cat"], ["t", "black"]], ca=now - 10)
    other_kind = k.ev("meme cat k7", 7, [["t", "meme"], ["t", "cat"]], ca=now - 5)
    for e in (mc, mcb, mcw, m_only, c_only, other_kind):
        m = w.publish(e); assert m and m[2], m
    evs, end = w.req("a", {"kinds": [1], "&t": ["meme", "cat"]})
    check("&t [meme, cat]: only events tagged with both", idset(evs) == {mc["id"], mcb["id"], mcw["id"]} and end[0] == "EOSE", ids(evs))
    check("&t results newest first", ids(evs) == [mcw["id"], mcb["id"], mc["id"]], ids(evs))
    evs, _ = w.req("b", {"kinds": [1], "&t": ["meme", "cat"], "#t": ["meme", "cat", "black", "white"]})
    check("spec example: &t [meme, cat] + #t [meme, cat, black, white] -> both AND (black OR white)",
          idset(evs) == {mcb["id"], mcw["id"]}, ids(evs))
    evs, _ = w.req("c", {"kinds": [1], "&t": ["meme", "cat"], "#t": ["meme", "cat"]})
    check("#t repeating only the & values (client compat form) imposes nothing more",
          idset(evs) == {mc["id"], mcb["id"], mcw["id"]}, ids(evs))
    evs, _ = w.req("d", {"kinds": [1], "#t&": ["meme", "cat"]})
    check("#t& (nostr-rs-relay spelling) is the same AND", idset(evs) == {mc["id"], mcb["id"], mcw["id"]}, ids(evs))
    evs, _ = w.req("e", {"&t": ["meme", "cat"]})
    check("&t without kinds also matches the kind 7", idset(evs) == {mc["id"], mcb["id"], mcw["id"], other_kind["id"]}, ids(evs))
    evs, _ = w.req("f", {"kinds": [1], "&t": ["meme", "nope"]})
    check("an & value no event has: nothing", evs == [], ids(evs))
    evs, _ = w.req("g", {"kinds": [1], "&t": ["cat"], "#t": ["black"]})
    check("&t [cat] + #t [black]", idset(evs) == {mcb["id"], c_only["id"]}, ids(evs))
    evs, _ = w.req("h", {"kinds": [1], "&t": ["meme", "cat"], "limit": 2})
    check("limit applies after the AND", ids(evs) == [mcw["id"], mcb["id"]], ids(evs))
    _, c = w.req("i", {"kinds": [1], "&t": ["meme", "cat"]}, verb="COUNT")
    check("COUNT with &t", c and c[0] == "COUNT" and c[2]["count"] == 3, c)
    _, end = w.req("j", {"&t": [str(i) for i in range(33)]})
    check("33 & values -> CLOSED error: (at most 32)", end and end[0] == "CLOSED" and end[2].startswith("error:"), end)
    _, end = w.req("k", {"&t": []})
    check("empty & list -> CLOSED invalid:", end and end[0] == "CLOSED" and end[2].startswith("invalid:"), end)
    _, end = w.req("l", {"&e": ["xyz"]})
    check("&e values must be 64-hex like #e", end and end[0] == "CLOSED" and end[2].startswith("invalid:"), end)
    # &p over two recipients (NIP-17 style "messages between all parties")
    a, b = Key(), Key()
    both = k.ev("to a and b", 1, [["p", a.pk], ["p", b.pk]])
    only_a = k.ev("to a", 1, [["p", a.pk]])
    w.publish(both); w.publish(only_a)
    evs, _ = w.req("p", {"&p": [a.pk, b.pk]})
    check("&p [a, b]: only the event naming both", ids(evs) == [both["id"]], ids(evs))
    # live: a subscription with & sees only matching new events
    live = WS(r.port)
    _, end = live.req("live", {"kinds": [1], "&t": ["x1", "x2"], "limit": 0})
    check("live & subscription: EOSE", end and end[0] == "EOSE", end)
    miss = k.ev("x1 only", 1, [["t", "x1"]]); hit = k.ev("x1 x2", 1, [["t", "x2"], ["t", "x1"]])
    w.publish(miss); w.publish(hit)
    got = []
    while True:
        m = live.recv(1)
        if m is None: break
        if m[0] == "EVENT": got.append(m[2]["id"])
    check("live: only the event with both values is delivered", got == [hit["id"]], got)
    r.stop()


@section
def nip02():
    """NIP-02 follow list: kind 3 is replaceable (newest wins; equal created_at: lowest id)."""
    r = Relay(); w = WS(r.port); k = Key(); f1, f2 = Key(), Key()
    now = int(time.time())
    new = k.ev("", 3, [["p", f2.pk, "wss://r.example", "bob"]], ca=now - 10)
    old = k.ev("", 3, [["p", f1.pk]], ca=now - 100)
    w.publish(new)
    m = w.publish(old)
    check("an older kind 3 after a newer one is not stored", m and m[0] == "OK", m)
    evs, _ = w.req("a", {"kinds": [3], "authors": [k.pk]})
    check("only the newest kind 3 is served", ids(evs) == [new["id"]], ids(evs))
    newer = k.ev("", 3, [["p", f1.pk], ["p", f2.pk]], ca=now - 5)
    w.publish(newer)
    evs, _ = w.req("b", {"kinds": [3], "authors": [k.pk]})
    check("a newer kind 3 replaces it", ids(evs) == [newer["id"]], ids(evs))
    evs, _ = w.req("c", {"kinds": [3], "#p": [f2.pk]})
    check("#p finds the current list only", ids(evs) == [newer["id"]], ids(evs))
    t = now - 1
    x, y = k.ev("x", 3, [], ca=t), k.ev("y", 3, [], ca=t)
    lo, hi = sorted([x, y], key=lambda e: e["id"])
    w.publish(hi); w.publish(lo)
    evs, _ = w.req("d", {"kinds": [3], "authors": [k.pk]})
    check("equal created_at: the lowest id is kept (published second)", ids(evs) == [lo["id"]], ids(evs))
    w.publish(hi)
    evs, _ = w.req("e", {"kinds": [3], "authors": [k.pk]})
    check("equal created_at: the higher id does not replace it", ids(evs) == [lo["id"]], ids(evs))
    r.stop()


@section
def nip03():
    """NIP-03 OpenTimestamps attestations (kind 1040): stored, queryable by #e and #k."""
    r = Relay(); w = WS(r.port); k = Key()
    target = k.ev("timestamp me")
    w.publish(target)
    ots = k.ev("AE9wZW5UaW1lc3RhbXBzAABQcm9vZgC/ieLohOiSlAEI", 1040, [["e", target["id"], "wss://r.example"], ["k", "1"]])
    m = w.publish(ots)
    check("kind 1040 accepted (the relay stores; clients verify the proof)", m and m[2] is True, m)
    evs, _ = w.req("a", {"kinds": [1040], "#e": [target["id"]]})
    check("attestation found by #e", ids(evs) == [ots["id"]], ids(evs))
    evs, _ = w.req("b", {"kinds": [1040], "#k": ["1"]})
    check("attestation found by #k", ids(evs) == [ots["id"]], ids(evs))
    r.stop()


@section
def nip12():
    """NIP-12 (now NIP-01) generic tag queries on any single letter, NIP-22 comment tags."""
    r = Relay(); w = WS(r.port); k = Key()
    root = k.ev("article")
    w.publish(root)
    comment = k.ev("nice", 1111, [["E", root["id"], "", k.pk], ["K", "1"], ["P", k.pk], ["e", root["id"]], ["k", "1"], ["p", k.pk]])
    geo = k.ev("here", 1, [["g", "u4pruydqqvj"], ["r", "https://example.com/"]])
    for e in (comment, geo): w.publish(e)
    evs, _ = w.req("a", {"#E": [root["id"]]})
    check("#E (uppercase, NIP-22 root scope)", ids(evs) == [comment["id"]], ids(evs))
    evs, _ = w.req("b", {"kinds": [1111], "#K": ["1"]})
    check("#K", ids(evs) == [comment["id"]], ids(evs))
    evs, _ = w.req("c", {"#g": ["u4pruydqqvj"]})
    check("#g", ids(evs) == [geo["id"]], ids(evs))
    evs, _ = w.req("d", {"#r": ["https://example.com/"]})
    check("#r", ids(evs) == [geo["id"]], ids(evs))
    evs, _ = w.req("e", {"#E": [root["id"].upper()]})
    check("tag values match exactly (case-sensitive)", evs == [], ids(evs))
    r.stop()


@section
def nip15_eose():
    """Old NIP-15 (now NIP-01): EOSE after the stored events, then live events."""
    r = Relay(); w = WS(r.port); k = Key()
    stored = k.ev("stored", ca=int(time.time()) - 5)
    w.publish(stored)
    sub = WS(r.port)
    sub.send(["REQ", "s", {"authors": [k.pk]}])
    order = []
    while True:
        m = sub.recv(2)
        if m is None: break
        order.append(m[0] if m[0] != "EVENT" else ("EVENT", m[2]["id"]))
        if m[0] == "EOSE": break
    check("stored event, then EOSE", order == [("EVENT", stored["id"]), "EOSE"], order)
    live = k.ev("live")
    w.publish(live)
    m = sub.recv(3)
    check("a new matching event follows the EOSE", m and m[0] == "EVENT" and m[2]["id"] == live["id"], m)
    r.stop()


@section
def nip16():
    """NIP-16 (now NIP-01) event treatment: replaceable 10000-19999 and 0, ephemeral 20000-29999."""
    r = Relay(); w = WS(r.port); k = Key()
    now = int(time.time())
    a, b = k.ev("v1", 10002, [["r", "wss://a"]], ca=now - 10), k.ev("v2", 10002, [["r", "wss://b"]], ca=now - 5)
    w.publish(a); w.publish(b)
    evs, _ = w.req("a", {"kinds": [10002], "authors": [k.pk]})
    check("replaceable 10002: newest only", ids(evs) == [b["id"]], ids(evs))
    p1, p2 = k.ev('{"name":"a"}', 0, ca=now - 10), k.ev('{"name":"b"}', 0, ca=now - 5)
    w.publish(p2); w.publish(p1)
    evs, _ = w.req("b", {"kinds": [0], "authors": [k.pk]})
    check("kind 0: newest only, an older one never replaces it", ids(evs) == [p2["id"]], ids(evs))
    sub = WS(r.port)
    sub.req("live", {"kinds": [20001], "limit": 0})
    eph = k.ev("ping", 20001)
    m = w.publish(eph)
    check("ephemeral event accepted", m and m[2] is True, m)
    m = sub.recv(3)
    check("ephemeral event delivered live", m and m[0] == "EVENT" and m[2]["id"] == eph["id"], m)
    evs, _ = w.req("c", {"kinds": [20001]})
    check("ephemeral event not stored", evs == [], ids(evs))
    r.stop()


@section
def nip20():
    """NIP-20 (now NIP-01) OK results with machine-readable prefixes."""
    r = Relay(); w = WS(r.port); k = Key()
    e = k.ev("hello")
    m = w.publish(e)
    check("accepted -> OK true", m and m[0] == "OK" and m[1] == e["id"] and m[2] is True, m)
    m = w.publish(e)
    check("again -> OK true duplicate:", m and m[2] is True and m[3].startswith("duplicate:"), m)
    bad = dict(k.ev("tampered")); bad["content"] = "changed"
    m = w.publish(bad)
    check("id mismatch -> OK false invalid:", m and m[2] is False and m[3].startswith("invalid:"), m)
    bad = dict(k.ev("bad sig")); bad["sig"] = "00" * 64
    m = w.publish(bad)
    check("bad signature -> OK false invalid:", m and m[2] is False and m[3].startswith("invalid:"), m)
    r.stop()


@section
def nip22_created_at():
    """Old NIP-22: created_at limits (created_at_lower_limit / created_at_upper_limit), in NIP-11."""
    r = Relay(); w = WS(r.port); k = Key()
    now = int(time.time())
    m = w.publish(k.ev("far future", ca=now + 2000))
    check("default upper limit 900 s: +2000 s -> OK false invalid:", m and m[2] is False and m[3].startswith("invalid:")
          and "created_at" in m[3], m)
    m = w.publish(k.ev("near future", ca=now + 60))
    check("+60 s accepted", m and m[2] is True, m)
    m = w.publish(k.ev("ancient", ca=1000))
    check("no lower limit by default: created_at 1000 accepted", m and m[2] is True, m)
    r.stop()
    r = Relay("created_at_lower_limit = 3600\ncreated_at_upper_limit = 30\n"); w = WS(r.port)
    m = w.publish(k.ev("old", ca=now - 7200))
    check("lower limit 3600: two hours old -> OK false invalid:", m and m[2] is False and m[3].startswith("invalid:"), m)
    m = w.publish(k.ev("recent", ca=now - 600))
    check("ten minutes old accepted", m and m[2] is True, m)
    m = w.publish(k.ev("future", ca=now + 120))
    check("upper limit 30: +120 s refused", m and m[2] is False and m[3].startswith("invalid:"), m)
    _, body = r.http("/", {"Accept": "application/nostr+json"})
    lim = json.loads(body).get("limitation", {})
    check("NIP-11 limitation shows both limits", lim.get("created_at_lower_limit") == 3600 and lim.get("created_at_upper_limit") == 30, lim)
    r.stop()
    r = Relay("created_at_upper_limit = 0\n"); w = WS(r.port)
    m = w.publish(k.ev("way ahead", ca=now + 10 ** 7))
    check("upper limit 0 = off: far future accepted", m and m[2] is True, m)
    _, body = r.http("/", {"Accept": "application/nostr+json"})
    check("upper limit 0: key left out of NIP-11", "created_at_upper_limit" not in json.loads(body).get("limitation", {}), body[:200])
    r.stop()


@section
def nip28():
    """NIP-28 public chat: kinds 40-44 stored; every kind 41 kept; newest metadata by author + #e."""
    r = Relay(); w = WS(r.port); owner = Key(); other = Key()
    now = int(time.time())
    ch = owner.ev('{"name":"Demo","about":"x","picture":"","relays":[]}', 40, ca=now - 100)
    w.publish(ch)
    meta1 = owner.ev('{"name":"Demo 1"}', 41, [["e", ch["id"], "", "root"], ["t", "chat"]], ca=now - 50)
    meta2 = owner.ev('{"name":"Demo 2"}', 41, [["e", ch["id"], "", "root"]], ca=now - 40)
    spoof = other.ev('{"name":"Hijacked"}', 41, [["e", ch["id"], "", "root"]], ca=now - 30)
    msg = other.ev("hi", 42, [["e", ch["id"], "", "root"]], ca=now - 20)
    hide = owner.ev('{"reason":"spam"}', 43, [["e", msg["id"]]], ca=now - 10)
    mute = owner.ev('{"reason":"spam"}', 44, [["p", other.pk]], ca=now - 5)
    for e in (meta1, meta2, spoof, msg, hide, mute):
        m = w.publish(e); assert m and m[2], m
    evs, _ = w.req("a", {"kinds": [41], "#e": [ch["id"]], "authors": [owner.pk], "limit": 1})
    check("newest kind 41 by the channel creator", ids(evs) == [meta2["id"]], ids(evs))
    evs, _ = w.req("b", {"kinds": [41], "#e": [ch["id"]]})
    check("kind 41 is regular: all kept, another pubkey's does not evict the creator's",
          idset(evs) == {meta1["id"], meta2["id"], spoof["id"]}, ids(evs))
    evs, _ = w.req("c", {"kinds": [42], "#e": [ch["id"]]})
    check("channel messages by #e", ids(evs) == [msg["id"]], ids(evs))
    evs, _ = w.req("d", {"kinds": [43, 44], "authors": [owner.pk]})
    check("hide (43) and mute (44) stored", idset(evs) == {hide["id"], mute["id"]}, ids(evs))
    evs, _ = w.req("e", {"kinds": [41], "#t": ["chat"]})
    check("channel category by #t", ids(evs) == [meta1["id"]], ids(evs))
    r.stop()


@section
def nip33():
    """NIP-33 (now NIP-01 addressable): replaced per (kind, pubkey, d); no d tag = ""."""
    r = Relay(); w = WS(r.port); k = Key()
    now = int(time.time())
    a1 = k.ev("a v1", 30023, [["d", "a"]], ca=now - 30)
    a2 = k.ev("a v2", 30023, [["d", "a"]], ca=now - 20)
    b1 = k.ev("b v1", 30023, [["d", "b"]], ca=now - 25)
    nod = k.ev("no d", 30023, [], ca=now - 15)
    empty_d = k.ev("empty d", 30023, [["d", ""]], ca=now - 10)
    for e in (a1, a2, b1, nod, empty_d): w.publish(e)
    evs, _ = w.req("a", {"kinds": [30023], "authors": [k.pk]})
    check("one event per d: a v2, b v1, and the \"\" slot", idset(evs) == {a2["id"], b1["id"], empty_d["id"]}, ids(evs))
    evs, _ = w.req("b", {"kinds": [30023], "#d": ["a"]})
    check("#d a -> the newest only", ids(evs) == [a2["id"]], ids(evs))
    m = w.publish(a1)
    evs, _ = w.req("c", {"kinds": [30023], "#d": ["a"]})
    check("republishing the older version does not bring it back", ids(evs) == [a2["id"]], (m, ids(evs)))
    r.stop()


if __name__ == "__main__":
    for name in sys.argv[1:] or SECTIONS:
        print(f"-- {name}: {SECTIONS[name].__doc__}")
        SECTIONS[name]()
    sys.exit(summary())
