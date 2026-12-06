# Matching engine threading and input queues: open-source, crypto-exchange and academic engines

Research date: 2026-12-05. Code was read from shallow clones of `exchange-core/exchange-core` (master at merge commit 41d1249, "Merge pull request #189 ... feat/revelator-pipeline", committed 2026-12-03) and `enewhuis/liquibook` (master, last commit 2026-12-04). Paths below are relative to each repo root. Where a link points to `blob/master`, master can move after this date.

## Q1. exchange-core: Disruptor pipeline, grouping, risk R1/R2, matching-engine sharding, batching, performance

### Takeaway
exchange-core is an LMAX-style pipeline built on one shared ring of mutable `OrderCommand` slots. A GroupingProcessor (G) stamps each command with an `eventsGroup` id, closing a group after N messages (256 by default) or after a time limit. Risk pre-processing (R1, sharded by user id) and matching-engine routers (ME, sharded by symbol) each read the whole ring and skip what they do not own. Risk release (R2) runs a group behind ME. So there is batching, but it controls when downstream stages synchronise and release work. There is no look-ahead or prefetch inside the matcher: ME handles one command at a time as it walks the ring. Master now also has a "Revelator" pipeline built on fixed 16-long frames, and its source comments tune release every N commands (7.0 MT/s on a Xeon Gold 6244).

