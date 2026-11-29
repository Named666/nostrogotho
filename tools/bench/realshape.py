#!/usr/bin/env python3
"""realshape.py - a realistic workload replayed from REAL events.

  realshape.py OUTDIR SAMPLE.jsonl [SAMPLE.jsonl ...] [--copies K] [--preload-frac F] [--users U] [--seed S]

Input: events fetched read-only from public relays (tools/bench/fetch_sample.py).
Every event is re-signed with a key derived from its real author (a copy c of the
sample uses a different derivation, so copies are distinct events of the same
shape). Everything else that shapes relay work is kept: kind, created_at order,
tag names/counts/values (p / e / a references are remapped consistently to the
re-signed authors and ids, so threads, mentions and follow lists still connect),
content bytes (prefixed with the line index that ngload uses as a latency stamp).
NIP-40 expiration values are moved 10 years out, so the workload does not change
as the sample ages.

Writes the ngload nostr-real files (same format as realgen.py):
  OUTDIR/preload.txt   history loaded before the run (nostr-pub)
  OUTDIR/events.txt    live events, in publish order
  OUTDIR/scenario.txt  one subscriber per line: its startup REQs (client shapes of
                       realload-model.md S3-S7), with REAL follow lists (kind 3 in the
                       sample) and REAL mention targets
  OUTDIR/browse.txt    thread / profile / metadata views over REAL ids and authors
  OUTDIR/shape.txt     the shape summary (kinds, sizes, tags) for docs/PERF-REFACTOR.md
"""
import collections, hashlib, json, os, random, re, sys
from coincurve import PrivateKey

HEX64 = re.compile(r"^[0-9a-f]{64}$")
COPY = 0
_keys = {}

def key(pk, c):
    k = _keys.get((pk, c))
    if k is None:
        sk = PrivateKey(hashlib.sha256(b"realshape:%d:" % c + pk.encode()).digest())
        k = _keys[(pk, c)] = (sk, sk.public_key_xonly.format().hex())
    return k

def mpk(pk, c): return key(pk, c)[1] if HEX64.match(pk) else pk

def remap_tags(tags, c, idmap, exp_shift):
    out = []
    for t in tags:
        if not isinstance(t, list) or not t: out.append(t); continue
        t = list(t); n = t[0]
        if len(t) > 1 and isinstance(t[1], str):
            if n in ("p", "P") and HEX64.match(t[1]): t[1] = mpk(t[1], c)
            elif n in ("e", "E", "q") and HEX64.match(t[1]): t[1] = idmap.get(t[1], t[1])
            elif n in ("a", "A") and t[1].count(":") >= 2:
                k, pk, d = t[1].split(":", 2); t[1] = "%s:%s:%s" % (k, mpk(pk, c), d)
            elif n == "expiration" and t[1].isdigit(): t[1] = str(int(t[1]) + exp_shift)
        out.append(t)
    return out

def sign(args):
    """args: (line index, event, copy, remapped tags, content) -> (old id, new id, ["EVENT", ev] line)"""
    i, ev, c, tags, content = args
    sk, pk = key(ev["pubkey"], c)
    ser = json.dumps([0, pk, ev["created_at"], ev["kind"], tags, content], separators=(",", ":"), ensure_ascii=False)
    eid = hashlib.sha256(ser.encode()).hexdigest()
    e = {"id": eid, "pubkey": pk, "created_at": ev["created_at"], "kind": ev["kind"], "tags": tags,
         "content": content, "sig": sk.sign_schnorr(bytes.fromhex(eid)).hex()}
    return ev["id"], eid, json.dumps(["EVENT", e], separators=(",", ":"), ensure_ascii=False)

