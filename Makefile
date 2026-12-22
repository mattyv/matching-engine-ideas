# Copyright (c) 2026 Matt Varendorff. All rights reserved.
#
# Third-party builds. Everything lands under build/, which git ignores.
#
#   make aeron        fetch and build the Aeron C client and media driver (with the e2e compiler)
#   make aeron-clean  remove them
#   make e2e          build the end-to-end Aeron inbound benchmark in build/e2e-<compiler>/aeron_e2e (build/aeron_e2e links to it)
#   make lob_bench    build build/lob_bench (the benchmark harness)
#   make replay_bench build build/replay_bench (market-data replay; see scripts/es_to_requests.py)
#   make instrument_bench  build build/instrument_bench (what timestamps and off-thread logging add to the matching
#                     loop; fetches Quill, XTR, fmt and HdrHistogram_c into build/third_party; not part of check or quick)
#   make check        build and run the header checks and the node-ops equivalence check (release build)
#   make quick        the fast loop while editing: normal build, one seed of the main checks (aim: well under a minute); GCC only
#   make check-avx2   the same checks with the AVX2 node operations forced (-DLOB_RT_FORCE_AVX2)
#   make check-v3     the same checks built with -march=x86-64-v3 (no AVX-512 at all)
#   make check-scan   the same checks with the older best-price search (-DLOB_LADDER_SEARCH_SCAN);
#                     also check-avx2-scan, check-v3-scan
#   make check-clang  the same checks built by Clang (build/clang); check-clang-avx2 with the AVX2 operations forced
#   make check-all    every variant above, GCC and Clang (each also runs price_ladder_check)
#   make ladder-both  build/lob_bench and replay_bench with the new search, and _scan ones with the old
#   make fuzz         FuzzTest + ASan/UBSan + coverage of rt/engine.hpp, rt/node.hpp, rt/stats.hpp (FUZZ_SECONDS per test, compact cores)
#   make mutate       Mull mutation test of rt/engine.hpp, rt/node.hpp, rt/stats.hpp (compact cores)
#
# Compilers: toolchain.mk names them (GCC 16.2 from ~/opt for the benchmarks, checks and e2e; Clang 22
# for the Clang checks, fuzz and mutation tests) and says how to override them. Every binary comes
# entirely from one compiler: GCC output is under build/, Clang output under build/clang*, and each
# build directory has a stamp of the compiler that made it; change the compiler and everything rebuilds.
#
# Aeron builds with CMake itself; this file only pins the release and drives it. Its C library is
# built by the same compiler as aeron_e2e, in a directory named after that compiler.
# Off the benchmark cores: taskset -c 4-11,16-23 make aeron

include toolchain.mk

AERON_VERSION := 1.54.3
AERON_REPO    := https://github.com/aeron-io/aeron.git
AERON_SRC     := build/aeron-src
# AERON_BUILD and AERON_PREFIX (named after the end-to-end compiler) come from toolchain.mk.
JOBS          ?= 4

.PHONY: quick aeron aeron-clean e2e lob_bench replay_bench instrument_bench check check-avx2 check-v3 check-scan check-avx2-scan check-v3-scan check-clang check-clang-avx2 check-all ladder-both fuzz mutate FORCE

FUZZ_SECONDS ?= 5
fuzz:
	scripts/test_header.sh $(FUZZ_SECONDS)
mutate:
	scripts/mutate_header.sh

# ------------------------------------------------------------- compiler stamps
# A stamp file holds the identity of a compiler and the flags it is given, and is
# rewritten only when either changes, so a binary that depends on it is rebuilt
# when it was made by another compiler or with other flags. (Without it, make would
# keep an -O2 binary after the flags change to -O3.)
STAMP_GCC   := build/.compiler-gcc
STAMP_CLANG := build/.compiler-clang
CLANG_ID    := $(shell p=$$(command -v '$(CLANGXX)') && echo "$$(realpath "$$p"): $$('$(CLANGXX)' --version | head -n 1), libstdc++ from $(CXX_ID)")

FORCE:
$(STAMP_GCC): FORCE
	@mkdir -p build
	@printf '%s\n' '$(CXX_ID)' '$(BENCH_FLAGS)' '$(V3_FLAGS)' | cmp -s - $@ || printf '%s\n' '$(CXX_ID)' '$(BENCH_FLAGS)' '$(V3_FLAGS)' > $@
