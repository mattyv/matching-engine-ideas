#!/usr/bin/env bash
# clang-tidy over the header, on the Mac always; over the test too when a compile_commands.json
# from a real CMake configure is present. The test now includes fuzztest/gtest headers, which
# CMakeLists.txt FetchContent's on the box -- this Mac has no local checkout of them, so without a
# compile_commands.json naming their real include paths, clang-tidy cannot resolve those includes
# and the test is skipped with a note rather than run into an inevitable "file not found".
# Usage: scripts/tidy.sh [extra clang-tidy args]     (needs Homebrew llvm)
set -euo pipefail
cd "$(dirname "$0")/.."
TIDY=${TIDY:-/opt/homebrew/opt/llvm/bin/clang-tidy}
SDK=${SDK:-/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk}
COMPILE_DB=${COMPILE_DB:-build/test_header/fuzz/compile_commands.json}

"$TIDY" include/lob/rt16_engine.hpp --quiet \
  --extra-arg=-Wno-pragma-once-outside-header "$@" -- -x c++ \
  --target=x86_64-apple-darwin -isysroot "$SDK" -std=c++26 \
  -mavx512f -mavx512bw -mavx512vl -mavx512vbmi2 -Iinclude

if [ -f "$COMPILE_DB" ]; then
  "$TIDY" -p "$(dirname "$COMPILE_DB")" tests/rt16_engine_fuzz.cpp --quiet \
    --extra-arg=-Wno-pragma-once-outside-header "$@"
else
  echo "NOTE: tests/rt16_engine_fuzz.cpp not tidied -- no $COMPILE_DB." \
       "This Mac has no local fuzztest/googletest/abseil checkout; run the box's CMake configure" \
       "(CMakeLists.txt already sets CMAKE_EXPORT_COMPILE_COMMANDS) and copy that file here, or" \
       "run clang-tidy on the box itself, to cover the test."
fi
