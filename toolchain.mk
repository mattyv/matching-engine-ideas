# Copyright (c) 2026 Matt Varendorff. All rights reserved.
#
# The one place the compilers are named. The Makefile includes this file, and
# scripts/toolchain.sh reads the same values from it (make -s -f toolchain.mk
# shell-env), so make and the scripts cannot disagree.
#
# The rule: every binary comes entirely from one compiler, libraries included.
# GCC builds the benchmarks, the checks and the Aeron end-to-end test; Clang
# builds the fuzz test, the coverage and mutation runs, and the Clang copies of
# the checks (make check-clang). Clang uses GCC's libstdc++ (no libc++ here), so
# a Clang binary has Clang's code and GCC 16.2's C++ library. Output of the two
# never shares a build path.
#
# Override any value on the command line or in the environment, for example
#   make CXX_BENCH=g++-16 lob_bench        another GCC (the Ubuntu snapshot)
#   make GCC_HOME=/opt/gcc-16.2 check      GCC 16.2 installed somewhere else
#   make CLANGXX=clang++-21 check-clang    another Clang
# There is no silent fallback: if the compiler named here is missing, make stops.

GCC_VERSION  ?= 16.2
GCC_HOME     ?= $(HOME)/opt/gcc-$(GCC_VERSION)
CXX_BENCH    ?= $(GCC_HOME)/bin/g++-$(GCC_VERSION)
# The C compiler that goes with a C++ compiler, in the same directory: g++ -> gcc, clang++ -> clang.
c_compiler_of = $(if $(findstring /,$(1)),$(dir $(1)))$(subst g++,gcc,$(subst clang++,clang,$(notdir $(1))))
CC_BENCH     ?= $(call c_compiler_of,$(CXX_BENCH))
E2E_CXX      ?= $(CXX_BENCH)
E2E_CC       ?= $(call c_compiler_of,$(E2E_CXX))

LLVM_VERSION  ?= 22
CLANGXX       ?= clang++-$(LLVM_VERSION)
CLANG         ?= clang-$(LLVM_VERSION)
LLVM_COV      ?= llvm-cov-$(LLVM_VERSION)
LLVM_PROFDATA ?= llvm-profdata-$(LLVM_VERSION)
MULL_RUNNER   ?= mull-runner-$(LLVM_VERSION)
MULL_PLUGIN   ?= /usr/lib/mull-ir-frontend-$(LLVM_VERSION)
CLANG_TIDY    ?= clang-tidy-$(LLVM_VERSION)

# ----------------------------------------------------------------- GCC checks
# The scripts take the GCC from GXX; make takes it from CXX_BENCH. If both are
# given they must agree, or one of them would be silently ignored.
ifneq ($(GXX),)
ifneq ($(GXX),$(CXX_BENCH))
$(error GXX='$(GXX)' but CXX_BENCH='$(CXX_BENCH)': make uses CXX_BENCH and ignores GXX. Set CXX_BENCH (or unset GXX); the scripts take GXX and pass it on as CXX_BENCH)
endif
endif
resolve = $(shell command -v '$(1)' 2>/dev/null)
ifeq ($(call resolve,$(CXX_BENCH)),)
$(error GCC not found: '$(CXX_BENCH)'. The default is GCC $(GCC_VERSION) at $(GCC_HOME) (a release build kept outside the system). Install it there, or point GCC_HOME at it, or override CXX_BENCH (for example CXX_BENCH=g++-16). Nothing falls back to another compiler)
endif
ifeq ($(call resolve,$(CC_BENCH)),)
$(error The C compiler that goes with $(CXX_BENCH) was not found: '$(CC_BENCH)'. Override CC_BENCH, or CXX_BENCH)
endif
ifeq ($(call resolve,$(E2E_CXX)),)
$(error GCC for the end-to-end build not found: '$(E2E_CXX)'. Override E2E_CXX)
endif
ifeq ($(call resolve,$(E2E_CC)),)
$(error The C compiler that goes with $(E2E_CXX) was not found: '$(E2E_CC)'. Override E2E_CC, or E2E_CXX)
endif
ifneq ($(findstring clang,$(notdir $(E2E_CXX)) $(notdir $(E2E_CC))),)
$(error The end-to-end build (Aeron and aeron_e2e) is set up for GCC only: E2E_CXX='$(E2E_CXX)', E2E_CC='$(E2E_CC)')
endif

