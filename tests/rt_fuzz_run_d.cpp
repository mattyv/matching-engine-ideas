// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_run_d.cpp - the FUZZ_TESTs for config(s) cfg_tiny_lookahead, cfg_small_levels: each runs run_ops<Config> on generated
// operation sequences.
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

RT_ENGINE_FUZZ_TEST(cfg_tiny_lookahead, run_tiny_lookahead);
RT_ENGINE_FUZZ_TEST(cfg_small_levels, run_small_levels);

#undef RT_ENGINE_FUZZ_TEST
