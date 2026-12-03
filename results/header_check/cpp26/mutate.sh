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
try "1 no tail-cache refresh after prepend merge" "606d"
try "2 cancel skips the slot after the cancelled one" "380s/(r + 1)/(r + 2)/"
try "3 no tail-cache reload when the tail node is freed" "548s/node.next == nil \&\& node.prev != nil/false/"
try "4 wrong tag written to the ID table in prepend merge" "599s/(x << 4) | t/(x << 4)/"
try "5 control: unmodified header (comment-only edit)" "1s/^/\/\/ /"
