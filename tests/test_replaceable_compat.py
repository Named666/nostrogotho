#!/usr/bin/env python3
"""NIP-01 / NIP-09 compatibility cases found by mikedilger/relay-tester
(strfry passes them): a superseded replaceable / addressable version is
refused (OK false "replaced:") and stays refused on resend; an "a"-tag
deletion removes versions up to AND including its created_at, only for its
own address; a version at or before an address deletion is refused even
after the original was accepted once (recent-id cache must not answer
"duplicate: true"); a version after the deletion is accepted."""
import os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ngtest import Key, WS, Relay, check, summary

r = Relay("")
k, other = Key(), Key()
now = int(time.time())
w = WS(r.port)

def ok(m): return m is not None and m[0] == "OK" and m[2] is True
def refused(m, prefix): return m is not None and m[0] == "OK" and m[2] is False and m[3].startswith(prefix)
def ids(*filters): return {e["id"] for e in w.req("q%d" % time.monotonic_ns(), *filters)[0]}

# --- superseded replaceable (kind 0) and addressable (kind 30023) ---
old0, new0 = k.ev("old", 0, [], now - 300), k.ev("new", 0, [], now - 100)
check("replaceable old accepted first", ok(w.publish(old0)))
check("replaceable newer accepted", ok(w.publish(new0)))
check("old replaceable resend -> OK false replaced:", refused(w.publish(old0), "replaced:"), w.publish(old0))
check("old replaceable resend again -> still replaced: (not a cached duplicate)", refused(w.publish(old0), "replaced:"))
check("exact resend of the current version -> OK true duplicate:", (lambda m: m and m[2] is True and m[3].startswith("duplicate:"))(w.publish(new0)))
check("only the newer kind 0 is stored", ids({"authors": [k.pk], "kinds": [0]}) == {new0["id"]})

olda = k.ev("v1", 30023, [["d", "art"]], now - 300)
newa = k.ev("v2", 30023, [["d", "art"]], now - 100)
check("addressable v1, v2 accepted", ok(w.publish(olda)) and ok(w.publish(newa)))
check("old addressable resend -> OK false replaced:", refused(w.publish(olda), "replaced:"))
other_d = k.ev("other d", 30023, [["d", "art-x"]], now - 300)
check("older version of another d is independent", ok(w.publish(other_d)))

# --- a-tag deletion, same second as the target ---
t = now - 50
tgt = k.ev("wrong", 30023, [["d", "same-second"]], t)
check("target accepted", ok(w.publish(tgt)))
bound = [k.ev("other d", 30023, [["d", "same-second-x"]], t),
         other.ev("other author", 30023, [["d", "same-second"]], t),
         k.ev("other kind", 30024, [["d", "same-second"]], t)]
check("bound-check events accepted", all(ok(w.publish(e)) for e in bound))
addr = "30023:%s:same-second" % k.pk
d1 = k.ev("", 5, [["a", addr]], t)
check("deletion accepted", ok(w.publish(d1)))
check("a-tag deletes the version with the same created_at", ids({"ids": [tgt["id"]]}) == set())
check("a-tag deletion bound by kind, author and d", ids({"ids": [e["id"] for e in bound]}) == {e["id"] for e in bound})
check("resend of the deleted version -> OK false blocked:", refused(w.publish(tgt), "blocked:"))
v_before = k.ev("before", 30023, [["d", "same-second"]], t - 10)
check("new version older than the deletion -> blocked:", refused(w.publish(v_before), "blocked:"))
v_after = k.ev("after", 30023, [["d", "same-second"]], t + 10)
check("version after the deletion accepted", ok(w.publish(v_after)))

# --- replaceable (kind 10002) deleted by "<kind>:<pubkey>:" and by "<kind>:<pubkey>" ---
for form in ("10002:%s:" % k.pk, "10002:%s" % k.pk):
    t2 = int(time.time()) - 5
    rl = k.ev("", 10002, [["r", "wss://x.example/%d" % len(form)]], t2 - 1)
    w.publish(rl)
    check(f"delete replaceable via {form[:6]}... accepted", ok(w.publish(k.ev("", 5, [["a", form]], t2))))
    check(f"replaceable deleted ({len(form)})", ids({"authors": [k.pk], "kinds": [10002], "until": t2}) == set())
    check(f"older replaceable refused after deletion ({len(form)})", refused(w.publish(k.ev("", 10002, [], t2 - 2)), "blocked:"))
    time.sleep(1.1)

# --- "k" tag that excludes the kind: no deletion, no block ---
t3 = int(time.time()) - 3
kk = k.ev("kept", 30023, [["d", "k-guard"]], t3 - 1)
w.publish(kk)
w.publish(k.ev("", 5, [["a", "30023:%s:k-guard" % k.pk], ["k", "1"]], t3))
check("deletion with a non-matching k tag deletes nothing", ids({"ids": [kk["id"]]}) == {kk["id"]})
check("and does not block an older version from replacement order", refused(w.publish(k.ev("older", 30023, [["d", "k-guard"]], t3 - 2)), "replaced:"))

w.close(); r.stop()
summary()
