#!/bin/bash
# Fast tier, the loop for every change: build (0 warnings), strict warning
# check, C unit tests, the functional suite in parallel. ~1-2 min.
# Usage: tools/test_fast.sh        (J=<jobs>, ONLY="<suite tests>")
cd "$(dirname "$0")/.."
t0=$(date +%s); mkdir -p build
step() { printf '%-7s %4ss  %s\n' "$1" $(( $(date +%s) - t0 )) "$2"; }
./nob linux > build/fast_build.log 2>&1 || { grep -E 'error' build/fast_build.log | head; echo "BUILD FAIL"; exit 1; }
w=$(grep -cE '^(src|tools|tests)/.*warning' build/fast_build.log); step build "warnings: $w"
s=$(tools/strict_check.sh | head -1); step strict "$s"
tools/run_ctests.sh > build/fast_ctest.log 2>&1; c=$?; step ctest "$(grep -c '^PASS' build/fast_ctest.log) pass, rc=$c"
[ $c = 0 ] || grep -v '^PASS' build/fast_ctest.log
tools/run_all_tests.sh > build/fast_suite.log 2>&1; r=$?; step suite "$(tail -1 build/fast_suite.log), rc=$r"
[ $r = 0 ] || grep -B6 '^!! FAILED' build/fast_suite.log
[ "$w" = 0 ] && [[ $s == "total warnings: 0, errors: 0"* ]] && [ $c = 0 ] && [ $r = 0 ]
