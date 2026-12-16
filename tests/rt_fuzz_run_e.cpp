// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_run_e.cpp - the FUZZ_TESTs for config(s) cfg_big_levels, cfg_stats: each runs run_ops<Config> on generated
// operation sequences.
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

RT_ENGINE_FUZZ_TEST(cfg_big_levels, run_big_levels);
RT_ENGINE_FUZZ_TEST(cfg_stats, run_stats);

#undef RT_ENGINE_FUZZ_TEST
