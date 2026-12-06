# Regulatory resilience requirements for trading-venue matching systems, and what outage post-mortems show about failover

Research date: 5 Dec 2026. Scope: US Reg SCI, EU MiFID II RTS 7 + DORA, UK (brief), and documented exchange outages (NYSE 2015, Nasdaq SIP 2013, LSE 2019, Xetra 2020, Euronext Oct 2020, TSE Oct 2020). The tool budget was limited: several primary PDFs (the JPX investigation report, the Euronext outage-plan PDF) could not be fetched directly (403 errors or binary content), so some TSE details come from search-result summaries of the JPX documents. Those are marked.

## Q1. US Regulation SCI (17 CFR 242.1000-1007): BC/DR, backup sites, two-hour / next-business-day resumption, member testing, notification, amendments

### Takeaway
Reg SCI requires written policies covering capacity planning, stress testing and BC/DR. The BC/DR plans must keep "geographically diverse" backup capabilities "reasonably designed" to achieve **two-hour resumption of critical SCI systems** and **next-business-day resumption of trading** after a wide-scale disruption. Venues must also run mandatory BC/DR testing with designated members at least every 12 months, and they face tight SEC notification clocks. The 2023 proposal to expand Reg SCI was withdrawn in June 2025, so the core 2014 rule text still governs.

