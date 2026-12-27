#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
exec python3 bench/kmp5000_flow.py \
  --functions 5000 --runtimes 30 --per-runtime 167 --repeats 1 \
  --text-len 4096 "$@"
