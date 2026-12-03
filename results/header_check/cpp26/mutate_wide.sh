#!/bin/sh
# One-off: plant a known bug in a scratch copy of the header and see whether the random test catches it.
H=include/lob/rt16_book.hpp
try() {  # $1 label, $2 sed expression
  rm -rf /tmp/mut && mkdir -p /tmp/mut/lob && sed "$2" $H > /tmp/mut/lob/rt16_book.hpp
  if cmp -s $H /tmp/mut/lob/rt16_book.hpp; then echo "$1: SED DID NOT APPLY"; return; fi
  g++ -O1 -g -march=native -std=c++26 -fcontracts -I/tmp/mut -fsanitize=address,undefined -fno-sanitize-recover=all tests/rt16_book_fuzz.cpp -o /tmp/mut/f 2>/tmp/mut/build.log || { echo "$1: BUILD FAILED"; head -3 /tmp/mut/build.log; return; }
  s=$(date +%s.%N); /tmp/mut/f 5000 1 > /tmp/mut/out.txt 2> /tmp/mut/err.txt; rc=$?; e=$(date +%s.%N)
  echo "$1: exit $rc after $(awk "BEGIN{printf \"%.1f\", $e-$s}")s | $(grep -m1 -E "contract violation|ERROR|runtime error|mismatch|differ|op " /tmp/mut/err.txt | cut -c1-150)"
}
try "A merge into a wide previous node allowed" "637s/ \&\& !nodes_\[p\].wide//"
try "B deferred merge runs on a node recycled as wide" "384s/ \&\& !due_node.wide//"
try "C partial fill of a wide order does not reduce it" "486s/wq - taken/wq/"
try "D normal order appended to a wide tail (no tail cache)" "322s/node.wide ? static_cast<std::uint32_t>(slots_per_node) : node.count/node.count/"
try "E tail cache not marked full for a new wide node" "364s/node.wide ? 0u : //"
try "F control: unmodified header" "1s/^/\/\/ /"
