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
