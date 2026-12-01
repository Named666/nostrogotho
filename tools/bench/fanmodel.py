"""Independent fan-out model: for each published live event, how many live
('L*') subscriptions of the 2,000 nostr-real subscribers does NIP-01 say it
matches? Mirrors the relay's gating: subscriptions naming kinds 4/1059/21059
are CLOSED (no AUTH); those kinds are never delivered; kind 5 is not
broadcast live. Prints matches per event over an index range, and the
per-connection unique count (a connection with two matching subs gets two)."""
import json, sys, collections
W = sys.argv[1]; lo, hi = int(sys.argv[2]), int(sys.argv[3])
RESTR = {4, 1059, 21059}
filters = []          # (conn, subid, fdict)
closed = 0
for conn, line in enumerate(open(f"{W}/scenario.txt")):
    parts = line.rstrip("\n").split("\t")[1:]
    for p in parts:
        m = json.loads(p)
        if m[0] != "REQ" or not m[1].startswith("L"): continue
        fs = m[2:]
        if any(set(f.get("kinds", [])) & RESTR for f in fs): closed += 1; continue
        for f in fs:
            g = {"kinds": set(f["kinds"]) if "kinds" in f else None,
                 "authors": set(f["authors"]) if "authors" in f else None,
                 "ids": set(f["ids"]) if "ids" in f else None,
                 "since": f.get("since"), "until": f.get("until"),
                 "tags": {k[1]: set(v) for k, v in f.items() if k.startswith("#")}}
            filters.append((conn, m[1], g))
bykind = collections.defaultdict(list); anykind = []
for t in filters:
    (anykind if t[2]["kinds"] is None else None) is not None and anykind.append(t)
    if t[2]["kinds"] is not None:
        for k in t[2]["kinds"]: bykind[k].append(t)
def match(g, e, tagmap):
    if g["authors"] is not None and e["pubkey"] not in g["authors"]: return False
    if g["ids"] is not None and e["id"] not in g["ids"]: return False
    if g["since"] is not None and e["created_at"] < g["since"]: return False
    if g["until"] is not None and e["created_at"] > g["until"]: return False
    for k, vals in g["tags"].items():
        if not (tagmap.get(k, set()) & vals): return False
    return True
tot_sub = tot_conn = n = 0; bykindcount = collections.Counter(); undeliv = 0
for i, line in enumerate(open(f"{W}/events.txt")):
    if i < lo: continue
    if i >= hi: break
    e = json.loads(line)[1]; n += 1
    if e["kind"] in RESTR or e["kind"] == 5: undeliv += 1; continue
    tagmap = collections.defaultdict(set)
    for t in e["tags"]:
        if len(t) >= 2 and len(t[0]) == 1: tagmap[t[0]].add(t[1])
    subs = set()
    for (conn, sid, g) in bykind.get(e["kind"], []) + anykind:
        if (conn, sid) not in subs and match(g, e, tagmap): subs.add((conn, sid))
    tot_sub += len(subs); tot_conn += len({c for c, _ in subs}); bykindcount[e["kind"]] += len(subs)
print(f"events {n} (not deliverable live: {undeliv}) live subs {len({(c,s) for c,s,_ in filters})} closed(auth) {closed}")
print(f"matches/event: per-subscription {tot_sub/n:.2f}  per-connection {tot_conn/n:.2f}")
print("top kinds by deliveries:", bykindcount.most_common(6))
