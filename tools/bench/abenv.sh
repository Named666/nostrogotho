#!/bin/bash
# abenv.sh BIN WLDIR REPS LABEL='ENV=v ...' [LABEL='ENV=v ...' ...]
# One binary, several environments, interleaved: rep r runs the variants in
# rotating order so drift hits each equally. Lines append to
# /workspace/bench/loop/results/ab_<time>.txt; compare two labels with
#   python3 tools/bench/loopcmp.py FILE LABEL_A LABEL_B
# Config lines go through RB_CONF (realbench.sh), e.g. a='RB_CONF=search=0'.
# Example: tools/bench/abenv.sh build/main /workspace/bench/realwl/w1 3 p2= p4='NG_PAGE_SIZE=4096'
cd "$(dirname "$0")/../.."
BIN=$1; W=$2; REPS=$3; shift 3
R=/workspace/bench/loop/results/ab_$(date +%Y%m%d_%H%M%S).txt; mkdir -p "$(dirname "$R")"
V=("$@"); n=${#V[@]}
for r in $(seq "$REPS"); do
  for i in $(seq 0 $((n - 1))); do
    v=${V[$(( (i + r) % n ))]}; lab=${v%%=*}; envs=${v#*=}
    env $envs L=$PWD/build/ngload tools/bench/realbench.sh "$BIN" "$W" "$lab" >> "$R" || echo "bench failed: $lab"
    tail -1 "$R"
  done
done
echo "results: $R"
