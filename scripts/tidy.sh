#!/usr/bin/env bash
# clang-tidy over the header and its test, on the Mac. Clang cannot parse C++26 contracts yet, so the
# contract keywords are defined away for this run only; contract conditions are therefore not checked.
# Usage: scripts/tidy.sh [extra clang-tidy args]     (needs Homebrew llvm)
set -euo pipefail
cd "$(dirname "$0")/.."
TIDY=${TIDY:-/opt/homebrew/opt/llvm/bin/clang-tidy}
SDK=${SDK:-/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk}
"$TIDY" include/lob/rt16_engine.hpp tests/rt16_engine_fuzz.cpp --quiet \
  --extra-arg=-Wno-pragma-once-outside-header "$@" -- -x c++ \
  --target=x86_64-apple-darwin -isysroot "$SDK" -std=c++26 \
  -mavx512f -mavx512bw -mavx512vl -mavx512vbmi2 -Iinclude \
  -D__cpp_contracts=202502L '-Dpre(...)=' '-Dpost(...)=' '-Dcontract_assert(...)=((void)0)'