$(STAMP_CLANG): FORCE
	@test -n '$(CLANG_ID)' || { echo "error: Clang not found: '$(CLANGXX)'. Install clang-$(LLVM_VERSION), or override CLANGXX. Nothing falls back to another compiler." >&2; exit 1; }
	@mkdir -p build
	@printf '%s\n' '$(CLANG_ID)' '$(BASE_FLAGS)' | cmp -s - $@ || printf '%s\n' '$(CLANG_ID)' '$(BASE_FLAGS)' > $@

# ------------------------------------------------------------------ the builds
E2E_CXXFLAGS := $(OPT_LEVEL) $(LTO_FLAGS) -march=native -std=c++26 -DNDEBUG -DLOB_NO_MAIN \
                -Iinclude -I$(AERON_PREFIX)/include -Wl,-rpath,$(E2E_LIBDIR)
E2E_LIBS     := $(AERON_PREFIX)/lib/libaeron_static.a -lpthread -ldl -lm -lrt

HDRS         := include/lob/rt/engine.hpp include/lob/rt/node.hpp include/lob/rt/stats.hpp include/lob/classic/engine.hpp include/lob/common/request.hpp include/lob/common/ticket_table.hpp include/lob/common/price_ladder.hpp include/lob/common/contract.hpp include/lob/common/book_contracts.hpp
# What the harness, lob_bench.cpp, includes besides the engine headers.
BENCH_HDRS   := bench/huge_page_report.hpp
# Flags every build shares; GCC builds add link-time optimisation (LTO_FLAGS in
# toolchain.mk) and the run path of GCC 16.2's libstdc++
# (Clang gets the same through CLANG_GCC_FLAGS).
BASE_FLAGS   := $(OPT_LEVEL) -march=native -std=c++26 -DNDEBUG -Iinclude
BENCH_FLAGS  := $(BASE_FLAGS) $(LTO_FLAGS) -Wl,-rpath,$(CXX_LIBDIR)

# aeron_e2e is built per compiler, in build/e2e-<tag>/ beside the Aeron build of the same
# tag (with a .compiler file naming both compilers); build/aeron_e2e is a link to the one
# this command selected, so builds by two compilers exist side by side. The scripts take
# the same E2E_CXX and use the binary and the media driver of that compiler.
e2e: $(E2E_BIN)
	ln -sfn e2e-$(E2E_TAG)/aeron_e2e build/aeron_e2e

lob_bench: build/lob_bench

replay_bench: build/replay_bench

build/replay_bench: bench/replay_bench.cpp bench/lob_bench.cpp $(HDRS) $(BENCH_HDRS) $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/replay_bench.cpp -o $@
	@printf '%s\n%s\n' '$(CXX_ID)' '$(RELEASE_FLAGS_ID)' > $@.compiler

build/lob_bench: bench/lob_bench.cpp $(HDRS) $(BENCH_HDRS) $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/lob_bench.cpp -o $@
	@printf '%s\n%s\n' '$(CXX_ID)' '$(RELEASE_FLAGS_ID)' > $@.compiler

build/rt_engine_check: bench/rt_engine_check.cpp bench/lob_bench.cpp bench/rt_stats_check.hpp $(HDRS) $(BENCH_HDRS) $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/rt_engine_check.cpp -o $@

build/classic_engine_check: bench/classic_engine_check.cpp $(HDRS) $(BENCH_HDRS) $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/classic_engine_check.cpp -o $@

build/node_ops_check: bench/node_ops_check.cpp include/lob/rt/node.hpp $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/node_ops_check.cpp -o $@

build/price_ladder_check: bench/price_ladder_check.cpp include/lob/common/price_ladder.hpp $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/price_ladder_check.cpp -o $@

quick: build/rt_engine_check build/classic_engine_check build/node_ops_check build/price_ladder_check
	@mkdir -p out
	build/rt_engine_check > out/quick_rt.log || { cat out/quick_rt.log; exit 1; }
	build/classic_engine_check quick > out/quick_classic.log || { cat out/quick_classic.log; exit 1; }
	build/node_ops_check > out/quick_node.log || { cat out/quick_node.log; exit 1; }
	build/price_ladder_check > out/quick_ladder.log || { cat out/quick_ladder.log; exit 1; }
	@tail -n 1 out/quick_rt.log out/quick_classic.log out/quick_node.log out/quick_ladder.log

check: build/rt_engine_check build/classic_engine_check build/node_ops_check build/price_ladder_check
	build/rt_engine_check
	build/classic_engine_check
	build/node_ops_check
	build/price_ladder_check

