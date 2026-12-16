// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt_fuzz_run_a.cpp - the FUZZ_TESTs for config(s) cfg_default, cfg_merge_delay1: each runs run_ops<Config> on generated
// operation sequences.
// Part of the rt engine fuzz test; shared models and helpers are in
// rt_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt_fuzz_common.hpp"

using namespace rt_fuzz;

RT_ENGINE_FUZZ_TEST(cfg_default, run_default);
RT_ENGINE_FUZZ_TEST(cfg_merge_delay1, run_merge_delay1);

#undef RT_ENGINE_FUZZ_TEST
