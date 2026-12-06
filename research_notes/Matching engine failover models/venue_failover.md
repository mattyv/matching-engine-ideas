# Matching engine failover models: what venues have published (as of 5 Dec 2026)

Scope note: exchange internals are proprietary. The documents that describe failover most fully are Deutsche Börse's T7 Incident Handling Guide (v5.7, 07-03-2025) and its "Insights into trading system dynamics" deck (2018), CME's client-systems wiki (MSGW failover), an SEC order (NYSE 2018), a CME patent (2006), and Cboe's matching-engine resiliency page. Everything else is gleaned from protocol specs, talks and press. Material that was already in `../Matching engine threading and queues/` (regulated_exchanges.md, lmax_disruptor_aeron.md) is only summarised here, with its sources re-cited.

Bottom line across venues: no regulated venue I found documents a *transparent*, zero-loss matcher failover to clients. The usual published model is a primary with a hot or warm standby **per partition or segment**. Takeover is automatic within a site, and the switch to a disaster recovery (DR) site is a manual business decision. On takeover there is a visible "market reset" or "technical pause": sessions may be dropped, non-persistent orders or quotes are cancelled, and market data restarts or refreshes with sequence resets.

---

## 1. Deutsche Börse T7 (Eurex / Xetra): partition failover, standby matchers, persistency

### Takeaway
T7 is the best-documented case. Each partition has a primary and a standby matcher (combined PS gateway/matcher process for HF markets), in different backend rooms. The matcher keeps order state in **non-persistent memory**. A separate, replicated **persistency layer** stores only actions not flagged non-persistent. On failover the standby **loads persistent orders from the persistency layer**: it does not replay the primary's input. The failover is explicitly "not transparent". It always produces a **Market Reset**: all non-persistent orders and quotes are deleted, HF sessions are disconnected, an order book restatement is sent, EOBI/EMDI restart from a new source IP, and order maintenance resumes after a 30 s (configurable) activation phase. A double failure needs manual restart, and the partition reopens in Halt and then an auction.

