#!/bin/bash
# tools/loop.sh - the work loop: change something, run this, see what happened.
#
#   tools/loop.sh [-b REF] [-r REPS] [-t] [-n] [-a]
#     1. build      incremental (./nob linux)
#     2. tests      the targeted tests for the files changed since REF
#                   (tools/testmap.txt), or everything with -a; -t: tests only
#     3. bench      realistic workload (tools/bench/realbench.sh), REPS (3)
#                   interleaved reps of the REF binary and this build, order
#                   alternating per rep; tools/bench/loopcmp.py prints each
#                   metric's medians, spreads and change, flags regressions
#                   beyond the noise and ends with one SUMMARY line; -n: no bench
#   REF: default the commit in tools/loop.baseline (the saved baseline). Its
#   binary is built once in a worktree and cached in $LOOP_DIR/bin.
#   Workload: $REALWL (default /workspace/bench/realwl/w1), made by
#   tools/bench/realshape.py from samples fetched by tools/bench/fetch_sample.py.
# Exit status: non-zero on a build failure, a failed test or a flagged regression.
set -o pipefail
cd "$(dirname "$0")/.."
REF=$(cat tools/loop.baseline 2>/dev/null || echo HEAD); REPS=3; TESTS=1; BENCH=1; ALLT=0
while getopts "b:r:tna" o; do case $o in b) REF=$OPTARG;; r) REPS=$OPTARG;; t) BENCH=0;; n) BENCH=0;; a) ALLT=1;; *) exit 2;; esac; done
LOOP_DIR=${LOOP_DIR:-/workspace/bench/loop}; REALWL=${REALWL:-/workspace/bench/realwl/w1}
mkdir -p "$LOOP_DIR/bin" "$LOOP_DIR/results"
t0=$(date +%s.%N)
lap() { printf '%-6s %6.1fs  %s\n' "$1" "$(echo "$(date +%s.%N) $t0" | awk '{print $1 - $2}')" "$2"; }

# 1. build (nob is not tracked: bootstrap it from nob.c when missing)
nob() { [ -x ./nob ] || cc -o nob nob.c || return 1; ./nob linux; }
export -f nob
nob > build/loop_build.log 2>&1 || { grep -E 'error' build/loop_build.log | head -20; lap build FAIL; exit 1; }
lap build "warnings: $(grep -cE '^(src|tools|tests)/.*warning' build/loop_build.log)"

# 2. targeted tests
changed=$( (git diff --name-only "$REF" -- src src_build tests tools; git ls-files --others --exclude-standard src tests) | sort -u)
ct=""; st=""
if [ $ALLT = 1 ]; then ct=ALL; st=ALL
else
  for f in $changed; do
    hit=0
    while read -r pat tests; do
      [[ -z $pat || $pat == \#* ]] && continue
      [[ $f == $pat ]] || continue
      hit=1
      for t in $tests; do
        if [ "$t" = SELF ]; then n=$(basename "$f"); n=${n%.*}; [[ $f == *.c ]] && ct="$ct $n" || st="$st ${n#test_}"
        elif [[ $t == ctest:* ]]; then ct="$ct ${t#ctest:}"; else st="$st $t"; fi
      done
    done < tools/testmap.txt
    [[ $hit = 0 && $f == src/* ]] && st="$st core nips"
  done
fi
ct=$(tr ' ' '\n' <<< "$ct" | sort -u | xargs); st=$(tr ' ' '\n' <<< "$st" | sort -u | xargs)
rc=0
if [ -n "$ct" ]; then
  if [ "$ct" = ALL ]; then tools/run_ctests.sh > build/loop_ctest.log 2>&1; else tools/run_ctests.sh $ct > build/loop_ctest.log 2>&1; fi || rc=1
  lap ctest "$(grep -c '^PASS' build/loop_ctest.log) pass $(grep -v '^PASS' build/loop_ctest.log | grep -E 'FAIL' | xargs)"
fi
if [ -n "$st" ]; then
  if [ "$st" = ALL ]; then tools/run_all_tests.sh > build/loop_suite.log 2>&1; else ONLY="$st" tools/run_all_tests.sh > build/loop_suite.log 2>&1; fi || rc=1
  lap suite "[$st] $(tail -1 build/loop_suite.log)"
  [ $rc = 0 ] || grep -B6 '^!! FAILED' build/loop_suite.log | head -40
fi
[ -z "$ct$st" ] && lap tests "none mapped (changed: $(echo $changed | wc -w) files)"
[ $rc = 0 ] || { lap tests FAIL; exit 1; }
[ $BENCH = 1 ] || exit 0

# 3. bench: REF binary (cached) vs this build, interleaved
[ -f "$REALWL/preload.txt" ] || { echo "no workload in $REALWL: tools/bench/realshape.py $REALWL <samples>.jsonl --copies 3"; exit 1; }
sha=$(git rev-parse --short "$REF") || exit 1
BASEBIN=$LOOP_DIR/bin/main_$sha
if [ ! -x "$BASEBIN" ]; then
  wt=$LOOP_DIR/wt
  [ -d "$wt" ] || git worktree add --detach "$wt" "$sha" > /dev/null 2>&1
  (cd "$wt" && git checkout -q --detach "$sha" && nob > build.log 2>&1) || { echo "baseline build failed: $wt/build.log"; exit 1; }
  cp "$wt/build/main" "$BASEBIN"
  lap base "built $sha"
fi
CUR=$LOOP_DIR/bin/main_cur_$$; cp build/main "$CUR"
R=$LOOP_DIR/results/$(date +%Y%m%d-%H%M%S)_${sha}_vs_$(git rev-parse --short HEAD)$(git diff --quiet HEAD -- src || echo +dirty).txt
for r in $(seq "$REPS"); do
  if [ $((r % 2)) = 1 ]; then order="$BASEBIN:base_$sha $CUR:cur"; else order="$CUR:cur $BASEBIN:base_$sha"; fi
  for b in $order; do L=$PWD/build/ngload tools/bench/realbench.sh "${b%%:*}" "$REALWL" "${b##*:}" >> "$R" || echo "bench failed: ${b##*:}"; done
done
rm -f "$CUR"
lap bench "$REPS reps -> $R"
python3 tools/bench/loopcmp.py "$R" "base_$sha" cur
