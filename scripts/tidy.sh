#!/usr/bin/env bash
# clang-tidy over the header, and over the fuzz test when scripts/test_header.sh has configured
# build/test_header/fuzz (its compile_commands.json names the fetched FuzzTest/gtest includes).
# Needs clang-tidy-19 (not installed by default: sudo apt install clang-tidy-19).
# Usage: scripts/tidy.sh [extra clang-tidy args]
set -euo pipefail
cd "$(dirname "$0")/.."
LLVM_VER=${LLVM_VER:-19}
TIDY=${TIDY:-clang-tidy-$LLVM_VER}
GXX=${GXX:-g++-16}
COMPILE_DB=${COMPILE_DB:-build/test_header/fuzz/compile_commands.json}
command -v "$TIDY" >/dev/null || { echo "no $TIDY: sudo apt install clang-tidy-$LLVM_VER"; exit 2; }

"$TIDY" include/lob/rt16/engine.hpp include/lob/rt16/node.hpp include/lob/rt16/stats.hpp include/lob/classic/engine.hpp include/lob/common/request.hpp \
  include/lob/common/ticket_table.hpp include/lob/common/price_ladder.hpp --quiet \
  --extra-arg=-Wno-pragma-once-outside-header "$@" -- -x c++ \
  --gcc-install-dir="$(dirname "$($GXX -print-libgcc-file-name)")" -std=c++26 -march=native -Iinclude

if [ -f "$COMPILE_DB" ]; then
  "$TIDY" -p "$(dirname "$COMPILE_DB")" tests/rt16_engine_fuzz.cpp --quiet \
    --extra-arg=-Wno-pragma-once-outside-header "$@"
else
  echo "NOTE: tests/rt16_engine_fuzz.cpp not tidied -- run scripts/test_header.sh first to create $COMPILE_DB."
fi
