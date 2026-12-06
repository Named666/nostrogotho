#!/usr/bin/env python3
"""Module dependency graph from #include "..." lines under src/.
Usage: tools/depgraph.py [--mermaid] [--check]
  default    one line per module: module -> its dependencies
  --mermaid  a mermaid flowchart grouped by layer (docs/ARCHITECTURE.md)
  --layers   a mermaid flowchart of layer -> layer edges (with edge counts)
  --check    print every edge that goes against the layer order (exit 1 if any)
A module is a .c/.h pair (core/relay_conn.c + .h = core/relay_conn); its layer
is its directory under src/ (util < net < storage < core < nips)."""
import collections, glob, os, re, sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src")

# A module may depend on its own layer and lower ones.
LAYERS = [  # low -> high; the directory is the layer (src/<layer>/...)
    ("util", r"^util/"),
    ("net", r"^net/"),
    ("storage", r"^storage/"),
    ("core", r"^(core/|nips/nip_plugin$|nips/nip01$|nips/nip_registry$)"),   # the plugin interface, NIP-01 and the NIP table are core
    ("nips", r"^nips/"),
]

def layer(m):
    for i, (name, rx) in enumerate(LAYERS):
        if re.match(rx, m): return i
    return len(LAYERS)

def edges():
    e = collections.defaultdict(set)
    for f in glob.glob(os.path.join(ROOT, "**", "*.[ch]"), recursive=True):
        a = os.path.splitext(os.path.relpath(f, ROOT))[0]
        for inc in re.findall(r'#include "([^"]+)"', open(f, errors="replace").read()):
            for c in [os.path.join(os.path.dirname(f), inc), os.path.join(ROOT, inc)] + \
                     [os.path.join(ROOT, d, inc) for d in ("util", "net", "storage", "core")]:   # the -I list
                if os.path.exists(c):
                    b = os.path.splitext(os.path.relpath(os.path.normpath(c), ROOT))[0]
                    if b != a and not (b.startswith(a + "_internal") or a.startswith(b + "_internal")): e[a].add(b)
                    break
    return e

def main():
    e = edges()
    if "--check" in sys.argv:
        bad = [(a, b) for a in sorted(e) for b in sorted(e[a]) if layer(b) > layer(a)]
        for a, b in bad: print(f"{a} ({LAYERS[layer(a)][0]}) -> {b} ({LAYERS[layer(b)][0]})")
        sys.exit(1 if bad else 0)
    if "--layers" in sys.argv:
        c = collections.Counter((LAYERS[layer(a)][0], LAYERS[layer(b)][0]) for a in e for b in e[a]
                                if layer(a) != layer(b) and "/platform/" not in a and "/platform/" not in b)
        print("flowchart BT")
        for (a, b), n in sorted(c.items()): print(f"  {a} -->|{n}| {b}")
        return
    if "--mermaid" in sys.argv:
        print("flowchart BT")
        groups = collections.defaultdict(list)
        for m in sorted(set(e) | {b for v in e.values() for b in v}):
            if "/platform/" not in m: groups[LAYERS[layer(m)][0] if layer(m) < len(LAYERS) else "other"].append(m)
        nid = lambda m: m.replace("/", "_")
        for g, ms in groups.items():
            print(f"  subgraph {g}"); [print(f"    {nid(m)}[{m}]") for m in ms]; print("  end")
        for a in sorted(e):
            for b in sorted(e[a]):
                if "/platform/" not in b and "/platform/" not in a:
                    print(f"  {nid(a)} --> {nid(b)}")
        return
    for a in sorted(e): print(a, "->", " ".join(sorted(e[a])))

main()
