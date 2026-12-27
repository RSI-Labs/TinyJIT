#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
exec python3 bench/kmp500_compare.py "$@"
