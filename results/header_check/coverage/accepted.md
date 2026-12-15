# Accepted never-executed lines

Lines that scripts/test_header.sh step 3 (scripts/coverage_gate.py) lets stay unexecuted, after the
fuzz tests and the directed tests have run in both the normal build and the forced-AVX2 build. An
entry matches by source text, never by line number; a trailing `...` matches any line that starts
with it. An entry excuses one line; if the same text is unexecuted in several places, write the
number after the closing backtick (``- `break;` x3 -- reason``), and a further line with that text
fails the gate. An entry that excuses no line also fails it. Add a line here only with a reason; first try a directed test in
tests/rt16_fuzz_*.cpp (the whole set of files). Format: ``- `source text` -- reason``, under a `## header` heading.

## rt16/engine.hpp

- `default:` -- process()'s switch over request_type: a value outside the enum is a caller error,
  not a request; nothing reaches it from the public interface. Not a request path in practice.
- `LOB_PRE(false && "unknown request type");` -- same: the precondition (debug builds only) in that default.
- `break;` -- same default case.
- `case refusal::none: break;` -- count_refusal() is only called with a reason merge_node() has set
  (no_neighbour, wide, too_full or overflow); `none` is the unused fourth value of the enum, kept so
  the switch names every value.
- `return false;` x3 -- the failing answers of the contract helpers `contract_book_ok()` (two) and
  `contract_emptied_free()` (one), which feed `LOB_INVARIANT` / `LOB_POST`. They run only when a
  contract is violated, which a passing test never reaches: a test would need a broken engine. (The
  review's planted "locked book" bug reached `contract_book_ok` and the contract caught it, but not
  necessarily both of its lines; no plant was found that reaches the others. Removing the bad-price check does not: it stops earlier, at
  the `price < levels_per_book` invariant.)

## common/request.hpp

- `throw std::bad_alloc();` -- the huge-page memory resource's failure to get memory; a test cannot
  make mmap fail without faking the operating system.

## common/price_ladder.hpp

Everything in `make_shape()` is evaluated by the compiler (it is `constexpr` and its result is a
`static constexpr` member), so it never runs at run time and the coverage tool sees it as
unexecuted. `bench/price_ladder_check.cpp` exercises the result at widths 1, 63, 64, 65, 128,
4096, 4097, 20000 and 300000 (four layers), so a wrong shape would fail there.

- `static constexpr shape_type make_shape() {` -- compile-time only.
- `shape_type shape{};` -- compile-time only.
- `u32 words = words_per_book;` -- compile-time only.
- `u32 total = 0;` -- compile-time only.
- `for (;;) {` -- compile-time only.
- `shape.words_in_layer[shape.layers] = words;` -- compile-time only.
- `shape.first_word[shape.layers] = total;` -- compile-time only.
- `total += words;` -- compile-time only.
- `++shape.layers;` -- compile-time only.
- `if (words == 1) {` -- compile-time only.
- `break;` -- the loop exit of `make_shape()`, compile-time only.
- `words = (words + bits_per_word - 1) / bits_per_word;` -- compile-time only.
- `shape.words_per_book_total = total;` -- compile-time only.
- `return shape;` -- compile-time only.

## common/contract.hpp

`contract_failed()` runs only when a contract fails, and it ends in `std::abort()`, so a run that
reaches it ends there and writes no coverage. The death tests (`RT16EngineContractDeathTest`) do
reach it, in a child process that aborts, which the profile cannot record.

- `const char* kind, const char* condition, const char* file, int line) {` -- the parameters of `contract_failed()`; see above.
- `std::fprintf(stderr, "lob contract failed: %s: %s\n (%s:%d)\n", kind,` -- the message printed on a contract failure; see above.
- `condition, file, line);` -- the rest of that message call.
- `std::abort();` -- the abort that follows it.
