#!/bin/sh
# Phase 0 of the TS translator: the same kernel as idiomatic fut, as generic std/js helper calls, with the helpers'
# fast paths written in place, and under Node (JIT and --jitless). Run from anywhere: sh bench/ts/run.sh
cd "$(dirname "$0")" && FUT=../../build/fut && T=$(mktemp -d) && cp js.fut "$T/"
for f in idiomatic generic inline; do cat $f.fut harness.fut > "$T/$f.fut"; echo "== $f"; $FUT "$T/$f.fut"; done
echo "== node"; node kernel.mjs
echo "== node --jitless"; node --jitless kernel.mjs
rm -rf "$T"
