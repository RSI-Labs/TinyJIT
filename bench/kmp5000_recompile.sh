#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
exec python3 bench/kmp5000_recompile.py \
  --functions 5000 --runtimes 30 --per-runtime 167 --repeats 1 \
  --text-len 4096 --compile-jobs 8 --languages c,rust,go "$@"
