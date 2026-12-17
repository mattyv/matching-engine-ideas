// Copyright (c) 2026 Matt Varendorff. All rights reserved.
//
// lob/common/contract.hpp -- written contracts for the engines' public
// operations: LOB_PRE, LOB_POST and LOB_INVARIANT.
//
// Why not the language's contracts. Native C++26 contracts are not an option
// here: Clang 22 does not support them, and the standard feature is not
// settled.
//
// What each one says. A precondition (LOB_PRE) is what the caller must
// guarantee before calling: breaking it is the caller's bug. A postcondition
// (LOB_POST) is what the operation guarantees on return. An invariant
// (LOB_INVARIANT) is a fact about the engine's own state that must hold
// whenever the engine is between operations, so a failure is the engine's
// bug. The engines refuse at run time only four things, with a result and no
// abort: a price outside the book, no node or order slot free, no ticket free,
// and a handle that names no live order (see result in ticket_table.hpp).
// Everything else the caller must get right is a precondition, checked in debug
// builds only (the gateway enforces it, see docs/gateway.md).
//
// What a failure does. It prints the kind, the condition, the file and the
// line to stderr, and aborts. Example:
//
//   lob contract failed: postcondition: filled + rested == qty
//       (include/lob/rt/engine.hpp:512)
//
// Release builds. Under -DNDEBUG the condition of LOB_PRE, LOB_POST and
// LOB_INVARIANT sits inside sizeof, so it is never evaluated and generates
// nothing, yet the names in it still count as used: no unused-variable
// warnings. LOB_CAPTURE (a value taken before the operation, for a
// postcondition to compare with) becomes a variable of the right type that is
// never computed. A contract may not call a function that exists only in
// debug builds; LOB_CONTRACT_CALL removes such a call altogether.
//
// One build setting per program. Every file of a program that includes these
// headers must be built with the same NDEBUG, LOB_LADDER_SEARCH_SCAN and
// LOB_RT_FORCE_AVX2 settings and the same -march, because they change what the
// header classes contain (debug-only members of the ticket table, the
// occupancy map's layout, which node operations the inline functions name).
// Mixing them breaks the one-definition rule, and nothing diagnoses it.
// Example: a library built without NDEBUG and a caller built with it disagree
// on the size of the ticket table.
//
// Cost. The checks are for tests and debug builds. They may read a level or a
// few counters per request but must never walk a whole book.
#pragma once

#include <cstdio>
#include <cstdlib>

namespace lob::detail {

// True in a build that checks contracts (no -DNDEBUG).
#ifdef NDEBUG
inline constexpr bool contracts_enabled = false;
#else
inline constexpr bool contracts_enabled = true;
#endif

[[noreturn, gnu::cold, gnu::noinline]] inline void contract_failed(
    const char* kind, const char* condition, const char* file, int line) {
  std::fprintf(stderr, "lob contract failed: %s: %s\n    (%s:%d)\n", kind,
               condition, file, line);
  std::abort();
}

}  // namespace lob::detail

#ifdef NDEBUG
#define LOB_CONTRACT_CHECK_(kind, condition) \
  static_cast<void>(sizeof(static_cast<bool>(condition)))
#define LOB_CAPTURE(name, expression) \
  [[maybe_unused]] const decltype(expression) name {}
#else
#define LOB_CONTRACT_CHECK_(kind, condition)                              \
  (static_cast<bool>(condition)                                           \
       ? static_cast<void>(0)                                             \
       : ::lob::detail::contract_failed(kind, #condition, __FILE__, __LINE__))
// A value taken before the operation, for a postcondition to compare with.
// `name` becomes a const variable holding `expression`.
#define LOB_CAPTURE(name, expression) const auto name = (expression)
#endif

// A call that exists only to check contracts (a function that has LOB_POST
// lines inside it): nothing in a release build.
#ifdef NDEBUG
#define LOB_CONTRACT_CALL(statement) static_cast<void>(0)
#else
#define LOB_CONTRACT_CALL(statement) statement
#endif

#define LOB_PRE(condition) LOB_CONTRACT_CHECK_("precondition", condition)
#define LOB_POST(condition) LOB_CONTRACT_CHECK_("postcondition", condition)
#define LOB_INVARIANT(condition) LOB_CONTRACT_CHECK_("invariant", condition)
