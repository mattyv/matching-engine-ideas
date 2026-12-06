# Fault tolerance for a single-threaded deterministic matching engine: replication models and failover edge cases

Context: a research engine where a separate receiver process writes a memory-mapped shared-memory SPSC ring that is also the journal, feeding a single-threaded deterministic matcher. Notes are current as of 5 Dec 2026. Each source carries its own date. Aeron defaults come from the `master` branch of aeron-io/aeron, fetched on 5 Dec 2026.

## Q1. Replication models (SMR, primary-backup replaying output, Raft/Aeron Cluster, LMAX, Chronicle, hot-hot / hot-warm / cold) and replay time

### Takeaway
All of the production designs found are forms of state machine replication (SMR). Every replica applies the same totally ordered input with deterministic code. The designs differ in three ways:
- **Where the total order comes from:** a leader's journal and multicast (LMAX), the primary engine's sequenced output (Jane Street JX), or a Raft-committed log (Aeron Cluster).
- **Whether input is made durable or replicated before the business logic runs:** LMAX gates on it, and Aeron Cluster processes only committed entries.
- **Whether failover is automatic:** Aeron and LMAX fail over automatically on heartbeat loss. JX fails over manually, by an operator.

Cold restart from a snapshot plus journal replay is cheap if the state is small. LMAX reports under a minute to replay a day of journals.

### Cited Findings

