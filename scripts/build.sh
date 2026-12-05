#!/bin/sh
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
OUTPUT="${1:-$ROOT/dist/hk4e-fps-unlock.exe}"
CXX="${CXX:-x86_64-w64-mingw32-g++}"

mkdir -p "$(dirname "$OUTPUT")"

"$CXX" \
    -std=c++20 \
    -O2 \
    -Wall -Wextra \
    -mwindows \
    -static \
    -static-libgcc \
    -static-libstdc++ \
    "$ROOT/src/main.cpp" \
    -o "$OUTPUT" \
    -lpsapi \
    -lshell32

echo "Built $OUTPUT"