# A compiler's identity: where it really is and what it says its version is.
# Written into stamp files, so that a binary built before the compiler changed
# is rebuilt, and used to name the Aeron build.
identity_of = $(shell p=$$(realpath "$$(command -v '$(1)')"); echo "$$p: $$('$(1)' --version | head -n 1)")
CXX_ID       := $(call identity_of,$(CXX_BENCH))
E2E_ID       := $(call identity_of,$(E2E_CXX))
E2E_CC_ID    := $(call identity_of,$(E2E_CC))
# Aeron's C library and aeron_e2e must come from one GCC: the C and C++ compilers
# must sit in one directory and have one version.
dir_of = $(shell dirname "$$(realpath "$$(command -v '$(1)')")")
version_of = $(shell '$(1)' -dumpfullversion)
ifneq ($(call dir_of,$(E2E_CC))|$(call version_of,$(E2E_CC)),$(call dir_of,$(E2E_CXX))|$(call version_of,$(E2E_CXX)))
$(error E2E_CC='$(E2E_CC)' and E2E_CXX='$(E2E_CXX)' are not the same GCC (different directory or version): a binary must come entirely from one compiler)
endif
# The optimisation level of every release build (GCC and Clang), since 16 Dec 2026.
# Results recorded before that are -O2 without link-time optimisation.
OPT_LEVEL    := -O3
# Link-time optimisation, for every GCC release build. Aeron's C library is compiled
# separately from aeron_e2e, so without this each poll and publish stays a real call;
# with it GCC can inline them into the matcher. Both sides must be built with the flag.
# The number is how many link-time compiles may run at once; it changes nothing in
# the code, so it stays out of RELEASE_FLAGS_ID.
LTO_JOBS     := 4
LTO_FLAGS    := -flto=$(LTO_JOBS)
# What Aeron's own build is given (CMake's Release type adds -O3 -DNDEBUG). It is
# compiled for this machine's CPU, like the engine: without -march=native it would be
# built for any x86-64. So a library built on one machine must not be copied to another.
AERON_FLAGS  := $(LTO_FLAGS) -march=native
# What a GCC release binary records next to its compiler (the second line of its
# .compiler file), and what scripts/toolchain.sh requires before it will use the
# binary: the optimisation level and whether link-time optimisation was on.
RELEASE_FLAGS_ID := $(OPT_LEVEL) -flto
# An archive of link-time objects needs GCC's own ar and ranlib (plain ar cannot index
# them). They sit beside the C compiler: gcc -> gcc-ar, gcc-16.2 -> gcc-ar-16.2.
E2E_AR       := $(call dir_of,$(E2E_CC))/$(subst gcc,gcc-ar,$(notdir $(E2E_CC)))
E2E_RANLIB   := $(call dir_of,$(E2E_CC))/$(subst gcc,gcc-ranlib,$(notdir $(E2E_CC)))
ifeq ($(call resolve,$(E2E_AR)),)
$(error gcc-ar for the end-to-end build not found: '$(E2E_AR)'. Aeron is built with link-time optimisation, which needs GCC's own ar beside '$(E2E_CC)'. Install it there, or override E2E_AR)
endif
ifeq ($(call resolve,$(E2E_RANLIB)),)
$(error gcc-ranlib for the end-to-end build not found: '$(E2E_RANLIB)'. Aeron is built with link-time optimisation, which needs GCC's own ranlib beside '$(E2E_CC)'. Install it there, or override E2E_RANLIB)
endif
# The tag names everything built for one end-to-end compiler pair: the version, and a
# hash of where each compiler is, what it says its version is, the optimisation flags
# (RELEASE_FLAGS_ID: level and link-time on or off, not the job count) and the CPU Aeron is
# built for, so a library built with other flags is never linked by mistake.
E2E_TAG      := $(call version_of,$(E2E_CXX))-$(shell printf '%s' '$(E2E_ID)|$(E2E_CC_ID)|$(RELEASE_FLAGS_ID)|$(filter -march=%,$(AERON_FLAGS))' | sha1sum | cut -c1-8)
# The Aeron C library and media driver, and aeron_e2e, built by that compiler
# pair and only by it: another compiler gets other directories, so the builds
# for two compilers exist side by side and a switch rebuilds nothing.
AERON_BUILD  := build/aeron-build-$(E2E_TAG)
AERON_PREFIX := build/aeron-$(E2E_TAG)
E2E_DIR      := build/e2e-$(E2E_TAG)
E2E_BIN      := $(E2E_DIR)/aeron_e2e

# The directory holding the libstdc++ that belongs to the compiler. Binaries
# carry it as their run path, so they run on the library they were built with.
libdir_of = $(shell dirname "$$(realpath "$$('$(1)' -print-file-name=libstdc++.so.6)")")
CXX_LIBDIR   := $(call libdir_of,$(CXX_BENCH))
E2E_LIBDIR   := $(call libdir_of,$(E2E_CXX))
# Clang is pointed at the same GCC's headers and libraries.
GCC_INSTALL_DIR := $(patsubst %/,%,$(dir $(shell '$(CXX_BENCH)' -print-libgcc-file-name)))
CLANG_GCC_FLAGS := --gcc-install-dir=$(GCC_INSTALL_DIR) -Wl,-rpath,$(CXX_LIBDIR)

.PHONY: shell-env
shell-env:
	@echo "GXX='$(CXX_BENCH)'"
	@echo "GCC_CC='$(CC_BENCH)'"
	@echo "GCC_ID='$(CXX_ID)'"
	@echo "RELEASE_FLAGS_ID='$(RELEASE_FLAGS_ID)'"
	@echo "LTO_FLAGS='$(LTO_FLAGS)'"
	@echo "GCC_LIBDIR='$(CXX_LIBDIR)'"
	@echo "GCC_INSTALL_DIR='$(GCC_INSTALL_DIR)'"
	@echo "E2E_CXX='$(E2E_CXX)'"
	@echo "E2E_CC='$(E2E_CC)'"
	@echo "E2E_ID='$(E2E_ID)'"
	@echo "E2E_CC_ID='$(E2E_CC_ID)'"
	@echo "AERON_PREFIX='$(AERON_PREFIX)'"
	@echo "E2E_BIN='$(E2E_BIN)'"
	@echo "LLVM_VER='$(LLVM_VERSION)'"
	@echo "CLANGXX='$(CLANGXX)'"
	@echo "CLANG='$(CLANG)'"
	@echo "LLVM_COV='$(LLVM_COV)'"
	@echo "LLVM_PROFDATA='$(LLVM_PROFDATA)'"
	@echo "MULL_RUNNER='$(MULL_RUNNER)'"
	@echo "MULL_PLUGIN='$(MULL_PLUGIN)'"
	@echo "CLANG_TIDY='$(CLANG_TIDY)'"
