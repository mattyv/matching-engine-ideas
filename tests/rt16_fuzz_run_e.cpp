// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_run_e.cpp - the FUZZ_TESTs for config(s) cfg_big_levels, cfg_stats: each runs run_ops<Config> on generated
// operation sequences.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

RT16_ENGINE_FUZZ_TEST(cfg_big_levels, run_big_levels);
RT16_ENGINE_FUZZ_TEST(cfg_stats, run_stats);

#undef RT16_ENGINE_FUZZ_TEST