# Variants of the checks and of lob_bench, each in its own directory under build/:
#   avx2        the AVX2 node operations forced on this machine (-DLOB_RT_FORCE_AVX2)
#   v3          built for a CPU with no AVX-512 at all (-march=x86-64-v3)
#   scan        the older best-price search (-DLOB_LADDER_SEARCH_SCAN: walk the
#               bitmap from position 0, nothing remembered)
#   avx2-scan, v3-scan   both
#   clang, clang-avx2    the normal build and the AVX2 build, made by Clang instead of GCC
# check-NAME builds a variant and runs the four header checks plus a short lob_bench
# correctness run (not a timing). check-all runs every variant. A variant is
# built entirely by the one compiler it names, and depends on that compiler's stamp.
# variant arguments: 1 name, 2 compiler command, 3 flags, 4 compiler stamp
V3_FLAGS := $(OPT_LEVEL) $(LTO_FLAGS) -march=x86-64-v3 -mtune=znver5 -std=c++26 -DNDEBUG -Iinclude -Wl,-rpath,$(CXX_LIBDIR)
define variant
build/$(1)/rt_engine_check: bench/rt_engine_check.cpp bench/lob_bench.cpp bench/rt_stats_check.hpp $$(HDRS) $$(BENCH_HDRS) $(4)
	@mkdir -p build/$(1)
	$(2) $(3) bench/rt_engine_check.cpp -o $$@
build/$(1)/classic_engine_check: bench/classic_engine_check.cpp $$(HDRS) $$(BENCH_HDRS) $(4)
	@mkdir -p build/$(1)
	$(2) $(3) bench/classic_engine_check.cpp -o $$@
build/$(1)/lob_bench: bench/lob_bench.cpp $$(HDRS) $$(BENCH_HDRS) $(4)
	@mkdir -p build/$(1)
	$(2) $(3) bench/lob_bench.cpp -o $$@
build/$(1)/node_ops_check: bench/node_ops_check.cpp include/lob/rt/node.hpp $(4)
	@mkdir -p build/$(1)
	$(2) $(3) bench/node_ops_check.cpp -o $$@
build/$(1)/price_ladder_check: bench/price_ladder_check.cpp include/lob/common/price_ladder.hpp $(4)
	@mkdir -p build/$(1)
	$(2) $(3) bench/price_ladder_check.cpp -o $$@
check-$(1): build/$(1)/rt_engine_check build/$(1)/classic_engine_check build/$(1)/node_ops_check build/$(1)/lob_bench build/$(1)/price_ladder_check
	build/$(1)/rt_engine_check
	build/$(1)/classic_engine_check
	build/$(1)/node_ops_check
	build/$(1)/price_ladder_check
	build/$(1)/lob_bench 20 amend=0.2 seed=0 > build/$(1)/lob_bench.out
	@grep -E "OK|MISMATCH" build/$(1)/lob_bench.out
	@! grep -q MISMATCH build/$(1)/lob_bench.out && grep -q OK build/$(1)/lob_bench.out
endef
$(eval $(call variant,avx2,$(CXX_BENCH),$(BENCH_FLAGS) -DLOB_RT_FORCE_AVX2,$(STAMP_GCC)))
$(eval $(call variant,v3,$(CXX_BENCH),$(V3_FLAGS),$(STAMP_GCC)))
$(eval $(call variant,scan,$(CXX_BENCH),$(BENCH_FLAGS) -DLOB_LADDER_SEARCH_SCAN,$(STAMP_GCC)))
$(eval $(call variant,avx2-scan,$(CXX_BENCH),$(BENCH_FLAGS) -DLOB_RT_FORCE_AVX2 -DLOB_LADDER_SEARCH_SCAN,$(STAMP_GCC)))
$(eval $(call variant,v3-scan,$(CXX_BENCH),$(V3_FLAGS) -DLOB_LADDER_SEARCH_SCAN,$(STAMP_GCC)))
$(eval $(call variant,clang,$(CLANGXX) $(CLANG_GCC_FLAGS),$(BASE_FLAGS),$(STAMP_CLANG)))
$(eval $(call variant,clang-avx2,$(CLANGXX) $(CLANG_GCC_FLAGS),$(BASE_FLAGS) -DLOB_RT_FORCE_AVX2,$(STAMP_CLANG)))
check-all: check check-avx2 check-v3 check-scan check-avx2-scan check-v3-scan check-clang check-clang-avx2

