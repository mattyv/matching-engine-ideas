# Regulated exchange matching engines: threading, partitioning and how input is sequenced

Scope: Nasdaq INET / Genium INET / Nasdaq on AWS Outposts, CME Globex (and its move to Google Cloud), LSEG Millennium Exchange, Deutsche Börse T7 (Eurex/Xetra), IEX, NYSE Pillar, and the generic "sequencer architecture" (Jane Street / Brian Nigito). Research date: December 2026. Most exchange internals are proprietary. The best primary source by far is Deutsche Börse's "Insights into trading system dynamics" deck (July 2018). Everything else comes from protocol specs (which show partition IDs and sequence numbers), vendor marketing figures, or talks.

---

## 1. Is the matcher a single thread per partition (instrument group) fed by a total-order sequencer? How many partitions?

### Takeaway
Every venue with public documentation partitions by instrument or symbol group. Each partition has one sequenced input stream and one logical matcher, and the matcher processes messages strictly one at a time. Documented partition counts: T7 has 10 Eurex plus 10 Xetra partitions (2018). LSE Millennium has 3 matching partitions (Native spec, 2011 to 2024). CME iLink has roughly 17 to 19 market segments, each with its own gateway. NYSE Pillar has an unpublished number of "ME symbol partitions" (System IDs). No exchange explicitly documents "one OS thread" per partition. That is inference, but strongly supported.

