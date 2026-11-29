#!/usr/bin/env python3
"""loopcmp.py RESULTS [BASE_LABEL CUR_LABEL]: compare interleaved realbench lines.

RESULTS holds realbench.sh lines ("<label> key=value ..."). For every metric it
prints the median of each label, the spread of each ((max - min) / median over
the reps), and the change cur vs base. A change is flagged REGRESSION when it
goes the bad way by more than max(both spreads, FLOOR) (default 5 %): a change
smaller than the run-to-run noise of either side is not evidence.
Exit 1 if any metric regressed."""
import os, re, statistics, sys

# +1: higher is better, -1: lower is better
DIR = {"pub": 1, "pub_p50": -1, "fan": 1, "live_p50": -1, "eose_p50": -1, "eose_p99": -1, "browse_p50": -1,
       "churn": 1, "idle_B": -1, "sub_B": -1, "B_ev": -1, "wal_f_ev": -1, "qhit": 1}
FLOOR = float(os.environ.get("FLOOR", "0.05"))

def parse(path):
    runs = {}
    for line in open(path):
        f = line.split()
        if not f or "=" in f[0]: continue
        kv = dict(x.split("=", 1) for x in f[1:] if "=" in x)
        runs.setdefault(f[0], []).append({k: float(v.rstrip("%")) for k, v in kv.items() if k in DIR and re.match(r"^-?[0-9.]+%?$", v)})
    return runs

def stats(rs, k):
    v = [r[k] for r in rs if k in r]
    if not v: return None, None
    m = statistics.median(v)
    return m, ((max(v) - min(v)) / m if m else 0.0)

def main():
    runs = parse(sys.argv[1]); labels = list(runs)
    base, cur = (sys.argv[2], sys.argv[3]) if len(sys.argv) > 3 else (labels[0], labels[-1])
    bad = []
    print(f"{'metric':11} {base[:14]:>14} {'spread':>7} {cur[:14]:>14} {'spread':>7} {'change':>8}  verdict   (reps {len(runs[base])}/{len(runs[cur])})")
    for k, d in DIR.items():
        bm, bs = stats(runs[base], k); cm, cs = stats(runs[cur], k)
        if bm is None or cm is None: continue
        ch = (cm - bm) / bm if bm else 0.0
        noise = max(bs, cs, FLOOR)
        verdict = "REGRESSION" if d * ch < -noise else "better" if d * ch > noise else "~"
        if verdict == "REGRESSION": bad.append(k)
        print(f"{k:11} {bm:14.2f} {bs:7.1%} {cm:14.2f} {cs:7.1%} {ch:+8.1%}  {verdict}")
    summ = " ".join(f"{k}={stats(runs[cur], k)[0]:.4g}" for k in DIR if stats(runs[cur], k)[0] is not None)
    print(f"SUMMARY {cur}: {summ}  regressions: {','.join(bad) or 'none'}")
    sys.exit(1 if bad else 0)

main()
