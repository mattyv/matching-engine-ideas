// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_run_a.cpp - the FUZZ_TESTs for config(s) cfg_default, cfg_merge_delay1: each runs run_ops<Config> on generated
// operation sequences.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

RT16_ENGINE_FUZZ_TEST(cfg_default, run_default);
RT16_ENGINE_FUZZ_TEST(cfg_merge_delay1, run_merge_delay1);

#undef RT16_ENGINE_FUZZ_TEST
