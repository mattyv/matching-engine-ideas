# The request boundary: how a matching thread receives requests, batching, look-ahead prefetching, and realistic queue depth

Research date: 2026-12-05. Scope was narrowed by the user mid-task: transport/IO stacks are not evaluated or recommended, and pinning/NUMA gets one sentence. Transports appear only where they set batch shape. Tool budget was about 17 calls.

Sources fetched directly:
- Carl Cook's CppCon 2017 slide PDF (text extracted)
- the LMAX Disruptor technical paper
- Erik Rigtorp's ring buffer article
- the OPRA capacity notice (2025-09-15)
- the CTA SIP 4Q2025 processor metrics PDF
- the DPDK l3fwd example source (main branch, fetched 2026-12-05)

Everything else came from search snippets and is marked as such.

## Q1. How the matcher receives requests: one call per request vs draining a batch/span from a queue or log, and the cost of a queue hop

### Takeaway
Practitioners prefer one thread owning the book (single writer). If other threads feed it, they hand it copies through a single-producer/single-consumer lock-free queue. Once requests sit in such a queue, the consumer can take everything visible with one synchronization and get a contiguous span. That is the "batch effect", and it costs nothing extra. Each queue hop costs at least one cross-core cache-line transfer: about 48–81 ns on one socket of current server CPUs, about 138 ns across sockets. A well-built hop measures about 50 ns mean, with a microsecond-scale far tail.