### Cited Findings
**Deutsche Börse T7 (Eurex/Xetra)**
- "T7 consists of partitions. Here, a partition is a failure domain in charge of matching, persisting and producing market data for a subset of products." "There are 10 Eurex T7 and 10 Xetra T7 partitions." Vienna, Dublin and EEX have separate partitions, and reference data maps products to partition IDs. Source: Deutsche Börse "Insights into trading system dynamics", July 2018 — [Eurex PDF](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- Each partition has an active and a standby half. The active half and its partition-specific gateway sit on side A for even partitions and side B for odd ones. The diagram shows "Matcher 1 … Matcher 10", each with an active and a standby PS gateway — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- "The matching priority is assigned when the orders/quotes are read into the matching engine." The core matching component processes each arriving order or quote functionally (books it or matches it), then hands off "all data resulting from the (atomic) processing of the incoming order/quote to the market data and persistency components in the partition" — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- "Inbound sequencing inside the T7 system takes place on the network in front of the PS trading gateway, [and] in the matcher for messages from PS and LF gateways." The matcher is the "logical sequencing point for HF and LF sessions" — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- A 2021 Deutsche Börse deck (via search summary) says that in November 2020 the matcher's downstream components (Persistency Layer, EMDI publisher, Trademanager) were consolidated onto single servers — [Nodal Exchange-hosted Insights 2021-02](https://www.nodalexchange.com/wp-content/uploads/Insights_202102.pdf) (not opened directly)

**LSEG Millennium Exchange (London Stock Exchange)**
- The Native Trading Gateway spec (MIT203) carries an App ID that "will correspond to the partition ID of the instrument the message is sent for, and the Sequence No will be a sequence number assigned to messages of the given partition." The enumerated values are Partition 1, 2 and 3. The revision history records "Introduction of the third partition" on 5 Dec 2011. Source: MIT203 Issue 18, 21 Aug 2024 — [LSEG PDF](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit203-native-trading-gateway-specification-issue-18.0.0.1.pdf)
- Sequence numbers "are not maintained per client". A client sees increasing but non-contiguous numbers. This shows the sequence is a single per-partition output stream shared by all clients — [MIT203 Issue 18](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit203-native-trading-gateway-specification-issue-18.0.0.1.pdf)
- "The system handles mass cancel requests per partition internally". One Order Mass Cancel Report is sent per matching partition. A partition outage produces the reject "Matching Partition Suspended" (9998) — [MIT203 Issue 18](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit203-native-trading-gateway-specification-issue-18.0.0.1.pdf)
- LSEG's marketing figure is "100,000 orders per second per partition, scalable to a million", with end-to-end gateway latency under 30 µs on commodity hardware — [LSEG Markets Technology fact sheet](https://www.lseg.com/content/dam/lseg/en_us/documents/fact-sheets/lseg-markets-technology-exchange-fact-sheet.pdf) (undated vendor claim)

**NYSE Pillar**
- The Pillar Equities Common Client Spec v2.4r (21 Jul 2026) defines System ID as a "Unique ID for a single matching engine instance (Pillar Symbol Partition)". It also says "Source Time Reference messages are published per Matching Engine partition (per TXN, which is equivalent to the Integrated Feed channel number)" and "The Trade ID is unique per ME symbol partition" — [NYSE Pillar Equities Common Client Spec v2.4r](https://www.ice.com/publicdocs/nyse/data/NYSE_Pillar_Equities_Common_Client_Specification_v2.4r.pdf)
- On Matching Engine or Pillar Publisher failover, the publisher sends a Symbol Clear message followed by a full state refresh — [same spec](https://www.ice.com/publicdocs/nyse/data/NYSE_Pillar_Equities_Common_Client_Specification_v2.4r.pdf)
- NYSE describes Pillar as "fully integrated, high throughput, low latency, deterministic, and highly redundant" — [NYSE data insights](https://nyse.com/data-insights/nyse-pillar-migration-adding-efficiency-to-the-marketplace)

**CME Globex**
- iLink uses Market Segment Gateways (MSGW). A direct MSGW connection reaches one trading engine (market segment). A Convenience Gateway routes to the right engine. CME's session policy mentions 19 MSGW instances, while the Confluence "iLink Architecture" page says 17 market segments. The current count is unconfirmed. Clients route using the Market Segment ID (tag 1300) — [CME iLink Session ID policy](https://www.cmegroup.com/globex/files/iLinkSessionIDPolicy.pdf); [CME iLink Architecture wiki](https://cmegroupclientsite.atlassian.net/wiki/x/uwfAAg); [CME notice Mar 2020](https://www.cmegroup.com/notices/electronic-trading/2020/03/20200316.html) (via search summaries; the wiki page itself failed to load)
- CME patents describe "one MSG for each market/product" as the point of ingress and egress for that market, with determinism located "at each match engine (where there may be multiple match engines, each for a given product/market)". These are patents, not specifications — [USPTO 10692144](https://image-ppubs.uspto.gov/dirsearch-public/print/downloadPdf/10692144)

**Nasdaq**
- Brian Nigito, who comes from Island/INET, says: "NASDAQ matching I believe is running eight threads", with symbol fan-out. He hedges this as uncertain. He also says options at Nasdaq ran multiple instances behind a front layer — [Jane Street "How to Build an Exchange" transcript](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Nigito: "the sequence has to pretty much be done in one place for the same security… In that one place, you want to do as little work as possible so that you could be fast and deterministic" — [Signals & Threads, "Multicast and the Markets" (2020)](https://signalsandthreads.com/multicast-and-the-markets/)
- I found no official Nasdaq document giving INET's partition or thread count. Secondary blogs claiming "per-symbol single-threaded engines" at Nasdaq are unsourced — [chainscorelabs blog](https://chainscorelabs.com/blog/trading/best-matching-engine/nasdaq-matching-engine-architecture)

### Inferences
- The universal pattern is: partition = symbol group, with one totally ordered input per partition and one logical matcher, plus a hot standby replica. T7's rule that "the matching priority is assigned when read into the matching engine", together with "no batching takes place" (see §5), strongly implies a single consumer thread per partition matcher. Per-partition sequence numbers at LSE (App ID) and NYSE (System ID / TXN channel) imply the same thing.
- Partition counts are small, from 3 (LSE) to tens (T7 20+, CME around 19), and much smaller than the number of instruments. Each partition holds many books.
- There is no total order across partitions at any venue. LSE mass cancel is fanned out per partition, and clients must recover per partition. Nigito notes that cross-symbol atomic risk checks are harder to enforce once matching is split.

### Gaps
- Actual OS thread counts per partition (T7, Millennium, Pillar, Globex) are not published.
- Current T7 partition counts (post-2018) and current Pillar System ID counts were not verified.
- Nasdaq INET partitioning: only Nigito's hedged "eight threads" remark.

---

## 2. What sits between gateway and matcher? Internal transport; single producer or many?

### Takeaway
At T7 the matcher has a small number of producers. Each partition has exactly one low-latency PS gateway, which is a FIFO single producer, plus several low-frequency gateways. All of them feed the matcher over Infiniband messaging middleware, and the matcher is the merge and sequencing point. In the classic Island/INET-style "sequencer architecture", gateways multicast to one sequencer/matcher process, which stamps a global sequence number. Every downstream component (drop copies, market data, standby matcher) consumes that ordered output stream. IEX inserts an explicit sequencer between the client gateway and the matching engines.

### Cited Findings
- T7: "Each partition has only one partition-specific (PS) gateway assigned to it. This gateway operates in first-in first-out (FIFO) mode. Thus the reception sequence of the PS gateway determines the sequence of matching (based on the time-stamp of the first bit…)". Six (later four) LF gateways give access to all partitions — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- T7: "Inbound ordering is preserved within all messages from one PS gateway between the messages sent from each LF/PS gateway to one matching engine (=partition)." This means per-producer FIFO, merged in the matcher — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- T7: "T7 internal communication between its core components is based on Confinity Low Latency Messaging using an Infiniband network" — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- T7: gateways perform "all validations that do not need the knowledge of the order book or market state" — [search summary of Eurex deck](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- T7 multi-producer race: in microbursts "requests sent via a lightly loaded LF gateway may overtake those that queue in the PS gateway… at around queue position 20-25". LF base latency is 80 to 90 µs higher — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- T7 moved to one PS gateway per partition in January to April 2018 because "latency jitter on parallel inbound paths has incentivized multiplicity", meaning members sent the same order through several gateways. FIFO processing plus a single low-latency entry point "led to a sizable reduction of multiplicity" — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- Jane Street JX: ports (gateways) speak FIX/TCP to clients and talk to the engine over internal UDP multicast. Each port has "one unacknowledged transaction in flight". The engine's output is multicast to all consumers with a global sequence number. Retransmitter servers fill gaps — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Nigito: some exchanges "have just a sequencer piece that does no matching that really just determines the order", and "sidecar pieces are the ones that are actually determining whether matches do indeed happen". He calls multicast "universal at this stage". Island added its own sequencing and retransmission on top of multicast — [Signals & Threads (2020)](https://signalsandthreads.com/multicast-and-the-markets/)
- IEX (c.2016): messages pass the coil "then the client gateway and then a sequencer and head towards IEX's matching engines". The sequencer input is larger because of an "Active-Active" design — [Business Insider (c.2016, may be outdated)](https://www.businessinsider.in/Why-Americas-newest-stock-exchange-is-preparing-for-failure/articleshow/53903329.cms)
- CME: one Market Segment Gateway per market segment, with sequence streams keyed by session ID plus Market Segment ID — [CME iLink Architecture wiki](https://cmegroupclientsite.atlassian.net/wiki/x/uwfAAg) (via search summary)

### Inferences
- T7's matcher input is effectively a multi-producer merge with one dominant producer (the PS gateway) and a few LF producers. The "queue" in front of the matcher is mostly the PS gateway's FIFO. This is roughly an MPSC queue across a network.
- The INET/JX family takes the opposite approach. The sequencer (often the matcher itself) is the single writer of a sequenced multicast log, MoldUDP64-like with retransmitters. All replicas consume that log, so the matcher's input is a single ordered stream.
- No public evidence shows shared-memory queues between gateway and matcher at these venues. Gateways run on separate hosts at T7 (Skylake gateways vs Haswell matchers) and at IEX. JX ports often run on the same machine as the engine (see §3).

### Gaps
- Nasdaq's internal bus (whether it uses a MoldUDP-style sequenced multicast internally) is not publicly documented. Only Nigito's descriptions, which are hedged and historical, cover it.
- Millennium internal middleware, NYSE Pillar internal transport, and CME internal transport are undocumented.
- I found no current IEX engineering source confirming whether the 2016 sequencer and active-active design still holds.

---

## 3. Does any venue combine gateway and matching on one thread or host? Is any matching done on FPGAs?

### Takeaway
At Jane Street's JX, gateway "ports" are separate processes, typically on the same x86 machine as the matching engine. The regulated exchanges with documentation (T7, IEX) put gateways on separate servers. I found no source documenting FPGA matching at any of these venues. Documented acceleration is kernel-bypass NICs (Solarflare Onload at T7), cut-through switches, a real-time Linux kernel, and Infiniband.

### Cited Findings
- JX: ports are "typically running as separate processes on the same machine", and the whole market runs on "a single prototypical x86 machine" — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- T7 hardware (2018): Haswell E5-2667 v3 for matchers and market data publishers, Skylake Gold 6144 for PS gateways. Red Hat 6.9 with a real-time kernel on all core components. Solarflare EnterpriseOnload on participant-facing NICs "to bypass the kernel TCP stack". Cisco Nexus 3548x cut-through switches in "warp mode" with ±4 ns jitter. Cross-connect lengths normalised to ±5 ns — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- Nasdaq and AWS co-developed an Outpost "specifically optimized to run ultra-low-latency workloads for capital markets" — [search summary of Nasdaq/AWS material](https://www.nextplatform.com/cloud/2021/12/07/nasdaqs-cloudy-outlook-for-global-market-technologies/1645819)
- CME/Google: Dallas testing from July 2026 includes "hardware accelerators", with "GLink ULL-Dallas and the U4C Bare Metal instances" as the lowest-latency access. The details are not public — [CME notice May 2026 (via search summary)](https://www.cmegroup.com/notices/electronic-trading/2026/05/20260511.html)

### Inferences
- Because deterministic replication needs a clean software state machine, the matcher stays in software everywhere. FPGAs, where used, sit in the network, timestamping or risk layer (T7 uses hardware timestamps on taps).

### Gaps
- I found no evidence of FPGA matching, or of documented FPGA pre-trade risk inside the exchange, at any of the named venues.
- No venue publishes CPU pinning or busy-polling details, although the real-time kernel and Onload at T7 are consistent with both.

---

## 4. Published latencies and throughput

### Takeaway
Exchange-internal round-trips are tens of microseconds, and pure matcher compute is single-digit microseconds. Per-partition sustained throughput is on the order of 100k to 200k messages/s (T7 measured about 140 per ms at the matcher; LSE claims 100k orders/s per partition). Nasdaq claims about 3M messages/s per matching server on AWS Outposts.

### Cited Findings
- T7 (Eurex futures, PS gateway, 2018): median t3a→t4a round-trip 52.671 µs. Gateway request 7.9 µs, gateway→matcher 2.6 µs. LF gateways add 82 to 91 µs on the inbound path. Release 6.1 (June 2018) cut median PS latency to under 52 µs — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- T7 microburst (FESX, 18 June 2018): "Typical throughput rates (1/ms) are 8000 at t_3n [network arrival], ~170 at t_3' [gateway out], 140 at t_7 [start matching] and 150 at t_4." Bursts that exceed capacity cause queueing — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- Nasdaq (MRX on AWS Outposts, about 2023): "end-to-end order-to-trade process occurs in 20 microseconds or less". A later release cites a 10% round-trip improvement and "low double-digit microseconds". "Each of its matching servers process three million messages per second" — [Nasdaq IR release (403 on fetch; via search summary)](https://ir.nasdaq.com/node/105581); [Nasdaq MRX migration lessons](https://www.nasdaq.com/articles/making-the-move:-key-lessons-from-nasdaq-mrx-cloud-migration)
- Nasdaq platform marketing: "more than one million messages per second at sub-40 microsecond speeds" (circa 2012). Genium INET is quoted at more than 100k (Celent) or 200k (Risk.net) orders/s at sub-40 µs average. A-Team says the US Nasdaq market runs proprietary "INET", not Genium INET. SGX's Genium INET was quoted under 90 µs door-to-door — [nasdaqtrader INET](https://www.nasdaqtrader.com/snippets/inet2.html); [Risk.net](https://www.risk.net/technology/6142511/trading-systems-ficc-nasdaq); [A-Team](https://a-teaminsight.com/blog/sgx-reaches-for-lower-latency) (these sources conflict on naming)
- NYSE Pillar order-entry gateway latency, Q2 2026 (excluding about 10 µs of edge network): NYSE BIN median 33 µs, P99.9 7,820 µs. NYSE Texas BIN median 20 µs. FIX medians about 26 to 80 µs — [NYSE Pillar page (via search summary)](https://www.nyse.com/pillar)
- LSE Millennium: under 30 µs end-to-end gateway latency, 100k orders/s per partition (vendor claim) — [LSEG fact sheet](https://www.lseg.com/content/dam/lseg/en_us/documents/fact-sheets/lseg-markets-technology-exchange-fact-sheet.pdf)
- IEX: about 350 µs deliberate delay from about 44 miles of coiled fiber (38 miles before the 2024 data-centre move) — [IEX technology](https://www.iex.io/technology)
- JX: components handle "500k/sec range with latencies in the single-digit microseconds". US equities peak is "about 3 million messages per second". About 30% of time went on one cache-missing array dereference — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- CME on Google Cloud: initial testing showed "faster round-trip times", with no figures. The Aurora cloud region and colo are targeted for client testing in mid-2027, with migration from late 2027 (livestock first). The interim Dallas move is no longer needed. Dallas is DR, open for testing since June 2026 — [Markets Media, 13 Oct 2026](https://www.marketsmedia.com/cme-accelerates-progress-on-migrating-markets-to-the-cloud/); [CME press release 12 Oct 2026](https://www.cmegroup.com/media-room/press-releases/2026/10/12/cme_group_announcescloudmigrationmilestones.html)

### Inferences
- T7's measured matcher service rate of about 140 to 170 messages per ms per partition (2018 hardware), against burst arrivals of 8,000 per ms at the network, shows that a matcher's input queue absorbs bursts roughly 50 times its service rate. Queueing in front of a single-threaded matcher dominates tail latency, which explains NYSE's P99.9 of about 7.8 ms against a 33 µs median.

### Gaps
- No post-2018 T7 latency breakdown was obtained (the 2019 latency roadmap PDF returned 404).
- No CME matcher latency figures were found.

---

## 5. Anything published on batching or look-ahead in matcher input

### Takeaway
Deutsche Börse is the only exchange that explicitly documents this, and it says no batching happens. Each order or quote is processed atomically, in arrival order, even when others are waiting. Jane Street JX reads the "next batch of messages" only to issue memory prefetches. That is a micro-architectural look-ahead, not a semantic batch.

### Cited Findings
- T7: "In case that during this phase several new orders/quotes transactions arrive at the core matching component the processing remains unchanged, i.e. no batching takes place." Downstream messages (non-EOBI market data, listener broadcasts, trade confirmations) are produced on separate servers, "hence the order of the resulting messages from these servers is not deterministic" — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- T7 response ordering: first the direct response, then fast execution info. EOBI market data usually goes out before the gateway sends the response — [Eurex PDF, 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf?)
- JX: the talk mentions reading "the next batch of messages" and prefetching their memory. Profiling showed the order-index dereference cache miss costing about 30%. Parallelism within a machine is mostly about overlapping memory fetches — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)

### Inferences
- A matcher can legally drain its input in batches for I/O or prefetch efficiency, as long as it applies each message sequentially and atomically. That is the T7 semantics. Semantic batching (as in frequent batch auctions) is not used by any of these continuous-market venues. IEX's delay is a fixed latency, not batching.

### Gaps
- No public statements were found from Nasdaq, NYSE, CME or LSEG on matcher input batching or prefetch.

---

## 6. The "sequencer architecture" pattern and how it shapes the matcher's input

### Takeaway
The core idea is a single process, per partition, that assigns a global sequence number to every input. It does minimal work and publishes a sequenced multicast stream. All other components are deterministic state machines replaying that stream: the matcher (when it is separate from the sequencer), the hot standby, drop copy, market data and risk. This gives the matcher a single-producer, totally ordered, replayable input. It also makes failover and audit straightforward, at the cost of requiring all state changes, including timers, to flow through the sequence.

### Cited Findings
- "Anything a client will act on must come from the global ordered stream". Cancel rejects are sequenced too. Per-topic sequence numbers work as optimistic locks — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- The passive matching engine listens to the primary's output, not to the ports, and runs "the identical code". It regenerates any messages lost if the primary crashes mid-transaction. Failover is operator-driven, and Nigito knows of no exchange that uses Paxos because of the extra round trip — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Rebuilding any app by replay "inside of 30 seconds, or a minute" removes the need for state transfer. The downside is discipline: no state changes from timers or threads. Timed cancels ("Cancel Fairy") and auctions run outside the engine and inject messages through the sequence — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Partitioning has costs. Each partition needs its own sequence space, and cross-symbol atomic risk limits get harder — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Island lineage: early Island ran "thousands of machines that were mostly idle". Nigito's rule of thumb is that a component you "can't rewrite… correctly and perfectly in a weekend" is too complex — [Signals & Threads (2020)](https://signalsandthreads.com/multicast-and-the-markets/)
- Mapping onto the venues: T7's matcher is its own sequencing point, and downstream persistency and market data run on separate servers. LSE and NYSE publish per-partition sequence streams. IEX has an explicit separate sequencer — sources above.

### Inferences
- For a matching-engine design, the pattern implies three things. First, the matcher consumes one ordered stream per partition, with no locks and no MPMC. Second, any fan-in from many gateways happens before the matcher, either in a sequencer or in a FIFO merge at the NIC or middleware. Third, the matcher stays single-threaded and deterministic so replicas stay bit-identical.

### Gaps
- No primary Aquis write-up was found within the tool budget. The QCon SF Nov 2025 "How to build an exchange" talk ([QCon](https://qconsf.com/presentation/nov2025/how-build-exchange)) and the InfoQ "exchange systems cloud" talk were not reviewed.
- Sources are dated: T7 2018, Business Insider c.2016, Nigito 2017 to 2020. The architectures may have changed.
