#!/bin/sh
# Phase 0 of the TS translator: the same kernel as idiomatic wika, as generic std/js helper calls, with the helpers'
# fast paths written in place, and under Node (JIT and --jitless). Run from anywhere: sh bench/ts/run.sh
cd "$(dirname "$0")" && WIKA=../../build/wika && T=$(mktemp -d) && cp js.wika "$T/"
for f in idiomatic generic inline; do cat $f.wika harness.wika > "$T/$f.wika"; echo "== $f"; $WIKA "$T/$f.wika"; done
echo "== node"; node kernel.mjs
echo "== node --jitless"; node --jitless kernel.mjs
rm -rf "$T"
