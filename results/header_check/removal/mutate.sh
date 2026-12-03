#!/bin/sh
# One-off: plant a known bug in a scratch copy of the header and see whether the random test catches it.
H=include/lob/rt16_books.hpp
try() {  # $1 label, $2 sed expression
  rm -rf /tmp/mut && mkdir -p /tmp/mut/lob && sed "$2" $H > /tmp/mut/lob/rt16_books.hpp
  if cmp -s $H /tmp/mut/lob/rt16_books.hpp; then echo "$1: SED DID NOT APPLY"; return; fi
  g++ -O1 -g -march=native -std=c++26 -fcontracts -I/tmp/mut -fsanitize=address,undefined -fno-sanitize-recover=all tests/rt16_books_fuzz.cpp -o /tmp/mut/f 2>/tmp/mut/build.log || { echo "$1: BUILD FAILED"; head -3 /tmp/mut/build.log; return; }
  /tmp/mut/f 5000 1 > /tmp/mut/out.txt 2> /tmp/mut/err.txt; rc=$?
  echo "$1: exit $rc | $(grep -m1 -E "contract violation|ERROR|runtime error|mismatch" /tmp/mut/err.txt | cut -c1-110)"
}
try "1 no tail-cache refresh after prepend merge" "654d"
try "2 wrong tag written to the ID table in prepend merge" "647s/pack_location(x, t)/pack_location(x, 0)/"
try "3 merge into a wide previous node allowed" "614s/ \&\& !nodes_\[p\].wide//"
try "4 partial fill of a wide order does not reduce it" "476s/wq - taken/wq/"
try "5 tail cache reload ignores a wide previous node" "593s/prev_node.wide ? 0u : //"
try "6 control: unmodified header" "1s/^/\/\/ /"