# The two ladder searches side by side, for interleaved timing: build/lob_bench
# and build/replay_bench use the remembered best price and the layered bitmap;
# the _scan binaries walk the bitmap from position 0 as before.
ladder-both: build/lob_bench build/lob_bench_scan build/replay_bench build/replay_bench_scan
build/lob_bench_scan: bench/lob_bench.cpp $(HDRS) $(BENCH_HDRS) $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) -DLOB_LADDER_SEARCH_SCAN bench/lob_bench.cpp -o $@
	@printf '%s\n%s\n' '$(CXX_ID)' '$(RELEASE_FLAGS_ID)' > $@.compiler
build/replay_bench_scan: bench/replay_bench.cpp bench/lob_bench.cpp $(HDRS) $(BENCH_HDRS) $(STAMP_GCC)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) -DLOB_LADDER_SEARCH_SCAN bench/replay_bench.cpp -o $@
	@printf '%s\n%s\n' '$(CXX_ID)' '$(RELEASE_FLAGS_ID)' > $@.compiler

# ------------------------------------------------------------ instrument_bench
# Third-party code goes under build/ only, fetched at pinned tags like Aeron. Everything in
# the binary is built by the one compiler: HdrHistogram_c (C) by the C compiler that goes with
# CXX_BENCH, Quill (header only), XTR (its single-header form) and fmt (header only mode) by
# CXX_BENCH inside the benchmark's own translation unit. No liburing: XTR then uses plain
# write(2). The third-party headers are -isystem, so warnings are only about our code.
#   make instrument_bench INSTRUMENT_DEFS=-DINSTRUMENT_RING_BYTES=4096 INSTRUMENT_BIN=build/instrument_bench_ring4k
# builds a copy with another ring size (compile-time in both libraries).
QUILL_VERSION := v14.1.0
XTR_VERSION   := 3.1.0
FMT_VERSION   := 12.1.0
HDR_VERSION   := 0.12.1
THIRD_SRC     := build/third_party
INSTRUMENT_BIN  ?= build/instrument_bench
INSTRUMENT_DEFS ?=
CC_ID           := $(call identity_of,$(CC_BENCH))
INSTRUMENT_TAG  := $(call version_of,$(CXX_BENCH))-$(shell printf '%s' '$(CXX_ID)|$(CC_ID)|$(RELEASE_FLAGS_ID)|-march=native' | sha1sum | cut -c1-8)
INSTRUMENT_DIR  := build/instrument-$(INSTRUMENT_TAG)
HDR_OBJECTS     := $(addprefix $(INSTRUMENT_DIR)/hdr/,hdr_histogram.o hdr_interval_recorder.o hdr_thread.o hdr_time.o hdr_writer_reader_phaser.o)
THIRD_STAMPS    := $(THIRD_SRC)/quill/.fetched $(THIRD_SRC)/xtr/.fetched $(THIRD_SRC)/fmt/.fetched $(THIRD_SRC)/hdr/.fetched
# -fno-ipa-icf: `none` and `none_again` are the same code instantiated twice; the compiler must not merge them.
INSTRUMENT_FLAGS := $(BENCH_FLAGS) -Wall -Wextra -fno-ipa-icf -DFMT_HEADER_ONLY $(INSTRUMENT_DEFS) \
                    -isystem $(THIRD_SRC)/quill/include -isystem $(THIRD_SRC)/xtr/single_include \
                    -isystem $(THIRD_SRC)/fmt/include -isystem $(THIRD_SRC)/hdr/include

instrument_bench: $(INSTRUMENT_BIN)

$(INSTRUMENT_BIN): bench/instrument_bench.cpp bench/replay_bench.cpp bench/lob_bench.cpp $(HDRS) $(BENCH_HDRS) $(HDR_OBJECTS) $(THIRD_STAMPS) $(STAMP_GCC)
	@mkdir -p $(dir $@)
	$(CXX_BENCH) $(INSTRUMENT_FLAGS) bench/instrument_bench.cpp $(HDR_OBJECTS) -o $@ -lpthread -lrt
	@printf '%s\n%s\n' '$(CXX_ID)' '$(RELEASE_FLAGS_ID)' > $@.compiler

$(INSTRUMENT_DIR)/hdr/%.o: $(THIRD_SRC)/hdr/.fetched
	@mkdir -p $(dir $@)
	$(CC_BENCH) $(OPT_LEVEL) $(LTO_FLAGS) -march=native -std=gnu11 -DNDEBUG -I$(THIRD_SRC)/hdr/include -I$(THIRD_SRC)/hdr/src -c $(THIRD_SRC)/hdr/src/$*.c -o $@

