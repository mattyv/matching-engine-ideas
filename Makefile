# Third-party builds. Everything lands under build/, which git ignores.
#
#   make aeron        fetch and build the Aeron C client and media driver
#   make aeron-clean  remove them
#   make e2e          build build/aeron_e2e (end-to-end Aeron inbound benchmark)
#   make lob_bench    build build/lob_bench (the benchmark harness)
#   make replay_bench build build/replay_bench (market-data replay; see scripts/es_to_requests.py)
#   make check        build and run the header checks and the node-ops equivalence check (release build)
#   make quick        the fast loop while editing: normal build, one seed of the main checks (aim: well under a minute)
#   make check-avx2   the same checks with the AVX2 node operations forced (-DLOB_RT16_FORCE_AVX2)
#   make check-v3     the same checks built with -march=x86-64-v3 (no AVX-512 at all)
#   make check-scan   the same checks with the older best-price search (-DLOB_LADDER_SEARCH_SCAN);
#                     also check-avx2-scan, check-v3-scan; check-all runs every variant (each also runs price_ladder_check)
#   make ladder-both  build/lob_bench and replay_bench with the new search, and _scan ones with the old
#   make fuzz         FuzzTest + ASan/UBSan + coverage of rt16/engine.hpp, rt16/node.hpp, rt16/stats.hpp (FUZZ_SECONDS per test, compact cores)
#   make mutate       Mull mutation test of rt16/engine.hpp, rt16/node.hpp, rt16/stats.hpp (compact cores)
#
# Aeron builds with CMake itself; this file only pins the release and drives it.
# Off the benchmark cores: taskset -c 4-11,16-23 make aeron

AERON_VERSION := 1.54.3
AERON_REPO    := https://github.com/aeron-io/aeron.git
AERON_SRC     := build/aeron-src
AERON_BUILD   := build/aeron-build
AERON_PREFIX  := build/aeron
JOBS          ?= 16

.PHONY: quick aeron aeron-clean e2e lob_bench replay_bench check check-avx2 check-v3 check-scan check-avx2-scan check-v3-scan check-all ladder-both fuzz mutate

FUZZ_SECONDS ?= 5
fuzz:
	scripts/test_header.sh $(FUZZ_SECONDS)
mutate:
	scripts/mutate_header.sh

E2E_CXX      ?= g++
E2E_CXXFLAGS := -O2 -march=native -std=c++26 -DNDEBUG -DLOB_NO_MAIN \
                -Iinclude -Ibuild/aeron/include
E2E_LIBS     := build/aeron/lib/libaeron_static.a -lpthread -ldl -lm -lrt

HDRS         := include/lob/rt16/engine.hpp include/lob/rt16/node.hpp include/lob/rt16/stats.hpp include/lob/classic/engine.hpp include/lob/common/request.hpp include/lob/common/ticket_table.hpp include/lob/common/price_ladder.hpp include/lob/common/contract.hpp include/lob/common/book_contracts.hpp
CXX_BENCH    ?= g++-16
BENCH_FLAGS  := -O2 -march=native -std=c++26 -DNDEBUG -Iinclude

e2e: build/aeron_e2e

lob_bench: build/lob_bench

replay_bench: build/replay_bench

build/replay_bench: bench/replay_bench.cpp bench/lob_bench.cpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/replay_bench.cpp -o $@

build/lob_bench: bench/lob_bench.cpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/lob_bench.cpp -o $@

build/rt16_engine_check: bench/rt16_engine_check.cpp bench/lob_bench.cpp bench/rt16_stats_check.hpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/rt16_engine_check.cpp -o $@

build/classic_engine_check: bench/classic_engine_check.cpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/classic_engine_check.cpp -o $@

build/node_ops_check: bench/node_ops_check.cpp include/lob/rt16/node.hpp
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/node_ops_check.cpp -o $@

build/price_ladder_check: bench/price_ladder_check.cpp include/lob/common/price_ladder.hpp
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/price_ladder_check.cpp -o $@

quick: build/rt16_engine_check build/classic_engine_check build/node_ops_check build/price_ladder_check
	@mkdir -p out
	build/rt16_engine_check > out/quick_rt16.log || { cat out/quick_rt16.log; exit 1; }
	build/classic_engine_check quick > out/quick_classic.log || { cat out/quick_classic.log; exit 1; }
	build/node_ops_check > out/quick_node.log || { cat out/quick_node.log; exit 1; }
	build/price_ladder_check > out/quick_ladder.log || { cat out/quick_ladder.log; exit 1; }
	@tail -n 1 out/quick_rt16.log out/quick_classic.log out/quick_node.log out/quick_ladder.log

check: build/rt16_engine_check build/classic_engine_check build/node_ops_check build/price_ladder_check
	build/rt16_engine_check
	build/classic_engine_check
	build/node_ops_check
	build/price_ladder_check

