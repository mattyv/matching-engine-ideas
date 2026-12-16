#!/usr/bin/env bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# clang-tidy over the header, and over the fuzz test files when scripts/test_header.sh has configured
# its fuzz build (build/test_header-<compilers>/fuzz; its compile_commands.json names the fetched FuzzTest/gtest includes).
# Needs clang-tidy-22 (not installed by default: sudo apt install clang-tidy-22).
# Usage: scripts/tidy.sh [extra clang-tidy args]
set -euo pipefail
cd "$(dirname "$0")/.."
. scripts/toolchain.sh  # GXX, GCC_INSTALL_DIR, LLVM_VER, CLANG_TIDY (stops here if GCC 16.2 is missing)
require_clang          # also sets CLANG_TAG, which names the build that has the compile database
TIDY=${TIDY:-$CLANG_TIDY}
COMPILE_DB=${COMPILE_DB:-build/test_header-$CLANG_TAG/fuzz/compile_commands.json}
command -v "$TIDY" >/dev/null || { echo "no $TIDY: sudo apt install clang-tidy-$LLVM_VER"; exit 2; }

"$TIDY" include/lob/rt16/engine.hpp include/lob/rt16/node.hpp include/lob/rt16/stats.hpp include/lob/classic/engine.hpp include/lob/common/request.hpp \
  include/lob/common/ticket_table.hpp include/lob/common/price_ladder.hpp --quiet \
  --extra-arg=-Wno-pragma-once-outside-header "$@" -- -x c++ \
  --gcc-install-dir="$GCC_INSTALL_DIR" -std=c++26 -march=native -Iinclude

if [ -f "$COMPILE_DB" ]; then
  "$TIDY" -p "$(dirname "$COMPILE_DB")" tests/rt16_fuzz_*.cpp --quiet \
    --extra-arg=-Wno-pragma-once-outside-header "$@"
else
  echo "NOTE: tests/rt16_fuzz_*.cpp not tidied -- run scripts/test_header.sh first to create $COMPILE_DB."
fi