$(THIRD_SRC)/quill/.fetched:
	rm -rf $(dir $@)
	git clone --quiet --depth 1 --branch $(QUILL_VERSION) https://github.com/odygrd/quill.git $(THIRD_SRC)/quill
	touch $@
$(THIRD_SRC)/xtr/.fetched:
	rm -rf $(dir $@)
	git clone --quiet --depth 1 --branch $(XTR_VERSION) https://github.com/choll/xtr.git $(THIRD_SRC)/xtr
	touch $@
$(THIRD_SRC)/fmt/.fetched:
	rm -rf $(dir $@)
	git clone --quiet --depth 1 --branch $(FMT_VERSION) https://github.com/fmtlib/fmt.git $(THIRD_SRC)/fmt
	touch $@
$(THIRD_SRC)/hdr/.fetched:
	rm -rf $(dir $@)
	git clone --quiet --depth 1 --branch $(HDR_VERSION) https://github.com/HdrHistogram/HdrHistogram_c.git $(THIRD_SRC)/hdr
	touch $@

# ----------------------------------------------------------------------- Aeron
# aeron_e2e links Aeron's C library, so both are built by E2E_CXX / E2E_CC (the
# CMake build is told the compilers outright, not left to pick up cc and c++).
# The directories are named after the compiler pair (the tag in toolchain.mk), so a
# switch of compiler builds new ones and rebuilds nothing; .built records the
# compilers that made the library, and if they differ from the ones in use the
# link is refused rather than attempted.
$(E2E_BIN): bench/aeron_e2e.cpp bench/lob_bench.cpp $(HDRS) $(BENCH_HDRS) $(AERON_PREFIX)/.built Makefile
	@test "$$(cat $(AERON_PREFIX)/.built)" = "$$(printf '%s\n%s\n' '$(E2E_CC_ID)' '$(E2E_ID)')" || { \
	  echo "error: $(AERON_PREFIX) was built by a different compiler than the one now building aeron_e2e ($(E2E_ID))." >&2; \
	  echo "  built by: $$(tr '\n' ' ' < $(AERON_PREFIX)/.built)" >&2; \
	  echo "  run: make aeron-clean aeron" >&2; exit 1; }
	@mkdir -p $(E2E_DIR)
	$(E2E_CXX) $(E2E_CXXFLAGS) bench/aeron_e2e.cpp -o $@ $(E2E_LIBS)
	@printf '%s\n%s\n%s\n' '$(E2E_CC_ID)' '$(E2E_ID)' '$(RELEASE_FLAGS_ID)' > $@.compiler

aeron: $(AERON_PREFIX)/.built

$(AERON_SRC)/.fetched:
	rm -rf $(AERON_SRC)
	git clone --quiet --depth 1 --branch $(AERON_VERSION) $(AERON_REPO) $(AERON_SRC)
	touch $@

$(AERON_PREFIX)/.built: $(AERON_SRC)/.fetched
	rm -rf $(AERON_BUILD) $(AERON_PREFIX)
	cmake -S $(AERON_SRC) -B $(AERON_BUILD) -G Ninja \
	  -DCMAKE_C_COMPILER=$(E2E_CC) \
	  -DCMAKE_CXX_COMPILER=$(E2E_CXX) \
	  -DCMAKE_BUILD_TYPE=Release \
	  -DCMAKE_C_FLAGS='$(AERON_FLAGS)' -DCMAKE_CXX_FLAGS='$(AERON_FLAGS)' \
	  -DCMAKE_AR=$(E2E_AR) -DCMAKE_RANLIB=$(E2E_RANLIB) \
	  -DCMAKE_INSTALL_PREFIX=$(abspath $(AERON_PREFIX)) \
	  -DBUILD_AERON_DRIVER=ON \
	  -DBUILD_AERON_ARCHIVE_API=OFF \
	  -DAERON_TESTS=OFF \
	  -DAERON_SYSTEM_TESTS=OFF \
	  -DAERON_BUILD_SAMPLES=ON \
	  -DAERON_INSTALL_TARGETS=ON
	cmake --build $(AERON_BUILD) -j $(JOBS)
	cmake --install $(AERON_BUILD)
	printf '%s\n%s\n' '$(E2E_CC_ID)' '$(E2E_ID)' > $@

# Removes the Aeron source and the build for the current end-to-end compiler
# (builds for other compilers are in their own build/aeron-<version>-<hash> directories).
aeron-clean:
	rm -rf $(AERON_SRC) $(AERON_BUILD) $(AERON_PREFIX) $(E2E_DIR)
