#!/bin/sh
# Build and run the C unit tests in tests/ (Linux), in parallel.
# Usage: tools/run_ctests.sh [test_name ...]   (default: every tests/test_*.c)
# CT_OPT: optimisation / sanitizer flags (default -O1). CT_JOBS: parallel jobs (default nproc).
# The shared sources are compiled once per run into build/tests/obj; each test
# links them with its own file (minus any source the test #includes itself).
set -e
cd "$(dirname "$0")/.."
J=${CT_JOBS:-$(nproc)}
F="${CT_OPT:--O1} -g -std=gnu99 -D_GNU_SOURCE -DSECP256K1_STATIC -DENABLE_MODULE_EXTRAKEYS=1 -DENABLE_MODULE_SCHNORRSIG=1 -DECMULT_WINDOW_SIZE=15 -DCOMB_BLOCKS=43 -DCOMB_TEETH=6 -I. -Isrc -Ithirdparty -Ithirdparty/secp256k1/include -Ithirdparty/secp256k1 -Ithirdparty/secp256k1/src -w"
LIB="src/ng_config.c src/relay_wire.c src/ws_proto.c src/json_lite.c src/json_util.c src/nostrogotho.c src/event_tags.c src/crypto.c src/relay_conn.c src/relay_body.c src/nips/*.c src/schnorr_batch.c src/ratelimit.c src/memidx.c src/qcache.c src/negentropy.c src/storage_*.c src/relay_core.c src/dedupe.c thirdparty/secp256k1/src/precomputed_ecmult.c thirdparty/secp256k1/src/precomputed_ecmult_gen.c"
O=build/tests/obj
rm -rf $O; mkdir -p $O
[ -f build/tests/sqlite3_fts5.o ] || cc -O2 -w -DSQLITE_ENABLE_FTS5=1 -c thirdparty/sqlite3.c -o build/tests/sqlite3_fts5.o
export F O
# 1. shared objects
if ! printf '%s\n' $LIB | xargs -P "$J" -I{} sh -c 'o=$O/$(basename {} .c).o; cc $F -c {} -o $o 2>$o.log || { echo "BUILD-FAIL {} (see $o.log)"; exit 1; }'; then exit 1; fi
# 2. link + run each test
[ $# -gt 0 ] && T=$(for n in "$@"; do echo tests/$n.c; done) || T=$(ls tests/test_*.c)
printf '%s\n' $T | xargs -P "$J" -I{} sh -c '
  n=$(basename {} .c); objs=$(ls $O/*.o)
  for inc in $(grep -o "#include \"\.\./src/[a-z_0-9]*\.c\"" {} | sed "s|.*/||; s|\.c\"||"); do objs=$(echo "$objs" | grep -v "/$inc\.o$"); done
  if ! cc $F -o build/tests/$n {} $objs build/tests/sqlite3_fts5.o -lpthread -lm -ldl 2>build/tests/$n.log; then echo "BUILD-FAIL $n (see build/tests/$n.log)"; exit 0; fi
  # A test fails on a non-zero exit OR any "FAIL" line.
  if ./build/tests/$n >build/tests/$n.out 2>&1 && ! grep -q "^FAIL" build/tests/$n.out; then echo "PASS $n"; else echo "FAIL $n (see build/tests/$n.out)"; fi
' | sort > build/tests/summary.txt
cat build/tests/summary.txt
! grep -qv '^PASS' build/tests/summary.txt
