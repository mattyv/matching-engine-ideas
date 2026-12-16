// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_run_c.cpp - the FUZZ_TESTs for config(s) cfg_gen1, cfg_gen2_small: each runs run_ops<Config> on generated
// operation sequences.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

RT16_ENGINE_FUZZ_TEST(cfg_gen1, run_gen1);
RT16_ENGINE_FUZZ_TEST(cfg_gen2_small, run_gen2_small);

#undef RT16_ENGINE_FUZZ_TEST