### Cited Findings
- **Rule text, 242.1001(a)(2)(v):** policies must include "Business continuity and disaster recovery plans that include maintaining backup and recovery capabilities sufficiently resilient and geographically diverse and that are reasonably designed to achieve next business day resumption of trading and two-hour resumption of critical SCI systems following a wide-scale disruption." — [LII 17 CFR 242.1001](https://www.law.cornell.edu/cfr/text/17/242.1001)
  - Note the wording: "two-hour" applies to *critical SCI systems*, and "next business day" applies to *resumption of trading* generally. The rule does not say "next business day for other SCI systems." — same source
- **Other required policy topics, 242.1001(a)(2)(i)-(iv):** current and future capacity planning estimates; "periodic capacity stress tests"; a program to keep the systems development and testing methodology current; and regular reviews and testing "including backup systems" for internal and external threats, physical hazards, and natural or manmade disasters. — [LII 242.1001](https://www.law.cornell.edu/cfr/text/17/242.1001)
- **Definition of "critical SCI systems"** (Rule 1000, as quoted in the SEC's NYSE order): systems that directly support (i) clearance and settlement systems of clearing agencies; (ii) openings, reopenings and closings on the primary listing market; (iii) trading halts; (iv) IPOs; (v) consolidated market data; or (vi) exclusively-listed securities; **or** that provide functionality "for which the availability of alternatives is significantly limited or nonexistent." For a primary listing exchange, the matching engine's open, reopen and close auctions therefore fall under the two-hour bucket. — [SEC Order, In re NYSE et al., Rel. 33-10463 (6 Mar 2018), fn. 8](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)
- **Dates:** Reg SCI was adopted Dec 2014 (79 Fed. Reg. 72252, 5 Dec 2014). It took effect 3 Feb 2015, and the compliance date for the BC/DR provisions was 3 Nov 2015. — [SEC Order 33-10463, paras 33-35](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)
- **242.1004, BC/DR testing with members:** the SCI entity must set standards for designating the members or participants it needs, taken together, to maintain fair and orderly markets when the BC/DR plans are activated. It must require those designated members to take part in scheduled functional and performance testing of the plans, including backup systems, at the frequency the entity sets but **not less than once every 12 months**, and it must coordinate that testing industry- or sector-wide with other SCI entities. — [LII 242.1004](https://www.law.cornell.edu/cfr/text/17/242.1004)
- **242.1002, incident notification:**
  - The SEC must be notified **immediately** once responsible SCI personnel have a reasonable basis to conclude an SCI event occurred.
  - Written notice is due **within 24 hours**, with regular updates after that.
  - Final report: due within 5 business days after resolution if the event is resolved and the investigation closed within 30 days. Otherwise an interim report is due at 30 calendar days and the final report follows within 5 business days of resolution.
  - Affected members must be told promptly, and for *major* SCI events all members must be told.
  - De minimis events are logged and reported in a quarterly summary.
  - Source: [LII 242.1002](https://www.law.cornell.edu/cfr/text/17/242.1002)
- **Enforcement shows what "reasonably designed" means.** In the first-ever charged Reg SCI violation (Mar 2018, part of a $14m settlement), the SEC found that from 3 Nov 2015 to 23 Nov 2016 the NYSE and NYSE American BC/DR plans did not comply.
  - Under those plans, if Mahwah (NJ) went down, the NYSE and American platforms "would not operate." Instead, the Arca backup system in Chicago would run their opening and closing auctions, and intraday trading would take place under *Arca rules*, reported as Arca trades.
  - The SEC held that this was not a plan reasonably designed for next-business-day and two-hour resumption.
  - Lesson: the backup has to run *the venue's own* market (its own rules and its own auctions), not a substitute venue.
  - Sources: [SEC Order 33-10463, paras 36-39](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf); [SEC press release 2018-31](https://www.sec.gov/news/press-release/2018-31)
- **2023-2026 amendments:**
  - The April 2023 proposal to expand Reg SCI (broader "SCI entity" definition, e.g. larger broker-dealers, plus other changes) was **formally withdrawn on 12 June 2025**, one of 14 Gensler-era proposals withdrawn. The SEC said it would issue new proposals if it pursues the area again. — [Alston & Bird, June 2025](https://www.alston.com/en/insights/publications/2025/06/sec-withdraws-multiple-rule-proposals); [Traders Magazine](https://www.tradersmagazine.com/featured_articles/sec-withdraws-14-key-proposed-rules-signaling-regulatory-reset/)
  - Separately, a June 2025 SEC release concerns applying Reg SCI to ATSs that trade US government securities. I did not read its contents. — [SEC rules page (June 2025)](https://www.sec.gov/rules-regulations/2025/06/regulation-ats-atss-trade-us-government-securities-nms-stock-other-securities-regulation-sci-atss)
  - A 2026 SEC order against NYSE concerns a January 2023 systems disruption (the opening-auction failure). I did not review it. — [SEC 34-104934 (2026)](https://www.sec.gov/files/litigation/admin/2026/34-104934.pdf)

### Inferences
- For a research engine modelled on a US primary listing market, the strictest constraint is two-hour recovery of auction and halt functionality at a geographically remote site. Recovery that preserves the venue's own state and rules is required; handing flow to a sister venue was judged insufficient.
- The two-hour figure is a recovery time objective (RTO) for a *wide-scale disruption*, meaning a site loss. Reg SCI sets no recovery point objective (RPO) or data-loss figure (unlike the EU, below). An intra-site primary/secondary matcher failover, which is usually seconds, is a design choice that Reg SCI does not directly specify.

### Gaps
- I did not verify the text of 242.1001(a)(4) on industry standards (the "safe harbor" via current SCI industry standards).
- Whether the June 2025 Treasury-ATS release changed any Reg SCI BC/DR text was not checked.
- The details of the 2026 NYSE order (34-104934) were not read. It may contain relevant lessons on 2023 auction failures and recovery.

## Q2. EU MiFID II RTS 7 (Delegated Reg. 2017/584), DORA, and UK equivalents

### Takeaway
RTS 7 Art. 11 requires capacity of at least **2x the highest messages per second recorded over the previous five years**. Art. 15 requires that trading can be **resumed "within or close to two hours"** of a disruptive incident, with near-zero data loss. Art. 16 requires a plan for relocating to and operating from a backup site, Art. 17 requires periodic testing, and Art. 18 requires a kill function. DORA (applying from 17 Jan 2025) now carries the same two-hour and near-zero-data-loss rule for trading venues in its RTS on ICT risk management (Delegated Reg. 2024/1774), on top of DORA's general ICT risk, incident-reporting and testing regime.

### Cited Findings
- **RTS 7 structure (24 articles):**
  - Art. 2 self-assessment; Art. 8 testing of trading systems; Art. 9 conformance testing; Art. 10 testing members' algorithms; Art. 11 capacity.
  - Arts. 12-14 monitoring and periodic review of performance and capacity.
  - Art. 15 business continuity arrangements; Art. 16 business continuity plan; Art. 17 periodic review of BC arrangements.
  - Art. 18 prevention of disorderly trading; Art. 19 volatility mechanisms; Art. 20 pre/post-trade controls; Art. 23 security.
  - Source: [legislation.gov.uk copy of 2017/584](https://www.legislation.gov.uk/eur/2017/584/contents)
- **Art. 11 capacity:** systems must handle at least the highest number of messages per second recorded on the system in the previous five years, multiplied by two, without system failures or matching errors. — [EUR-Lex 2017/584](https://eur-lex.europa.eu/legal-content/EN/TXT/HTML/?uri=CELEX:32017R0584)
- **Art. 15 business continuity:** arrangements must ensure "trading can be resumed within or close to two hours of a disruptive incident," with the maximum data loss close to zero. — [EUR-Lex 2017/584](https://eur-lex.europa.eu/legal-content/EN/TXT/HTML/?uri=CELEX:32017R0584)
- **Art. 16 BC plan:** must set a maximum recovery time and include "procedures for relocating the trading system to a back-up site and operating the trading system from that site," plus staff training and ongoing testing. — [EUR-Lex 2017/584](https://eur-lex.europa.eu/legal-content/EN/TXT/HTML/?uri=CELEX:32017R0584)
- **Art. 17 periodic review:** the plan must be tested against realistic scenarios, with independent review where necessary, and testing must not disrupt normal trading. — [EUR-Lex 2017/584](https://eur-lex.europa.eu/legal-content/EN/TXT/HTML/?uri=CELEX:32017R0584)
- **Art. 2:** annual self-assessment of compliance with MiFID II Art. 48 (and before deploying a trading system), with records kept for 5 years. **Art. 9:** members must conformance-test before deploying or substantially updating their systems, in an environment separate from production. — [EUR-Lex 2017/584](https://eur-lex.europa.eu/legal-content/EN/TXT/HTML/?uri=CELEX:32017R0584)
- **Art. 18:** venues must be able to operate a **kill functionality** "to cancel unexecuted orders submitted by a member," and to "cancel or revoke transactions in case of malfunction of the trading venue's mechanisms to manage volatility." This is the legal basis for mass-cancel and trade-bust tooling. — [EUR-Lex 2017/584](https://eur-lex.europa.eu/legal-content/EN/TXT/HTML/?uri=CELEX:32017R0584)
- **DORA overlay:** the DORA RTS on ICT risk management framework (Commission Delegated Regulation (EU) 2024/1774, Art. 24 "components of the ICT business continuity policy") says that trading venues shall additionally ensure "trading can be resumed within or close to 2 hours of a disruptive incident" and that "the maximum amount of data that may be lost from any IT service of the trading venue after a disruptive incident is close to zero." — [DigitalActs: DORA RTS ICT risk mgmt Art. 24](https://www.digitalacts.eu/regulation/dora-rts-ict-risk-mgt/article/24/components-of-the-ict-business-continuity-policy); [Commission text C(2024)1532](https://ec.europa.eu/finance/docs/level-2-measures/dora-regulation-rts--2024-1532_en.pdf)
- The ESAs explained that these trading-venue, CCP and CSD provisions are "more stringent than DORA requirements" and were carried over from the existing sectoral Level 2 rules (i.e. RTS 7). — [ESAs Final report JC 2023 86](https://www.eiopa.europa.eu/system/files/2024-01/JC%202023%2086%20-%20Final%20report%20on%20draft%20RTS%20on%20ICT%20Risk%20Management%20Framework%20and%20on%20simplified%20ICT%20Risk%20Management%20Framework.pdf)
- Practitioner commentary treats DORA as the detailed ICT framework that operationalises the existing MiFID II Art. 48 and RTS 7 duties rather than replacing them. This is a secondary source. — [regulation-dora.eu market infrastructures](https://www.regulation-dora.eu/market-infrastructure)

### Inferences
- The EU regime is stricter than Reg SCI in two ways. It applies the ~2h RTO to *trading generally* (not only "critical" functions), and it adds an explicit **RPO close to zero**. For a matching engine, RPO near zero effectively requires synchronous, or at least loss-bounded, replication of the sequenced input or event log to the backup site. Otherwise acknowledged orders and executions can be lost.
- The 2x five-year peak capacity rule should apply to the *backup* path as well, since the BC plan requires operating "the trading system" from the backup site. This is my inference, not a stated rule.

### Gaps
- **Possible superseded rule:** I could not confirm whether the DORA amending acts (Directive (EU) 2022/2556 amending MiFID II Art. 48) or later Commission acts deleted or amended RTS 7 Arts. 15-17 now that DORA covers ICT business continuity. Check the consolidated RTS 7 on EUR-Lex.
- DORA major-incident reporting clocks were not verified from primary text. My unverified recollection of the incident-reporting RTS/ITS: initial notification within 4h of classification as major (and no later than 24h after detection), an intermediate report within 72h, and a final report within 1 month. DORA's application date of 17 Jan 2025 is well known but was not re-verified here. DORA also requires threat-led penetration testing (TLPT) for significant entities.
- **UK:** not researched within the budget. My unverified background: the onshored RTS 7 continues in UK law. FCA PS21/3 / PRA PS6/21 operational-resilience rules (important business services, impact tolerances, mapping and scenario testing) applied from 31 Mar 2022, with entities required to remain within impact tolerances by **31 Mar 2025**. Recognised investment exchanges (RIEs) fall under the FCA's REC requirements. Verify before relying on this.
- ESMA guidance specific to outages: Optiver's "Building resilience in EU equity markets" piece and ESMA's market-outage work (ESMA has discussed outage-protocol expectations, e.g. in its MiFID II review reports) were found but not read. — [Optiver](https://optiver.com/insights/building-resilience-in-eu-equity-markets/)

## Q3. Outage post-mortems: what failed, did failover work, recovery time, order handling, lessons

### Takeaway
In none of the documented cases did an automatic failover cleanly save the trading day:
- At TSE (2020) and the Nasdaq SIP (2013), the automatic failover mechanism itself failed to trigger.
- At NYSE (2015) and LSE (2019), the faults were software or configuration errors introduced by releases, which a hot standby running the same code would not fix.
- At Euronext (2020), failovers happened but were driven by the same underlying memory issue and were followed by a broken close.

Recovery was measured in hours, or the rest of the day, and the dominant constraint was not the matcher restart. It was the coordination problem of reconciling order and execution state with members.

### Cited Findings

**Tokyo Stock Exchange (arrowhead), 1 Oct 2020: full-day halt, the worst in TSE history**
- At 7:04 JST a memory module failed in Device 1 of the shared-disk NAS. The automatic switchover to Device 2 "did not function as expected." With the NAS at its configured setting, the product's actual specification meant automatic switchover *would not* work for a memory-module failure. A deficiency in the vendor (Fujitsu) manual meant TSE had not understood this. — [JPX/TSE report, 19 Oct 2020 (search summary of JPX document)](https://www.jpx.co.jp/english/corporate/news/news-releases/0060/b5b4pj000003qm41-att/arrowhead_e.pdf); [Data Center Knowledge](https://www.datacenterknowledge.com/uptime/how-one-piece-of-hardware-took-down-a-6-trillion-stock-market); [Blocks & Files](https://blocksandfiles.com/2020/10/02/tokyo-stock-exchange-outage-storage-fault/)
- TSE's requirement was NAS failover within 30 seconds. Switchover tests simulated *network* failures, not memory faults, and TSE assumed the vendor had verified the settings. Failure-response procedures assumed the switchover would happen automatically. — [JPX report (search summary)](https://www.jpx.co.jp/english/corporate/news/news-releases/0060/b5b4pj000003qm41-att/arrowhead_e.pdf); [The Register](https://www.theregister.com/2020/12/01/tokyo_stock_exchange_outage/)
- A manual switchover to Device 2 succeeded at **9:26**, but trading did not resume. The reasons given:
  - Orders received before 8:54 had already been matched, and their execution notices had accumulated inside arrowhead without being sent to participants.
  - Resuming was expected to cause confusion.
  - At 11:45 TSE decided to halt for the whole day.
  - Source: [JPX "trading system" report, 19 Oct 2020](https://www.jpx.co.jp/english/corporate/news/news-releases/0060/b5b4pj000003r769-att/trading_system.pdf) (via search summary)
- **Orders:** all orders placed on 1 Oct were **invalidated**. Trading resumed 2 Oct from the 30 Sep closing prices. Per the report, only ~38% (by trading-value share) of participants said they could have resent orders after a reboot, all of them overseas firms. TSE admitted it had contingency plans for halting trading but not for an intraday halt and same-day resumption. — [JPX report (search summary)](https://www.jpx.co.jp/english/corporate/news/news-releases/0060/b5b4pj000003r769-att/trading_system.pdf); [FX News Group](https://fxnewsgroup.com/forex-news/exchanges/tokyo-stock-exchange-issues-report-on-trading-system-failure-on-oct-1-2020/)
- **Fix and follow-up:** the NAS setting was corrected so that a memory failure triggers automatic switchover (by 5 Oct). JPX later published a framework for system-failure responses describing an afternoon-resumption procedure via reboot. It includes a period where no orders are accepted and requires participants to **resend invalidated orders**. — [JPX system-failure framework (English)](https://www.jpx.co.jp/english/corporate/research-study/system-failure/b5b4pj000003rlat-att/english2.pdf) (via search summary); the formal investigation-committee report is at [JPX InvestigationReport.pdf](https://www.jpx.co.jp/english/corporate/news/news-releases/0020/b5b4pj000003xrsa-att/InvestigationReport.pdf), which returned 403 and was not read.

**NYSE / NYSE American, 8 Jul 2015: ~3.5h intraday suspension**
- From ~10:45 ET, connectivity problems escalated between the trading units and customer gateways. By 11:14, 22 of 25 primary trading units had connectivity problems to various gateways, affecting the majority of symbols. Other venues declared self-help from 10:51. The President ordered a full suspension at 11:27, effective about 11:32. — [SEC Order 33-10463, paras 8-12](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)
- **Cause (press):**
  - NYSE Group President Farley called it a "configuration problem" and said it was not a cyber breach.
  - Floor traders were reportedly told it stemmed from a systems upgrade rolled out before the open.
  - Gateway alerts had been issued earlier that morning, and NYSE said issues were fixed as of 10:37.
  - Trading restarted around **15:10**.
  - Sources: [Fortune 8 Jul 2015](https://fortune.com/2015/07/08/trading-halted-nyse); [CBS New York](https://www.cbsnews.com/newyork/news/new-york-stock-exchange-trading-halted/). I did not obtain NYSE's own post-mortem.
- **SEC findings:** NYSE kept disseminating quotes flagged as "automated" (quote condition R) while customers could not reach them, a negligent misrepresentation under Reg NMS Rule 600/611. NYSE afterwards adopted standards for deciding when customer connectivity is insufficient to keep automated quotes, and for suspending trading in that case. — [SEC Order paras 13-16](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)
- **Related NYSE Arca incident, 31 Mar 2015:**
  - A trade process entered a software loop and sent 212 million extraneous messages to market data, which queued them.
  - After ~20 minutes of failing to clear the queue, Arca halted 134 symbols and **cancelled all live orders except GTC** ("All live orders, with the exception of GTC orders, will be canceled in impacted symbols").
  - Remediation included an industry initiative to let **exchanges act as designated backups for one another's closing auctions**, with a set intraday time to decide whether to hold one's own close or use the backup.
  - Source: [SEC Order paras 23-24, 32](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)

**Nasdaq UTP SIP, 22 Aug 2013 ("flash freeze"): ~3h halt of Nasdaq-listed trading**
- Nasdaq's initial notice cited connectivity issues with a UTP participant that degraded SIP software. A configuration change later allowed the SIP "to handle a controlled recovery." — [Nasdaq UTP Vendor Alert 2013-9](https://www.nasdaqtrader.com/TraderNews.aspx?id=uva2013-9)
- **Later account:** a flood of quote messages from NYSE Arca exposed a software flaw that left the SIP unable to trip its fail-safe, so the backup did not engage. The fix was a change that automatically disconnects the front-end and back-end processors when a failover occurs. Nasdaq said the root cause was fixed in ~30 minutes, and the rest of the ~3h went to ensuring a stable, coordinated reopening. — [Forbes, 29 Aug 2013](https://www.forbes.com/sites/steveschaefer/2013/08/29/nasdaq-details-flash-freeze-failure-it-was-our-fault-but-not-entirely/); [Wikipedia summary](https://en.wikipedia.org/wiki/August_2013_NASDAQ_flash_freeze)
- Nasdaq's initial and later explanations differ (participant connectivity vs. Arca message flood).
- Commenters to the SEC flagged the SIP as a single point of failure whose backups needed rethinking. — [SEC comment letter s7-01-13](https://www.sec.gov/comments/s7-01-13/s70113-64.pdf)

**London Stock Exchange, 16 Aug 2019: delayed open, ~100 minutes**
- LSE attributed the delay to "a technical software configuration issue following an upgrade of functionality." It said this was not a cyber incident and not caused by a third-party vendor. Roughly 489 stocks (reported elsewhere as ~500) were unable to trade for ~1h40m. — [bobsguide](https://www.bobsguide.com/guide/news/2019/Aug/19/lse-trading-delay-an-internal-problem/); [DCD](https://www.datacenterdynamics.com/en/news/software-outage-knocks-500-stocks-london-stock-exchange/)

**Deutsche Börse Xetra, 2020**
- **April 2020:** Frankfurt trading halted for more than four hours. Cause not found. **1 Jul 2020:** ~3h outage, which a later roundup attributed to a third-party software problem. Deutsche Börse declined to comment at the time. — [Investing.com / Reuters](https://investing.com/news/technology-news/german-stock-trading-platform-xetra-down-all-securities-affected-2217266); [Business Standard roundup](https://www.business-standard.com/amp/article/markets/from-bse-to-tokyo-stock-exchange-here-s-a-history-of-trading-outages-121022500054_1.html)

**Euronext (Optiq), 19 Oct 2020: ~2h halt across all cash and derivatives markets, then cascading failovers and a broken close**
All details below are from Euronext's official market-status notice, [live.euronext.com/market-status-20201019](https://live.euronext.com/market-status-20201019).
- **Halt and cause:** trading halted ~10:02 CET (Reuters/Bloomberg report 9:48). Root cause was "a technical issue affecting the middleware system." Euronext promised a pre-open phase of at least 15 minutes before resumption.
- **Restart (12:14-13:00):**
  - At the midday restart, Market Operations **purged day orders** and sent cancellation messages to members.
  - Members were asked to cancel their own GTC, GTD and other persistent orders.
  - Reopening was **staggered via call (auction) phases** by segment: FX/commodities at 12:30, equities and ETFs at 12:45, equity derivatives at 12:50, index derivatives at 13:00.
- **Afternoon failovers:** at 14:59-15:17 the ETF, EQD2 and EQD0 partitions failed over, caused by higher memory consumption "partly linked to the morning issue." Drop copies were delayed. ETF and equity-derivatives partitions reopened at 17:15 after failover completed. Warrants & Certificates stayed closed for the rest of the day.
- **Broken close:** the cash closing auctions **did not run** for many instruments, and continuous trading carried on. Euronext then **cancelled all trades after 17:30 CET** (17:28 for Dublin) across asset classes except commodities, working with CCPs. It set the official close to the last traded price.
- **Next day:** **all open orders in all segments were purged** in the post-session so that every book started clean, and members were asked to connect early and resubmit.
- **Follow-up:** Euronext strengthened its Serious Incident Process (firm-wide outage dry-runs, communications, a framework for software and hardware upgrades). It published an outage playbook for Optiq markets, noting that procedures "may vary depending on the nature and complexity of the incident." — [Euronext playbook page](https://connect2.euronext.com/en/trade/playbook); the full plan PDF is [here](https://connect2.euronext.com/en/media/1390/download) (not read)
- Bloomberg described it as Euronext's biggest outage in two years. — [Bloomberg](https://www.bloomberg.com/news/articles/2020-10-19/euronext-says-trading-halted-in-all-products-on-technical-issue)

### Inferences
- **Failover often fails on untested failure modes.**
  - TSE tested network faults, not memory faults.
  - The Nasdaq SIP fail-safe did not trip under message overload.
  - Euronext's failovers were triggered by a *shared* root cause (memory growth), so the standby inherited the same problem.
  - A research model should treat "failover succeeded" as a probabilistic event that depends on the fault type, and should model correlated or common-mode faults: the same code, the same input stream and the same configuration on primary and standby.
- **Software releases and configuration changes are a leading trigger** (NYSE 2015, LSE 2019, likely the Euronext middleware). These are common-mode faults: a hot standby replaying the same deterministic input stream with the same code will fail identically. Defences are diverse versions or rollback, not replicas.
- **The bottleneck is reconciliation, not restart.** TSE recovered the hardware in ~2h20m but abandoned the day because accumulated, undelivered execution reports and member readiness made state ambiguous. Nasdaq fixed its root cause in ~30 minutes but needed ~2.5h more to reopen. Any failover model needs an explicit "member state reconciliation" phase: who has seen which acknowledgements and fills.
- **Gray failures matter.** NYSE's problem was partial connectivity (gateway to trading unit) that escalated over 47 minutes before a human decided to halt. Regulators then required explicit thresholds for declaring the venue non-automated. Failure detection policy is part of the regulated surface.

### Gaps
- NYSE's own July 2015 root-cause statement (reportedly a software release to gateways the night before, with a configuration mismatch) was not obtained from a primary source. Whether resting orders were cancelled at NYSE on 8 Jul 2015 was not confirmed.
- No primary source was found on the cause of the April 2020 Xetra outage or on how the Xetra order books were handled.
- LSE Group's other 2020 incidents (e.g. the early-2020 issues and the LSE derivatives problems) were not researched.
- The full JPX investigation-committee report (Nov 2020) could not be fetched. Its recommendations on resumption rules and member coordination are only partly captured.

## Q4. Common recovery practice: cancel resting orders or restore the book? How do venues reopen?

### Takeaway
Documented practice after a serious matcher or platform failure is to **purge resting orders and reopen through an auction or call phase**. Venues do not restore the pre-failure book.
- Euronext 2020 purged day orders at the midday restart and all orders overnight.
- TSE 2020 invalidated the entire day's orders.
- Arca 2015 cancelled all live non-GTC orders in affected symbols.

Trade busting for the period of unreliable operation is also used (Euronext). The regulatory toolkit explicitly provides for this: the RTS 7 Art. 18 kill function and transaction cancellation.

### Cited Findings
- **Euronext 19 Oct 2020:**
  - Day-validity orders were purged at the midday restart, and members were asked to cancel their persistent orders.
  - Reopening was through a call phase of at least 15 minutes, staggered by segment.
  - All open orders in all segments were purged overnight before the next morning's call phase.
  - Trades after 17:30 were cancelled, and the close was set to the last traded price.
  - Source: [Euronext market status](https://live.euronext.com/market-status-20201019)
- **TSE 1 Oct 2020:** all orders that day were invalidated. The next day opened as normal from the prior close. TSE's later framework for afternoon resumption after a reboot includes a no-order-acceptance period and member *resending* of invalidated orders. — [JPX trading_system report](https://www.jpx.co.jp/english/corporate/news/news-releases/0060/b5b4pj000003r769-att/trading_system.pdf); [JPX system-failure framework](https://www.jpx.co.jp/english/corporate/research-study/system-failure/b5b4pj000003rlat-att/english2.pdf) (both via search summary)
- **NYSE Arca 31 Mar 2015:** "All live orders, with the exception of GTC orders, will be canceled in impacted symbols." — [SEC Order para 24](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)
- **Closing-auction fallback:** after 2015, US listing exchanges set up designated backup exchanges for the closing auction, with a set intraday decision time. — [SEC Order para 32](https://www.sec.gov/files/litigation/admin/2018/33-10463.pdf)
- **Regulatory basis:** RTS 7 Art. 18 requires the ability to cancel unexecuted orders (kill functionality) and to cancel or revoke transactions when volatility mechanisms malfunction. — [EUR-Lex 2017/584](https://eur-lex.europa.eu/legal-content/EN/TXT/HTML/?uri=CELEX:32017R0584)

### Inferences
- Venues prefer "purge plus auction reopen" because, after an unclean failure, the venue cannot be sure that its book matches what members believe they have resting. Members cannot be sure either, because acknowledgements, cancels and fills may have been lost in flight. A clean book plus a call auction gives price discovery without stale or phantom liquidity. This answers why "restore the book" is rare in practice, even though a deterministic replicated engine could technically restore it.
- A research engine could model at least three recovery modes:
  1. Transparent hot failover with the book preserved: the design goal, which needs RPO≈0 and exactly-once delivery of acknowledgements and fills.
  2. Restore the book from the log, then reopen via auction.
  3. Purge, then reopen via auction: what venues actually did in the documented severe cases.
- Each mode should have a member-reconciliation cost, and outcome (1) should be conditioned on the fault being non-common-mode.
- The two-hour RTOs in Reg SCI and RTS 7 / DORA are consistent with mode (3) plus a ≥15-minute call phase. They do not by themselves require book preservation.

### Gaps
- I found no published source documenting a major venue that *restored* resting orders after a matcher failover and announced it as such. Routine intra-site primary/backup matcher failovers that preserve books are likely common but invisible, since they do not generate incident notices. This is unconfirmed.
- The Euronext Market Outage Plan PDF (rules on order purging and the closing-price fallback hierarchy) and equivalent LSE/Deutsche Börse outage protocols were not read. Those would give the standardized "default" recovery behaviour per venue.