def main():
    a = sys.argv[1:]
    opt = lambda k, v, f=int: f(a[a.index(k) + 1]) if k in a else v
    copies, pfrac, users, seed = opt("--copies", 1), opt("--preload-frac", 0.7, float), opt("--users", 2000), opt("--seed", 1)
    files = [x for x in a[1:] if x.endswith(".jsonl")]
    d = a[0]; os.makedirs(d, exist_ok=True)
    seen, evs = set(), []
    for f in files:
        for line in open(f):
            ev = json.loads(line)
            if ev.get("id") in seen or not HEX64.match(ev.get("pubkey", "")): continue
            seen.add(ev["id"]); evs.append(ev)
    evs.sort(key=lambda e: (e["created_at"], e["id"]))
    exp_shift = 10 * 365 * 86400
    rng = random.Random(seed)
    # Sequential, in created_at order: an e / q tag can point to an earlier event
    # of the same copy, whose re-signed id must already be known.
    n = len(evs); cut = int(n * pfrac)
    files = {"preload": open(os.path.join(d, "preload.txt"), "w"), "events": open(os.path.join(d, "events.txt"), "w")}
    ix = {"preload": 0, "events": 0}
    out = {}
    for c in range(copies):
        idmap = out[c] = {}
        for k, ev in enumerate(evs):
            part = "preload" if k < cut else "events"
            tags = remap_tags(ev.get("tags", []), c, idmap, exp_shift)
            content = "%d %s" % (ix[part], ev.get("content", ""))
            old, new, line = sign((ix[part], ev, c, tags, content))
            idmap[old] = new; files[part].write(line + "\n"); ix[part] += 1
    for f in files.values(): f.close()
    base = out.get(0, {})
    kinds = collections.Counter(e["kind"] for e in evs)
    notes = [base[e["id"]] for e in evs if e["kind"] == 1 and e["id"] in base]
    authors = [mpk(e["pubkey"], 0) for e in evs]
    pop = collections.Counter(mpk(t[1], 0) for e in evs for t in e.get("tags", [])
                              if isinstance(t, list) and len(t) > 1 and t[0] == "p" and isinstance(t[1], str) and HEX64.match(t[1]))
    pop_l = [p for p, _ in pop.most_common()] or authors
    follow_lists = [[mpk(t[1], 0) for t in e["tags"] if isinstance(t, list) and len(t) > 1 and t[0] == "p" and isinstance(t[1], str) and HEX64.match(t[1])]
                    for e in evs if e["kind"] == 3]
    follow_lists = [fl for fl in follow_lists if fl]
    hashtags = [t[1] for e in evs for t in e.get("tags", []) if isinstance(t, list) and len(t) > 1 and t[0] == "t" and isinstance(t[1], str)]
    zpick = lambda lst: lst[min(len(lst) - 1, int(len(lst) ** rng.random()) - 1)]
    sc = []
    for u in range(users):
        me = zpick(pop_l); r = rng.random()
        if r < 0.55:
            fr = [["REQ", "Ln", {"kinds": [1, 6, 7, 9735], "#p": [me], "limit": 0}],
                  ["REQ", "Ld", {"kinds": [1059], "#p": [me], "limit": 0}]]; cls = "idle"
        elif r < 0.95:
            fl = sorted(set(rng.choice(follow_lists))) if follow_lists else pop_l[:300]
            fr = []
            for c in range(0, len(fl), 500):
                ch = fl[c:c + 500]
                fr.append(["REQ", "Lh%d" % (c // 500), {"kinds": [1, 6, 7, 30023, 9802], "authors": ch, "limit": min(500, 10 * len(ch))}])
            fr += [["REQ", "Ln", {"kinds": [1, 6, 7, 9735], "#p": [me], "limit": 100}],
                   ["REQ", "Ld", {"kinds": [1059], "#p": [me]}],
                   ["REQ", "Lm", {"kinds": [0, 3, 10002, 10000], "authors": [me]}]]
            for c in range(0, min(len(fl), 1000), 500):
                fr.append(["REQ", "P%d" % (c // 500), {"kinds": [0], "authors": fl[c:c + 500]}])
            cls = "active"
        else:
            fr = [["REQ", "Lg", {"kinds": [1], "limit": 100}]]
            if hashtags: fr.append(["REQ", "Lt", {"kinds": [1], "#t": sorted({rng.choice(hashtags) for _ in range(5)}), "limit": 50}])
            cls = "global"
        sc.append(cls + "\t" + "\t".join(json.dumps(f, separators=(",", ":")) for f in fr))
    with open(os.path.join(d, "scenario.txt"), "w") as f: f.write("\n".join(sc) + "\n")
    br = []
    for _ in range(20000):
        r = rng.random()
        if r < 0.5 and notes: br.append({"#e": [zpick(notes[::-1])], "kinds": [1, 6, 7, 9735, 1111], "limit": 200})
        elif r < 0.8: br.append({"authors": [zpick(pop_l)], "kinds": [1, 6], "limit": 50})
        else: br.append({"kinds": [0], "authors": sorted({zpick(pop_l) for _ in range(rng.randint(1, 30))})})
    with open(os.path.join(d, "browse.txt"), "w") as f: f.write("\n".join(json.dumps(b, separators=(",", ":")) for b in br) + "\n")
    sz = sorted(len(json.dumps(e, separators=(",", ":"))) for e in evs); nt = sorted(len(e.get("tags", [])) for e in evs)
    q = lambda v, p: v[min(len(v) - 1, int(p * len(v)))]
    with open(os.path.join(d, "shape.txt"), "w") as f:
        f.write("events %d x %d copies (first %d of each copy history, rest live); authors %d; kind-3 lists %d\n" % (len(evs), copies, cut, len(set(authors)), len(follow_lists)))
        f.write("kinds " + " ".join("%d:%.1f%%" % (k, 100 * n / len(evs)) for k, n in kinds.most_common(15)) + "\n")
        f.write("size p50 %d p90 %d p99 %d max %d; tags p50 %d p90 %d p99 %d max %d\n" % (q(sz, .5), q(sz, .9), q(sz, .99), sz[-1], q(nt, .5), q(nt, .9), q(nt, .99), nt[-1]))
    print(open(os.path.join(d, "shape.txt")).read(), end="")

main()