### Cited Findings
- The README describes the design as "Pipelined multi-core processing (based on LMAX Disruptor): each CPU core is responsible for certain processing stage, user accounts shard, or symbol order books shard", with "Low GC pressure, objects pooling, single ring-buffer". — [exchange-core README](https://github.com/exchange-core/exchange-core/blob/master/README.md)
- Stage wiring in `src/main/java/exchange/core2/core/pipeline/DisruptorExchangePipeline.java`, per its comments:
  1. "grouping processor (G)", installed with `disruptor.handleEventsWith(... new GroupingProcessor(...))`.
  2. "[journaling (J)] in parallel with risk hold (R1) + matching engine (ME)". One `TwoStepMasterProcessor` "R1_i" runs per risk shard, and `afterRisk.handleEventsWith(matchingEngineHandlers)` runs ME after all R1 shards.
  3. "risk release (R2) after matching engine (ME)", with one `TwoStepSlaveProcessor` "R2_i" per risk shard.
  4. "results handler (E) after matching engine (ME) + [journaling (J)]".
  The Disruptor supports `ProducerType.MULTI` (the legacy default) or `ProducerType.SINGLE` (pipeline type `DISRUPTOR_SINGLE`). — [DisruptorExchangePipeline.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/pipeline/DisruptorExchangePipeline.java)
- `ExchangeCore.java` builds `matchingEnginesNum` `MatchingEngineRouter`s and `riskEnginesNum` `RiskEngine`s in parallel, on loader threads that sit on the same CPU socket as the pipeline. It then selects one of three pipeline types: `DISRUPTOR`, `DISRUPTOR_SINGLE` or `REVELATOR`. — [ExchangeCore.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/ExchangeCore.java)
- GroupingProcessor (`src/main/java/exchange/core2/core/processors/GroupingProcessor.java`):
  - It drains every available ring sequence in a tight loop (`waitSpinningHelper.tryWaitFor(nextSequence)`, then `while (nextSequence <= availableSequence)`).
  - It sets `cmd.eventsGroup = groupCounter` on each command.
  - It increments `groupCounter` in these cases: after `msgsInGroupLimit` messages; when the ring is idle and `maxGroupDurationNs` has passed with a non-empty group; on RESET, PERSIST_STATE_MATCHING, GROUPING_CONTROL or a negative BALANCE_ADJUSTMENT; on the last message of a binary command or query; and on the command after a binary command.
  - It also clears and recycles attached trade-event chains into a `SharedPool`, and sets an L2-data request flag every 10 ms (`L2_PUBLISH_INTERVAL_NS = 10_000_000`).
  - The constructor throws unless `msgsInGroupLimit <= ringBufferSize/4`. — [GroupingProcessor.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/processors/GroupingProcessor.java)
- `TwoStepMasterProcessor.processEvents()` (R1) processes commands one at a time with `eventHandler.onEvent(seq, cmd)`. When `cmd.eventsGroup != currentSequenceGroup` it calls `publishProgressAndTriggerSlaveProcessor(nextSequence)`, which lets R2 process the completed group. The handler can also return `forcedPublish` to publish its sequence early. — [TwoStepMasterProcessor.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/processors/TwoStepMasterProcessor.java)
- The `PerformanceConfiguration` javadoc defines `msgsInGroupLimit` as the "max number of messages not processed by R2 stage. Must be less than quarter of ringBufferSize". The presets are:

  | Preset | ringBufferSize | ME shards | risk shards | msgsInGroupLimit | maxGroupDurationNs |
  |---|---|---|---|---|---|
  | base | 16K | 1 | 1 | 256 | 10,000 |
  | latency | 2K | 1 | 1 | 256 | 10,000 |
  | throughput | 64K | 4 | 2 | 4,096 | 4,000,000 |

  — [PerformanceConfiguration.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/common/config/PerformanceConfiguration.java)
- Sharding works as follows:
  - **Matching engine:** `MatchingEngineRouter.symbolForThisHandler(symbol)` returns `(shardMask == 0) || ((symbol & shardMask) == shardId)`. Every ME shard sees every ring slot and filters by symbol. Shard 0 handles shared or binary commands. — [MatchingEngineRouter.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/processors/MatchingEngineRouter.java)
  - **Risk engine:** shards by a hash of the 128-bit UUID user id, `(((uidHi ^ uidLo) * 0x9E3779B97F4A7C15L) >>> 32) & shardMask`.
  - **R1 pre-processing** (from the javadoc on `RiskEngine.preProcessCommand`): MOVE and CANCEL commands are "ignored, for specific uid marked as valid for matching engine". PLACE ORDER is checked by the risk engine for that uid. BINARY_DATA is processed by all risk shards.
  — [RiskEngine.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/processors/RiskEngine.java)
- `grep -ri prefetch src/main` finds only a comment in `pipeline/LhsPad.java` about the adjacent-line hardware prefetcher, which explains why fields are padded. There is no software prefetch or look-ahead in matching. — [LhsPad.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/pipeline/LhsPad.java)
- The Revelator pipeline (`pipeline/RevelatorExchangePipeline.java`, added by PR #189 around Dec 2026):
  - The javadoc says it "Uses fixed 16-long command frames (`CURSOR` + `PACKED`), inline `CommandGrouper` on a single-producer admission lock, `TwoStepFlowProcessor` per risk shard, ... matching engine shards, and results, and dense single-writer columns indexed by `frameOrdinal` for all stage outputs."
  - Source comments: "How many commands a stage handles before it lets the next one have them; with no input it does so at once. Measured on a Xeon Gold 6244 with 1 risk and 1 matching engine, saturated."
  - `RISK_RELEASE_EVERY = 16` ("4 and 1 are slower than 16, 256 is slower too").
  - Matching releases "a quarter of a group, at most" 256: "With groups of 256 it is 64: 7.0 MT/s, 6.5 with 256 and 6.1 with 16, probably because results and R2 follow ME too closely then and take the lines of the columns from it."
  — [RevelatorExchangePipeline.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/pipeline/RevelatorExchangePipeline.java)
- README performance figures (old benchmark: dual Xeon X5690, Java 8u192, single symbol):
  - "5M operations per second on 10-years old hardware (Intel® Xeon® X5690) with moderate latency degradation".
  - Latency at 1M ops/s: p50 0.5µs, p99 4µs, p99.99 31µs, worst 45µs. At 5M ops/s: p50 1.5µs, p99 42µs, worst 190µs. At 7M ops/s: p50 60µs, worst 1.9ms.
  - Workload: 9% GTC, 3% IOC, 6% cancel, 82% move. About 1,000 active orders across about 750 price slots.
  - "Latency results are only for risk processing and orders matching."
  - Per-operation means: "limit-order-move ... ~0.5µs. Cancel operation takes ~0.7µs, placing new order ~1.0µs"; "150ns per matching for large market orders".
  - Design targets: "3M users ... 10M accounts", "100K order books ... 4M pending orders".
  — [exchange-core README](https://github.com/exchange-core/exchange-core/blob/master/README.md)
- The latest published release is 0.5.3 (Java 8). Master targets Java 25 or newer (`0.5.4-SNAPSHOT`). — [exchange-core README](https://github.com/exchange-core/exchange-core/blob/master/README.md)
- The third-party paper arXiv 2606.01183 characterises exchange-core as using a "hash-map cancel" (§6.4.3). — [Yoon, arXiv 2606.01183](https://arxiv.org/html/2606.01183v1)

### Inferences
- In exchange-core a "group" is not a unit of processing. It is a unit of inter-stage synchronisation: R2 accounting is deferred until a group closes, which bounds how far R1/ME can run ahead of R2. Within a group, each stage still handles commands one by one. The closest analogue to `process(span<request>)` is the Disruptor's natural batching: each consumer drains `[nextSequence, availableSequence]` in one loop.
- The Revelator comments are direct empirical evidence for a moderate batch size. Releasing every 64 commands was faster than 16 or 256, and the author attributes the 256 case to cache-line contention with downstream readers. This supports a bounded, tunable batch size (tens to low hundreds) for a `process(span)` API.
- Broadcast-and-filter sharding means every ME thread touches every ring slot. That costs some bandwidth but needs no router thread. A single-book research engine avoids this cost altogether.
- No look-ahead prefetch exists to compare against, so a batch-prefetch design would be novel relative to exchange-core.

### Gaps
- The README benchmark numbers date from the Java 8 / X5690 era. The only Revelator number is a source comment (7.0 MT/s), not a published benchmark with latency percentiles.
- I did not read `MatchingEngineRouter` or the "Direct" order book in detail (ART tree, order-id hash map). I inferred the hash-map cancel lookup from a third-party paper, not from reading the code.

## Q2. Liquibook (Object Computing): threading model and queues

### Takeaway
Liquibook is a header-only library driven by the caller. It has no threads and no input queue: the application calls `add` / `cancel` / `replace` on an `OrderBook` and receives synchronous listener callbacks. The old deferred-callback, cross-thread mechanism is deprecated and does nothing now. Its cancel path takes an `OrderPtr`, not an id, and scans a `std::multimap` price level linearly.

### Cited Findings
- `src/book/order_book.h` exposes `virtual bool add(const OrderPtr& order, OrderConditions conditions = 0);` and `virtual void cancel(const OrderPtr& order);`. — [order_book.h](https://github.com/enewhuis/liquibook/blob/master/src/book/order_book.h)
- `move_callbacks` ("move callbacks to another thread's container") and `perform_callbacks` are both marked "@deprecated This doesn't do anything now". The implementation says: "We get to decide when callbacks happen. And it *certainly* doesn't happen on another thread!" — [order_book.h](https://github.com/enewhuis/liquibook/blob/master/src/book/order_book.h)
- `depth.h` says depth levels are "Designed so that the depth levels themselves are easily copyable with a single memcpy when used with a separate callback thread". That is the only remaining nod to cross-thread use. — [depth.h](https://github.com/enewhuis/liquibook/blob/master/src/book/depth.h)
- Book containers are `typedef std::multimap<ComparablePrice, Tracker> TrackerMap;`. `find_on_market` locates an order with `sideMap.find(key)` and then iterates, comparing `result->second.ptr() == order`. — [order_book.h](https://github.com/enewhuis/liquibook/blob/master/src/book/order_book.h)
- An independent benchmark paper notes that "Liquibook performs a linear scan through std::multimap (find_on_market()) on every cancel" (§6.4.2). — [Yoon, arXiv 2606.01183](https://arxiv.org/html/2606.01183v1)
- `PERFORMANCE.md` reports insert throughput, newest first: 2,062,158 inserts/s with 5-level depth, 2,139,950 with BBO only, and 2,494,532 for the order book only, "on a modern laptop (2.4 GHZ i7)". It gives no date. — [PERFORMANCE.md](https://github.com/enewhuis/liquibook/blob/master/PERFORMANCE.md)
- The README describes Liquibook as providing "the low-level components that make up an order matching engine" and notifying the application through callbacks (accept, fill, cancel, depth and BBO changes). — [Liquibook README](https://github.com/enewhuis/liquibook/blob/master/README.md)

### Inferences
- Liquibook is the "pure core" end of the spectrum: sequencing, threading and queues are left entirely to the embedding application. A `process(span<request>)` API would sit one level above where Liquibook stops.
- Because cancel takes an `OrderPtr`, the caller must already have resolved the id to an order object. Liquibook has no internal id-to-order structure to prefetch.

### Gaps
- `PERFORMANCE.md` has no dates or cancel-latency numbers.

## Q3. Other engines: crypto exchanges, on-chain books, and how input is sequenced and consumed

### Takeaway
Two families emerge:
- **Centralised engines** (Coinbase, LMAX lineage): a single deterministic, single-threaded matching state machine behind a sequencer or consensus log (Raft / Aeron Cluster). Input is consumed in log order, and consensus is batched and pipelined.
- **On-chain books** (Hyperliquid, dYdX v4, Injective, Serum/OpenBook): input is inherently batched by blocks. Hyperliquid re-sorts each consensus batch by category (non-order actions, then cancels, then GTC/IOC), which is effectively a per-batch reordering policy. Injective runs a frequent batch auction per block. dYdX matches continuously in each validator's in-memory book, then replays against the committed block's operations.

### Cited Findings
**LMAX (the architectural ancestor of exchange-core), article dated 12 July 2011:**
- "a Business Logic Processor that can handle 6 million orders per second on a single thread". It "runs entirely in-memory using event sourcing".
- "Input messages need to be taken off a network gateway and unmarshaled, replicated and journaled", and these tasks are handled by consumers on the input disruptor.
- A consumer that falls behind "can read data from slots 16-30 in one batch to catch up".
- Single-writer principle: "to get the best caching behavior, you need a design that has only one core writing to any memory location".
— [Fowler, "The LMAX Architecture"](https://martinfowler.com/articles/lmax.html)

**Coinbase:**
- A search-engine summary of USENIX SREcon23 Americas slides ("The Making of an Ultra Low Latency Trading System with Go and Java") reports these points: the hot path is single-threaded; the system is a deterministic state machine that can be snapshotted and replayed; it is paired with Aeron Cluster (Raft), which requires a deterministic, single-threaded application; "consensus batched & pipelined with application"; and store-and-forward latency of 5–50µs. I could not extract the PDF text myself, so treat this as secondary. — [SREcon23 slides (PDF)](https://www.usenix.org/sites/default/files/conference/protected-files/sre23amer_slides_sun.pdf)
- A Coinbase blog post says its new derivatives matching engine (used on Deribit) handles more than 100,000 orders per second with sub-millisecond matching latency, on the same core infrastructure as Coinbase International Exchange. The post does not describe internals. — [Coinbase blog](https://coinbase.com/blog/coinbase-launches-a-new-matching-engine)
- A QCon SF talk by Frank Yu of Coinbase argues for a single-threaded matching core, citing determinism, with durability via Raft. I saw this only through a search summary. — [InfoQ presentation](https://infoq.com/presentations/exchange-systems-cloud)

**Hyperliquid (HyperCore, on HyperBFT):**
- "Within a block, actions are sorted within each consensus batch", and "there are usually 1-2 consensus batches of actions in a block".
- Within each batch the order is: (1) "Actions that do not send GTC or IOC orders to any book", (2) "Cancels", (3) "Actions that send at least one GTC or IOC". "Within each category, actions are sorted in the order they were proposed by the block proposer."
- "Modifies are categorized according to the new order they place." Matching is price-time priority.
— [Hyperliquid docs: Order book](https://hyperliquid.gitbook.io/hyperliquid-docs/hypercore/order-book)
- The Hyperliquid docs (as summarised by search) state end-to-end latency for a co-located client of median 0.2s and p99 0.9s, and that HyperCore "currently supports 200k orders / second". — [Hyperliquid docs: HyperCore overview](https://hyperliquid.gitbook.io/hyperliquid-docs/hypercore/overview)
- Glassnode measured a median of about 884ms from AWS Tokyo in March 2026 across 120 samples, which conflicts with the documented 0.2s. — [Glassnode hyperlatency](https://hyperlatency.glassnode.com/fill-latency)

**dYdX v4:**
- Each full node keeps an in-memory order book that "undergoes state changes in real time". Books can differ between nodes because messages arrive in different orders.
- The proposer builds its block from local matches in price-time priority.
- When a block is committed, nodes discard their local state, apply the block, then replay local orders. Orders "may match differently, fail to place due to cancellation, or not match at all".
- Short-term orders live only in node memory. Stateful orders are on-chain.
— [dYdX docs: Limit order book and matching](https://docs.dydx.xyz/concepts/trading/limit-orderbook)
- The keeper has a `GenerateProcessProposerMatchesEvents(ctx, operations []types.InternalOperation)` function. A block's operations are "all-or-nothing", and filled short-term orders are pruned in PrepareCheckState. — [pkg.go.dev v4-chain clob keeper](https://pkg.go.dev/github.com/dydxprotocol/v4-chain/protocol@v0.2.3/x/clob/keeper); [dYdX short-term vs stateful](https://docs.dYdX.exchange/trading/short_term_vs_stateful)

**Injective (frequent batch auction per block; promotional or secondary sources):**
- The auction interval is one block.
- Fill priority: market orders first, then resting limit orders from earlier intervals, then new limit orders.
- Clearing is at a uniform price where crossing quantity is highest.
- Orders are not shown on the book until the batch executes.
— [Injective blog](https://injective.com/blog/injective-exchange-upgrade-a-novel-order-matching-mechanism)

**Serum / OpenBook (Solana):**
- A request queue holds unprocessed place and cancel requests. Matching outputs (fills) go to an event queue, which a permissionless "crank" later consumes (`MatchOrders`, `ConsumeEvents`).
- Serum added the event queue because the Solana runtime made the matching engine hard to predict and non-sequential.
- Reports say OpenBook v2 settles most trades instantly and leaves exceptions to the crank. The source for the v2 claim is AI-generated notes.
— [Serum Core docs](https://serum.gitbook.io/appendix/serum-core); [DeepWiki openbook-dex/program](https://deepwiki.com/openbook-dex/program); [Solana Compass on OpenBook v2](https://solanacompass.com/learn/breakpoint-23/breakpoint-2023-openbook-v2)

### Inferences
- In block-based systems the "batch" is a consensus artefact (one or two consensus batches per block on Hyperliquid), and its contents are known in full before execution. This is exactly the setting where look-ahead prefetching (for example, resolving all cancel targets in the batch first) is natural. Hyperliquid's cancels-before-orders rule even reorders within the batch. That is a semantic change, though: it alters fairness relative to arrival order. A research engine that wants arrival-order semantics should prefetch without reordering.
- Centralised engines consume a totally ordered log. Batches are whatever the consumer finds available when it polls (the LMAX "catch up" behaviour). This fits a `process(span)` drain of an SPSC ring, where the batch size floats with load.

### Gaps
- I found no public engineering posts from Kraken, Binance or OKX that describe matching-engine threading or input queues. Binance and OKX publish no engine internals I could locate in this pass.
- I did not read Hyperliquid's node code (it is closed source) or confirm how HyperCore executes a batch internally.
- I did not read the Injective `EndBlocker` source or Serum/OpenBook code directly.

## Q4. Engines that drain requests in batches and prefetch ahead, or process per batch

### Takeaway
I found no open-source or documented engine that drains a request batch and software-prefetches order-book state for upcoming cancels. Batching appears in three forms: Disruptor drain loops (LMAX, exchange-core), group-gated stage release (exchange-core, Revelator), and auction or block batches (Injective FBA, Hyperliquid per-batch sorting, dYdX blocks). Patents cover adjacent ideas: pre-matching against a local book copy, freezing a book side and queueing input, and hash-map cancel lookup.

### Cited Findings
- exchange-core contains no software prefetch. The only "prefetch" mention concerns padding against the adjacent-line hardware prefetcher. — [LhsPad.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/pipeline/LhsPad.java)
- In Revelator, measured release granularity mattered: releasing every 64 commands gave 7.0 MT/s, every 256 gave 6.5, and every 16 gave 6.1. — [RevelatorExchangePipeline.java](https://github.com/exchange-core/exchange-core/blob/master/src/main/java/exchange/core2/core/pipeline/RevelatorExchangePipeline.java)
- Yoon (arXiv 2606.01183) motivates contiguous storage because "hardware prefetchers cannot predict pointer chains" (§4.1). The visible text describes no software prefetch or look-ahead. — [arXiv 2606.01183](https://arxiv.org/html/2606.01183v1)
- USPTO patents found in search cover related mechanisms. "Pre-matching orders at wire rate in a central limit order book" uses a pre-processor holding a partial book copy that flags crossing orders. Another describes freezing one side of the book and queueing messages, with cancels on the frozen side processed immediately. "Ultra low-latency, high-throughput matching engine" describes cancel via a hash map keyed by order id. — [US 11216875](https://image-ppubs.uspto.gov/dirsearch-public/print/downloadPdf/11216875); [US 12462304](https://image-ppubs.uspto.gov/dirsearch-public/print/downloadPdf/12462304)
- Frequent batch auctions: Injective runs one batch auction per block (see Q3). — [Injective blog](https://injective.com/blog/injective-exchange-upgrade-a-novel-order-matching-mechanism)

### Inferences
- Batch look-ahead prefetching of cancel targets appears to be an open niche in published matching-engine work. The technique itself is well known elsewhere: batched or group prefetching in hash joins and in-memory index lookups, as in AMAC and coroutine-based interleaving from the database literature. I did not research that literature here, so cite it separately.
- Workload realism strengthens the case. Yoon reports that about 95% of messages are cancels in his benchmark and quotes SEC data that about 97% of orders are cancelled before trading. If cancels dominate and target arbitrary queue positions, the order-id-to-order lookup and the price-level touch are the likely cache misses that look-ahead could hide.

### Gaps
- I found no engine with explicit software prefetching across a request batch, and no measured result for one. This is absence of evidence from a limited search, about 25 tool calls.

## Q5. Academic and industry papers on matching-engine architecture, latency and cache behaviour

### Takeaway
Academic work on matching engines is thin. The most relevant recent item is a single-author arXiv preprint, Yoon 2606.01183 (May–Sep 2026). It benchmarks 247 engines and describes a sequencer-plus-symbol-sharded-matcher architecture with cache-hierarchy-driven latency. FPGA work focuses on order-book data structures (fixed-tick arrays and top-of-book caches). Market-design work on frequent batch auctions (Budish et al.) is the canonical argument for batch processing, though it is economic rather than systems work.

### Cited Findings
- Yoon, "The World's Fastest Matching Engine Algorithm", arXiv 2606.01183 (v1 31 May 2026, v9 29 Sep 2026, cs.DC). The claims are self-reported and unverified:
  - 247 open-source and in-house FIFO engines were run through one C ABI harness, and about 47 were correct as shipped.
  - Reported throughput is about 103.4M msgs/s on one core (122.09M on AMD EPYC), with single-book p99 under 1µs up to 82M msgs/s, and about 1.3B msgs/s on 96 cores across more than 10,000 symbols.
  - Architecture (§3.1): "Each TCP shard parses inbound order-entry messages and emits compact internal order descriptors into a shared ingress queue". A single sequencer thread drains the ingress queue, assigns sequence ids and routes each message by symbol to a core-pinned matcher that "owns all order-book state for its assigned symbol range". Queues are "bounded inter-stage communication (lock-free queues)".
  - Results: "Cancel operations resolve in O(1) without cache misses". The latency histogram's "multi-modal shape reflects the CPU cache hierarchy". At 10,000 symbols, "72% of the overhead is attributable to memory hierarchy effects rather than matching logic". The benchmark injects orders "directly into the matcher thread" in back-to-back bursts.
  — [arXiv 2606.01183](https://arxiv.org/html/2606.01183v1)
- An Imperial College FPL 2017 FPGA order-book paper proposes a fixed-tick data structure suited to hardware plus a top-5-levels cache, with speedups reported over CPU and earlier FPGA designs. — [fpl17ch.pdf](https://www.doc.ic.ac.uk/~wl/papers/17/fpl17ch.pdf)
- LMAX (Fowler 2011): a single-threaded in-memory business-logic processor, an input disruptor with journal and replicate consumers, and the single-writer principle for caching. — [martinfowler.com](https://martinfowler.com/articles/lmax.html)
- An AWS reference architecture for digital-asset exchanges places a single sequencer in front of the matching engine to impose one deterministic order, backed by a 3-node Raft cluster. I saw this only through a search summary. — [AWS Web3 blog](https://aws.amazon.com/blogs/web3/build-a-digital-assets-exchange-on-aws-a-reference-architecture/)

### Inferences
- The consensus architecture across sources is: gateways/parsers, then one sequencer (or a consensus log), then single-threaded matcher(s) sharded by symbol over SPSC or bounded lock-free queues, then output and journal fan-out. A single-book research engine sits at the matcher node, and `process(span<request>)` naturally consumes a sequencer-ordered SPSC ring.
- Yoon's finding that memory hierarchy, not matching logic, dominates at scale supports investing in latency-hiding techniques such as batch prefetch. But his engine reportedly achieves cancels without cache misses through its layout, so the gain from prefetching depends on whether the book and id index fit in cache.

### Gaps
- I did not retrieve Budish, Cramton & Shim (QJE 2015, "The High-Frequency Trading Arms Race: Frequent Batch Auctions as a Market Design Response") in this session. Cite it from the primary source if needed.
- I found no peer-reviewed systems paper on batch versus continuous processing throughput inside a matching engine, or on prefetching in order books.
- I could not text-extract the Coinbase SREcon23 slides, so the Coinbase details rest on a search summary.