# Variants of the checks and of lob_bench, each in its own directory:
#   avx2        the AVX2 node operations forced on this machine (-DLOB_RT16_FORCE_AVX2)
#   v3          built for a CPU with no AVX-512 at all (-march=x86-64-v3)
#   scan        the older best-price search (-DLOB_LADDER_SEARCH_SCAN: walk the
#               bitmap from position 0, nothing remembered)
#   avx2-scan, v3-scan   both
# check-NAME builds a variant and runs the four header checks plus a short lob_bench
# correctness run (not a timing). check-all runs every variant.
V3_FLAGS := -O2 -march=x86-64-v3 -mtune=znver5 -std=c++26 -DNDEBUG -Iinclude
define variant
build/$(1)/rt16_engine_check: bench/rt16_engine_check.cpp bench/lob_bench.cpp bench/rt16_stats_check.hpp $$(HDRS)
	@mkdir -p build/$(1)
	$$(CXX_BENCH) $(2) bench/rt16_engine_check.cpp -o $$@
build/$(1)/classic_engine_check: bench/classic_engine_check.cpp $$(HDRS)
	@mkdir -p build/$(1)
	$$(CXX_BENCH) $(2) bench/classic_engine_check.cpp -o $$@
build/$(1)/lob_bench: bench/lob_bench.cpp $$(HDRS)
	@mkdir -p build/$(1)
	$$(CXX_BENCH) $(2) bench/lob_bench.cpp -o $$@
build/$(1)/node_ops_check: bench/node_ops_check.cpp include/lob/rt16/node.hpp
	@mkdir -p build/$(1)
	$$(CXX_BENCH) $(2) bench/node_ops_check.cpp -o $$@
build/$(1)/price_ladder_check: bench/price_ladder_check.cpp include/lob/common/price_ladder.hpp
	@mkdir -p build/$(1)
	$$(CXX_BENCH) $(2) bench/price_ladder_check.cpp -o $$@
check-$(1): build/$(1)/rt16_engine_check build/$(1)/classic_engine_check build/$(1)/node_ops_check build/$(1)/lob_bench build/$(1)/price_ladder_check
	build/$(1)/rt16_engine_check
	build/$(1)/classic_engine_check
	build/$(1)/node_ops_check
	build/$(1)/price_ladder_check
	build/$(1)/lob_bench 20 amend=0.2 seed=0 > build/$(1)/lob_bench.out
	@grep -E "OK|MISMATCH" build/$(1)/lob_bench.out
	@! grep -q MISMATCH build/$(1)/lob_bench.out && grep -q OK build/$(1)/lob_bench.out
endef
$(eval $(call variant,avx2,$(BENCH_FLAGS) -DLOB_RT16_FORCE_AVX2))
$(eval $(call variant,v3,$(V3_FLAGS)))
$(eval $(call variant,scan,$(BENCH_FLAGS) -DLOB_LADDER_SEARCH_SCAN))
$(eval $(call variant,avx2-scan,$(BENCH_FLAGS) -DLOB_RT16_FORCE_AVX2 -DLOB_LADDER_SEARCH_SCAN))
$(eval $(call variant,v3-scan,$(V3_FLAGS) -DLOB_LADDER_SEARCH_SCAN))
check-all: check check-avx2 check-v3 check-scan check-avx2-scan check-v3-scan

# The two ladder searches side by side, for interleaved timing: build/lob_bench
# and build/replay_bench use the remembered best price and the layered bitmap;
# the _scan binaries walk the bitmap from position 0 as before.
ladder-both: build/lob_bench build/lob_bench_scan build/replay_bench build/replay_bench_scan
build/lob_bench_scan: bench/lob_bench.cpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) -DLOB_LADDER_SEARCH_SCAN bench/lob_bench.cpp -o $@
build/replay_bench_scan: bench/replay_bench.cpp bench/lob_bench.cpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) -DLOB_LADDER_SEARCH_SCAN bench/replay_bench.cpp -o $@

build/aeron_e2e: bench/aeron_e2e.cpp bench/lob_bench.cpp $(HDRS) $(AERON_PREFIX)/.built
	$(E2E_CXX) $(E2E_CXXFLAGS) bench/aeron_e2e.cpp -o $@ $(E2E_LIBS)

aeron: $(AERON_PREFIX)/.built

$(AERON_SRC)/.fetched:
	rm -rf $(AERON_SRC)
	git clone --quiet --depth 1 --branch $(AERON_VERSION) $(AERON_REPO) $(AERON_SRC)
	touch $@

$(AERON_PREFIX)/.built: $(AERON_SRC)/.fetched
	cmake -S $(AERON_SRC) -B $(AERON_BUILD) -G Ninja \
	  -DCMAKE_BUILD_TYPE=Release \
	  -DCMAKE_INSTALL_PREFIX=$(abspath $(AERON_PREFIX)) \
	  -DBUILD_AERON_DRIVER=ON \
	  -DBUILD_AERON_ARCHIVE_API=OFF \
	  -DAERON_TESTS=OFF \
	  -DAERON_SYSTEM_TESTS=OFF \
	  -DAERON_BUILD_SAMPLES=ON \
	  -DAERON_INSTALL_TARGETS=ON
	cmake --build $(AERON_BUILD) -j $(JOBS)
	cmake --install $(AERON_BUILD)
	touch $@

aeron-clean:
	rm -rf $(AERON_SRC) $(AERON_BUILD) $(AERON_PREFIX)