### Cited Findings
- Cook (Optiver, CppCon 2017): "Multithreading is best avoided for latency-sensitive code… Easy for the producer to accidentally saturate the consumer." If you must, "Consider passing copies of data rather than sharing data, e.g. a single writer, single reader lock free queue"; "Multiple threads writing to the same cacheline will get expensive." — [Cook slides PDF](https://www.smallake.kr/wp-content/uploads/2023/04/When-a-Microsecond-Is-an-Eternity-Carl-Cook-CppCon-2017.pdf) (third-party-hosted copy; talk listed at [isocpp.org](https://isocpp.org/blog/2018/09/cppcon-2017-when-a-microsecond-is-an-eternity-high-performance-trading-syst))
- Cook's other numbers:
  - "A very good minimum time (wire to wire) for a software-based trading system is around 2.5us."
  - The hotpath "is only exercised 0.01% of the time," so caches are "trampled." He recommends a frequent dummy path through the whole system to keep the I-cache, D-cache and branch predictor warm.
  - Source: [Cook slides](https://www.smallake.kr/wp-content/uploads/2023/04/When-a-Microsecond-Is-an-Eternity-Carl-Cook-CppCon-2017.pdf)
- LMAX Disruptor, the single-writer principle: "the ideal algorithm would be one with only a single thread owning all writes to a single resource with other threads reading the results." Cost of 500M increments:
  - single thread: 300 ms
  - single thread with CAS: 5,700 ms
  - two threads with CAS: 30,000 ms
  - two threads with lock: 224,000 ms
  - Source: [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Disruptor batch effect: when the consumer finds the cursor several steps ahead, it "can process up to that sequence without using the concurrency mechanisms." Latency stays "close to constant time… regardless of load" until memory saturates, unlike the "J" curve of conventional queues. — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Disruptor three-stage pipeline latency per hop chain: min 29 ns, mean 52 ns, 99% under 128 ns, 99.99% under 8,192 ns, max 175,567 ns. ArrayBlockingQueue: mean 32,757 ns, 99% under 2,097,152 ns. — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Fan-in costs throughput. On AMD EPYC 9374F, unicast 1P-1C runs at 160M ops/s with Disruptor 4 (ABQ 20.9M). A 3-producer/1-consumer sequencer runs at 29.7M (Disruptor 4) and 16.0M (Disruptor 3). — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Rigtorp SPSC ring buffer:
  - Each side caches the other's index, and the indices are `alignas(64)`. A reader that sees N items does N−1 reads without touching the shared write index.
  - Throughput rose from about 5.5M to 112M items/s (100M ints, Ryzen 9 3900X, threads on different CCXs).
  - Cache misses fell from about 3.5 to about 0.15 per item. No per-operation latency is given.
  - Source: [Rigtorp ringbuffer](https://rigtorp.se/ringbuffer/)
- Cost of one cache-line hop, core to core:
  - Sapphire Rapids: 59 ns average (81 worst) within a socket, 138 ns across sockets.
  - Zen 4 Genoa-X: 48 ns average.
  - Threadripper 7980X: 7–20 ns inside a CCX, 89–96 ns across CCDs.
  - Sources: [Chips and Cheese](https://chipsandcheese.com/p/core-to-core-latency-data-on-large-systems) (snippet); [AnandTech](https://www.anandtech.com/show/21124/amd-ryzen-threadripper-7980x-and-7970x-review/4) (snippet); tool: [nviennot/core-to-core-latency](https://github.com/nviennot/core-to-core-latency)
- Gross (Optiver) talks, for follow-up on order-book and concurrent-structure practice (not fetched):
  - Meeting C++ 2022 (not CppCon): "Trading at light speed" — [listing](https://www.meetingcpp.com/2022/Talks/items/Trading_at_light_speed__designing_low_latency_systems_in_Cpp.html)
  - CppCon 2024 keynote: "When Nanoseconds Matter" — [CppCon](https://cppcon.org/2024-keynote-david-gross/); [slides copy](https://wu-yikun.github.io/documents/cpp/When-Nanoseconds-Matter_Ultrafast-Trading-Systems-in-C++.pdf)

### Inferences
- The two receive shapes compare as follows:
  - Per-request callback (`on_request(const req&)`): look-ahead is invisible to the matcher.
  - Draining an SPSC/log span (`process(std::span<const req>)`, i.e. read the producer index once, then handle [head, tail)): the matcher sees exactly the queued requests at the cost of one acquire load, and can prefetch over them.
  - The span shape strictly dominates if the matcher still handles items in strict sequence and never waits to fill a batch.
- A queue hop adds about 50–100 ns at the median on one socket (one payload line plus an amortized index line). That is a few percent of Cook's 2.5 µs wire-to-wire floor. Its larger cost is in the tail.
- With several gateways, one SPSC per gateway, polled by the matcher, keeps the single-writer property and the batch effect. A shared MPSC queue gives up much of the producer-side throughput (above) and adds a CAS per enqueue. With per-gateway queues, arrival order across queues must be defined by a merge rule (timestamp or round robin), which matters for price-time priority.
- Pinning/NUMA, one sentence: keep producer and matcher cores on the same socket and, on AMD, the same CCD, because a hop costs about 10–50 ns there against about 90–140 ns across CCDs or sockets (figures above).

### Gaps
- I found no published per-hop latency histogram for a C++ SPSC queue on current Xeon/EPYC. The 50–100 ns estimate comes from core-to-core ping-pong data and the Java Disruptor.
- Martin Thompson's Mechanical Sympathy posts were not fetched.

## Q2. Batching effects at the boundary: what shape do batches arrive in?

### Takeaway
Batches form at two places. At the NIC/poll layer, a poll returns up to N packets at once (DPDK's l3fwd example defaults to a 32-packet burst, max 512). At the inter-thread queue, the consumer finds whatever accumulated while it was busy. Both only produce a batch larger than one when arrivals outpace service. In a quiet market the batch size is 1.

### Cited Findings
- DPDK `examples/l3fwd/l3fwd.h`:
  - `#define DEFAULT_PKT_BURST 32`
  - `#define MAX_PKT_BURST 512`
  - `#define BURST_TX_DRAIN_US 100 /* TX drain every ~100us */`
  - `#define PREFETCH_OFFSET 3`
  - Source: [l3fwd.h](https://github.com/DPDK/dpdk/blob/main/examples/l3fwd/l3fwd.h)
- DPDK `l3fwd_lpm_sse.h` handles a received burst in steps of `FWDSTEP` (4) with SIMD and does the remainder one at a time. The burst returned by a poll is the unit of work. — [l3fwd_lpm_sse.h](https://github.com/DPDK/dpdk/blob/main/examples/l3fwd/l3fwd_lpm_sse.h)
- Disruptor and Rigtorp both show that the consumer-side batch costs one synchronization for N items (Q1 above). — [Disruptor](https://lmax-exchange.github.io/disruptor/disruptor.html); [Rigtorp](https://rigtorp.se/ringbuffer/)

### Inferences
- A burst API's maximum (32) is a ceiling, not a typical size. A poll returns only what has already arrived, so the batch depends on the arrival process (Q4).
- Whether the matcher is fed by its own NIC poll or by a queue from gateway threads, the look-ahead it can see is the same: requests that have arrived and are not yet processed. The queue version also lets gateways decode TCP/FIX into fixed-size records first, which makes prefetch addresses (order ID, price) readable from contiguous memory.
- Never delay to grow a batch. That converts a throughput trick into added median latency.

### Gaps
- NIC interrupt coalescing and TX drain timers were not researched. They matter only if a kernel or interrupt path sits in front of the matcher.

## Q3. Software look-ahead prefetching across a batch: precedents

### Takeaway
There are strong precedents.
- DPDK's l3fwd prefetches the next group of 8 or 16 packets while it looks up the current group.
- Database work (group prefetching, AMAC, coroutine interleaving) overlaps cache misses across independent lookups. AMAC reports up to 2.3x over lockstep group prefetching on irregular lookups.

For a matcher, only the memory-fetch phase can be overlapped. State changes must stay in arrival order, so the right model is group or rolling prefetch with in-order processing, not AMAC's out-of-order completion.

### Cited Findings
- DPDK `l3fwd_em_hlm.h` (exact-match, "hash lookup multi"):
  - `EM_HASH_LOOKUP_COUNT` is 16 or 8 depending on build.
  - It first prefetches the headers of packets 0..G−1: `rte_prefetch0(rte_pktmbuf_mtod(pkts_burst[j], struct rte_ether_hdr *) + 1)`.
  - Then, for each group starting at j, it prefetches packets j+G..j+2G−1 before running a bulk hash lookup (`em_get_dst_port_ipv4xN`) on group j.
  - This is a one-group-ahead pipeline over the rx burst.
  - Source: [l3fwd_em_hlm.h](https://github.com/DPDK/dpdk/blob/main/examples/l3fwd/l3fwd_em_hlm.h)
- DPDK uses a fixed prefetch distance of `PREFETCH_OFFSET 3` (packets ahead) in l3fwd's per-packet paths. — [l3fwd.h](https://github.com/DPDK/dpdk/blob/main/examples/l3fwd/l3fwd.h)
- AMAC (Kocberber, Falsafi, Grot, PVLDB 9(4):252–263, 2015):
  - Prior techniques (group prefetching, software-pipelined prefetching) "arrange a set of independent lookups into a group or a pipeline and advance their pointer chains in lockstep," which breaks down under irregularity.
  - AMAC keeps per-lookup state separate and starts a new lookup as soon as any finishes. It matches the prior techniques on regular patterns and gives up to 2.3x on irregular ones, reaching "the maximum number of memory accesses the hardware allows."
  - Sources: [EPFL Infoscience](https://infoscience.epfl.ch/record/220654?ln=en); [dblp](https://dblp.dagstuhl.de/rec/journals/pvldb/KocberberFG15.html); [PDF](https://core.ac.uk/download/43718028.pdf)
- Psaropoulos, Legler, May, Ailamaki, "Interleaving with Coroutines: A Practical Approach for Robust Index Joins," PVLDB 11(2):230–242 (2017):
  - Stackless coroutines interleave binary-search and CSB+-tree lookups in SAP HANA, with performance similar to GP/AMAC and code close to the original.
  - The VLDB Journal 2019 extension models the interleaving speedup.
  - Sources: [EPFL](https://infoscience.epfl.ch/record/231318); [PDF](https://core.ac.uk/download/148033241.pdf)
- CoroBase (2020) extends coroutine interleaving to whole transactions in a main-memory DB. — [arXiv 2010.15981](https://arxiv.org/pdf/2010.15981)
- Cook shows the payoff of prefetch-friendly lookup: a hybrid hash map with "prefetched candidate hash values" finds in 7–9 ns, against 14–24 ns for `std::unordered_map`. — [Cook slides](https://www.smallake.kr/wp-content/uploads/2023/04/When-a-Microsecond-Is-an-Eternity-Carl-Cook-CppCon-2017.pdf)

### Inferences
- Mapping to a matcher: with a span of k queued requests, issue prefetches for request i+d while handling request i. Targets:
  - for cancel/amend: the ID-table entry, then the order's node
  - for add: the price-level entry or tail
- Two-stage chains, where the ID table yields the node address, need two passes. Prefetch the table entry at distance 2d and the node at distance d. That is DPDK's group pipeline or group prefetching.
- Prefetches are hints, so prefetching a line that request i is about to change is harmless. Correctness is unaffected as long as processing order is preserved.
- Choosing the distance: distance ≈ miss latency ÷ per-request work. With about 80–100 ns DRAM latency and about 20–50 ns per request at throughput, d ≈ 2–5. DPDK's fixed offset of 3 and group of 8–16 fall in that range.
- This repo's existing finding (`CLAUDE.md`: prefetching a cancel's target 8 messages ahead cuts 25–30% cold) is consistent with this. My inference: a distance beyond about 4–8 buys little unless per-request work is very short.
- Prefetch code must cost almost nothing when k = 1: one bounds check, no prefetch. Quiet periods dominate wall-clock time (Q4).

### Gaps
- Intel's Optimization Reference Manual guidance on prefetch distance, and Chen et al. (ICDE 2004 / TODS 2007, group and software-pipelined prefetching for hash joins), were not fetched. The distance rule above is a standard heuristic, not cited.
- I found no public matching engine that documents prefetching across its inbound queue.

## Q4. Real message rates and microbursts: how deep is the look-ahead under load vs quiet?

### Takeaway
Official SIP metrics show the busiest 1 ms of a quarter is about 6x the busiest second. US equities consolidated quotes peak at about 1.4M msg/s and about 8.6k msg in the peak millisecond (4Q2025). OPRA plans for 1.42M messages per 10 ms (Oct 2025). These are totals across every venue and symbol. A single matcher shard sees a fraction, so the queue a matcher finds is usually 0–1 deep. It reaches tens only in µs-scale clustered bursts, at open/close, or when the matcher is near saturation. Look-ahead is a burst-draining and tail-latency tool, not a median-latency one.

### Cited Findings
- CTA SIP CQS (Tape A&B quotes), consolidated:

  | Quarter | Peak msg/s | Peak 100 ms | Peak 10 ms | Peak 1 ms | Peak transactions/day | Median latency |
  |---|---|---|---|---|---|---|
  | 1Q25 | 1,385k | 287.6k | 56.3k | 7.3k | | |
  | 2Q25 (April 2025 tariff volatility) | 1,344k | | | 7.8k | 3.698 bn | |
  | 4Q25 | 1,409k | 262.9k | 58.0k | 8.6k | | 17.6 µs |

  - The highest peak 1 ms in 2023–2025 was 8.7k.
  - Capacity is 950k per 100 ms.
  - Source: [CTAPLAN Processor Metrics 4Q2025](https://www.ctaplan.com/publicdocs/ctaplan/CTAPLAN_Processor_Metrics_4Q2025.pdf)
- CTA SIP CTS (trades), 4Q25: peak 136.2k/s; 100 ms 76.2k; 10 ms 17.6k; 1 ms 4.9k. — [same PDF](https://www.ctaplan.com/publicdocs/ctaplan/CTAPLAN_Processor_Metrics_4Q2025.pdf)
- OPRA capacity projections (2025-09-15), one stream:
  - 10/2025: 12.322M msg/100 ms; 1.417M msg/10 ms; 253 bn msg/day.
  - 7/2026: 13.575M/100 ms; 1.562M/10 ms.
  - 7/2027: 14.964M/100 ms; 1.721M/10 ms.
  - Per output line: 625k/100 ms.
  - "The use of a 10-millisecond interval reflects system utilization during bursts of traffic."
  - Source: [OPRA notice](https://cdn.opraplan.com/documents/notices/OPRA_Capacity_Projections_Update_0925.pdf)
  - Conflict: a search snippet elsewhere paraphrased this as "12.3 billion messages per day." The PDF's 12.322 is millions per 100 ms, and its per-day figure is 253 billion. Trust the PDF.
- MarketDataPeaks (Exegy) measures 1 ms rates, which "often can be 10 times greater than the rate seen in a one-second interval." Exegy reported OPRA peaks above 50M msg/s in NY4 in April 2025, but the methodology is unverified. — [a-teaminsight](https://a-teaminsight.com/scaling-new-market-data-peaks/) (snippet); [Exegy 2025 capacity report](https://www.exegy.com/market-data-capacity-report-2025/) (figures behind download)
- NYSE reportedly processed about 1.166 trillion messages on 2026-11-23, about 4% above the April 2025 peak. — [Markets Media](https://www.marketsmedia.com/?p=160826) (snippet only, unverified)
- SEC MIDAS (dated data):
  - Aggregate cancel-to-trade averaged 22.6 (19.4 excluding Amex/NYSE) for the 18 months to Dec 2013.
  - Stock trade-to-order volume ran 2.5–4.2% (3.5% in Q4 2012); ETPs were under one-tenth of that.
  - Sources: [SEC trade-to-order ratios](https://www.sec.gov/about/trade-order-volume-ratios); [SEC highlight 2014-03](https://www.sec.gov/marketstructure/research/highlight-2014-03.html); [MAR methodology](https://www.sec.gov/marketstructure/mar_methodology.html)

### Inferences (look-ahead depth estimate)
- Burst ladder (CQS 4Q25), per millisecond:
  - peak second: 1.41k/ms
  - peak 100 ms: 2.6k/ms
  - peak 10 ms: 5.8k/ms
  - peak 1 ms: 8.6k/ms
  - So intensity roughly doubles at each step down in window size. The distribution below 1 ms is not published but is presumably burstier still: correlated reactions to one print or quote.
- Rough queue model. A matcher shard takes 1/16 of consolidated flow at the peak-1 ms rate, about 0.54 req/µs. With a service time of 0.5 µs, utilization ρ ≈ 0.27. An M/D/1 queue gives mean waiting count Lq = ρ²/(2(1−ρ)) ≈ 0.05. With service at 0.1 µs (this repo's 16–25 ns per message plus overhead), ρ is lower still.
  - Conclusion: even in the busiest millisecond of a quarter, a reasonably fast matcher mostly finds 0–1 requests waiting, unless arrivals come in trains. Poisson is the optimistic case; real flow is clustered.
- Expected look-ahead:
  - Quiet: 0. Every request arrives alone, and there is nothing to prefetch. Cook's dummy-path warming is the relevant tool there.
  - Normal busy: mostly 0–2.
  - Microbursts (one event, many participants cancel or reprice within a few µs; a gateway delivering a whole rx burst): transient spans of roughly 5–50.
  - Open/close, news, overload: tens to hundreds.
  - These are inferences, not measurements. They match this repo's run 13 observation that "in a quiet market… no prefetch is possible."
- With a cancel-to-trade ratio of about 20:1, roughly 95% of inbound messages are add/cancel/modify. Cancels and modifies need an ID lookup whose address is computable from the message alone, which is the ideal prefetch target. This is why look-ahead pays during cancel storms, which are exactly the bursts that build queues.
- Design implication: drain the span, prefetch min(k−1, d) ahead with d ≈ 3–8, and make k = 1 cost nothing. Judge the result by p99/p99.9 under bursty load tests, not by median latency.

### Gaps
- No exchange publishes per-matching-engine inbound rates or queue-depth distributions. The depth figures above are modelled.
- No primary source was found for inter-arrival statistics below 1 ms. MarketDataPeaks historical tables were not fetched.
- Current (2025–2026) SEC cancel-to-trade figures were not retrieved; only 2012–2013 values are cited.
