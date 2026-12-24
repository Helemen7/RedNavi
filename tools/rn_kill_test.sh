#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7
# Closes programs in the middle of their GPU work: N of them (default 4) draw or compute and are killed at the same moment, ROUNDS times, and after each round a small program
# checks that both queues still give the right result. Stops at the first failure. usage: rn_kill_test.sh draw|compute|both [ROUNDS] [N], next to rn_kill_draw
cd "$(dirname "$0")" || exit 1
m=${1:-both}; r=${2:-20}; n=${3:-4}; i=0
prop() { ioreg -rn RedNaviProbe -d1 -l -w0 | grep -E '"queue-reset"' | cut -c1-300; }
before=$(prop); start=$(date +%s)
while [ $i -lt "$r" ]; do
  i=$((i + 1)); p=""; j=0; rm -f busy.*
  while [ $j -lt "$n" ]; do
    k=$m; [ "$m" = both ] && { [ $((j % 2)) = 0 ] && k=draw || k=compute; }
    ./rn_kill_draw $k > busy.$j 2>&1 & p="$p $!"; j=$((j + 1))
  done
  w=0; while [ "$(cat busy.* | grep -c busy)" -lt "$n" ] && [ $w -lt 100 ]; do sleep 0.1; w=$((w + 1)); done
  [ $w = 100 ] && echo "round $i: only $(cat busy.* | grep -c busy) of $n were drawing: $(cat busy.* | grep -v busy | head -2)"
  kill -9 $p; wait $p 2>/dev/null
  ./rn_kill_draw check > check.out 2>&1 & c=$!
  w=0; while kill -0 $c 2>/dev/null && [ $w -lt 200 ]; do sleep 0.1; w=$((w + 1)); done
  kill -9 $c 2>/dev/null
  if ! grep -q "check: ok" check.out || [ "$(prop)" != "$before" ]; then echo "round $i: FAILED"; cat check.out; prop; exit 1; fi
done 2>/dev/null
echo "$m: $r rounds of $n programs killed while working, all checks ok, $(($(date +%s) - start)) s"
