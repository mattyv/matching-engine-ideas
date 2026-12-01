# References

Links are given only where one was actually fetched during the work. The rest are named from
memory and should be looked up before being cited.

## Read during the work

- **Flash One preprint**, arXiv 2606.01183: https://arxiv.org/abs/2606.01183
  Fixed-capacity contiguous nodes with depth-dependent capacity over a balanced tree of price
  levels. Reports about 31 ns per order on one symbol, rising to 89 ns at 1,000 symbols and
  101 ns at 10,000, with 72% of the overhead blamed on the memory hierarchy. Caveats: the numbers
  are back-to-back throughput on small books (6.6K to 33.5K orders) against weak baselines, they
  are self-reported by a company that licenses the patent, and the paper does not disclose its
  ID-to-slot mapping or struct sizes. The design is patented.
- **Flash One benchmark harness**: https://github.com/flash1-dev/matching-engine-benchmark
  C interface (`matching_engine_api.h`), engines as `.so` plugins,
  `./harness --engine your_engine.so --scenario normal --mode perf`.

## Background, from memory (verify before citing)

- **Liquibook**: open-source C++ matching engine. Its cancel scans a multimap linearly.
- **LMAX**: single-threaded business logic fed by the Disruptor ring buffer.
- **Jane Street JX**: a single matching-engine process with a passive replica.
- **Eurex T7**: partitioned by product group; matching, persistence and market data per partition.
- **Nasdaq ITCH**: the order-by-order feed format, useful as a replay workload.
- **Elias-Fano** and **Golomb-Rice** coding: the unary bitmap is the high-bits half of
  Elias-Fano; the unit-plus-leftover bitmap is Rice coding with the remainders split out.
- **Stream VByte** (Lemire and Kurz): separates control bits from data bytes so decoding does not
  have to walk the stream. The same reason the leftovers are kept in their own row.
- **Magic ring buffer**: mapping the same pages twice in adjacent virtual ranges
  (`memfd_create` plus two `MAP_FIXED | MAP_SHARED` mappings).

## x86 instructions the designs lean on

| Instruction | Used for | Needs |
|---|---|---|
| `POPCNT` | order count | - |
| `TZCNT`, `LZCNT` | first set bit, used length | BMI1 / LZCNT |
| `PDEP` | position of the Nth set bit | BMI2 (slow on AMD before Zen 3) |
| `VPCMPEQB` | find a tag in the tag row | AVX2 / AVX-512BW |
| `VPCOMPRESSB`, `VPCOMPRESSW` | close the gap after a cancel | AVX-512 VBMI2 |
| `VPCMPUW` | which running totals are filled | AVX-512BW |
| `VPSUBUSW` | rebase the row after a match | AVX2 |
| `VPERMB`, `VPMULTISHIFTQB` | unpack 6-bit tags (`node64p`) | AVX-512 VBMI |

AVX-512 status as checked on 1 Dec 2026: present on Intel server chips since Sapphire Rapids and
on AMD since Zen 4; Intel dropped it from client chips at Alder Lake and is reported to be
bringing it back as AVX10.2 with Nova Lake.

## Related artifacts

- Whiteboard of the original bitmap design: https://claude.ai/artifact/3oH39r5HztX2fWFHrk1eLc

## What a production engine needs (web research, 1 Dec 2026)

Read through a summarising tool; items marked (snippet) were seen only in a search excerpt. Check
wording before quoting.

- **Variability over speed.** CME: "it's not about low latency but low variability".
  https://www.marketsmedia.com/taking-variability-out-of-velocity
- **Published engine latencies.** Eurex T7 2017, average / median / p99 in µs: FESX 104 / 27 /
  900, DAX equities 24 / 20 / 92. The p99 is 15 to 35 times the median, blamed on queueing in
  bursts. https://www.slideshare.net/slideshow/deutsche-brses-t7-insights-into-trading-system-dynamics/80499344
- **Jane Street, "Building an Exchange"** (Nigito). Adds about half of messages, cancels 30 to
  40%, executions 1 to 2%. An order reference is "typically just an array index", and
  dereferencing it is a cache miss costing about 30% of the time in fast engines. State is rebuilt
  by replaying the input, so the layout must be deterministic. About 10,000 US equity symbols.
  https://www.janestreet.com/tech-talks/building-an-exchange/
- **One core.** Nasdaq: "every single transaction on the entire exchange goes through a single
  machine on a single core". https://signalsandthreads.com/multicast-and-the-markets
- **SEC MIDAS (2013 equities).** 95.6% of non-add events are cancels; about 62% of cancels are
  away from the best price; 38.7% of cancelled orders lived 0.5 s or less.
  https://sec.gov/about/equity-market-speed-relative-order-placement-2014-02-market-structure and
  https://www.sec.gov/marketstructure/data-highlight/speed-equity-markets
- **Order sizes.** Power-law tail with exponent near 1, clustered at 10, 100 and 1,000 (via the
  Gould et al. review, snippet). https://arxiv.org/pdf/1012.0349 . Average clip about 10 lots on
  E-mini futures (snippet). 54.8% of US equity trades were odd lots in 2021.
  https://www.cboe.com/insights/posts/an-in-depth-view-into-odd-lots
- **Modify rules.** Eurex and CME: reducing quantity keeps priority; a price change or a quantity
  increase loses it; the order ID does not change. https://www.eurex.com/ex-en/trade/order-book-trading/order-handling
- **Icebergs (CME).** A refreshed slice joins the back of the queue with the same order ID
  (snippet). https://www.cmegroup.com/articles/faqs/market-by-order-mbo.html
- **Optiver, CppCon 2024** (Gross, via third-party notes): "most of the time, you don't want node
  containers"; sorted vector for a market-data book.
  https://sususu5.github.io/p/when-nanoseconds-matter-ultrafast-trading-systems-in-c
- **exchange-core** (open source): at 1M msg/s p50 0.5 µs, p99 4 µs, p99.9 22 µs.
  https://github.com/exchange-core/exchange-core
- Nothing published by a production engine on prefetching or batching was found. Not sourced:
  self-trade prevention, mass cancel, stop orders, auctions, any crypto venue.
