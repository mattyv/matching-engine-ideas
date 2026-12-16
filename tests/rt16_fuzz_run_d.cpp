// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_run_d.cpp - the FUZZ_TESTs for config(s) cfg_tiny_lookahead, cfg_small_levels: each runs run_ops<Config> on generated
// operation sequences.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

RT16_ENGINE_FUZZ_TEST(cfg_tiny_lookahead, run_tiny_lookahead);
RT16_ENGINE_FUZZ_TEST(cfg_small_levels, run_small_levels);

#undef RT16_ENGINE_FUZZ_TEST