**Theory: SMR (Schneider 1990, ACM Computing Surveys 22(4))**
- A state machine is defined semantically: "Outputs of a state machine are completely determined by the sequence of requests it processes, independent of time and any other activity in a system." — [Schneider 1990](https://pdos.csail.mit.edu/archive/6.824-2007/papers/schneider-rsm.pdf)
- "Replica Coordination. All replicas receive and process the same sequence of requests." This splits into two requirements. **Agreement:** "Every non-faulty state machine replica receives every request." **Order:** "Every non-faulty state machine replica processes the requests it receives in the same relative order." — [Schneider 1990](https://pdos.csail.mit.edu/archive/6.824-2007/papers/schneider-rsm.pdf)
- Ensemble size depends on the failure model. Fail-stop failures need t+1 replicas, and the output of any one member can be used. Byzantine failures need 2t+1 replicas with majority voting on output. — [Schneider 1990](https://pdos.csail.mit.edu/archive/6.824-2007/papers/schneider-rsm.pdf)
- Schneider's ordering rules O1 and O2: requests from a single client are processed in the order issued, and causally related requests are processed in causal order. — [Schneider 1990](https://courses.csail.mit.edu/6.895/fall02/papers/Schneider/p299-schneider.pdf)
- FLP: no deterministic protocol can implement agreement in a fully asynchronous system with even one processor that fails by halting. In practice, systems rely on timeouts (partial synchrony). — [Schneider 1990](https://pdos.csail.mit.edu/archive/6.824-2007/papers/schneider-rsm.pdf)

**LMAX (Fowler article, 12 Jul 2011)**
- The input journal is on the file system, not a database. "They stream the events onto the disk." — [Fowler, The LMAX Architecture](https://martinfowler.com/articles/lmax.html)
- Only the leader node listens to input and runs a replicator. "The replicator broadcasts the input events to the follower nodes." All communication uses IP multicast. "The leader node provides a deterministic sequence for the rest of the processing." — [Fowler](https://martinfowler.com/articles/lmax.html)
- The journaller, replicator and unmarshaller run before the business logic: "All of them need to be done before the Business Logic Processor works on a message." Each node has its own input disruptor, journal and unmarshaller. — [Fowler](https://martinfowler.com/articles/lmax.html)
- Snapshots and replay: "They take a snapshot every night during periods of low activity." Restarting the JVM, loading the snapshot and "replaying a days worth of journals" takes "less than a minute." — [Fowler](https://martinfowler.com/articles/lmax.html)
- Hot-hot business logic. LMAX runs "two Business Logic Processors in its main data center and a third at a disaster recovery site." "Each input event is processed by multiple processors, but all but one processor has its output ignored." They "can switch between processors in a matter of micro-seconds." — [Fowler, footnote 6](https://martinfowler.com/articles/lmax.html)
- Leader failure is detected when its "lack of heartbeat will be noticed." Another node "becomes leader, starts processing input events, and starts its replicator." The article gives no details of the election protocol. — [Fowler](https://martinfowler.com/articles/lmax.html)
- Output events are not journalled. Doing so is "possible" but "isn't worthwhile." — [Fowler, footnote 12](https://martinfowler.com/articles/lmax.html)

**Jane Street JX (Brian Nigito, "How to Build an Exchange"; no date on the page)**
- The whole market runs in a single matching engine process on one x86 machine. Everything visible to clients "has to essentially come from that global totally ordered stream of messages." — [Jane Street tech talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Internal traffic is UDP multicast. Retransmitter servers record every message. A retransmitter that misses a sequence number asks its peers first, then the matching engine, which keeps an in-memory copy of its output. — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)
- The passive (secondary) engine listens to the primary's output, not to the ports, because UDP arrival order at the ports isn't guaranteed. It runs identical code and so regenerates the same messages, and it "ignores those messages from the publisher ID," meaning its own output. Failover is manual: "an operator switches over to this one." — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Paxos-style consensus was rejected as "pretty complicated," and it involves "an extra round trip and a hop." The speaker knew of no exchanges using it and called the JX design "a little brittle." — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)
- JX components handle about 500k msgs/s at single-digit-microsecond latency, which "helped the team build a replicated system that is both simple and robust." The system is "designed from the ground up around state machine replication." — [Jane Street talk page](https://www.janestreet.com/tech-talks/building-an-exchange/); [MIT CSAIL listing](https://www.csail.mit.edu/node/12857)

**Aeron Cluster (Raft)**
- It implements Raft for log replication and leader election, and Aeron Archive persists the log. It stays available while "(n / 2) + 1" nodes are up. — [Aeron Cluster Tutorial wiki](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial)
- Election states seen in its logs include CANVASS, NOMINATE, CANDIDATE_BALLOT and LEADER_READY. Followers "timeout after not receiving a heartbeat from the leader before deciding to elect a new one." — [Cluster Tutorial](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial)
- Default timings in `ConsensusModule.java` (master):

  | Setting | Default |
  |---|---|
  | `LEADER_HEARTBEAT_TIMEOUT_DEFAULT_NS` | 10 s |
  | `LEADER_HEARTBEAT_INTERVAL_DEFAULT_NS` (heartbeat sent "if the log is not progressing") | 200 ms |
  | `ELECTION_TIMEOUT_DEFAULT_NS` (candidate fails without a majority) | 1 s |
  | `ELECTION_STATUS_INTERVAL_DEFAULT_NS` | 100 ms |
  | `STARTUP_CANVASS_TIMEOUT_DEFAULT_NS` | 60 s |
  | `SESSION_TIMEOUT_DEFAULT_NS` | 10 s |

  — [aeron ConsensusModule.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/ConsensusModule.java)
- Raft itself recommends "a conservative election timeout such as 150–300ms." With 12–24 ms timeouts, leader election took 35 ms on average (worst case 152 ms). Going lower violates Raft's timing requirement. — [Raft paper (Ongaro & Ousterhout 2014)](https://raft.github.io/raft.pdf)
- Raft's Leader Completeness property: a committed entry is present in the logs of all later leaders. Term numbers detect stale leaders. A lagging follower catches up through AppendEntries, or through InstallSnapshot if the leader has compacted the log. — [Raft paper](https://raft.github.io/raft.pdf)
- Raft paper implementation note: copy-on-write `fork()` can produce an in-memory snapshot of the whole state machine without blocking. — [Raft paper](https://raft.github.io/raft.pdf)
- Aeron snapshots: `onTakeSnapshot` writes state to a publication, and `onStart` loads the latest snapshot image. A node then replays the log from that point "before input messages are received, either from log replay or live from a client." The tutorial says snapshot frequency trades off against recovery time, for example "every 30 minutes." — [Cluster Tutorial](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial)
- Aeron's community source walkthrough (2025-12-08, Aeron 1.48.x) names follower catch-up election states FOLLOWER_CATCHUP_AWAIT and FOLLOWER_CATCHUP, in which a follower receives replay from the leader. This is a secondary source that I did not verify against the source code. — [cluster-code-reading](https://cluster-code-reading.pages.dev)
- Adaptive measured Hydra, their Raft-on-Aeron platform, on 1 Oct 2020. The figures are 99.99th-percentile round trips at 100k round trips/s with 100-byte messages:

  | Setup | Round trip |
  |---|---|
  | Non-clustered, bare metal | 50 µs |
  | Non-clustered, bare metal with kernel bypass | 23 µs |
  | 3-node cluster, bare metal | 175 µs |
  | 3-node cluster, bare metal with kernel bypass | 73 µs |

  — [Adaptive blog, Zachary Bray](https://weareadaptive.com/2020/10/01/building-fault-tolerant-low-latency-exchanges/)
- Hydra's monitoring prevents a diverged follower from becoming leader and raises an alert. — [Adaptive Hydra part IV, Jun 2020](https://weareadaptive.com/trading-resources/blog/accelerating-trading-system-development-aeron-hydra-platform-adaptive-part-iv/) (from a search snippet; I did not fetch the page)

**Chronicle**
- Chronicle Queue Enterprise replication can run with or without acknowledgement, set by `ReplicatedQueueCfg.acknowledge`; the default is non-acknowledged. A tailer can be set with `readAfterReplicaAcknowledged(true)` so it reads only entries a replica has acknowledged. — [Chronicle Queue replication.adoc](https://www.github.com/OpenHFT/Chronicle-Queue/blob/ea/docs/replication.adoc) (from a search snippet)
- Chronicle FIX failover: the acceptor's outgoing messages and sequence numbers are logged to a Chronicle Queue and replicated to a secondary acceptor. A strategy controls whether the primary waits for the secondary's acknowledgement before sending to the counterparty:
  - `NEVER_TIMES_OUT` "doesn't wait" and risks losing messages.
  - `WAIT_FOREVER_FOR_REPLICA_ACK` "guarantees consistency" at the cost of availability.

  After failover the secondary continues "from the same state as it did with the primary." — [foojay, F. Goudarzi, 7 Apr 2023](https://foojay.io/today/chronicle-fix-designed-not-to-skip-a-message-even-if-your-data-centre-fails/)
- A Chronicle vendor piece claims acknowledged replication is quicker than disk sync for similar guarantees, and suggests adding a disk sync at business-risk thresholds. — [DZone/foojay "Comparing approaches to durability"](https://dzone.com/articles/comparing-approaches-to-durability-in-low-latency) (from a search snippet; vendor-authored)

**Venue behaviour**
- At Cboe, if a matching engine or order handler fails during an opening, closing or halt auction, the default is to "cancel all orders back to Members." IPO auctions persist orders by default. These are per-session settings. — [Cboe auction contingency: order persistence](https://www.cboe.com/document/tech-spec/content/technical-specifications/cboe-titanium-u.s.-equities-auction-process/auction-contingency-plans/order-persistence)

### Inferences
- The models form a spectrum, ordered by where the order point and the durability point sit relative to the matcher:
  1. **Cold:** snapshot plus local journal replay. RTO is the replay time; RPO is whatever the journal had not yet made durable.
  2. **Hot-warm / primary-backup on output:** JX. The backup's input is the primary's sequenced output, so the backup can never be ahead of what clients saw. Anything the primary sequenced but never multicast is lost along with the primary. That is fine, because nobody saw it.
  3. **Hot-hot on replicated input:** LMAX. Several live matchers process the same input, one output is selected, and the switch takes microseconds.
  4. **Consensus log:** Aeron/Raft. An input is applied only after a majority commits it. This costs one replication round trip per message (about 50 µs extra at p99.99 in Adaptive's numbers), and failover is automatic and safe.
- The proposed architecture has one receiver writing an SPSC ring that is both journal and order point, so the receiver is the sequencer. To add a standby you need one of two things:
  - **(a)** Replicate the ring bytes to a second host before, or while, the matcher consumes them. This is the LMAX model, with the receiver/replicator gating the matcher.
  - **(b)** Publish the matcher's sequenced output and have a standby re-derive state from it. This is the JX model. It only works if the output carries everything needed to rebuild state, including rejects; JX sequences cancel rejects for exactly this reason.
- Feeding each host's receiver from the same raw multicast without a single sequencer does **not** give the same order on both hosts (JX's stated reason for not doing it). A per-host receiver design needs an upstream sequencer that stamps a global sequence number on each message, or one host must act as leader and forward its ring order to the other.
- Replay time scales with message count and per-message cost. LMAX-class engines handle millions of messages per second, so replaying a trading day (tens to hundreds of millions of events) in under a minute is plausible. It does require the replay path to skip output I/O.

### Gaps
- Chronicle Services' failover and leader model: I found no primary documentation. Search turned up only Queue/FIX replication material.
- LMAX's exact election and "who is leader" mechanism, and how they pick which business logic processor's output is live, are not described beyond heartbeat loss.
- Aeron's default `newLeaderTimeoutNs` and `messageTimeoutNs` client values were not extracted.
- No published replay throughput figures for Aeron Cluster or JX were found.

## Q2. Determinism requirements and how engines handle time

### Takeaway
Anything not carried in the ordered input breaks determinism:
- wall-clock time
- unseeded randomness
- hash iteration order
- local timers
- configuration read from the environment
- by inference: uninitialised memory, platform-dependent floating point, and races

Engines fix this by putting a sequencer- or cluster-assigned timestamp into every logged message, and by turning timers, auctions and time-based cancels into messages in the ordered stream.

### Cited Findings
- Aeron Cluster: "Time, as timestamps, is provided by Aeron Cluster." Services must use that, not the system clock. `Cluster.time()` returns "Cluster time ... since 1 Jan 1970 UTC." — [Cluster Tutorial](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial); [Cluster.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/Cluster.java)
- Aeron on randomness: "Random numbers are best avoided or use a seed fixed in the initial state or via a message." On configuration: "Configuration changes should be pushed into the application logic via messages." On iteration: "Iterating over some types of collections, e.g. HashMaps" is a pitfall; use a known iteration order. — [Cluster Tutorial](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial)
- Aeron timers are scheduled with `scheduleTimer(correlationId, deadline)` against cluster time, and timer events are delivered to the service through `onTimerEvent`. The consensus module offers a timer wheel (default; 8 ms tick resolution) or a "sequence-preserving" priority-heap `TimerService`. — [ConsensusModule.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/ConsensusModule.java); [Cluster.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/service/Cluster.java)
- JX keeps time-based logic out of the engine. Timed cancels are handled by an external "Cancel Fairy" process that submits ordinary cancels. "You can't just act on the timer on that box"; state changes must be represented as messages. New engine versions are validated by replaying weeks of production input, plus fuzz testing. — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Adaptive: "Non-determinism occurs when a developer uses something that isn't the same across all nodes or isn't the same if we replay the log, for example, system time." Their mitigations are static analysis and runtime divergence monitoring. — [Adaptive, 1 Oct 2020](https://weareadaptive.com/2020/10/01/building-fault-tolerant-low-latency-exchanges/)
- LMAX: "The business logic is deterministic and very fast." The article does not say how time is sourced. — [Fowler](https://martinfowler.com/articles/lmax.html)
- Schneider defines determinism as output depending only on the request sequence, "independent of time." He orders requests with logical clocks, or with synchronized real-time clocks plus a stability test, rather than with local time. — [Schneider 1990](https://pdos.csail.mit.edu/archive/6.824-2007/papers/schneider-rsm.pdf)

### Inferences
These are engineering inferences; I found no single source that lists them.
- **Time:** the receiver should stamp each ring entry with its ingest timestamp. That stamp is the single source of "now" for the matcher (GTD expiry, auction uncross times, self-trade or throttle windows). The matcher must never call `clock_gettime` in business logic. Latency-measurement timestamps can be taken but must not influence decisions.
- **Timers and auctions:** the matcher can derive "timer fired" deterministically as "the first input whose timestamp is at or past the deadline." That makes timers fire late during quiet periods, so the receiver should inject periodic heartbeat/clock-tick messages into the ring (compare MoldUDP64's one-second heartbeats). The other option is an external scheduler, like JX's Cancel Fairy, that writes auction-start and expiry commands into the ring.
- **Other hazards:**
  - pointer-keyed or address-ordered containers, where ASLR changes iteration order
  - uninitialised padding written into the output or into snapshots
  - floating point: x87 vs SSE, FMA contraction, `-ffast-math`, different libm versions. Use integer ticks and lots.
  - reading environment, config or files mid-run
  - multithreaded helpers
  - a different binary or compiler between primary and standby. This makes binary version an explicit part of the replication contract (JX validates by replay).
- **Divergence detection:** periodically hash the state, or a running hash of the output stream, and emit it as a message so replicas can compare. Adaptive's divergence monitoring is the production precedent.

### Gaps
- No primary source found on LMAX's handling of time.
- No source found that explicitly discusses uninitialised memory or floating point in matching-engine determinism. The items above are inference.

## Q3. Edge cases at switchover

### Takeaway
The hard cases at switchover are:
- inputs a client sent that never reached the durable or replicated order point
- outputs emitted by the old primary that the new one regenerates or lacks
- gaps
- zombie primaries

The standard tools are:
- monotonic per-stream output sequence numbers, so that regenerated outputs are byte-identical and receivers deduplicate by sequence number
- client-supplied IDs, so retries are idempotent
- term or epoch numbers, which fence stale leaders
- sequence-number-based session recovery (FIX ResendRequest/GapFill, SoupBinTCP login with next sequence number, MoldUDP64 re-request)
- cancel-on-disconnect or cancel-on-failover policies
- for market data, snapshot or recovery channels and explicit channel resets

### Cited Findings

**In-flight and lost requests**
- Aeron: "when the leader fails some messages sent into the cluster can be lost," so "it is important for the client to track responses for its messages" and use timeouts. The client is expected to "automatically resume sending messages into the cluster and receiving responses." — [Cluster Tutorial](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial)
- How the Aeron client handles a leader change: on a NEW_LEADER egress event, `onNewLeader(clusterSessionId, leadershipTermId, leaderMemberId, ingressEndpoints)` moves the client to state AWAIT_NEW_LEADER_CONNECTION. The client stamps the new `leadershipTermId` into its session message header, and `newLeaderTimeoutNs` bounds the wait, after which "the cluster will be considered lost and the client will close." Egress is unicast to the session that sent the ingress. — [AeronCluster.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/client/AeronCluster.java); [Cluster Tutorial](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial)
- Raft on duplicate execution: if a leader "crashes after committing the log entry but before responding to the client, the client will retry the command with a new leader, causing it to be executed a second time." The fix is for clients to "assign unique serial numbers to every command." The state machine tracks the latest serial number and response per client and answers duplicates without re-executing them. — [Raft paper §8](https://raft.github.io/raft.pdf)
- Example of ClOrdID idempotency: zerohash rejects a replayed new-order that reuses a ClOrdID, including after a session reset triggers a resend. — [zerohash session management](https://docs.zerohash.com/reference/session-management-clob)
- JX ports allow only one unacknowledged transaction in flight per client, which simplifies rollback. Small socket buffers push back through TCP. — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)
- JX topic sequence numbers act as optimistic concurrency control. A proposal with a stale topic sequence is "dropped on the ground," and the proposer learns the outcome from the sequenced stream. — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)

**Output dedup and gaps**
- JX: on reconnect or failover, the client and port agree on the last sequence number seen, and the port resends what was missed. A replacement port rebuilds its state by replaying from a retransmitter. — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)
- LMAX: in hot-hot mode only one processor's output is used, so dedup is by selection rather than by downstream filtering. — [Fowler](https://martinfowler.com/articles/lmax.html)

**Fencing and split brain**
- Raft uses term numbers "to detect obsolete information such as stale leaders." A leader must check whether it has been deposed before serving reads, because leases "rely on timing for safety." — [Raft paper](https://raft.github.io/raft.pdf)
- Aeron fencing: ingress session messages carry `leadershipTermId`. A majority quorum means a partitioned old leader cannot commit. — [AeronCluster.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/client/AeronCluster.java); [Cluster Tutorial](https://github.com/real-logic/aeron/wiki/Cluster-Tutorial)
- JX avoids split brain by human-operated failover, at the cost of availability. — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)

**FIX session recovery**
- A ResendRequest asks the counterparty to retransmit a gap range. — [Kraken FIX ResendRequest](https://docs.kraken.com/exchange/api-reference/unified-fix/resend-request)
- Administrative messages (Logon, Logout, ResendRequest, Heartbeat, TestRequest, SequenceReset) are not resent and are replaced by a SequenceReset-GapFill. — [OnixS FIXT1.1 Message Recovery](https://www.onixs.biz/fix-dictionary/FIXT1.1/section_message_recovery.html)
- Consecutive administrative messages can be collapsed into one GapFill. "Sequence Reset - Reset ... is used only as a last resort, and always by human intervention." — [Cboe FIX spec](https://www.cboe.com/document/tech-spec/content/technical-specifications/cboe-titanium-u.s.-equities-fix-specification/implementation-notes/common-session-level-issues/financial-information-exchange-protocol--administrative-messages--sequence-reset-gap-fill)
- Retransmissions carry PossDupFlag(43)=Y. "the FIX session should be terminated if the incoming sequence number is less than expected and the PossDupFlag is not set." — [Cboe FIX message recovery](https://www.cboe.com/document/tech-spec/content/technical-specifications/cboe-titanium-u.s.-options-fix-specification/implementation-issues/common-session-level-issues/financial-information-exchange-protocol--session-protocol--message-recovery); [OnixS](https://www.onixs.biz/fix-dictionary/FIXT1.1/section_message_recovery.html)
- Venue variation:
  - Coinbase derivatives order entry answers a ResendRequest with a single GapFill and no retransmission, and resets sequences weekly.
  - Kraken resets FIX sessions daily at 22:00 UTC.

  — [Coinbase CDE FIX session](https://docs.cdp.coinbase.com/derivatives/fix/session); [Kraken](https://docs.kraken.com/exchange/api-reference/unified-fix/resend-request)

**SoupBinTCP (v3.00)**
- Sequenced Data Packets carry no explicit sequence number; "both client and server compute the sequence number locally by counting messages." A session's first message is always 1. After a broken connection the client logs in again with its Session and Requested Sequence Number, "guaranteed to always receive every sequenced message in order, despite TCP/IP connection failures." — [Nasdaq SoupBinTCP 3.00](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/soupbintcp.pdf)
- Client-to-server Unsequenced Data Packets "may be lost in the event of a socket failure. The higher-level protocol must be able to handle these lost messages." This is exactly the gateway-accepted-but-not-sequenced case. — [SoupBinTCP](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/soupbintcp.pdf)
- Heartbeats are sent in both directions if more than 1 s passes with no data. The server typically drops a silent client after 15 s. The End of Session packet `Z` means the client must log in to the new session ID. — [SoupBinTCP](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/soupbintcp.pdf)

**MoldUDP64 (v1.00)**
- Packet header: Session (10 bytes, alphanumeric), Sequence Number (8 bytes; sequence of the first message, later messages numbered implicitly) and Message Count (2 bytes). A count of 0 is a heartbeat (typically once per second, carrying the next expected sequence number). A count of 0xFFFF is end of session. — [Nasdaq MoldUDP64](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf)
- Gap recovery: the listener sends a Request Packet (session, first sequence, count) to a Re-request Server and gets the reply as unicast downstream packets. A reply holds only what fits in one UDP payload. Receivers abort if the session doesn't match the expected one. — [MoldUDP64](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf)

**Cancel-on-disconnect**
- Cboe members can enable cancel-on-disconnect per session, or keep only their auction orders alive through a disconnect. — [Cboe order persistence](https://www.cboe.com/document/tech-spec/content/technical-specifications/cboe-titanium-u.s.-equities-auction-process/auction-contingency-plans/order-persistence)
- Coinbase CDE applies cancel-on-disconnect to Day orders and not GTC, and only to the session that dropped. zerohash keeps it off by default. — [Coinbase CDE runbook](https://docs.cdp.coinbase.com/derivatives/introduction/runbook.md); [zerohash](https://docs.zerohash.com/reference/session-management-clob)

**Market data continuity (CME MDP 3.0)**
- A looping snapshot recovery feed carries tag 369 (last incremental sequence processed), so clients can align the snapshot with buffered incrementals. Iteration order is not guaranteed, so clients process a full loop. — [CME MDP3 Market Recovery](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/46732945)
- After a dual-component failure, CME sends a Channel Reset (entry type J). Clients must empty the affected books, and the per-instrument RptSeq restarts at 1. — [CME MDP3 Channel Reset](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/46924872/MDP+3.0+-+Channel+Reset)
- TCP replay exists for small gaps and is "not meant as a performance-based option." — [CME TCP Recovery](https://cmegroupclientsite.atlassian.net/wiki/x/QQdGGw)
- Kraken guidance: on reconnect, discard the local book and rebuild from the authoritative snapshot. — [Kraken reconnection guide](https://docs.kraken.com/exchange/guides/websockets/reconnection)

### Inferences
- **Not yet sequenced** (accepted by a gateway but not in the ring or journal): it is lost, and the gateway must not have acked it. The rule is: ack to the client only after the order has a sequence number. For hot standby, ack only after it is replicated too (as with Chronicle FIX's `WAIT_FOREVER_FOR_REPLICA_ACK`). The client then times out and resends with the same ClOrdID. The engine keeps a per-session last-ClOrdID or serial set, in the snapshotted deterministic state, and rejects duplicates.
- **Sequenced but not yet processed**: safe when the ring's contents survive or are replicated, because the standby will process it in the same order. This is why the replicated journal, not the matcher, must define the commit point.
- **Duplicate outputs**: because the matcher is deterministic, the standby regenerates the same (output-seq, payload) pairs. Downstream consumers (gateways, market data publisher, drop copy) keep a high-water mark per output stream and drop anything at or below it. JX ports and SoupBinTCP's "count messages" model both rely on this. The output sequence number must therefore be a deterministic function of the input sequence: no gaps from transient errors, and no I/O-dependent numbering.
- **Fencing a zombie primary** in a two-node, non-consensus design:
  - Put an epoch or term in every output and input message, and have consumers reject lower epochs.
  - Have the sequencer or receiver refuse writes from a matcher that has lost its lease.
  - Use an external arbiter or third witness, or STONITH/power fencing, to stop a dual-primary.

  Pure heartbeat-based two-node failover cannot tell a partition from a crash.
- **Gateway-held sessions**: gateways, not the matcher, should own FIX and Soup session sequence numbers and the resend store. That way a matcher failover is invisible to client sessions apart from latency, provided the gateway can replay from the output log. If the gateway itself fails over, it rebuilds from the output log (as JX ports do from retransmitters) or from a replicated session store (as with Chronicle FIX).
- **Market data**: the publisher should deduplicate by engine output sequence so its own feed sequence stays continuous across a matcher failover. If continuity can't be guaranteed, it should send an explicit channel reset and serve snapshots, as CME does.

### Gaps
- I did not retrieve the official FIX Trading Community session-layer specification, only exchange and vendor implementations of it.
- No public source found describing how LMAX deduplicates downstream after a switch, beyond "output ignored."
- No authoritative source found on fencing practice at specific exchanges. Fencing approaches beyond Raft terms are inference.

## Q4. Shared memory specifics: what survives a process crash vs a host crash, msync/fsync, persistent memory, replicating the ring

### Takeaway
A `MAP_SHARED` file-backed ring lives in the kernel page cache, so it survives a crash of the receiver or the matcher process (inference, consistent with the msync man page's account of how the kernel tracks dirty pages). It does not survive a kernel panic or power loss unless the pages have been written back with `msync(MS_SYNC)`/`fsync`. That costs milliseconds and so isn't done per message on the hot path.

Production systems therefore get durability mainly from replication to another host, and treat disk as asynchronous:
- Aeron Cluster's default file sync level is 0.
- Chronicle offers acknowledged replication, which their vendor writing promotes as a faster route to similar guarantees than disk sync.

### Cited Findings
- `msync` `MS_SYNC` "Requests an update and waits for it to complete." `MS_ASYNC` "Specifies that an update be scheduled, but the call returns immediately." Since Linux 2.6.19, "MS_ASYNC is in fact a no-op, since the kernel properly tracks dirty pages and flushes them to storage as necessary." Without msync there is no guarantee changes are written back before `munmap()`. — [msync(2) man page](https://man7.org/linux/man-pages/man2/msync.2.html)
- Aeron Cluster `aeron.cluster.file.sync.level`: 0 = normal writes (the default), 1 = sync file data, 2 = sync file data and metadata. — [ConsensusModule.java](https://github.com/aeron-io/aeron/blob/master/aeron-cluster/src/main/java/io/aeron/cluster/ConsensusModule.java)
- The Chronicle Queue replication tailer option `readAfterReplicaAcknowledged` lets a consumer process only entries a replica has acknowledged. This is the "gate the business logic on replication" pattern applied to an mmap'd queue. — [Chronicle Queue replication.adoc](https://www.github.com/OpenHFT/Chronicle-Queue/blob/ea/docs/replication.adoc) (from a search snippet)
- The LMAX precedent for gating: the journaller and replicator must finish before the business logic processor consumes a message. — [Fowler](https://martinfowler.com/articles/lmax.html)
- JX precedent for a per-host feed: a standby fed from raw multicast at the ports would see a different order. JX feeds the standby from the primary's sequenced output instead. — [Jane Street](https://www.janestreet.com/tech-talks/building-an-exchange/)

### Inferences
- **Process crash, matcher only:** the ring and its producer/consumer cursors persist in `/dev/shm` or the mapped file. A restarted matcher loads the last snapshot and re-reads the ring from the snapshot's input sequence. This needs the ring to keep entries back to the last snapshot, so as a journal it must be append-only or segment-rolling, not overwrite-on-wrap. Otherwise the snapshot interval is bounded by ring capacity.
- **Process crash, receiver:** a torn half-written entry is possible. Use a commit word or length that is published last with release ordering, plus a per-entry checksum, so the matcher never consumes a partial record and a restarted receiver can truncate the tail.
- **Host crash or power loss:** anything not msync'd or replicated off-host is lost. `/dev/shm` (tmpfs) loses everything even on a clean reboot. Options:
  - **(a)** A background `msync(MS_SYNC)` or `fdatasync` thread, giving bounded RPO but no hot-path cost.
  - **(b)** Synchronous replication of each entry to a second host's ring before the matcher consumes it, and before the gateway acks. RPO is 0 against a single-host failure; the cost is one network round trip (single-digit to tens of µs with kernel bypass, per the order of magnitude in Adaptive's figures).
  - **(c)** Persistent memory or CXL-attached persistence with cache-line flushes. Intel Optane DC PMem is, from background knowledge rather than a source fetched here, discontinued; verify before relying on it.
- **Hot standby topology:**
  - **Leader-forwarding:** the primary's receiver both writes its local ring and sends each sequenced entry, with its sequence number, to the standby's receiver. The standby writes it to its own ring, and its matcher runs hot. This is the LMAX replicator model.
  - **Upstream sequencer:** stamp a global sequence on each message, multicast it to both hosts' receivers, and have each receiver order by stamp and fill gaps from a retransmitter (as in JX or MoldUDP64). This needs the sequencer itself to be fault tolerant.
  - Raw independent multicast to both receivers, without a single sequencer, gives no ordering guarantee, so it is unsafe.
  - For automatic failover, put a third witness or a Raft group around the sequence/commit point (Aeron Cluster's role) rather than relying on heartbeat between two nodes.

### Gaps
- I found no authoritative source quantifying `msync(MS_SYNC)` latency on modern NVMe for small ring segments, or the page-cache-survives-process-crash guarantee stated explicitly. The latter is inference from mmap/page-cache semantics and the msync man page.
- Chronicle's documented guarantees for a Queue's mmap'd files on host crash (for example, whether it uses periodic sync) were not retrieved.
- No current (2026) primary source checked on the availability of persistent memory products.