### Cited Findings
- Architecture: "The T7 trading system is operated in two redundant backend rooms. The primary and secondary partners of central processing components are always deployed in different rooms". Central components "have a standby partner that takes over immediately when the primary component fails", and for most of them this happens "transparently". The combined PS Gateway/Matcher and the market-data processes are named exceptions, as "non-transparent" failovers — [T7 Release 13.1 Incident Handling Guide v5.7, 07-03-2025](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- State model: "the T7 Matching Engine handles all incoming orders and the state of the orders in non-persistent memory. The persistency layer receives the modification and persists all actions not marked as non-persistent, e.g. modification to persistent orders" — [IHG v5.7](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- "A Matching Engine failover is not transparent but always implies a Market Reset. In case the primary Matching Engine fails, the secondary component will take over by loading the persistent orders from the persistency layer and trading continues after a Market Reset - all non-persistent orders and quotes are deleted." — [IHG v5.7 §3.4](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- Acks can be lost: actions "may have triggered a preliminary acknowledgement to the trading participant but may not have been persisted". Participants must resync from the restatement, because "there may have been order modifications, order cancels, order adds, or order executions acknowledged by the Matching Engine which did not reach the persistency layer and thus are not taken into consideration after a Market Reset" — [IHG v5.7 §3.4, §3.4.4](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- Legal finality: only trades on the Trade Broadcast (Trade Capture Reports) are binding. "Order or quote executions reported only via Execution Reports (or public market data) and not via Trade Capture Reports were not legally executed". After failover those orders are "either deleted (non-persistent orders) or become again part of the active orderbook for successfully persisted orders" — [IHG v5.7 §3.4.4](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- ETI message sequence on failover:
  1. ServiceAvailabilityBroadcast with MatchingEngineStatus=0, after which new messages are "rejected directly in the Gateway".
  2. TradingSessionEvent "102 = Market Reset" carrying RefApplLastMsgID ("message key of the last persisted application message").
  3. ExtendedOrderInformation with ExecRestatementReason "1 = Order Book Restatement".
  4. TradingSessionEvent "103 = End of Restatement".
  5. ServiceAvailability=1, then "Trading then continues".
  
  Product state is unchanged if it was Start of Day, Pre-Trading, Trading or Post-Trading. It goes to Halt if the product was Closing, or "under certain internal conditions e.g. failover takes very long" — [IHG v5.7 §3.4.1](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- Combined PS Gateway/Matcher (HF markets): a gateway failure "implies the simultaneous failure of the Matching Engine and vice versa". Failover "always implies a Market Reset and that active sessions connected to that combined PS Gateway/Matching Engine will be disconnected… After a timeout of 30 seconds (configurable) order maintenance will become available". HF sessions "must establish a new TCP/IP connection to the backup PS Gateway/Matching Engine before they can receive retransmissions". The system itself "will recognize the failure… and will activate the standby", so takeover is automatic. A public news message reads "Partition x: Gateway failover triggered, active PS Gateway has changed." — [IHG v5.7 §3.5](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- Market data: "Since EOBI and EMDI are sent out from the Matching Engine, both EOBI and EMDI will always restart following the Matching Engine fail-over. A change of source IP of the affected multicast streams will happen as the secondary takes over". After a restart, "the ApplSeqNum and MsgSeqNum in EOBI messages are both reset to 1" — [IHG v5.7 §3.4.2, §3.11](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- Persistency layer failover: the TradeManager (trade broadcast recovery) and ApplSeq (order-status broadcast recovery) services each have a standby partner. Failover of these "is completely transparent for all interfaces but sometimes duplicate or missing messages (gaps) might occur", and these are handled by ETI gap detection and retransmission plus duplicate detection. Gaps can occur on sequence-number streams but "will not happen for message key-based streams" — [IHG v5.7 §3.10](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- Double failure: "The T7 system is not prepared to automatically handle the simultaneous failure of primary and standby partner… require manual interception from T7 operations". A central-component failure (matcher, EMDI, MDI, EOBI, or persistency) stops trading on the partition, needs "manual intervention… and will take considerably longer than a few seconds as a restart of the Matching Engine is needed". On re-enable, products are in "Halt", non-persistent orders and quotes are deleted, and "trading continues with an auction" — [IHG v5.7 §2, §3.11](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- Processing-delay variant: if a matcher delay ends in a restart, the TradingSessionEvent carries "102 = Market Reset" instead of "105 = Service Resumed" — [IHG v5.7](https://www.eurex.com/resource/blob/4332366/80b23170afd5b8436329d742e39bb869/data/T7_-_Incident_Handling_Guide_v.5.7.pdf)
- 2018 deck, older PS-gateway-only failover:
  - "When a failure of a partition-specific gateway is detected, all sessions logged in via that gateway will be logged out and their orders and quotes are deleted". The standby is then activated.
  - Clients re-query the connection gateway to find the active PS gateway.
  - An "activation phase… set to 60 seconds" blocks order management "to allow Participants some time to evaluate the situation and re-login".
  - The diagram shows detection to standby activation in "< 20 sec", then the 60 s activation phase.
  - Active halves alternate sides: side A for even partitions, side B for odd.
  - Clients can send a test logon to the standby, which is rejected.
  - On the DR facility, all ETI sessions are throttled to 30 msg/s.
  
  — [Deutsche Börse "Insights into trading system dynamics", 2018](https://www.eurexchange.com/resource/blob/281834/ba7e2c5900f1069bc04f4785b15783eb/data/Insight-into-trading-system-dynamics.pdf)
- The same deck says that from Nov 2020 the matcher's downstream components (Persistency Layer, EMDI publisher, Trademanager) were consolidated onto single servers. I saw this only via a search summary — [Insights 2021-02 (Nodal-hosted)](https://www.nodalexchange.com/wp-content/uploads/Insights_202102.pdf)

### Inferences
- T7 is a **primary + standby with restore-from-persistent-store** design, not a lockstep or input-replay replica. A standby that replayed the same sequenced input would not need to delete non-persistent orders. The deliberate split between persistent and non-persistent orders and quotes, with quotes and lean orders not persisted, trades durability for latency, and failover exposes that trade-off to clients.
- RefApplLastMsgID plus the restatement amounts to a published "last durable point" protocol. Anything acked after that point is void, so the client reconciles. This is the opposite of the Jane Street/LMAX goal of making failover invisible.

### Gaps
- No published failover-time target for the matcher in the 2025 guide, beyond the 30 s configurable order-maintenance delay. The 2018 deck's "<20 s" covers PS gateway detection only.
- Whether the standby matcher runs warm (pre-loaded) or cold-loads from persistency at takeover is not stated. "Loading the persistent orders" suggests a load at takeover.
- No public post-mortem of a specific Eurex/Xetra matcher failover was found in this pass.

---

## 2. LSEG Millennium Exchange (London Stock Exchange)

### Takeaway
LSE documents primary and secondary **gateways**, plus a DR site (MIT601 "Guide to Trading Services Disaster Recovery", which I could not retrieve). Client guidance amounts to a reconnect policy: 3 tries to the primary gateway, then 3 to the secondary. LSE also documents partition-level suspension ("Matching Partition Suspended", reject 9998) and per-partition missed-message recovery. Cancel on disconnect (COD) is opt-in. The matcher's internal replication model is not published.

### Cited Findings
- "The system has been designed with fault tolerance and disaster recovery technology that ensures that trading should continue in the unlikely event of a process, gateway or site outage." On unexpected disconnect, clients follow the connectivity policy: "attempt to connect a maximum of three times to the primary gateway, with a minimum time out value of three seconds between attempts, before attempting to connect to the secondary gateway – and this should be retried a maximum of a further three times. After six failed connection attempts… contact London Stock Exchange" — [MIT203 Native Trading Gateway Issue 18, Aug 2024](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit203-native-trading-gateway-specification-issue-18.0.0.1.pdf)
- When a partition is unavailable:
  - The recovery gateway sends System Status per App ID (partition) with service unavailable.
  - In-flight Missed Message Requests get ResponseType=3.
  - On recovery, clients "resend the request for missed messages (preferably from the point of interruption)".
  - Order entry gets BusinessReject "9998… Matching Partition Suspended".
  - Sequence numbers are per partition (App ID) and not per client.
  
  — [MIT203 Issue 18](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit203-native-trading-gateway-specification-issue-18.0.0.1.pdf)
- Mass cancel on disconnect is configured per firm and marked per order (Auto Cancel). Cancelled orders come back as "Expired". It is best-effort: "does not guarantee that all outstanding marked orders will be successfully cancelled as executions that occur very near the time of disconnect may not be reported". Server-initiated disconnects trigger Auto Cancel on Logout, and client-side ones (e.g. heartbeat expiry) trigger Auto Cancel on Disconnect — [MIT203 §4.6](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit203-native-trading-gateway-specification-issue-18.0.0.1.pdf)
- MIT601 "Guide to Trading Services Disaster Recovery" is referenced as a companion document. MIT201 has a "Disaster recovery site" section — [MIT204 related docs list](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit204-post-trade-gateway-fix5.0-issue17.pdf); [MIT201](https://www.lseg.com/content/dam/lseg/en_us/documents/londonstockexchange-backup/mit201-guide-to-the-trading-system.pdf) (seen via search snippets only)
- Borsa Italiana (also Millennium) DR test guide: "Following the disaster recovery invocation, customer will be required to connect to the Secondary" data centre. This is a sister venue, so the wording may not match LSE exactly — [Borsa Italiana DR test session guide](https://www.borsaitaliana.it/borsaitaliana/gestione-mercati/comunicazionitecniche/guidetodisasterrecoverytestsession.pdf) (search snippet)
- 16 Aug 2019 outage: the open was delayed about 1 h 40 min. LSE attributed it to a "technical software configuration issue following an upgrade of functionality", not a cyber attack — [ITPro](https://www.itpro.com/security/cyber-security/354461/london-stock-exchange-outage-investigated-as-possible-cyber-attack); [Mondo Visione](https://mondovisione.com/news/london-stock-exchange-partition-1-and-2-open-delay-longest-outage-since-2011-2019816); [Bloomberg](https://www.bloomberg.com/news/articles/2019-08-16/london-stock-exchange-investigates-technical-trading-issue). The Mondo Visione headline indicates the delay affected **partitions 1 and 2**.

### Inferences
- The 2019 event looks like a common-mode software or configuration fault. A hot standby running the same build and configuration would not help, consistent with failover not being used.

### Gaps
- MIT601 content (DR invocation time, order state at DR site) was not retrieved, so I can't say whether resting orders survive a site failover at LSE.
- No public LSE technical post-mortem for 2019. I found no source for a "2 Nov 2020" LSE outage.

---

## 3. CME Globex: Market Segment Gateway (MSGW) failover, COD, Fault Tolerance; Falcon patent

### Takeaway
CME pairs each market segment's engine and gateway (MSGW) with a backup. Failover is exchange-initiated and automatic, with no announcement unless it is non-standard. Clients see:
- Business Rejects (380=138) during the switch.
- Cancellation of all resting mass quotes, and of COD-registered orders unless iLink "Fault Tolerance" is used.
- A 10 s "Technical Pause" (cancel-only), during which the MSGW replays unprocessed iLink messages and rejects all but cancels.
- A 10 s "Technical Pre-Open".

A 2006 CME patent describes a primary/backup match engine in which the backup processes the same inputs "behind, but in step with" the primary, with automatic takeover targeted at 7–10 s. For whole-site loss, CME's DR plan moves to a New York-area data centre, but in Nov 2025 CME chose **not** to invoke DR during a ~10–11 h cooling outage.

### Cited Findings
- MSGW failover:
  - "CME Globex initiates the failover", and GCC does not announce it because it is visible via MDP 3.0 and iLink. Only non-standard failovers are announced.
  - Business messages for the segment are rejected with 35=j, 380=138 ("internal technical error").
  - A futures engine failover halts all options on the associated options engine.
  - "All resting mass quotes are canceled". COD-registered orders are cancelled "unless Fault Tolerance is implemented".
  
  — [CME Client Systems Wiki: MSGW Failover Scenarios](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/714342429)
- Technical Pause: MDP Security Status 326=2, 327=6 ("Recovery in process"). Only cancels are allowed. It lasts "currently 10 seconds, and configurable". "After the pause, MSGW replays iLink messages that weren't processed during the failover", and these are rejected except cancels. A Technical Pre-Open of 10 s follows (326=21), which disallows FAK/FOK/Market orders. A failed backup MSGW does not affect the primary — [CME wiki MSGW Failover](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/714342429)
- COD: hard disconnects or exchange-detected lost connectivity trigger COD for registered sessions. Logons with Fault Tolerance do not trigger COD. Graceful Terminate does not trigger COD — [CME wiki: Cancel on Disconnect](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457216487/Cancel+on+Disconnect); [iLink BrokerTec](https://cmegroupclientsite.atlassian.net/wiki/display/EPICSANDBOX/iLink+Binary+Order+Entry+-+BrokerTec+Markets) (via search summary)
- CME patent US7434096 "Match server for a financial exchange having fault tolerant operation" (assignee Chicago Mercantile Exchange; priority 11 Aug 2006), plus family 7694170/7992034/8392749/8762767/9336087:
  - "the backup instance … is always processing behind, but in step with, the primary instance". Inputs are buffered and released to the backup once the primary has produced output for a later input.
  - The primary completes an ACID DB transaction before emitting output.
  - Backup outputs are compared with primary outputs, and mismatches go to failure detection.
  - Takeover is automatic, triggered by an output timeout, a heartbeat input, or a mismatch.
  - To fence a "run-away primary", the backup writes blocking data to the DB so that the old primary hits constraint violations.
  - On takeover, the new primary requests missed input IDs, and old-run orders and trades move to "Failover" tables.
  - Target "7-10 seconds", aiming for "no apparent interruption of service". Post-failover duplicates are marked possible-duplicate.
  
  Ties to the Falcon engine come from search snippets — [Google Patents US7434096B2](https://patents.google.com/patent/US7434096B2/en)
- Nov 27 2025: a chiller plant failure at CyrusOne CHI1 (Aurora, IL) halted CME markets for ~10–11 h (sources differ). "CME's disaster recovery plan calls for a move to a data center in the New York area, but the exchange opted against switching to a backup facility because the information it had pointed to a brief outage" (anonymous source). CyrusOne first notified clients at 4:19 a.m. CT — [TechRepublic](https://www.techrepublic.com/article/news-global-futures-cme-data-center-cooling-failure/); [Bloomberg 30 Nov 2025](https://www.bloomberg.com/news/articles/2025-11-30/cme-s-data-center-adds-more-cooling-after-outage-cyrusone-says); [Fortune](https://fortune.com/2025/11/30/cme-outage-financial-markets-data-center-cyrusone-aurora-illinois/); [Bloomberg Government](https://news.bgov.com/capital-markets/cme-data-center-woes-started-12-hours-before-the-market-opened)

### Inferences
- In-site MSGW failover is automatic and takes seconds. **Site** failover (DR) is a manual business decision with a high bar, and in 2025 it was judged worse than waiting.
- Replaying unprocessed iLink messages and then rejecting everything except cancels is a deliberate safety choice. It tells clients which messages were in flight without executing stale intent.
- The patent is from 2006. Today's Globex internals (and the move to Google Cloud) may differ, so treat it as design lineage, not current fact.

### Gaps
- No published MSGW failover time. The wiki gives only pause durations. Whether non-COD resting orders survive is implied (only COD and mass quotes are named as cancelled) but not explicitly stated.
- I found no CME post-mortem document for Nov 2025 beyond press.

---

## 4. NYSE Pillar

### Takeaway
NYSE publishes client-facing behaviour, not internals. If a matching engine "enters an unexpected state", the **Pillar Risk Mitigation** process cancels all live orders on that engine (reason 168), including GTC and auction-only orders. The engine then runs an **automatic recovery** during which new orders are rejected (reason 76 "System not available"). Market data sends Symbol Clear and then a full state refresh after matcher or publisher failover. Sessions are configured with primary-site and DR-site IP pairs. The SEC's 2018 order documents NYSE's DR topology: primary in Mahwah, backups in Chicago, and in 2015–16 NYSE relied on the **Arca** backup platform rather than an NYSE one.

### Cited Findings
- "In the event a matching engine enters an unexpected state, the Pillar Risk Mitigation process will be triggered". Users receive unsolicited cancels on all live orders on the impacted engine (incl. GTC, MOO, LOO, MOC, LOC) with reason "168 – Pillar Risk Mitigation". The engine "will initiate an automatic recovery during which period new orders will be rejected with… '76 – System not available'". Afterwards, users must resubmit MOO/LOO/MOC/LOC — [NYSE Pillar Gateway FIX Protocol Specification](https://www.nyse.com/publicdocs/nyse/NYSE_Pillar_Gateway_FIX_Protocol_Specification.pdf); [Pillar Options FIX spec](https://www.nyse.com/publicdocs/nyse/NYSE_Pillar_Options_Gateway_FIX_Protocol_Specification.pdf) (via search summary; spec dates not verified)
- Options gateway sessions are configured with "two pairs of destination Pillar IP addresses", one for Production and one for DR Production, and the DR pair is active only if the primary is unavailable — [Pillar Options FIX spec](https://www.nyse.com/publicdocs/nyse/NYSE_Pillar_Options_Gateway_FIX_Protocol_Specification.pdf) (search summary)
- Market data: on failure and recovery of a Matching Engine or Pillar Publisher, the publisher may send a full state refresh for affected symbols, and clients clear symbol state on Symbol Clear — [Pillar Common Client Specification](https://www.nyse.com/publicdocs/nyse/data/NYSE_Pillar_Equities_Common_Client_Specification.pdf); see also prior notes in regulated_exchanges.md
- SEC order (6 Mar 2018), BC/DR: "NYSE, American, and Arca maintain separate primary trading systems… in a Mahwah, New Jersey data center… The NYSE Exchanges' backup systems are located at a data center in Chicago". From Nov 3 2015 to Nov 23 2016, in a wide-scale disruption "the NYSE and American platforms would not operate. Instead, NYSE and American would rely on the Arca backup system in Chicago". This was found to violate Reg SCI 1001(a)(2)(v) ("next business day resumption of trading and two-hour resumption of critical SCI systems") — [SEC Admin Proceeding 33-10463 / 34-82808](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf); $14M penalty — [SEC press release 2018-31](https://www.sec.gov/news/press-release/2018-31)

### Inferences
- Pillar's documented reaction to an unhealthy matcher is "cancel everything on that engine, then auto-recover", not a transparent switch to a hot replica with state preserved. That suggests the recovered engine restarts from a clean (or reference-data-only) state, at least for live orders. This is inferred, and NYSE does not say so.

### Gaps
- No published Pillar recovery time and no description of standby replication. The FIX spec's "Failure Recovery" section was not read directly.

---

## 5. Nasdaq (INET/Genium), Cboe, IEX

### Takeaway
Nasdaq publishes little on matcher failover. Its Nordic COD factsheet notes that COD is also applied "in the event of a severe failure on the Host side", meaning resting orders are cancelled on host failure for COD subscribers. Cboe gives the clearest single number of any regulated venue: primary and secondary instance per matching engine, **automatic takeover in ~45 s**, with an effort to complete auctions on the secondary. For IEX, only a c.2016 press mention of an "Active-Active" design was found.

### Cited Findings
- Nasdaq Nordic COD: if a lost connection is detected by the Host, resting orders for the port are cancelled. "In the event of a severe failure on the Host side COD will also be applied" — [Nasdaq COD factsheet (2023)](https://www.nasdaq.com/docs/2023/04/03/Cancel-on-Disconnect-COD-Factsheet.pdf); [Nasdaq COD (2020)](https://www.nasdaq.com/docs/2020/03/09/CANCEL-ON-DISCONNECT-(COD).pdf) (search summary)
- Nigito (ex-Island/INET) on the sequencer lineage: see section 6 for the JX passive-replica model — [Jane Street talk](https://www.janestreet.com/tech-talks/building-an-exchange/)
- Cboe US equities: "each matching engine has a primary and secondary instance". If the primary fails (software or hardware), the secondary "automatically takes over continuous trading in approximately 45 seconds". During BZX auctions "Cboe endeavors to fail over to the secondary matching engine… to conduct the auction" — [Cboe Titanium US Equities: Matching Engine Resiliency](https://www.cboe.com/document/tech-spec/content/technical-specifications/cboe-titanium-u.s.-equities-auction-process/auction-contingency-plans/matching-engine-resiliency) (page undated)
- IEX (c.2016): the sequencer input is larger because of an "Active-Active" design — [Business Insider c.2016](https://www.businessinsider.in/Why-Americas-newest-stock-exchange-is-preparing-for-failure/articleshow/53903329.cms) (from prior notes, may be outdated)
- Nasdaq 22 Aug 2013 "flash freeze": the UTP **SIP** (not the matcher) failed. Nasdaq attributed this to a connectivity issue with an exchange participant (NYSE Arca sending repeated sequences) that exhausted SIP capacity. NYSE disputed that it was the primary cause. The halt ran ~12:14 to 15:25 ET, and Nasdaq said it was reviewing "design changes to further strengthen the SIP resiliency" — [Wikipedia summary](https://en.wikipedia.org/wiki/August_2013_NASDAQ_flash_freeze); [CNBC](https://www.cnbc.com/id/100997094); [Nasdaq Trader notice ETA2013-77](https://www.nasdaqtrader.com/TraderNews.aspx?id=ETA2013-77)

### Inferences
- A ~45 s automatic takeover at Cboe is consistent with a warm standby that must catch up or rebuild, not a lockstep hot replica (which would switch in sub-second time). This is an inference.
- The 2013 SIP event is a capacity/overload failure. Redundant replicas fed the same overload would fail together, so it is a poor example of failover.

### Gaps
- No Nasdaq INET/Genium document on matcher standby or failover timing was found. Whether resting orders survive an INET matcher failover (for non-COD users) is unknown.
- IEX's current matcher redundancy and DR model is not documented in what I found.

---

## 6. Sequencer/replicated-state-machine designs: Jane Street JX, LMAX, Coinbase (Aeron Raft), crypto

### Takeaway
These venues describe the **deterministic replicated state machine** model:
- **JX:** a passive engine consumes the primary's sequenced **output** and runs identical code. It can regenerate messages lost mid-transaction. Failover is **operator-driven** (no Paxos).
- **LMAX:** input is journaled and replicated (multicast) to followers *before* the business logic runs. Two BLPs run in the primary DC and one at DR, all processing the same input. Nightly snapshot plus journal replay restarts in under a minute.
- **Coinbase International:** Aeron Cluster Raft with automatic leader election. Its May 2026 outage showed the limit: the 5-node cluster sat in one AZ placement group, lost quorum (3/5 nodes down), and needed a manual rebuild over hours.

Crypto venues (Binance, Kraken, Hyperliquid) publish essentially nothing about matcher failover.

### Cited Findings
- JX: the passive matching engine listens to the primary's output, not to the ports, and runs "the identical code". It regenerates messages lost if the primary crashes mid-transaction. Failover is operator-driven, and Nigito knows of no exchange using Paxos (due to the extra round trip). Rebuilding any app by replay "inside of 30 seconds, or a minute" avoids state transfer. Timers and auctions must inject via the sequence — [Jane Street "How to Build an Exchange"](https://www.janestreet.com/tech-talks/building-an-exchange/) (via prior notes)
- LMAX: input is unmarshaled, journaled and replicated before the BLP. "The replicator runs only on the leader and sends input to followers by IP multicast". There are two BLPs in the primary DC and a third at DR, "each processes all input, but only the leader's output is used". Nightly snapshots; restart (JVM + snapshot + day's journal) in "less than a minute"; nightly restarts without downtime because replicas keep running — [Fowler, The LMAX Architecture, 2011](https://martinfowler.com/articles/lmax.html) (via prior notes)
- Coinbase International Exchange (re:Invent 2023): Raft cluster, "One leader, multiple followers; Requires majority before processing; All nodes run same code with same input; Code is single-threaded and deterministic; Built using open source Aeron library". Uses a single-AZ cluster placement group that "Must fit all hot-path components". Rolling deploys need "Replicated system must maintain behavior between versions" — [AWS re:Invent 2023 FSI309](https://d1.awsstatic.com/events/Summits/reinvent2023/FSI309_Coinbase-Building-an-ultra-low-latency-crypto-exchange-on-AWS.pdf)
- Aeron Cluster: the log is committed once a quorum has appended, and the service only sees committed input. Snapshots go to Aeron Archive and are loaded on start. Non-determinism risks "data loss in the event of a leader failure" — [aeron.io docs](https://aeron.io/docs/aeron-cluster/efficient-business-logic/) (via prior notes)
- Coinbase May 7 2026 outage:
  - A cooling failure in one AWS us-east-1 AZ took down 3 of the 5 matching-engine Raft nodes, which had been co-located in one Cluster Placement Group for latency. The cluster lost quorum.
  - The system "lacked an automated mechanism for failover to another availability zone". Recovery needed "emergency code changes and manual cluster reconstruction" and careful quorum restoration.
  - Trading returned via cancel-only and auction modes. Stranded Kafka backlogs in the impaired AZ delayed full restoration.
  - Remediation: automated cross-zone recovery, better quorum restoration, regular failover exercises.
  
  — [InfoQ, 16 Jun 2026](https://www.infoq.com/news/2026/06/coinbase-aws-failure-postmortem/). Primary post: [Coinbase blog postmortem](https://www.coinbase.com/blog/a-postmortem-of-our-may-7-2026-outage) (returned 403 to fetch; content seen only via search snippets).
- Per search snippets of the Coinbase blog and Crypto Times: the matching engine returned "in cancel-only mode at 2:25 AM ET on May 8", all books resumed at 3:49 AM ET, and consumer trading fully recovered at 9:53 AM ET. Coinbase says it is "improving warm cross-zone standby design for our matching engines on Coinbase Exchange" and moving "to production failover exercises on a regular cadence" — [Crypto Times](https://www.cryptotimes.io/2026/06/02/coinbase-publishes-post-mortem-on-may-7-service-outage/); [Coinbase blog](https://www.coinbase.com/blog/a-postmortem-of-our-may-7-2026-outage)
- Conflict: a Coinbase engineering post on X says "we maintain a distributed standby, but during this incident, failures in the primary zone that were designed to be isolated were not", which sits awkwardly with InfoQ's "no automated cross-AZ failover" — [X post](https://x.com/rwitoff/status/2052863502424133949). Reported outage length also varies (~8 h vs 18 h) across secondary sources — [FlowVerify](https://www.flowverify.co/blog/coinbase-aws-outage-multi-az-postmortem).
- Hyperliquid: runs on HyperBFT validator consensus. Documented incidents are validator governance actions (JELLY delisting and forced settlement, Mar 2025; a ~4 h Arbitrum bridge lock) and a Jul 2025 API outage attributed to a "spike in traffic". None is a matcher-failover description — [The Block, Jul 2025](https://www.theblock.co/post/364798/hyperliquid-outage-api-traffic-spike-not-hack-vulnerability-exploit); [Blockworks](https://blockworks.co/news/hyperliquid-decentralization-validator-put); [The Block bridge incident](https://www.theblock.co/amp/post/320278/hyperledger-posts-incident-report-for-arbitrum-bridge-failure-citing-extremely-rare-edge-case)

### Inferences
- Raft gives automatic, state-preserving leader failover *within* a quorum, but placing the whole quorum in one failure domain for latency makes a correlated failure a total outage. Recovery then reverts to manual rebuild from log and snapshot, the same profile as T7's "double failure". The Coinbase case is a concrete example of the latency-vs-failure-domain trade-off.
- The FSI309 talk describes Coinbase **International** Exchange, while the remediation quote names matching engines on Coinbase **Exchange**. Whether the May 2026 cluster is the same system is not confirmed from primary text.

### Gaps
- Binance and Kraken: no public matcher failover documentation or post-mortem found in this pass.
- The Coinbase primary postmortem text could not be fetched (403), so timestamps are from secondary sources.

---

## 7. Outage post-mortems with failover relevance: summary table

### Takeaway
In the documented major outages (NYSE 2015, LSE 2019, CME 2025, Coinbase 2026, Nasdaq SIP 2013), the root cause was a **common-mode** fault: a software or configuration release, a facility cooling failure, overload, or correlated failure-domain placement. Hot standbys running the same software in the same site did not help, and recovery was a manual halt-and-restart lasting hours, not an automatic failover. Venues also showed a reluctance to invoke DR sites (NYSE 2015 halted rather than fail over; CME 2025 explicitly declined DR).

### Cited Findings
- NYSE 8 Jul 2015:
  - From 10:45 a.m., escalating connectivity problems hit trading units and customer gateways. "by 11:14 a.m., 22 out of the exchanges' 25 primary trading units had been experiencing connectivity problems". Other venues declared self-help from 10:51.
  - An incident call started at 11:17. "At approximately 11:27 a.m., the President of the exchanges ordered a full trading suspension, which took effect at approximately 11:32 a.m."
  - Trading was suspended for "approximately three and one-half hours". This was a manual decision.
  
  — [SEC order 33-10463, Mar 2018](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)
- NYSE's stated cause: a software release rolled out Tuesday evening on one trading unit, ahead of a July 11 SIP-timestamp industry test. Customer gateways were not loaded with the matching configuration, causing communication problems with the trading unit. The fix was to update gateways with the correct software version. Reopening was ~3:05–3:10 p.m. (the 3:10 figure comes from an informal NANOG post) — [Fortune, 9 Jul 2015](https://fortune.com/2015/07/09/nyse-explains-why-it-went-down-wednesday/); [NPR](https://www.npr.org/sections/thetwo-way/2015/07/09/421485685/nyse-says-software-update-to-blame-for-trading-halt)
- LSE 16 Aug 2019: ~1 h 40 min delayed open, software configuration issue after an upgrade (see §2).
- CME 27 Nov 2025: facility chiller failure, ~10–11 h halt, DR not invoked (see §3).
- Coinbase 7–8 May 2026: AZ cooling failure, Raft quorum loss, manual rebuild, phased return via cancel-only and auction (see §6).
- Nasdaq 22 Aug 2013: UTP SIP capacity exhaustion, ~3 h halt (see §5).

### Inferences
- Lessons for design: (a) in-site hot standbys protect against independent process or host faults, but not against bad releases, configuration drift between components, or facility events; (b) DR-site failover is slow and politically costly, and in practice venues prefer halting; (c) a client-visible "cancel-only / technical pause → auction reopen" phase is the industry-standard recovery path (CME, T7, Coinbase).

### Gaps
- I did not find whether open orders were cancelled at the NYSE 2015 reopen. The SEC order excerpt read here does not say.
- No Eurex/Xetra outage post-mortem was retrieved in this pass.
