#!/usr/bin/env bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Sourced by the scripts that build or test: gives them the compilers named in
# toolchain.mk (the one place they are defined; read from it with make so the
# scripts and the Makefile cannot disagree). It sets GXX (GCC 16.2's g++),
# GCC_ID, GCC_LIBDIR, GCC_INSTALL_DIR, E2E_CXX, E2E_ID, E2E_CC_ID, AERON_PREFIX,
# E2E_BIN, LLVM_VER, CLANGXX, CLANG, LLVM_COV, LLVM_PROFDATA, MULL_RUNNER,
# MULL_PLUGIN and CLANG_TIDY, and stops the calling script, with a message, if
# GCC is missing (nothing falls back to another compiler). To use another GCC,
# set GXX=g++-16 (or any of the toolchain.mk names, such as GCC_HOME or
# CXX_BENCH) in the environment; E2E_CXX=g++-16 picks the end-to-end build made
# by that compiler.
# require_clang checks the Clang tools are installed; call it in scripts that need them.
# require_built_by_gcc BINARY and require_e2e_built_by_current print which compiler
# made a benchmark binary and stop the script if that is not the compiler named now.
_toolchain_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
_toolchain_overrides=()
[ -z "${GXX:-}" ] || _toolchain_overrides+=("CXX_BENCH=$GXX")
[ -z "${E2E_CXX:-}" ] || _toolchain_overrides+=("E2E_CXX=$E2E_CXX")
if ! _toolchain_env=$(make -s -C "$_toolchain_root" -f toolchain.mk shell-env "${_toolchain_overrides[@]}" 2>&1); then
  echo "$_toolchain_env" >&2
  exit 2
fi
eval "$_toolchain_env"
unset _toolchain_env _toolchain_overrides

# A benchmark binary built by make has a BINARY.compiler file beside it: line 1
# names the compiler, line 2 the optimisation flags (RELEASE_FLAGS_ID in
# toolchain.mk: level and link-time on or off). Refuse a binary whose compiler or
# flags are not the ones named now (for example one left from a build with
# CXX_BENCH=g++-16, or from before the move to -O3 with link-time optimisation).
require_built_by_gcc() {  # require_built_by_gcc BINARY
  local binary=$1 recorded
  if [ ! -f "$binary.compiler" ]; then
    echo "error: $binary has no $binary.compiler: rebuild it with make (it records the compiler that built it)" >&2
    exit 2
  fi
  recorded=$(cat "$binary.compiler")
  echo "$binary built by: $(echo "$recorded" | tr '\n' ' ')"
  if [ "$(echo "$recorded" | sed -n 1p)" != "$GCC_ID" ]; then
    echo "error: $binary was built by a different compiler than the one named now ($GCC_ID): rebuild it (make) or set GXX/CXX_BENCH to match" >&2
    exit 2
  fi
  if [ "$(echo "$recorded" | sed -n 2p)" != "$RELEASE_FLAGS_ID" ]; then
    echo "error: $binary was built with different flags (recorded: '$(echo "$recorded" | sed -n 2p)', wanted: '$RELEASE_FLAGS_ID'): rebuild it (make)" >&2
    exit 2
  fi
}
# The same for aeron_e2e (a three-line file: the C compiler, the C++ one, the flags)
# and the Aeron build beside it, whose media driver must come from the same compilers.
require_e2e_built_by_current() {
  local recorded wanted driver_recorded
  if [ ! -f "$E2E_BIN.compiler" ]; then
    echo "error: $E2E_BIN is missing or has no .compiler file: run make e2e (E2E_CXX=$E2E_CXX)" >&2
    exit 2
  fi
  recorded=$(cat "$E2E_BIN.compiler")
  wanted=$(printf '%s\n%s' "$E2E_CC_ID" "$E2E_ID")
  echo "aeron_e2e ($E2E_BIN) built by:"
  echo "$recorded" | sed 's/^/  /'
  if [ "$(echo "$recorded" | sed -n 1,2p)" != "$wanted" ]; then
    echo "error: $E2E_BIN was built by different compilers than the ones named now ($E2E_ID): rebuild it (make e2e)" >&2
    exit 2
  fi
  if [ "$(echo "$recorded" | sed -n 3p)" != "$RELEASE_FLAGS_ID" ]; then
    echo "error: $E2E_BIN was built with different flags (recorded: '$(echo "$recorded" | sed -n 3p)', wanted: '$RELEASE_FLAGS_ID'): rebuild it (make e2e)" >&2
    exit 2
  fi
  driver_recorded=$(cat "$AERON_PREFIX/.built" 2> /dev/null || true)
  if [ "$driver_recorded" != "$wanted" ] || [ ! -x "$AERON_PREFIX/bin/aeronmd" ]; then
    echo "error: the media driver $AERON_PREFIX/bin/aeronmd is missing or was not built by the compilers that built aeron_e2e" >&2
    exit 2
  fi
  echo "media driver: $AERON_PREFIX/bin/aeronmd (same compilers)"
}

# CLANG_TAG names build directories after the exact compilers that fill them
# (Clang's version, path and version line; the GCC whose libstdc++ it uses), so
# a directory built by one pair is never reused by another, even after an
# in-place upgrade. Set by require_clang.
require_clang() {
  local tool
  for tool in "$CLANGXX" "$CLANG" "$LLVM_COV" "$LLVM_PROFDATA" "$@"; do
    command -v "$tool" > /dev/null || { echo "error: $tool not found (Clang $LLVM_VER tools are required; nothing falls back to another version)" >&2; exit 2; }
  done
  local clang_version gcc_version clang_identity pair_hash
  clang_version=$("$CLANGXX" --version | sed -n 's/.*clang version \([0-9][0-9.]*\).*/\1/p' | head -n 1)
  gcc_version=$("$GXX" -dumpfullversion)
  clang_identity="$(realpath "$(command -v "$CLANGXX")"): $("$CLANGXX" --version | head -n 1)"
  pair_hash=$(printf '%s|%s' "$clang_identity" "$GCC_ID" | sha1sum | cut -c1-8)
  CLANG_TAG="clang-$clang_version-gcc-$gcc_version-$pair_hash"
}

# start_memory_sampler FILE: every 2 seconds, notes the lowest MemAvailable seen
# so far (in MB) in FILE, until the calling script exits. It only records: it
# kills nothing. Used by test_header.sh and mutate_header.sh, whose builds and
# test runs can fill the memory of the machine (15 Dec 2026: a parallel build ran
# the laptop out of memory). Call it once, after the output directory exists.
start_memory_sampler() {
  local file=$1
  (
    lowest=
    while sleep 2; do
      available=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
      if [ -z "$lowest" ] || [ "$available" -lt "$lowest" ]; then
        lowest=$available
        echo "$lowest" > "$file"
      fi
    done
  ) &
  MEM_SAMPLER=$!
  trap 'kill $MEM_SAMPLER 2>/dev/null' EXIT
}
