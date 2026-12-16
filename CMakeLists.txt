# Copyright (c) 2026 Matt Varendorff. All rights reserved.
#
# Builds the tests/rt16_fuzz_*.cpp files, linked into one test binary, against Google FuzzTest.
# This file exists only because FuzzTest's own build is CMake-based; everything else in the repo
# (the release/-Werror checks, bench/rt16_engine_check.cpp) stays a direct compiler invocation from
# scripts/test_header.sh. Needs Clang 22 (the version the Mull plugin and llvm-cov are matched to;
# scripts/toolchain.sh), CMake and Ninja. The Mac cannot configure or build this (no AVX-512).
# The tests are split into several files so the compiler can build them in parallel; the shared
# models and helpers are in tests/rt16_fuzz_common.hpp.
cmake_minimum_required(VERSION 3.19)
project(rt16_engine_fuzz CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)  # scripts/tidy.sh points clang-tidy at this for the test file

option(LOB_SANITIZE "Build rt16_engine_fuzz_test with ASan+UBSan" OFF)
# Path to Mull's mull-ir-frontend-N plugin; set only by scripts/mutate_header.sh. Scoped to this
# one target below, not CMAKE_CXX_FLAGS, so FuzzTest's own fetched dependencies are not
# instrumented too.
set(LOB_MULL_PLUGIN "" CACHE STRING "Path to Mull's Clang plugin, or empty to skip")

include(FetchContent)
FetchContent_Declare(
  fuzztest
  GIT_REPOSITORY https://github.com/google/fuzztest.git
  GIT_TAG c9bd5922d0ba8825ef703e04a65b32d424bbb06b  # main, 2026-12-03; pinned, not "latest"
  # FuzzTest forces C++17 on itself and Abseil; Abseil's ABI depends on the standard
  # (std::source_location), so a C++26 test would not link. Build them at our standard.
  PATCH_COMMAND sed -i "s/CMAKE_CXX_STANDARD 17/CMAKE_CXX_STANDARD 26/" CMakeLists.txt
)
# FetchContent_MakeAvailable() (which add_subdirectory()s fuzztest) must run before
# fuzztest_setup_fuzzing_flags(), per FuzzTest's own CMake quickstart.
FetchContent_MakeAvailable(fuzztest)

enable_testing()
include(GoogleTest)

fuzztest_setup_fuzzing_flags()

add_executable(rt16_engine_fuzz_test
  tests/rt16_fuzz_run_a.cpp
  tests/rt16_fuzz_run_b.cpp
  tests/rt16_fuzz_run_c.cpp
  tests/rt16_fuzz_run_d.cpp
  tests/rt16_fuzz_run_e.cpp
  tests/rt16_fuzz_run_f.cpp
  tests/rt16_fuzz_rt32.cpp
  tests/rt16_fuzz_nowide.cpp
  tests/rt16_fuzz_refusals.cpp
  tests/rt16_fuzz_capacity.cpp
  tests/rt16_fuzz_generations.cpp
  tests/rt16_fuzz_bad_prices.cpp
  tests/rt16_fuzz_stats.cpp
  tests/rt16_fuzz_instantiate.cpp)
target_include_directories(rt16_engine_fuzz_test PRIVATE include bench)
# RelWithDebInfo defines NDEBUG, which would switch every contract (lob/common/contract.hpp) off; the
# fuzz test exists to run them, so NDEBUG is undefined again here, after the build type's flags.
target_compile_options(rt16_engine_fuzz_test PRIVATE -march=native -Wall -Wextra -UNDEBUG)
if(LOB_SANITIZE)
  target_compile_options(rt16_engine_fuzz_test PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all)
  target_link_options(rt16_engine_fuzz_test PRIVATE -fsanitize=address,undefined)
endif()
if(LOB_MULL_PLUGIN)
  # -g -grecord-command-line: the debug info Mull needs to map mutants back to source lines.
  target_compile_options(rt16_engine_fuzz_test PRIVATE
      -fpass-plugin=${LOB_MULL_PLUGIN} -g -grecord-command-line)
endif()
link_fuzztest(rt16_engine_fuzz_test)
gtest_discover_tests(rt16_engine_fuzz_test)
