#!/bin/bash
# tools/bisect_run.sh - a `git bisect run` step: build, then judge the commit.
#
# Old commits do not have this script, so run a copy from outside the tree:
#   tools/bisect_run.sh --install            # copies itself + realbench.sh to /tmp/ngbisect
#   git bisect start <bad> <good>
#   git bisect run /tmp/ngbisect/bisect_run.sh test nips qcache        # suite tests / ctest:<name>
#   git bisect run /tmp/ngbisect/bisect_run.sh bench pub lt 14000      # bad when pub < 14000
#   git bisect run /tmp/ngbisect/bisect_run.sh bench live_p50 gt 4     # bad when live_p50 > 4
# Exit: 0 good, 1 bad, 125 skip (the commit does not build).
# bench: median of BISECT_REPS (3) realbench runs on $REALWL (realbench.sh metrics).
HERE=$(cd "$(dirname "$0")" && pwd)
if [ "$1" = --install ]; then
  mkdir -p /tmp/ngbisect && cp "$HERE/bisect_run.sh" "$HERE/bench/realbench.sh" /tmp/ngbisect/ && echo "installed: /tmp/ngbisect/bisect_run.sh"; exit 0
fi
cd "$(git rev-parse --show-toplevel)" || exit 125
[ -x ./nob ] || cc -o nob nob.c || exit 125
./nob linux > /tmp/ngbisect_build.log 2>&1 || exit 125
mode=$1; shift
case $mode in
  test)
    ct=""; st=""
    for t in "$@"; do [[ $t == ctest:* ]] && ct="$ct ${t#ctest:}" || st="$st $t"; done
    if [ -n "$ct" ]; then tools/run_ctests.sh $ct > /tmp/ngbisect_ctest.log 2>&1 || exit 1; fi
    if [ -n "$st" ]; then ONLY="$st" tools/run_all_tests.sh > /tmp/ngbisect_suite.log 2>&1 || exit 1; fi
    exit 0 ;;
  bench)
    k=$1 op=$2 lim=$3; W=${REALWL:-/workspace/bench/realwl/w1}; RB=$HERE/realbench.sh; [ -x "$RB" ] || RB=$HERE/bench/realbench.sh
    vals=""
    for r in $(seq "${BISECT_REPS:-3}"); do
      line=$(L=$PWD/build/ngload "$RB" build/main "$W" "$(git rev-parse --short HEAD)") || exit 125
      echo "$line" >> /tmp/ngbisect_bench.txt
      vals="$vals $(grep -oE " $k=[0-9.]+" <<< "$line" | cut -d= -f2)"
    done
    med=$(tr ' ' '\n' <<< "$vals" | grep . | sort -g | awk '{a[NR] = $1} END { print a[int((NR + 1) / 2)] }')
    echo "$(git rev-parse --short HEAD) $k median $med ($vals)" >&2
    awk -v m="$med" -v l="$lim" -v op="$op" 'BEGIN { bad = (op == "lt") ? (m < l) : (m > l); exit bad ? 1 : 0 }' ;;
  *) echo "usage: bisect_run.sh test <tests...> | bench <metric> lt|gt <limit> | --install" >&2; exit 125 ;;
esac
