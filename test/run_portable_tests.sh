#!/bin/sh
# Run the Windows-independent tests with any C++17 compiler.
set -eu
cd "$(dirname "$0")/.."
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT HUP INT TERM
for t in steady crowd_memory reliability; do
  "${CXX:-c++}" -std=c++17 -O2 -Isrc "test/${t}_test.cpp" -o "$OUT/$t"
  "$OUT/$t"
done
if command -v lua >/dev/null 2>&1; then
  lua test/frame_cap_test.lua
  lua test/limb_test.lua
elif command -v texlua >/dev/null 2>&1; then
  texlua test/frame_cap_test.lua
  texlua test/limb_test.lua
else
  echo "Lua unavailable: skipped Lua tests"
fi
