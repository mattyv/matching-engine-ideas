# Ring-buffer / sequenced-log matching engines: LMAX Disruptor, Aeron Cluster, Coinbase

Research date: 2026-12-05. Source dates are given inline. Source code was read from `master` on GitHub on 2026-12-05.

## 1. LMAX: what feeds the single-threaded Business Logic Processor (BLP), and how gateways connect

### Takeaway
At LMAX, a receiver thread per network interface writes raw messages into one large input Disruptor ring. The ring holds 20M slots. Unmarshal, journal and replicate stages run in parallel as consumers of that same ring. The single-threaded BLP is gated behind them and only sees events that are already journaled and replicated. LMAX moved toward a single producer on purpose: it cut its inbound network buses from 2 to 1 so the multi-producer CAS sequencer would not be needed.

### Cited Findings
- The BLP is "a single-threaded java program". It runs entirely in memory, uses event sourcing, and is deterministic, so replaying the input journal rebuilds its state. — [Fowler, The LMAX Architecture, 12 Jul 2011](https://martinfowler.com/articles/lmax.html)
- Input path: messages come in from the network and are unmarshaled, journaled and replicated before the BLP. The unmarshaler is the only consumer that writes into the ring, and only to its own fields. The journaler streams to the file system ("disk is the new tape"). The replicator runs only on the leader and sends input to followers by IP multicast. — [Fowler 2011](https://martinfowler.com/articles/lmax.html)
- Figure 3 in Fowler's article shows the input Disruptor with one producer and four consumers. Fowler also notes the Disruptor supports multiple producers through CAS. The input ring has 20 million slots. There is one output Disruptor per topic, each with 4 million slots and two consumers in sequence (marshal, then output). — [Fowler 2011](https://martinfowler.com/articles/lmax.html)
- Mike Barker (LMAX) on the Disruptor mailing list, 1 May 2013: network input is "possibly/probably one per network interface" rather than a single producer overall. "We have a thread per network interface". LMAX reduced "the number of network buses that we receive messages on from 2 to 1" to move to a strict single-producer model. With non-blocking I/O you can "multiplex multiple connections into a single server thread". — [lmax-disruptor Google Group](https://groups.google.com/g/lmax-disruptor/c/sKEk0a9ESvc)
- The Farley/Thompson GOTO Aarhus 2011 slides show the pipeline Receiver → Un-Marshaller → Replicator / Journaller → Business Logic, and say each stage can run several threads. The slides are diagram-heavy, so text extraction was partial. — [Farley & Thompson slides, GOTO Aarhus 2011](https://secure.trifork.com/dl/goto-aarhus-2011/slides/DaveFarley_and_MartinThompson_LMAXDisruptor100KTransactionsPerSecondAtLessThan1msLatency.pdf)
- The Disruptor user guide's canonical example has JournalConsumer and ReplicationConsumer running in parallel, with ApplicationConsumer gated so it cannot progress until both are done. — [Disruptor user guide](https://lmax-exchange.github.io/disruptor/user-guide/index.html) (via search summary)
- Clients do not need the leader's IP address because communication uses IP multicast. LMAX runs two BLPs in the primary data centre and a third at the DR site. Each processes all input, but only the leader's output is used. — [Fowler 2011](https://martinfowler.com/articles/lmax.html)
- Performance: the BLP handles 6M orders/sec on one thread. The test machine was a "3Ghz dual-socket quad-core Nehalem based Dell server with 32GB RAM". Early code ran at about 10K TPS. Refactoring into small methods and cache-friendly collections (for example a primitive `LongToObjectHashMap`) raised it to about 100K TPS before further work. — [Fowler 2011](https://martinfowler.com/articles/lmax.html)
- Snapshots are taken nightly. BLPs and Disruptors restart nightly with no downtime because replicas keep running. A restart (JVM restart + snapshot load + a day's journal replay) takes "less than a minute". Production event sequences are replayed in development for debugging. — [Fowler 2011](https://martinfowler.com/articles/lmax.html)

### Inferences
- The LMAX input ring is effectively single-producer. Network receiver threads were cut to one so the cheap `SingleProducerSequencer` could be used. Matching never touches the network or the producer side. It reads from a slot range that is already sequenced and durable.
- Because the BLP is gated behind the journaler and replicator, the gap between the BLP's sequence and the minimum of the upstream stages' sequences is the "available but unprocessed" window. That window is a natural `span<request>` to hand to the matcher.

### Gaps
- No primary source gives exact LMAX receiver-thread counts per gateway, how FIX/web gateways are partitioned, or how the 2→1 bus change was implemented.
- The Farley/Thompson 2011 slide text could not be fully extracted.

## 2. Disruptor batching ("batch effect"), the endOfBatch flag, batch size limits, and mechanical-sympathy reasons

### Takeaway
A `BatchEventProcessor` waits for any available sequence and then processes every published event up to the cursor without touching the concurrency mechanism again. It publishes its own progress once per batch. Since Disruptor 4.0, the batch can be capped with `maxBatchSize`. The handler is told both the batch size and the total queue depth through `onBatchStart(batchSize, queueDepth)`. Thompson's "smart batching" argument is that this adaptive, drain-what's-there batching keeps latency flat as load rises, until the device saturates.

### Cited Findings
- Disruptor paper (May 2011; page updated 2025-04-02): a lagging consumer "can process up to that sequence without getting involved in the concurrency mechanisms". This lets "the lagging consumer quickly regaining pace with the producers when the producers burst ahead". Latency stays nearly flat as load rises, instead of following the "J" curve seen with queues. — [Disruptor technical paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Fowler's example: a consumer stuck at slot 15 that resumes when the cursor is at 31 reads slots 16–30 in one batch to catch up. — [Fowler 2011](https://martinfowler.com/articles/lmax.html)
- `BatchEventProcessor` loop, from source on master:
  - `availableSequence = sequenceBarrier.waitFor(nextSequence)`, then `endOfBatchSequence = min(nextSequence + batchLimitOffset, availableSequence)`.
  - It calls `eventHandler.onBatchStart(endOfBatchSequence - nextSequence + 1, availableSequence - nextSequence + 1)`.
  - It calls `onEvent(event, seq, seq == endOfBatchSequence)` for each event.
  - It then calls `sequence.set(endOfBatchSequence)` once per batch.
  - `maxBatchSize` must be ≥ 1.
  — [BatchEventProcessor.java](https://github.com/LMAX-Exchange/disruptor/blob/master/src/main/java/com/lmax/disruptor/BatchEventProcessor.java)
- `onBatchStart` javadoc: "@param batchSize the size of the batch that is starting; @param queueDepth the total number of queued up events including the batch about to be processed". — [EventHandlerBase.java](https://github.com/LMAX-Exchange/disruptor/blob/master/src/main/java/com/lmax/disruptor/EventHandlerBase.java)
- `onEvent` javadoc: a batch is "all of the events available to be processed without having to wait for any new event to arrive". It is useful to "group together the data from multiple events into a single operation". Implementations should always complete the operation when `endOfBatch` is true, because "the time between that message and the next one is indeterminate". — [EventHandler.java](https://github.com/LMAX-Exchange/disruptor/blob/master/src/main/java/com/lmax/disruptor/EventHandler.java)
- Changelog:
  - 3.3.7 added the batch size to `BatchStartAware.onBatchStart()`.
  - 4.0.0 (Java 11 minimum) rolled `BatchStartAware` into `EventHandler`, added batch rewind, and added "a maximum batch size argument to `BatchEventProcessor`".
  - Also in 4.0.0, `onBatchStart` "now gets both the `batchSize` as well as `queueDepth` (previously it had `batchSize` which reported queue depth)".
  — [Disruptor changelog](https://github.com/LMAX-Exchange/disruptor/blob/master/src/docs/asciidoc/en/changelog.adoc)
- Batch rewind: a handler can throw `RewindableException` to replay the batch from its start (for example 150..153 fail → 150..155). This is aimed at transactional sinks that commit at batch end. — [Disruptor user guide](https://lmax-exchange.github.io/disruptor/user-guide/index.html)
- Smart Batching (Thompson, 19 Oct 2011):
  - One consumer thread drains a lock-free queue into a buffer and sends as soon as data is present: "wait for data to become available and as soon as it is, send it right away". There is no timeout-based batching.
  - Example with 10 messages and 100 µs per I/O: serial gives 100 / 500 / 1000 µs (best / average / worst). Smart batching gives 100 / 150 (worst-case average 190) / 200 µs.
  - "as load increases, latency stays constant until the underlying device is saturated."
  - A Disruptor exchange costs 50–100 ns.
  — [Mechanical Sympathy: Smart Batching](https://mechanical-sympathy.blogspot.com/2011/10/smart-batching.html)
- Single Writer Principle: "any data should be owned by only one thread for write access". A single producer needs no CAS. Multiple producers claim slots with CAS and commit by busy-spinning until the cursor reaches their sequence. — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Single vs multi producer throughput, OneToOne test on an i7 Sandy Bridge: multi-producer about 26.6–29.8M ops/s, single-producer about 77.6–89.4M ops/s. — [Disruptor user guide](https://lmax-exchange.github.io/disruptor/user-guide/index.html)
- Paper throughput and latency:
  - 1P-1C: about 26.0M ops/s against 5.3M for ArrayBlockingQueue on a 2.8 GHz Nehalem.
  - About 160.4M ops/s (Disruptor 4) against 20.9M on an AMD EPYC 9374F.
  - Three-stage pipeline mean latency 52 ns against 32,757 ns for ABQ. 99th percentile 128 ns against 2,097,152 ns.
  — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Mechanical sympathy:
  - Queues have contention on head, tail and size, which often share a cache line. They tend to be always full or always empty. They allocate garbage.
  - The Disruptor pre-allocates entries, which are "highly likely" to be contiguous and so "support cache striding". The hardware prefetcher detects predictable strides, while linked lists and trees defeat it.
  - Cache lines are typically 64 B. Writers in the same line suffer false sharing.
  — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html). Fowler adds that sequence counters are padded onto separate cache lines. — [Fowler 2011](https://martinfowler.com/articles/lmax.html)

### Inferences
- `onBatchStart(batchSize, queueDepth)` is the closest existing hook to a `process(span<request>)` API. The handler learns, before the first `onEvent`, how many events it is about to get and how many are queued behind them. A C++ engine could expose this directly as a span over [next, endOfBatch] and add an optional `maxBatchSize` to bound tail latency for events after a big burst.
- Because the processor publishes its own sequence only at batch end, downstream stages and producer back-pressure only see progress per batch. Large batches therefore delay output stages. `maxBatchSize` exists partly to limit this. The changelog doesn't give the rationale, so this is an inference.

### Gaps
- No primary source gives typical batch sizes or queue depths observed at LMAX under load versus idle. The `onBatchStart` hook exists, but no published histogram was found.

## 3. Does the literature use look-ahead over available entries to prefetch state?

### Takeaway
No. I found no LMAX, Disruptor, Aeron or Coinbase source that describes using the visible-but-unprocessed window to software-prefetch order-book or account state. The literature uses batches only for amortisation: I/O grouping, one sequence publish per batch, and transactional commit at endOfBatch. Prefetching is discussed only as the hardware stride prefetcher benefiting from contiguous ring entries.

### Cited Findings
- The Disruptor paper's prefetching discussion covers hardware stride prefetch over the contiguous pre-allocated ring. It does not cover explicit prefetch of state referenced by events. — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Smart Batching mentions no look-ahead or prefetch. It only says that separating I/O lets workers run "in a nice cache friendly manner". — [Smart Batching 2011](https://mechanical-sympathy.blogspot.com/2011/10/smart-batching.html)
- The nearest published idea found is outside the exchange domain: "Keyed Prefetching" in stream processing (arXiv, 2026). Look-ahead operators emit prefetch hints so state is warm when tuples arrive, and the authors suggest batching the hints for micro-batches. — [arXiv 2603.19890](https://arxiv.org/html/2603.19890v1) (only the search summary was read, not the full paper)
- The `onBatchStart` `queueDepth` argument shows how far ahead the consumer can safely look, since entries up to `availableSequence` are published and immutable to the consumer. — [EventHandlerBase.java](https://github.com/LMAX-Exchange/disruptor/blob/master/src/main/java/com/lmax/disruptor/EventHandlerBase.java)

### Inferences
- Look-ahead prefetching (for example `__builtin_prefetch` on the price-level or order-id hash bucket of event i+k while processing event i) looks like a gap in the literature, not established practice. It is compatible with these designs because the batch window is immutable and already sequenced. Prefetching changes only timing, not results, so determinism is preserved.
- Aeron's `boundedControlledPoll` hands fragments to a callback one at a time. It does not give the service a span over the visible range. To look ahead you would need to peek the term buffer yourself or build a span-style adapter. The Disruptor's `onBatchStart` plus direct `RingBuffer.get(seq)` access to later sequences already allows look-ahead.

### Gaps
- No source measures the benefit of state prefetching in a matching engine. This needs a benchmark of our own.

## 4. Aeron Cluster: ingress → consensus → log → clustered service, threading, snapshots, determinism

### Takeaway
The Consensus Module (one agent) polls client ingress with a fragment limit (default 50), appends messages to a single Raft log publication and advances a commit position once a quorum has appended them. The clustered service runs on its own `ClusteredServiceAgent` duty cycle. It polls the log through a `BoundedLogAdapter` capped at the commit position, with a log fragment limit (default 50). Each message is delivered to `onSessionMessage` one at a time on that single agent thread. Business logic must be deterministic. Snapshots are written to Aeron Archive and loaded in `onStart`.

### Cited Findings
- Aeron Cluster "sequences multiple client connections into a single, replicated log". It implements Raft, offers "reliable, sequenced timers", runs 1+ clustered services, and uses Archive for snapshots. — [aeron.io Cluster overview](https://aeron.io/docs/aeron-cluster/overview/)
- ConsensusModuleAgent is "the nerve centre": "All the application and consensus messages passes through this component". IngressAdapter decodes client messages for it. Messages are not delivered directly from ingress: "The message must be appended to a log on each of the cluster nodes and a quorum need to agree". The `BoundedLogAdapter` is "bounded because the log may have data in it that the cluster is yet to come to consensus". Components "run in parallel", which "reduces the possibility of having the application logic and the ConsensusModuleAgent logic stalling each other". — [Aeron wiki: Cluster Component Model](https://github.com/real-logic/aeron/wiki/Cluster-Component-Model)
- `ClusteredServiceAgent.doWork()` (source):
  - It measures the duty cycle, polls service-adapter work on clock ticks, then calls `logAdapter.poll(commitPosition.get())`, then runs background work.
  - `BoundedLogAdapter.poll(limit)` = `image.boundedControlledPoll(this, limit, fragmentLimit)`, and fragmented messages are reassembled.
  - `LOG_FRAGMENT_LIMIT_DEFAULT = 50` (`aeron.cluster.log.fragment.limit`).
  - The default idle strategy is `org.agrona.concurrent.BackoffIdleStrategy` (`aeron.cluster.idle.strategy`).
  — [ClusteredServiceAgent.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/ClusteredServiceAgent.java), [BoundedLogAdapter.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/BoundedLogAdapter.java), [ClusteredServiceContainer.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/ClusteredServiceContainer.java)
- Consensus module: `CLUSTER_INGRESS_FRAGMENT_LIMIT_DEFAULT = 50` (`aeron.cluster.ingress.fragment.limit`) bounds the fragments consumed per ingress poll. `ConsensusModuleAgent` calls `ingressAdapter.poll()` and `logPublisher.appendMessage(...)`. — [ConsensusModule.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/ConsensusModule.java), [ConsensusModuleAgent.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/ConsensusModuleAgent.java)
- `ClusteredService` API:
  - `onStart(cluster, snapshotImage)` loads snapshot state.
  - `onSessionMessage(session, timestamp, buffer, offset, length, header)` takes one message per call.
  - The API also has `onTimerEvent`, `onTakeSnapshot(ExclusivePublication)` and `onRoleChange`.
  - Long operations should call `Cluster#idleStrategy().idle()`.
  — [ClusteredService.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/ClusteredService.java)
- Determinism: "whatever business logic you write MUST be deterministic". Without it you "are likely to suffer data loss in the event of a leader failure". Do not block the cluster on synchronous I/O: "While a long-running task is being performed, the cluster cannot process commands and latency can spike". Long work should be split via timers or messages to self. On codec cost: about 600 µs JSON parsing limits throughput to about 1,667 req/s, about 50 ns allows about 2M req/s, and SBE-style codecs can be "single or double-digit nanoseconds". — [aeron.io: Efficient Business Logic](https://aeron.io/docs/aeron-cluster/efficient-business-logic/)
- Adaptive's flow description (May 2024):
  - Gateways submit commands to the cluster leader.
  - "RAFT Consensus sequences & co-ordinates the writing of the Command to local disk based log and followers".
  - "Once leader & at least one follower accepts the new command, the Log releases the NewOrderCommand to the Service".
  - All three service instances process it, and the leader sends the resulting events to gateways.
  — [Adaptive STAC Summit deck, 14 May 2024](https://docs.stacresearch.com/system/files/resource/files/STAC-Summit-14-May-2024-Adaptive.pdf)
- Adaptive ping-pong echo benchmark on GCP C3 instances in the same AZ (collocated placement), 288 B messages at 100K msg/s, in µs. Labelled "NOT STAC BENCHMARKS" and "indicative":

  | Media driver | p50 | p99 | p99.9 | p99.99 | max |
  |---|---|---|---|---|---|
  | Java driver | 85 | 109 | 979 | 1773 | 4002 |
  | C driver + DPDK | 30 | 36 | 152 | 1402 | 2630 |
  | C driver + ATS + DPDK | 37 | 45 | 544 | 1090 | 2107 |

  — [Adaptive STAC deck 2024](https://docs.stacresearch.com/system/files/resource/files/STAC-Summit-14-May-2024-Adaptive.pdf)

### Inferences
- Effective batch delivery in Aeron Cluster is "up to 50 committed fragments per duty cycle". It is bounded by the commit position, so under load batch size depends on how much the commit position jumps per Raft round. The service never sees uncommitted input.
- Unlike the Disruptor, the service API does not expose batch boundaries or queue depth. A research engine that wants batch semantics on an Aeron-style log would need its own adapter, for example peeking the image between position and commit position.

### Gaps
- No primary source found on Cluster agent-to-thread mapping options (for example whether consensus module and service can share a thread) beyond "components run in parallel".
- No published log poll batch-size distributions.

## 5. Coinbase exchange on Aeron: documented architecture, numbers, threading

### Takeaway
The best primary source is the AWS re:Invent 2023 talk (FSI309) by Coinbase engineers Kevin Arthur and Yucong Sun. It covers Coinbase International Exchange (launched May 2023):
- Trading systems are single-threaded and deterministic, run on a Raft cluster built with open-source Aeron, and use SBE.
- Core systems are built for 100k msg/s.
- Internal p99 round trip is under 1 ms, of which 80% is network and processing is single-digit µs.
- Hot threads are busy-spun and pinned to isolated CPUs with hyperthreading off.

I found no primary Coinbase source documenting a 2020s migration of the main Coinbase Exchange to Aeron/Java.

### Cited Findings
- Coinbase International Exchange: "Launched in May 2023", operates 24x7, regulated by the Bermuda Monetary Authority, ">$15B" volume traded. "Core systems built to handle 100k messages per second". — [AWS re:Invent 2023 FSI309 slides](https://d1.awsstatic.com/events/Summits/reinvent2023/FSI309_Coinbase-Building-an-ultra-low-latency-crypto-exchange-on-AWS.pdf)
- "Trading systems: Ultra-low latency; Single threaded, deterministic; Clustered for resilience". Gateways serve FIX, REST and WebSockets. Messaging is Aeron (UDP) with Simple Binary Encoding. Components are a matching engine (order book) and an OMS (balance, risk, margin, liquidations). — [FSI309](https://d1.awsstatic.com/events/Summits/reinvent2023/FSI309_Coinbase-Building-an-ultra-low-latency-crypto-exchange-on-AWS.pdf)
- Raft cluster: "One leader, multiple followers; Requires majority before processing; All nodes run same code with same input; Code is single-threaded and deterministic; Built using open source Aeron library". — [FSI309](https://d1.awsstatic.com/events/Summits/reinvent2023/FSI309_Coinbase-Building-an-ultra-low-latency-crypto-exchange-on-AWS.pdf)
- Latency: "Full internal p99 round-trip latencies under 1ms". Outliers are under 1 ms. Networking is 80% of the time (10 hops). Processing is 20%: "Single-digit μs", covering OMS + Trading System. Uses a single-AZ cluster placement group that "Must fit all hot-path components". — [FSI309](https://d1.awsstatic.com/events/Summits/reinvent2023/FSI309_Coinbase-Building-an-ultra-low-latency-crypto-exchange-on-AWS.pdf)
- Rolling deploys: "Replicated system must maintain behavior between versions". Gateways use blue/green deploys. — [FSI309](https://d1.awsstatic.com/events/Summits/reinvent2023/FSI309_Coinbase-Building-an-ultra-low-latency-crypto-exchange-on-AWS.pdf)
- SREcon notes (blog dated 22 Mar 2023, informal and incomplete):
  - Hot path is balance check plus order matching.
  - Separate trading-system processes run per market, and their output is merged into one event stream.
  - Raft is implemented with Aeron Cluster, and Aeron Archive stores the log, which is also used for debugging and CI traffic replay.
  - Determinism problems: iteration order varying with data-structure size, and needing "old inputs must produce old behavior", which is handled by encoding feature flags into state.
  — [Justin Abrahms, SREcon notes](https://justin.abrah.ms/notes/Building-a-HFT-system-w-go-and-java-(coinbase))
- Unverified secondary claims, such as a single-AZ deployment discussed after a May 2026 outage and a commercial Aeron licence, come from non-authoritative blogs and are excluded. — [blockcritics 2026](https://blockcritics.com/blog/2026/05/23/coinbase-exchange-architecture-what-the-may-2026-outage-revealed/)

### Inferences
- Per-market trading processes whose output is merged suggest sharding by market, with one single-threaded deterministic state machine per shard, rather than one global matcher.

### Gaps
- No primary Coinbase engineering post was found on migrating the main (US) Coinbase Exchange to Aeron. No per-thread queue or batch details are published, and there are no throughput numbers beyond "100k messages per second" design capacity.

## 6. Thread pinning, busy-spin vs blocking/yielding, NUMA

### Takeaway
All three sources agree: hot consumer threads busy-spin or yield, are pinned to isolated cores, and run with hyperthreading off or the sibling idle. Blocking wait strategies are kept for non-latency-critical consumers.

### Cited Findings
- Disruptor wait strategies:
  - `BlockingWaitStrategy` (the default) uses a lock and condvar. It is slowest but most CPU-conservative.
  - `SleepingWaitStrategy` uses `parkNanos(1)`, about 60 µs on Linux, and suits async logging.
  - `YieldingWaitStrategy` calls busy-spin + `Thread.yield()`. Use it when handler threads are fewer than logical cores, for example with HT on.
  - `BusySpinWaitStrategy` is fastest. Use it only when handler threads are fewer than physical cores, so HT is off.
  — [Disruptor user guide](https://lmax-exchange.github.io/disruptor/user-guide/index.html)
- The Disruptor paper describes blocking on a condition variable against busy-waiting "with or without a thread yield". In a three-stage pipeline, ABQ locks and condvar signalling were "the main cause of latency". — [Disruptor paper](https://lmax-exchange.github.io/disruptor/disruptor.html)
- Coinbase:
  - "Busy-spin hot threads to monopolize CPU (and for polling)".
  - "Pin hot threads to hardcoded CPUs (taskset, sched_setaffinity)" to prevent "context switching and cache misses".
  - Isolate CPUs (isolcpus, cpusets, nice, chrt) and steer IRQs away (`/proc/irq/*/smp_affinity`, tuna, `rcu_nocbs`, `nohz_full`).
  - Turn hyperthreading off "(or isolate corresponding logical CPU)" for "More available L1/L2 cache".
  - "No NUMA concerns on z1d instances". NUMA is listed as a capacity-planning factor.
  — [FSI309](https://d1.awsstatic.com/events/Summits/reinvent2023/FSI309_Coinbase-Building-an-ultra-low-latency-crypto-exchange-on-AWS.pdf)
- Aeron Cluster's default idle strategy is `BackoffIdleStrategy` (spin → yield → park), and it is configurable. — [ClusteredServiceContainer.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/ClusteredServiceContainer.java)
- Aeron Media Driver agents run on 1 (SHARED), 2 (SHARED_NETWORK) or 3 (DEDICATED) threads depending on threading mode. — [Aeron wiki: Media Driver Operation](https://github.com/real-logic/Aeron/wiki/Media-Driver-Operation) (via search summary)
- Kernel bypass (DPDK) cut the Aeron Cluster p50 from 85 µs (Java driver) to 30 µs (C + DPDK) on GCP C3. — [Adaptive STAC deck 2024](https://docs.stacresearch.com/system/files/resource/files/STAC-Summit-14-May-2024-Adaptive.pdf)

### Inferences
- With a busy-spin consumer, idle "batches" are size 1 or 0. Batching only appears under bursts, so a span API costs nothing when idle and pays off under load, consistent with Smart Batching.

### Gaps
- LMAX's own production wait-strategy and pinning configuration was not found in primary sources. Fowler's article gives no wait-strategy detail.
- No NUMA guidance was found from LMAX or Aeron primary sources in this pass.

## 7. Queue depth / batch sizes under load vs idle

### Takeaway
No source publishes measured batch-size or queue-depth distributions for LMAX, Aeron Cluster or Coinbase. Only mechanisms and configured limits are documented.

### Cited Findings
- Documented knobs are:
  - Disruptor `maxBatchSize`, with `onBatchStart(batchSize, queueDepth)` able to report real depth. — [Disruptor changelog](https://github.com/LMAX-Exchange/disruptor/blob/master/src/docs/asciidoc/en/changelog.adoc)
  - Aeron log and ingress fragment limits, both defaulting to 50. — [ClusteredServiceContainer.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/ClusteredServiceContainer.java), [ConsensusModule.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/ConsensusModule.java)
- Capacity provisioning: the LMAX input ring has 20M slots and output rings 4M each. — [Fowler 2011](https://martinfowler.com/articles/lmax.html)
- Thompson's worked example uses a 10-message burst. Batches grow with load up to the buffer size (MTU about 1500 B, or a 4 KB block). — [Smart Batching 2011](https://mechanical-sympathy.blogspot.com/2011/10/smart-batching.html)

### Inferences
- With an idle busy-spinning consumer, expect batch sizes of 1. During bursts, batches approach the configured cap (50 for Aeron Cluster), or the full backlog when the Disruptor has no `maxBatchSize`. A research engine should measure this itself, for example with an `onBatchStart`-style histogram.

### Gaps
- No empirical batch-size or queue-depth data was found in any primary source.
