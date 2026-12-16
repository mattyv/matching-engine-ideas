// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// tests/rt16_fuzz_run_f.cpp - the FUZZ_TESTs for the configs without wide orders (cfg_no_wide, cfg_no_wide_merge_delay1) and the 32-bit-total configs cfg32_default, cfg32_small_pool, cfg32_merge_delay1, cfg32_gen3:
// each runs run_ops<Config> on generated operation sequences.
// Part of the rt16 engine fuzz test; shared models and helpers are in
// rt16_fuzz_common.hpp (which also refuses to build with NDEBUG).
#include "rt16_fuzz_common.hpp"

using namespace rt16_fuzz;

RT16_ENGINE_FUZZ_TEST(cfg_no_wide, run_no_wide);
RT16_ENGINE_FUZZ_TEST(cfg_no_wide_merge_delay1, run_no_wide_merge_delay1);
RT16_ENGINE_FUZZ_TEST(cfg32_default, run32_default);
RT16_ENGINE_FUZZ_TEST(cfg32_small_pool, run32_small_pool);
RT16_ENGINE_FUZZ_TEST(cfg32_merge_delay1, run32_merge_delay1);
RT16_ENGINE_FUZZ_TEST(cfg32_gen3, run32_gen3);

#undef RT16_ENGINE_FUZZ_TEST
