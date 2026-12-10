# Third-party builds. Everything lands under build/, which git ignores.
#
#   make aeron        fetch and build the Aeron C client and media driver
#   make aeron-clean  remove them
#   make e2e          build build/aeron_e2e (end-to-end Aeron inbound benchmark)
#   make lob_bench    build build/lob_bench (the benchmark harness)
#   make replay_bench build build/replay_bench (market-data replay; see scripts/es_to_requests.py)
#   make check        build and run the two header checks (release build)
#   make fuzz         FuzzTest + ASan/UBSan + coverage of rt16_engine.hpp (FUZZ_SECONDS per test, compact cores)
#   make mutate       Mull mutation test of rt16_engine.hpp (compact cores)
#
# Aeron builds with CMake itself; this file only pins the release and drives it.
# Off the benchmark cores: taskset -c 4-11,16-23 make aeron

AERON_VERSION := 1.54.3
AERON_REPO    := https://github.com/aeron-io/aeron.git
AERON_SRC     := build/aeron-src
AERON_BUILD   := build/aeron-build
AERON_PREFIX  := build/aeron
JOBS          ?= 16

.PHONY: aeron aeron-clean e2e lob_bench replay_bench check fuzz mutate

FUZZ_SECONDS ?= 5
fuzz:
	scripts/test_header.sh $(FUZZ_SECONDS)
mutate:
	scripts/mutate_header.sh

E2E_CXX      ?= g++
E2E_CXXFLAGS := -O2 -march=native -std=c++26 -DNDEBUG -DLOB_NO_MAIN \
                -Iinclude -Ibuild/aeron/include
E2E_LIBS     := build/aeron/lib/libaeron_static.a -lpthread -ldl -lm -lrt

HDRS         := include/lob/rt16_engine.hpp include/lob/classic_engine.hpp include/lob/request.hpp include/lob/ticket_table.hpp include/lob/book_layout.hpp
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

build/rt16_engine_check: bench/rt16_engine_check.cpp bench/lob_bench.cpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/rt16_engine_check.cpp -o $@

build/classic_engine_check: bench/classic_engine_check.cpp $(HDRS)
	@mkdir -p build
	$(CXX_BENCH) $(BENCH_FLAGS) bench/classic_engine_check.cpp -o $@

check: build/rt16_engine_check build/classic_engine_check
	build/rt16_engine_check
	build/classic_engine_check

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
