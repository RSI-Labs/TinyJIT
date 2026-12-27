#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
exec python3 bench/kmp500_compare.py \
  --functions 5000 --runtimes 30 --per-runtime 167 --exact-partition \
  --repeats 1 --text-len 4096 --runs 2 "$@"
