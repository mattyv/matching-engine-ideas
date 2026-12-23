#!/usr/bin/env python3
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
"""Report on a latency run set (see scripts/latency_runset.sh).

    .venv/bin/python scripts/report.py RESULTS_DIR [--replay REPLAY_DIR] [--before REPLAY_DIR] [--rattle RATTLE_DIR]

Reads RESULTS_DIR (run.log, A_*, B_*, C_*, D_* files) and, with --replay, the
real-market-data replay runs in REPLAY_DIR (P<pass>_<window>_<speed>_<variant>
files from scripts/replay_runset.sh). Writes RESULTS_DIR/report/:

* index.html: the short front page (bottom line, highlights, verdict summary);
* detail pages that each stand alone and link back: replay.html,
  replay_verdicts.html, synthetic_inprocess.html, synthetic_aeron.html,
  counters.html, terms.html, refused.html (only when something was refused);
* plotly.min.js, written once and loaded by every page, so the folder works
  offline and each page stays small;
* png/, svg/ (every chart), summary.md (mirrors the front page) and details.md
  (the full verdict tables, terms and chart list as text).

The replay is the primary evidence: it is real CME E-mini S&P 500 futures (ES) flow. The synthetic sets
(A in-process, B in-process load sweep, C Aeron) use an assumed size mix and are
labelled so everywhere.

How the numbers are made, in one place:

* Every latency picture comes from the histograms (FILE.hist.csv, written by
  the harnesses under hist=1). A percentile is read from ONE seed's histogram;
  the report then takes the min, median and max of that percentile over the
  seeds. Histograms are never pooled across seeds before a percentile is taken,
  because a pooled p99.9 hides exactly the seed-to-seed spread that tells you
  whether a difference is real.
* A histogram bucket is 1 ns wide below 100 ns and 1% wide above, with the same
  edges in every file. A percentile is the lower edge of its bucket below
  100 ns (that is the tick value the clock gave) and the geometric mean of its
  two edges above, so it is within 0.5% of the sample.
* Rows with ok=0, rows with stats=1, every file written with the engine's
  counters on ("[stats on: not a clean timing]", or named D_stats_*), and Aeron
  rows where more than 0.1% of the completion stamps came out before their
  arrival tick (clamped to 0 by the harness), are refused as latency and listed
  at the bottom of the report.
* A verdict needs at least 3 passes (5 for the Aeron set), skips saturated
  panels, and counts a percentile difference under 10 ns as a tie (one RDTSC step on the
  laptop; on another machine the rule is kept so results compare, and the report says what a tick is there).

Two optional arguments add to the report; without them it is unchanged. A named folder or file that is missing or
malformed stops the report with an error.

* --before REPLAY_DIR (needs --replay): an earlier replay run set in the same format. Adds a front-page card and
  changes.html: each percentile before against after (dates from the two sets' run.log), and whether every later
  pass is higher than every earlier one, lower than every one, or neither.
* --rattle RATTLE_DIR: a folder with es.txt, books500.txt and their latency runs es_lat.txt and books500_lat.txt
  (LAT=1), all output of rattle/replay/run.sh. It must hold rt16, Rattle rt16 and classic; rt32 and Rattle rt32 are
  drawn too when all four files have them (RATTLE_ENGINES). big500.txt and big500_lat.txt (both or neither) add a
  workload of order sizes above 65,535 lots (RATTLE_WORKLOADS). A run.log there gives the date, kernel and thermal
  throttling. The front page then puts these engines side by side
  (time by sweep size and by message type, and flat out), rattle.html has the tables, and the --before card is
  replaced by a link to changes.html.

Standard library plus plotly and kaleido only.
"""
import bisect
import csv
import datetime
import gzip
import html
import math
import os
import re
import statistics
import sys
import zlib
from collections import defaultdict

# Chrome (for the PNG and SVG export) inherits this: keep the whole report off
# the benchmark cores of the machine it runs on (the laptop's Zen 5 cores 0-3 and
# 12-15, or the box's CPUs 0-7, where the timing cores are 4-6).
def machine_running_now():
    """"box" on the performance box (Core i7-13700), else "laptop": which cores to stay off."""
    try:
        with open("/proc/cpuinfo") as handle:
            return "box" if "i7-13700" in handle.read() else "laptop"
    except OSError:
        return "laptop"


if hasattr(os, "sched_setaffinity"):
    try:
        if machine_running_now() == "box":
            os.sched_setaffinity(0, set(range(8, 16)))
        else:
            os.sched_setaffinity(0, set(range(4, 12)) | set(range(16, 24)))
    except OSError:
        pass

import plotly.graph_objects as go
from plotly.subplots import make_subplots

# The machine the run set was measured on, read from the "machine NAME, CPU, core N" line of its
# run.log (scripts/machine.sh writes it). A run set without that line is the laptop's: the
# first one (10 Dec 2026) was taken before the line existed. set_machine() fills these in.
LAPTOP_MACHINE = ("ThinkPad P14s Gen 6", "Ryzen AI 9 HX PRO 370", "2")


def machine_facts(machine):
    """What the report knows about a machine given as (name, cpu, core): text, core, family, is_laptop."""
    name, cpu, core = machine
    if "Ryzen AI 9" in cpu:
        family = "Zen 5"
    elif "i7-13700" in cpu:
        family = "Raptor Lake"
    else:
        family = ""
    return dict(text=f"{name}, {cpu}, core {core}", core=core, family=family,
                is_laptop=(name, cpu) == LAPTOP_MACHINE[:2])


MACHINE = ""        # "NAME, CPU, core N": printed under every chart
MACHINE_IS_LAPTOP = True
MACHINE_CORE = "2"
MACHINE_FAMILY = ""  # the processor family, when this report knows it ("Zen 5")
MACHINE_SPARE_CORES = "compact cores"  # what set D ran on, in words
TSC_GHZ = None       # the clock rate the harness recorded ("tsc 2.112 GHz"), if the run set has one


def set_machine(name, cpu, core, tsc_ghz=None):
    """Say which machine the run set came from; everything that names it reads these."""
    global MACHINE, MACHINE_IS_LAPTOP, MACHINE_CORE, MACHINE_FAMILY, MACHINE_SPARE_CORES, TSC_GHZ
    facts = machine_facts((name, cpu, core))
    MACHINE = facts["text"]
    MACHINE_IS_LAPTOP = facts["is_laptop"]
    MACHINE_CORE = core
    MACHINE_FAMILY = facts["family"]
    MACHINE_SPARE_CORES = "compact cores" if MACHINE_IS_LAPTOP else "the spare cores"
    TSC_GHZ = tsc_ghz


set_machine(*LAPTOP_MACHINE)


def tsc_clause():
    """'the TSC counts at 2.112 GHz, one tick about 0.5 ns' from the rate the harness recorded."""
    if not TSC_GHZ:
        return "this machine's TSC rate is not recorded in this run set"
    return f"the TSC counts at {TSC_GHZ:.3f} GHz, one tick about {1.0 / TSC_GHZ:.1f} ns"


def tie_phrase():
    """How the 10 ns tie rule is worded. On the laptop it is one RDTSC step (measured); elsewhere it is a fixed
    10 ns kept so verdicts compare, and the clock text says what a tick is there."""
    return "one clock tick (10 ns)" if MACHINE_IS_LAPTOP else "10 ns"


def tie_phrase_short():
    return "one 10 ns tick" if MACHINE_IS_LAPTOP else "10 ns"


def tie_text(text):
    """Fill @TIE@ and @TIE_SHORT@ in a text that is written once for every machine."""
    return text.replace("@TIE_SHORT@", tie_phrase_short()).replace("@TIE@", tie_phrase())


def clock_step_phrases():
    """Three wordings about the clock, one for each place that needs it.

    The laptop's RDTSC was observed to tick in steps of about 10 ns, which is why medians of short operations are
    not used there and why the tie rule is 10 ns. On another machine the rules are kept so that results compare,
    and the text gives that machine's tick from the clock rate the harness recorded (a 2.112 GHz TSC ticks
    about every 0.5 ns, so 10 ns is about 21 ticks there)."""
    if MACHINE_IS_LAPTOP:
        return {
            "chart": "because the TSC moves in about 10 ns ticks",
            "cost": "because RDTSC ticks in ~10 ns steps",
            "method": "the TSC ticks in about 10 ns steps on this CPU, so percentile differences under 10 ns are ties, "
                      "and means (not medians) are used for short operations.",
        }
    ticks = f", so 10 ns is about {10.0 * TSC_GHZ:.0f} ticks" if TSC_GHZ else ""
    return {
        "chart": f"(a style kept from an earlier machine whose RDTSC ticked in about 10 ns steps; here {tsc_clause()})",
        "cost": f"a rule kept from an earlier machine whose RDTSC ticked in ~10 ns steps; here {tsc_clause()}",
        "method": "percentile differences under 10 ns are ties and means (not medians) are used for short operations. "
                  "Both rules were set on an earlier machine whose RDTSC ticked in about 10 ns steps and are kept so "
                  f"that results compare; here {tsc_clause()}{ticks}.",
    }


VARIANT_COLOUR = {"rt16blk": "#1f6fd0", "classicblk": "#e8800c", "noop": "#6b7280", "noopblk": "#6b7280"}
VARIANT_LABEL = {"rt16blk": "rt16", "classicblk": "classic", "noop": "noop floor", "noopblk": "noop floor"}
VARIANT_ORDER = ["rt16blk", "classicblk", "noop", "noopblk"]
# The no-book floor that matches each set's harness: the serialised pass and
# the Aeron matcher use the plain noop, the in-process load loop (block shaped
# like the engines) uses noopblk.
FLOOR_VARIANT = {"A": "noop", "B": "noopblk", "C": "noop"}
ENGINE_VARIANTS = ("rt16blk", "classicblk")
TICK_NS = 10.0  # one RDTSC tick on the laptop's CPU (not measured elsewhere): smaller differences are ties
MIN_PASSES = {"A": 3, "B": 3, "C": 5}

# Words the charts use, defined once at the top of the report, for readers who
# have not seen the workload generator. "Sweep" in particular means something
# specific here: one match trading through several resting orders.
TERMS = [
    ("Replay", "Real CME ES order flow (front month, Databento market-by-order data, see Source) fed to each "
     "engine message by message at the venue's own timestamps, one ES book per engine, hot in cache. Latency is completion time minus the message's scheduled arrival, so waiting "
     "in a queue counts. A match is an add that crosses the book."),
    ("Source", "CME E-mini S&P 500 futures (ES): the standard-size S&P 500 index future, $50 times the index, "
     "tick 0.25 points ($12.50), one of the most traded futures in the world (Micro E-mini, MES, is a tenth "
     "the size and not used here). Front month by volume (Databento continuous symbol ES.v.0, in November the "
     "December 2026 contract). Market-by-order feed from Databento (dataset GLBX.MDP3, "
     "schema mbo). Days: 5 Nov 2026 (a sell-off day) and 24 Nov 2026 (a typical day). scripts/es_to_requests.py "
     "turns it into engine requests and changes the feed in these ways: a cancel stamped in the same instant as "
     "a trade or crossing add just before it is moved ahead of that trade (self-match prevention shows up "
     "after the trade in the feed); an iceberg reload (a modify of an order already used up) becomes a new "
     "resting add; an order's hidden quantity is clamped to the size shown (the engine has no hidden size); a "
     "modify that restates what we already hold (an echo amend) is dropped; orders outside a 4096-tick price "
     "band are dropped."),
    ("Window", "The slice of the day that is timed. Everything before it is replayed untimed to build the book."),
    ("speed / max_gap", "Replay speed divides the gaps between the venue's timestamps: speed 1 is real time, "
     "speed 10 is ten times as dense, so queues form. max_gap first caps any single gap (for example 1 ms) so "
     "quiet stretches do not stall the run; the cap is applied before the speed divisor. Speed max (back to "
     "back) ignores timestamps and measures service time and throughput: nothing queues there."),
    ("Oracle", "The venue's own fills for every aggressor, from the feed. After a run the harness compares each "
     "aggressor's engine fills with the venue's (count, resting order, quantity). Up to 1% of aggressors may "
     "differ, because the converter cannot reproduce every detail; aggressors that hit an order the converter "
     "dropped (tainted) are not compared. The report also checks that rt16 and classic produce an identical "
     "whole-day fill stream: where they agree with each other, a mismatch with the venue comes from the data "
     "or the converter, not from one engine."),
    ("Behind a big sweep", "Non-match messages that follow a match which swept 16 or more orders, counted two "
     "ways. By time: the message arrives within 10 us after the sweep. Next 64: it is among the 64 messages "
     "after the sweep. They are compared with all other non-match messages. The question is whether a long "
     "sweep delays the messages queued behind it. The time version needs timestamps, so it does not exist at "
     "speed max."),
    ("Workload", "One-sided: sells rest on the book; buys arrive as IOC orders that only trade. "
     "Cancels and amends (amends are 20% of steps) hit resting sells."),
    ("Match", "One incoming IOC buy. It trades against resting sells, best price first and oldest first "
     "within a price, until it is filled or runs out of price; any rest is cancelled."),
    ("Sweep", "What one match does: walk the resting sells in time order, trading with each in turn. "
     "\"A sweep of 8 orders\" means one buy traded with 8 resting orders. A sweep can cross several "
     "price levels (\"levels swept\") and, in rt16, several 64-byte nodes of up to 16 orders each "
     "(\"nodes read\"). Classic reads one 32-byte order per order swept; rt16 reads one node per "
     "16 and finds how many it fills with one compare on the running totals, so by design its work "
     "per match grows more slowly with sweep length; whether the measured cost does is in the sweep-length charts."),
    ("Large mix", "Every resting order and every buy is 40-400 lots, so most sweeps touch 1-2 orders."),
    ("Mixed mix", "Resting sizes are assumed exchange-like: half are 1 lot, 2% are 200-1000 lots. "
     "Buys are the sum of two such draws, so one larger buy can sweep dozens of small orders. "
     "Not fitted to real data."),
    ("Single / burst N", "Arrival pattern in the load tests: single = evenly spaced messages; burst N = "
     "N messages arriving at the same instant, so p50 includes waiting behind the rest of the burst."),
    ("Saturated", "The engine cannot keep up with the offered rate, so latency measures the queue, "
     "not the engine. Such points are greyed and never get a verdict."),
    ("noop / noopblk", "The harness with no book: the floor that the machine, the harness and Aeron "
     "cost on their own."),
    ("Floor-subtracted", "An engine's latency percentile minus the floor's (noopblk, above) at the same percentile "
     "in the same pass, so it roughly shows what the book adds. Example (made-up numbers): an engine p50 of "
     "37 ns and a floor p50 of 19 ns mean the book adds about 18 ns. Shown p50 to p99.5 only: beyond about p99.5 the "
     "floor itself is machine noise. A point is 'within floor noise' when the per-pass differences do not all have "
     "the same sign, or one is within 10 ns of zero. At speed 1 and 10 the difference includes queueing behind "
     "earlier messages, not only the book's own work. Approximate: percentiles do not subtract exactly (the p99 of "
     "a sum is not the sum of the p99s), so it indicates book cost, not an exact figure."),
]

CLAMP_REFUSE_FRACTION = 0.001
SATURATED_COLOUR = "#c4c8cf"
STEP_BELOW_NS = 200.0  # RDTSC ticks in ~10 ns steps on the laptop: draw lower values as steps
MIX_LABEL = {"large": "large-size mix", "mixed": "mixed-size mix"}
SET_LABEL = {
    "A": "A: in-process service time (serialised)",
    "B": "B: in-process load sweep",
    "C": "C: Aeron IPC end to end",
}
TYPE_LIST = ["add", "cancel", "match", "amend"]
PERCENTILE_TICKS = [
    (2, "50%"), (10, "90%"), (100, "99%"), (1e3, "99.9%"), (1e4, "99.99%"),
    (1e5, "99.999%"), (1e6, "99.9999%"),
]
# The panels the per-type and floor charts show for each set (a chart of every
# panel would be unreadable); a set falls back to whatever it has.
HEADLINE_PANELS = {
    "A": [(0, 0)],
    "B": [(10_000_000, 1), (10_000_000, 100)],
    "C": [(10_000_000, 1), (1_000_000, 1), (10_000_000, 100)],
}
# Set B: a point is past saturation if the median late fraction exceeds this
# or the median largest backlog exceeds BACKLOG_LIMIT messages. Set C: any
# back-pressure on the producer.
LATE_FRACTION_LIMIT = 0.5
BACKLOG_LIMIT = 100_000
# Set B uses the median over passes; set C counts a point saturated if ANY pass
# saw producer back-pressure.

PAGE_STYLE = """
dl.terms{display:grid;grid-template-columns:max-content 1fr;gap:6px 16px;margin:0}
dl.terms dt{font-weight:600}
dl.terms dd{margin:0}
@media (max-width:600px){dl.terms{grid-template-columns:1fr}dl.terms dd{margin-bottom:8px}}
:root { --ink:#1f2933; --muted:#616e7c; --rule:#d9dee5; --paper:#ffffff; --wash:#f5f7fa;
        --rt16:#1f6fd0; --classic:#e8800c; --noop:#6b7280; }
* { box-sizing: border-box; }
body { margin:0; background:var(--wash); color:var(--ink);
       font-family: Inter, "Segoe UI", system-ui, -apple-system, sans-serif; line-height:1.45; }
main { max-width:1280px; margin:0 auto; padding:24px 20px 64px; }
h1 { font-size:26px; margin:0 0 4px; }
h2 { font-size:20px; margin:40px 0 8px; padding-top:16px; border-top:1px solid var(--rule); }
h3 { font-size:16px; margin:24px 0 4px; }
.meta { display:flex; flex-wrap:wrap; gap:8px 24px; color:var(--muted); font-size:14px; margin:8px 0 16px; }
.meta b { color:var(--ink); font-weight:600; }
.card { background:var(--paper); border:1px solid var(--rule); border-radius:8px; padding:12px; margin:12px 0; }
.caption { color:var(--muted); font-size:13px; margin:4px 4px 0; }
table { border-collapse:collapse; width:100%; font-size:13px; }
th, td { text-align:right; padding:4px 8px; border-bottom:1px solid var(--rule); }
th:first-child, td:first-child, td.left, th.left { text-align:left; }
th { color:var(--muted); font-weight:600; position:sticky; top:0; background:var(--paper); }
td.holds { color:#0b6b3a; font-weight:600; }
td.overlap { color:#8a5a00; }
.swatch { display:inline-block; width:10px; height:10px; border-radius:2px; margin-right:4px; }
.highlight p, .bottom-line p { max-width: 70ch; margin: 6px 4px; font-size: 14px; }
.card { overflow-x: auto; }
.note { background:#fff8e6; border:1px solid #f0d58a; border-radius:6px; padding:8px 12px; font-size:13px; }
nav a { margin-right:14px; font-size:14px; color:var(--rt16); text-decoration:none; }
nav.topnav { display:flex; flex-wrap:wrap; gap:6px 4px; padding:8px 0 10px; border-bottom:1px solid var(--rule); margin-bottom:8px; }
nav.topnav a { margin-right:10px; }
nav.topnav a.current { color:var(--ink); font-weight:700; }
.toc { font-size:14px; margin:8px 0 4px; }
.toc a { margin-right:12px; color:var(--rt16); text-decoration:none; white-space:nowrap; }
.scroll { overflow-x:auto; }
a.details { display:inline-block; margin:6px 4px 2px; font-size:14px; color:var(--rt16); text-decoration:none; font-weight:600; }
.bottom-line p { max-width:80ch; }
td.small { color:#6b7280; }
h2.first { border-top:0; margin-top:16px; }
@media (max-width:600px){ main{padding:12px 16px 48px} h1{font-size:22px} th,td{padding:4px 5px} }
"""


# ----------------------------------------------------------------- small helpers
def human_ns(value):
    if value is None or (isinstance(value, float) and math.isnan(value)):
        return "-"
    if value >= 1e6:
        return f"{value / 1e6:.2f} ms"
    if value >= 1e3:
        return f"{value / 1e3:.2f} us"
    return f"{value:.1f} ns"


def human_rate(rate):
    if not rate:
        return "n/a"
    if rate >= 1e6:
        return f"{rate / 1e6:g}M/s"
    if rate >= 1e3:
        return f"{rate / 1e3:g}K/s"
    return f"{rate:g}/s"


def panel_title(set_name, rate, burst):
    if set_name == "A":
        return "serialised, one message at a time"
    return f"{human_rate(rate)}, burst {burst}"


def to_float(text, default=float("nan")):
    try:
        return float(text)
    except (TypeError, ValueError):
        return default


def spread(values):
    """(min, median, max) of a list, or None when it is empty."""
    values = [value for value in values if value is not None and not math.isnan(value)]
    if not values:
        return None
    return (min(values), statistics.median(values), max(values))


def newest_hist_path(csv_path):
    """FILE.hist.csv or FILE.hist.csv.gz, whichever exists; the newer one if both do (a re-run after gzipping)."""
    plain = csv_path + ".hist.csv"
    candidates = [path for path in (plain, plain + ".gz") if os.path.exists(path)]
    return max(candidates, key=os.path.getmtime) if candidates else plain


def read_csv_rows(path):
    # Histogram files are gzipped before a results folder is committed (they
    # are most of its size), so read FILE.gz when it is what exists.
    if path.endswith(".gz"):
        with gzip.open(path, "rt", newline="") as handle:
            return list(csv.DictReader(handle))
    with open(path, newline="") as handle:
        return list(csv.DictReader(handle))


# ----------------------------------------------------------------- histograms
class Histogram:
    """Sorted buckets (low, high, count) with cumulative counts for quantiles."""

    def __init__(self, buckets):
        self.buckets = sorted(buckets)
        self.cumulative = []
        running = 0
        for _, _, count in self.buckets:
            running += count
            self.cumulative.append(running)
        self.total = running

    def value_of_bucket(self, index):
        low, high, _ = self.buckets[index]
        if high - low <= 1.0001:  # the 1 ns buckets: the tick value itself
            return low
        return math.sqrt(low * high)

    def quantile(self, fraction):
        """The value at sorted rank floor(fraction * (n - 1)), as the harness does."""
        if self.total == 0:
            return float("nan")
        rank = min(self.total - 1, int(fraction * (self.total - 1)))
        return self.value_of_bucket(bisect.bisect_right(self.cumulative, rank))

    def maximum(self):
        return self.value_of_bucket(len(self.buckets) - 1) if self.buckets else float("nan")

    def mean(self):
        if self.total == 0:
            return float("nan")
        return sum(self.value_of_bucket(index) * count
                   for index, (_, _, count) in enumerate(self.buckets)) / self.total


# ----------------------------------------------------------------- loading
def run_facts(runset):
    """[(label, text)] on how fit the runs were: whether memory was locked in the Aeron runs (columns
    mlockall_matcher and mlockall_producer), how many WARNING lines run.log holds (power or governor state not
    fit to time on), and whether the CPU's thermal-throttle counts grew during the run (box state lines only).
    Example: ('memory locked (Aeron runs)', 'matcher 180 of 180, producer 0 of 180 (failed (ENOMEM) 180)')."""
    facts = []
    info = runset.run_log
    totals = {role: sum(counts.values()) for role, counts in runset.mlock.items()}
    if any(totals.values()):
        parts = []
        for role in ("matcher", "producer"):
            counts = runset.mlock[role]
            failures = ", ".join(f"{outcome} {count}" for outcome, count in sorted(counts.items()) if outcome != "locked")
            parts.append(f"{role} {counts.get('locked', 0)} of {totals[role]}" + (f" ({failures})" if failures else ""))
        facts.append(("memory locked (Aeron runs)", ", ".join(parts)))
    else:
        facts.append(("memory locked (Aeron runs)", "no Aeron runs with the mlockall columns"))
    facts.append(("WARNING lines in run.log", str(info["warnings"])))
    throttle = info["throttle"]
    if throttle:
        grew = (f"grew in {throttle['grew']} of {throttle['runs']} runs" if throttle["grew"]
                else f"did not grow in any of {throttle['runs']} runs")
        facts.append(("thermal throttle counts", f"{grew} (over the whole run: core +{throttle['core_growth']}, "
                                                 f"package +{throttle['package_growth']})"))
    return facts


def parse_machine_line(line):
    """('NAME', 'CPU', 'CORE') from a run.log line 'machine NAME, CPU, core N', else None."""
    match = re.match(r"machine ([^,]+), ([^,]+), core (\d+)$", line)
    return match.groups() if match else None


class RunSet:
    """Everything read from one results directory."""

    def __init__(self, results_dir):
        self.results_dir = results_dir
        self.run_log = {}
        self.refused = []  # (file, reason)
        # hists[(set, mix, rate, burst, variant, kind)][seed] = Histogram
        self.hists = defaultdict(dict)
        # rows[(set, mix, rate, burst, variant)][seed] = csv row (dict)
        self.rows = defaultdict(dict)
        # bins[(mix, variant)][seed] = list of bins rows
        self.bins = defaultdict(dict)
        self.stats_rows = []
        self.stats_note = ""
        self.books_seen = set()
        self.mlock = {"matcher": defaultdict(int), "producer": defaultdict(int)}  # outcome -> Aeron runs
        self.clamped_total = self.clamped_samples = self.worst_negative = 0.0
        self.load()

    # -- run.log
    def read_run_log(self):
        path = os.path.join(self.results_dir, "run.log")
        info = {"commit": "?", "dirty": "?", "profile": "?", "ac": "?", "cpu": "?", "date": "?",
                "governor": "?", "no_turbo": "?", "nohz_full": "?", "machine": LAPTOP_MACHINE,
                "warnings": 0, "throttle": None}
        throttle_before = {}
        throttle_grew, throttle_runs = 0, 0
        first_throttle = last_throttle = None
        if os.path.exists(path):
            for line in open(path):
                line = line.strip()
                if line.startswith("WARNING"):
                    info["warnings"] += 1
                state = re.match(r"\S+ state (before|after) (\S+) .*\bthrottled=(\d+)/(\d+)", line)
                if state:
                    counts = (int(state.group(3)), int(state.group(4)))
                    first_throttle = first_throttle or counts
                    last_throttle = counts
                    if state.group(1) == "before":
                        throttle_before[state.group(2)] = counts
                    elif state.group(2) in throttle_before:
                        throttle_runs += 1
                        if counts != throttle_before[state.group(2)]:
                            throttle_grew += 1
                machine = parse_machine_line(line)
                if machine:
                    info["machine"] = machine
                    continue
                for key in ("governor", "no_turbo", "nohz_full"):
                    if re.match(key + r" \S+$", line):
                        info[key] = line.split()[1]
                match = re.match(r"commit (\S+)\s*(\S*)", line)
                if match:
                    info["commit"] = match.group(1)
                    info["dirty"] = match.group(2) or "?"
                elif line.startswith("platform_profile "):
                    info["profile"] = line.split(None, 1)[1]
                elif line.startswith("ac "):
                    info["ac"] = "on mains" if line.split()[1] == "1" else "on battery"
                elif line.startswith("cpu "):
                    info["cpu"] = line.split(None, 1)[1]
                elif line.startswith("date "):
                    info["date"] = line.split(None, 1)[1]
                elif line.startswith("books ") and "extra" in line:
                    info["extra"] = line
        if first_throttle:
            info["throttle"] = dict(runs=throttle_runs, grew=throttle_grew,
                                    core_growth=last_throttle[0] - first_throttle[0],
                                    package_growth=last_throttle[1] - first_throttle[1])
        self.run_log = info
        set_machine(*info["machine"], tsc_ghz=self.recorded_tsc_ghz())

    def recorded_tsc_ghz(self):
        """The 'tsc 2.112 GHz' the harness prints first in each output file, from the first file that has it."""
        for name in sorted(os.listdir(self.results_dir)):
            if name.endswith(".txt") and name[0] in "ABC":
                with open(os.path.join(self.results_dir, name), errors="replace") as handle:
                    match = re.match(r"tsc ([\d.]+) GHz", handle.readline())
                if match:
                    return float(match.group(1))
        return None

    # -- which files are clean timings
    def stats_on(self, csv_path):
        """True for a run written with the engine's counters on: not a timing."""
        if os.path.basename(csv_path).startswith("D_"):
            return True
        text_path = re.sub(r"\.csv$", ".txt", csv_path)
        if os.path.exists(text_path):
            with open(text_path, errors="replace") as handle:
                return "[stats on" in handle.read()
        return False

    def read_hist_file(self, hist_path, set_name, seed, ok_keys, csv_path):
        """Add one FILE.hist.csv: only for runs the csv says were ok."""
        per_run = defaultdict(list)
        for row in read_csv_rows(hist_path):
            rate = int(float(row["rate"])) if row["rate"] else 0
            burst = int(float(row["burst"])) if row["burst"] else 0
            key = (row["mix"], rate, burst, row["variant"])
            per_run[(key, row["type"])].append(
                (float(row["bucket_low_ns"]), float(row["bucket_high_ns"]), int(row["count"])))
        for (key, kind), buckets in per_run.items():
            mix, rate, burst, variant = key
            if (mix, rate, burst, variant) not in ok_keys:
                continue
            self.hists[(set_name, mix, rate, burst, variant, kind)][seed] = Histogram(buckets)

    def load(self):
        self.read_run_log()
        names = sorted(os.listdir(self.results_dir))
        patterns = {
            "A": re.compile(r"^A_seed(\d+)_(\w+)\.csv$"),
            "B": re.compile(r"^B_p(\d+)_(\w+)\.csv$"),
            "C": re.compile(r"^C_p(\d+)\.csv$"),
        }
        for name in names:
            path = os.path.join(self.results_dir, name)
            for set_name, pattern in patterns.items():
                match = pattern.match(name)
                if match:
                    self.load_timing_file(set_name, int(match.group(1)), path)
        self.load_stats()

    def load_timing_file(self, set_name, seed, csv_path):
        if self.stats_on(csv_path):
            self.refused.append((os.path.basename(csv_path), "counters on: not a clean timing"))
            return
        # A and C keep their rows in the main csv; B keeps the load rows in .load.csv.
        rows_path = csv_path + ".load.csv" if set_name == "B" else csv_path
        if not os.path.exists(rows_path):
            return
        ok_keys = set()
        for row in read_csv_rows(rows_path):
            rate = int(float(row["rate"])) if row.get("rate") else 0
            burst = int(float(row["burst"])) if row.get("burst") else 0
            key = (row["mix"], rate, burst, row["variant"])
            self.books_seen.add(row["books"])
            if set_name == "C" and "mlockall_matcher" in row:
                for role in ("matcher", "producer"):
                    outcome = row.get("mlockall_" + role, "") or "unknown"
                    self.mlock[role]["locked" if outcome == "ok" else outcome] += 1
            if row.get("ok") != "1":
                self.refused.append((f"{os.path.basename(rows_path)} {key}", "ok=0 (mismatch or failed run)"))
                continue
            if row.get("stats") == "1":
                self.refused.append((f"{os.path.basename(rows_path)} {key}", "stats=1: counters on, not a clean timing"))
                continue
            if row.get("clamped") not in (None, ""):
                clamped = to_float(row["clamped"], 0.0)
                samples = max(to_float(row.get("n"), 1.0), 1.0)
                if clamped / samples > CLAMP_REFUSE_FRACTION:
                    self.refused.append((f"{os.path.basename(rows_path)} {key}",
                                         f"{clamped:.0f} of {samples:.0f} completion stamps came before their arrival "
                                         f"tick (over {CLAMP_REFUSE_FRACTION:.1%})"))
                    continue
                # Totals count accepted rows only.
                self.clamped_total += clamped
                self.clamped_samples += samples
                self.worst_negative = max(self.worst_negative, to_float(row.get("worst_negative_ticks"), 0.0))
            ok_keys.add(key)
            self.rows[(set_name,) + key][seed] = row
        hist_path = newest_hist_path(csv_path)
        if os.path.exists(hist_path):
            self.read_hist_file(hist_path, set_name, seed, ok_keys, csv_path)
        bins_path = csv_path + ".bins.csv"
        if set_name == "A" and os.path.exists(bins_path):
            for row in read_csv_rows(bins_path):
                self.bins[(row["mix"], row["variant"])].setdefault(seed, []).append(row)

    def load_stats(self):
        for name in sorted(os.listdir(self.results_dir)):
            if name.startswith("D_stats") and name.endswith(".stats.csv"):
                self.stats_rows.extend(read_csv_rows(os.path.join(self.results_dir, name)))
                self.stats_note = name

    # -- queries
    def sets_present(self):
        return [name for name in "ABC" if any(key[0] == name for key in self.rows)]

    def mixes(self, set_name):
        return sorted({key[1] for key in self.rows if key[0] == set_name})

    def panels(self, set_name, mix):
        return sorted({(key[2], key[3]) for key in self.rows if key[0] == set_name and key[1] == mix})

    def variants(self, set_name, mix, rate, burst):
        present = {key[4] for key in self.rows if key[:4] == (set_name, mix, rate, burst)}
        return [variant for variant in VARIANT_ORDER if variant in present]

    def seeds_of(self, set_name, mix, rate, burst, variant, kind="all"):
        return sorted(self.hists.get((set_name, mix, rate, burst, variant, kind), {}))

    def hist(self, set_name, mix, rate, burst, variant, kind="all"):
        return self.hists.get((set_name, mix, rate, burst, variant, kind), {})

    def headline_panels(self, set_name, mix):
        have = self.panels(set_name, mix)
        chosen = [panel for panel in HEADLINE_PANELS.get(set_name, []) if panel in have]
        return chosen or have[:2]

    def passes(self, set_name, mix, rate, burst, variant):
        """Return the sorted seeds with a CSV row for this run."""
        return sorted(self.rows.get((set_name, mix, rate, burst, variant), {}))

    def bins_of(self, mix, variant):
        """Return the set A bins rows by seed."""
        return self.bins.get((mix, variant), {})

    def hist_values(self, set_name, mix, rate, burst, variant, fraction):
        """Return one histogram quantile per seed."""
        return {seed: histogram.quantile(fraction)
                for seed, histogram in self.hist(set_name, mix, rate, burst, variant).items()}

    def csv_values(self, set_name, mix, rate, burst, variant, column):
        """Return one numeric CSV column by seed."""
        return {seed: to_float(row.get(column))
                for seed, row in self.rows.get((set_name, mix, rate, burst, variant), {}).items()}


# ----------------------------------------------------------------- spectrum maths
def quantile_grid(sample_count, points=70):
    """Odds values 1/(1-q) from 2 up to the sample count, log-spaced."""
    top = max(2.0, float(sample_count))
    grid = []
    for index in range(points):
        odds = 2.0 * (top / 2.0) ** (index / (points - 1))
        grid.append(odds)
    return grid


def spectrum_over_seeds(seed_hists):
    """{seed: Histogram} -> (odds_grid, [(min, median, max) per grid point], max_spread)."""
    sample_count = min(histogram.total for histogram in seed_hists.values())
    grid = quantile_grid(sample_count)
    bands = []
    for odds in grid:
        fraction = 1.0 - 1.0 / odds
        values = [histogram.quantile(fraction) for histogram in seed_hists.values()]
        bands.append(spread(values))
    max_spread = spread([histogram.maximum() for histogram in seed_hists.values()])
    return grid, bands, max_spread, sample_count


def add_spectrum_traces(figure, row, col, seed_hists, variant, show_legend, name_suffix="", dashed=False):
    """One variant's median line, min-max band and max marker on one panel.

    dashed draws the median line dashed: the replay charts use it for the noop
    floor so it reads as a reference rather than a third engine."""
    if not seed_hists:
        return
    colour = VARIANT_COLOUR[variant]
    label = VARIANT_LABEL[variant] + name_suffix
    grid, bands, max_spread, sample_count = spectrum_over_seeds(seed_hists)
    floor = lambda value: max(value, 1.0)
    # Split into runs below and above the step threshold, sharing the boundary
    # point, so low values draw as steps (the clock moves in ~10 ns jumps) and
    # the rest as a plain line.
    segments = []
    start = 0
    below = bands[0][1] < STEP_BELOW_NS
    for index in range(1, len(bands) + 1):
        now_below = bands[index][1] < STEP_BELOW_NS if index < len(bands) else None
        if now_below != below:
            segments.append((start, min(index + 1, len(bands)), below))
            start = index
            below = now_below
    first_trace = True
    for begin, end, is_step in segments:
        shape = "hv" if is_step else "linear"
        xs = grid[begin:end]
        lows = [floor(band[0]) for band in bands[begin:end]]
        mids = [floor(band[1]) for band in bands[begin:end]]
        highs = [floor(band[2]) for band in bands[begin:end]]
        figure.add_trace(go.Scatter(x=xs, y=highs, mode="lines", line=dict(width=0, shape=shape),
                                    hoverinfo="skip", showlegend=False, legendgroup=variant),
                         row=row, col=col)
        figure.add_trace(go.Scatter(x=xs, y=lows, mode="lines", line=dict(width=0, shape=shape),
                                    fill="tonexty", fillcolor=colour + "26", hoverinfo="skip",
                                    showlegend=False, legendgroup=variant), row=row, col=col)
        figure.add_trace(go.Scatter(x=xs, y=mids, mode="lines",
                                    line=dict(width=2, color=colour, shape=shape, dash="dash" if dashed else "solid"),
                                    name=label, legendgroup=variant,
                                    showlegend=show_legend and first_trace,
                                    hovertemplate=label + " %{y:,.0f} ns at 1 in %{x:,.0f}<extra></extra>"),
                         row=row, col=col)
        first_trace = False
    if max_spread:
        figure.add_trace(go.Scatter(
            x=[sample_count], y=[floor(max_spread[1])], mode="markers",
            marker=dict(color=colour, symbol="diamond", size=9, line=dict(color="white", width=1)),
            error_y=dict(type="data", symmetric=False, array=[floor(max_spread[2]) - floor(max_spread[1])],
                         arrayminus=[floor(max_spread[1]) - floor(max_spread[0])], color=colour, thickness=1,
                         width=3),
            legendgroup=variant, showlegend=False,
            hovertemplate=label + " max %{y:,.0f} ns<extra></extra>"), row=row, col=col)


def style_spectrum_axes(figure, rows, cols, sample_count):
    # Keep the last percentile label clear of the "max" label at the right edge.
    ticks = [(odds, text) for odds, text in PERCENTILE_TICKS if odds <= sample_count / 8]
    tickvals = [odds for odds, _ in ticks] + [sample_count]
    ticktext = [text for _, text in ticks] + ["max"]
    figure.update_xaxes(type="log", tickmode="array", tickvals=tickvals, ticktext=ticktext,
                        range=[math.log10(2) - 0.05, math.log10(sample_count) + 0.12],
                        gridcolor="#e6e9ee", tickfont=dict(size=10), tickangle=0)
    figure.update_yaxes(type="log", dtick=1, tickformat="~s", gridcolor="#e6e9ee", tickfont=dict(size=10))
    for row in range(1, rows + 1):
        figure.update_yaxes(title_text="latency (ns)", row=row, col=1)


def base_layout(figure, title, height, width=1200):
    figure.update_layout(
        template="plotly_white", title=dict(text=title, x=0.01, y=0.985, yanchor="top", font=dict(size=18)),
        font=dict(family="Inter, Segoe UI, system-ui, sans-serif", size=12, color="#1f2933"),
        height=height, width=width, margin=dict(l=70, r=30, t=130, b=60),
        legend=dict(orientation="h", yanchor="bottom", x=1.0, xanchor="right",
                    y=1.0 + 62.0 / max(200.0, height - 190.0)), hovermode="closest")


# ----------------------------------------------------------------- figures
class Figures:
    """Collects (name, figure, caption) in report order."""

    def __init__(self):
        self.items = []  # (section, name, figure, caption)

    def add(self, section, name, figure, caption):
        self.items.append((section, name, figure, caption))


def caption_for(what, seed_count, extra=""):
    text = f"{what} Machine: {MACHINE}. {seed_count} seed(s)/pass(es) per point."
    return text + (" " + extra if extra else "")


def chart_spectrum(runset, figures):
    for set_name in runset.sets_present():
        for mix in runset.mixes(set_name):
            panels = [panel for panel in runset.panels(set_name, mix)
                      if any(runset.hist(set_name, mix, panel[0], panel[1], variant)
                             for variant in VARIANT_ORDER)]
            if not panels:
                continue
            cols = 1 if len(panels) == 1 else (2 if len(panels) <= 4 else 3)
            rows = math.ceil(len(panels) / cols)
            figure = make_subplots(rows=rows, cols=cols, shared_xaxes=False, shared_yaxes=False,
                                   subplot_titles=[panel_title(set_name, *panel) for panel in panels],
                                   vertical_spacing=0.10 if rows > 1 else 0.05, horizontal_spacing=0.07)
            sample_count = 2
            seed_total = 0
            for index, (rate, burst) in enumerate(panels):
                row, col = index // cols + 1, index % cols + 1
                for variant in runset.variants(set_name, mix, rate, burst):
                    seed_hists = runset.hist(set_name, mix, rate, burst, variant)
                    if not seed_hists:
                        continue
                    add_spectrum_traces(figure, row, col, seed_hists, variant, show_legend=index == 0)
                    sample_count = max(sample_count, min(item.total for item in seed_hists.values()))
                    seed_total = max(seed_total, len(seed_hists))
            style_spectrum_axes(figure, rows, cols, sample_count)
            base_layout(figure, f"Percentile spectrum, {SET_LABEL[set_name]}, {MIX_LABEL.get(mix, mix)}",
                        height=380 * rows + 120, width=1200 if cols < 3 else 1500)
            caption = caption_for(
                "Latency at each percentile (x: 1/(1-q), log; y: ns, log). Line = median over seeds, band = min to max "
                "over seeds, diamond with bar = the maximum. Each percentile is read per seed, then aggregated; "
                "histograms are never pooled. Below 200 ns the line is drawn as steps " + clock_step_phrases()["chart"] + ". Values under 1 ns are drawn at 1 ns. Burst sizes are separate panels with their "
                "own axes.", seed_total)
            figures.add("1. Percentile spectrum", f"spectrum_{set_name}_{mix}", figure, caption)


def load_point(runset, set_name, mix, rate, burst, variant, column):
    """(min, median, max) over passes of one csv column."""
    return spread(runset.csv_values(set_name, mix, rate, burst, variant, column).values())


def late_start_fraction(late, burst):
    """Fraction of arrival groups whose first message started late, from the harness's late_frac.

    The harness counts every message of a block except the first as late (it has
    already arrived when the block starts), so with bursts of N the raw late_frac
    sits at (N-1)/N even when the engine keeps up. Taking that baseline off and
    scaling by N leaves the fraction of bursts that began before the previous
    one had been finished. For burst 1 this is the raw late_frac."""
    size = max(burst, 1)
    return max(0.0, late * size - (size - 1.0))


def is_saturated(runset, set_name, mix, rate, burst, variant):
    """True if this (panel, variant) is past saturation: its latency is queueing, not service time."""
    if set_name == "B":  # median over passes
        late = spread(late_start_fraction(value, burst)
                      for value in runset.csv_values(set_name, mix, rate, burst, variant, "late_frac").values())
        backlog = load_point(runset, set_name, mix, rate, burst, variant, "max_backlog")
        return bool((late and late[1] > LATE_FRACTION_LIMIT) or (backlog and backlog[1] > BACKLOG_LIMIT))
    if set_name == "C":  # any pass
        return any(value > 0 for value in runset.csv_values(set_name, mix, rate, burst, variant, "backpressure").values())
    return False


def panel_saturated(runset, set_name, mix, rate, burst):
    return any(is_saturated(runset, set_name, mix, rate, burst, variant)
               for variant in runset.variants(set_name, mix, rate, burst))


def chart_load(runset, figures):
    for set_name in ("B", "C"):
        for mix in runset.mixes(set_name):
            bursts = sorted({burst for (_, burst) in runset.panels(set_name, mix)})
            for burst in bursts:  # never two burst sizes on one axis
                rates = sorted({rate for (rate, one_burst) in runset.panels(set_name, mix) if one_burst == burst})
                has_late = set_name == "B"
                figure = make_subplots(specs=[[{"secondary_y": has_late}]])
                side = dict(secondary_y=False) if has_late else {}
                pass_count = 0
                for variant in runset.variants(set_name, mix, rates[0], burst):
                    colour = VARIANT_COLOUR[variant]
                    label = VARIANT_LABEL[variant]
                    for column, percentile, dash in (("p50", "p50", "solid"), ("p99", "p99", "dash"),
                                                     ("p999", "p99.9", "dot")):
                        points = [(rate, load_point(runset, set_name, mix, rate, burst, variant, column))
                                  for rate in rates]
                        points = [(rate, point) for rate, point in points if point]
                        if not points:
                            continue
                        pass_count = max(pass_count, len(runset.passes(set_name, mix, rates[0], burst, variant)))
                        clear = [(rate, point) for rate, point in points
                                 if not is_saturated(runset, set_name, mix, rate, burst, variant)]
                        past = [(rate, point) for rate, point in points
                                if is_saturated(runset, set_name, mix, rate, burst, variant)]
                        if clear:
                            xs = [rate for rate, _ in clear]
                            figure.add_trace(go.Scatter(
                                x=xs + xs[::-1],
                                y=[max(point[2], 1) for _, point in clear] + [max(point[0], 1) for _, point in clear][::-1],
                                mode="lines", fill="toself", fillcolor=colour + "1f", line=dict(width=0),
                                hoverinfo="skip", showlegend=False, legendgroup=variant), **side)
                            figure.add_trace(go.Scatter(
                                x=xs, y=[max(point[1], 1) for _, point in clear], mode="lines+markers",
                                line=dict(color=colour, dash=dash, width=2), marker=dict(size=6, color=colour),
                                name=label, legendgroup=variant, showlegend=percentile == "p50",
                                hovertemplate=f"{label} {percentile} %{{y:,.0f}} ns at %{{x:,.0f}}/s<extra></extra>"), **side)
                        if past:
                            # Past saturation: grey, joined to the last clear point so the line reads as continuing.
                            joined = ([clear[-1]] if clear else []) + past
                            figure.add_trace(go.Scatter(
                                x=[rate for rate, _ in joined], y=[max(point[1], 1) for _, point in joined],
                                mode="lines+markers", line=dict(color=SATURATED_COLOUR, dash=dash, width=2),
                                marker=dict(size=6, color=SATURATED_COLOUR), showlegend=False, legendgroup=variant,
                                hovertemplate=f"{label} {percentile} (saturated) %{{y:,.0f}} ns at %{{x:,.0f}}/s<extra></extra>"), **side)
                    if has_late:
                        late_points = [(rate, spread(late_start_fraction(value, burst) for value in
                                                     runset.csv_values(set_name, mix, rate, burst, variant, "late_frac").values()))
                                       for rate in rates]
                        late_points = [(rate, point) for rate, point in late_points if point]
                        if late_points:
                            figure.add_trace(go.Scatter(
                                x=[rate for rate, _ in late_points], y=[point[1] for _, point in late_points],
                                mode="lines", line=dict(color=colour, width=1), opacity=0.45,
                                showlegend=False, legendgroup=variant,
                                hovertemplate=f"{label} late %{{y:.0%}}<extra></extra>"), secondary_y=True)
                # A compact key: colour = engine (above), line style = percentile (here).
                for percentile, dash in (("p50", "solid"), ("p99", "dash"), ("p99.9", "dot")):
                    figure.add_trace(go.Scatter(x=[None], y=[None], mode="lines", name=percentile,
                                                line=dict(color="#1f2933", dash=dash, width=2)), **side)
                figure.add_trace(go.Scatter(x=[None], y=[None], mode="lines", name="past saturation",
                                            line=dict(color=SATURATED_COLOUR, width=2)), **side)
                if has_late:
                    figure.add_trace(go.Scatter(x=[None], y=[None], mode="lines", name="late-start fraction (right axis)",
                                                line=dict(color="#1f2933", width=1)), secondary_y=True)
                figure.update_xaxes(type="log", title_text="offered load (messages/s)", tickvals=rates,
                                    ticktext=[human_rate(rate) for rate in rates], gridcolor="#e6e9ee")
                figure.update_yaxes(type="log", dtick=1, tickformat="~s", title_text="latency (ns)",
                                    gridcolor="#e6e9ee", **side)
                if has_late:
                    figure.update_yaxes(title_text="late-start fraction", range=[0, 1.02], tickvals=[0, 0.25, 0.5, 0.75, 1],
                                        tickformat=".0%", showgrid=False, secondary_y=True)
                base_layout(figure, f"Latency vs offered load, {SET_LABEL[set_name]}, {MIX_LABEL.get(mix, mix)}, burst {burst}",
                            height=560)
                figure.update_layout(margin=dict(l=70, r=70, t=70, b=120),
                                     legend=dict(orientation="h", x=0.5, xanchor="center", y=-0.18, yanchor="top"))
                rule = (f"median late-start fraction above {LATE_FRACTION_LIMIT:.0%} or median largest backlog above "
                        f"{BACKLOG_LIMIT:,} messages (median over passes)" if set_name == "B"
                        else "producer back-pressure in any pass")
                caption = caption_for(
                    f"p50 (solid), p99 (dashed), p99.9 (dotted) vs offered load: median over passes, band = min to max. "
                    f"Faint lines (right axis) = fraction of arrival groups whose first message started late (for bursts of N, the "
                    f"harness's late fraction minus its (N-1)/N baseline, scaled by N). Points in grey are past "
                    f"saturation ({rule}); read them as queueing, not service time.", pass_count)
                figures.add("2. Latency vs offered load", f"load_{set_name}_{mix}_burst{burst}", figure, caption)


def chart_per_type(runset, figures):
    for set_name in runset.sets_present():
        for mix in runset.mixes(set_name):
            for rate, burst in runset.headline_panels(set_name, mix):
                if not any(runset.hist(set_name, mix, rate, burst, variant, kind)
                           for variant in VARIANT_ORDER for kind in TYPE_LIST):
                    continue
                figure = make_subplots(rows=2, cols=2, shared_xaxes=False, shared_yaxes=False,
                                       subplot_titles=[name for name in TYPE_LIST],
                                       vertical_spacing=0.12, horizontal_spacing=0.07)
                sample_count = 2
                seed_total = 0
                for index, kind in enumerate(TYPE_LIST):
                    row, col = index // 2 + 1, index % 2 + 1
                    for variant in runset.variants(set_name, mix, rate, burst):
                        seed_hists = runset.hist(set_name, mix, rate, burst, variant, kind)
                        if not seed_hists or min(item.total for item in seed_hists.values()) < 2:
                            continue
                        add_spectrum_traces(figure, row, col, seed_hists, variant, show_legend=index == 0)
                        sample_count = max(sample_count, min(item.total for item in seed_hists.values()))
                        seed_total = max(seed_total, len(seed_hists))
                style_spectrum_axes(figure, 2, 2, sample_count)
                base_layout(figure, f"Per-type spectrum, {SET_LABEL[set_name]}, {MIX_LABEL.get(mix, mix)}, "
                                    f"{panel_title(set_name, rate, burst)}", height=800)
                caption = caption_for(
                    "The percentile spectrum split by message type; a match is one IOC buy sweeping resting sells (see Terms). "
                    "Type counts differ, so the far right of a rare type is thin.", seed_total)
                figures.add("3. Per-type spectrum", f"pertype_{set_name}_{mix}_{rate}_{burst}", figure, caption)


def chart_cost(runset, figures):
    for mix in runset.mixes("A"):
        variants = runset.variants("A", mix, 0, 0)
        if not variants:
            continue
        figure = make_subplots(rows=1, cols=2, column_widths=[0.28, 0.72], horizontal_spacing=0.10,
                               subplot_titles=["throughput, back to back (ns per message)",
                                               "serialised mean latency by type (ns)"])
        seed_total = 0
        for variant in variants:
            seed_total = max(seed_total, len(runset.passes("A", mix, 0, 0, variant)))
            colour = VARIANT_COLOUR[variant]
            label = VARIANT_LABEL[variant]
            per_message = load_point(runset, "A", mix, 0, 0, variant, "thr_med")
            if per_message:
                # The engines' throughput pass runs in blocks; the plain noop runs per message.
                bar_label = "noop floor<br>(per-message harness,<br>not comparable)" if variant == "noop" else label
                figure.add_trace(go.Scatter(
                    x=[bar_label], y=[per_message[1]], mode="markers", name=label, legendgroup=variant,
                    marker=dict(size=12, color=colour),
                    error_y=dict(type="data", symmetric=False, array=[per_message[2] - per_message[1]],
                                 arrayminus=[per_message[1] - per_message[0]], color=colour, thickness=2, width=6)),
                    row=1, col=1)
            xs, ys, up, down = [], [], [], []
            for kind in TYPE_LIST:
                values = load_point(runset, "A", mix, 0, 0, variant, f"{kind}_mean")
                if values and values[1] > 0:
                    xs.append(kind)
                    ys.append(values[1])
                    up.append(values[2] - values[1])
                    down.append(values[1] - values[0])
            if xs:
                figure.add_trace(go.Scatter(
                    x=xs, y=ys, mode="markers", name=label, legendgroup=variant, showlegend=False,
                    marker=dict(size=12, color=colour),
                    error_y=dict(type="data", symmetric=False, array=up, arrayminus=down, color=colour,
                                 thickness=2, width=6)), row=1, col=2)
        figure.update_xaxes(gridcolor="#e6e9ee", tickangle=0)
        figure.update_yaxes(gridcolor="#e6e9ee", rangemode="tozero")
        base_layout(figure, f"Per-message cost, set A, {MIX_LABEL.get(mix, mix)}", height=520)
        caption = caption_for(
            "Dot = median over seeds, whisker = min to max over seeds. Left: ns per message with no timer in the loop; "
            "the engines run it in blocks, the noop floor per message, so the noop bar is not a floor for them. "
            "Right: mean per type with an lfence + rdtsc pair around each message; the noop floor shows that overhead "
            "(means, not medians, " + clock_step_phrases()["cost"] + ").", seed_total)
        figures.add("4. Per-message cost", f"cost_{mix}", figure, caption)


def bin_means(rows):
    """{(type, size, depth): count-weighted mean} from one seed's bins rows."""
    weight = defaultdict(float)
    total = defaultdict(float)
    for row in rows:
        key = (row["type"], row["size"], row["depth"])
        count = to_float(row["count"], 0.0)
        weight[key] += count
        total[key] += count * to_float(row["mean"], 0.0)
    return {key: total[key] / weight[key] for key in weight if weight[key] > 0}


def chart_heatmap(runset, figures):
    size_order = ["1", "2-4", "5-19", "20-99", "100+"]
    depth_order = ["top", "1-7", "8-31", "32+"]
    for mix in runset.mixes("A"):
        rt16 = runset.bins_of(mix, "rt16blk")
        classic = runset.bins_of(mix, "classicblk")
        shared_seeds = sorted(set(rt16) & set(classic))
        if not shared_seeds:
            continue
        ratios = defaultdict(list)
        for seed in shared_seeds:
            rt16_means, classic_means = bin_means(rt16[seed]), bin_means(classic[seed])
            for key in set(rt16_means) & set(classic_means):
                if classic_means[key] > 0:
                    ratios[key].append(rt16_means[key] / classic_means[key])
        row_keys = [(kind, size) for kind in TYPE_LIST for size in size_order
                    if any((kind, size, depth) in ratios for depth in depth_order)]
        if not row_keys:
            continue
        values, text = [], []
        for kind, size in row_keys:
            value_row, text_row = [], []
            for depth in depth_order:
                found = ratios.get((kind, size, depth))
                if found:
                    median = statistics.median(found)
                    value_row.append(math.log2(median))
                    text_row.append(f"{median:.2f}")
                else:
                    value_row.append(None)
                    text_row.append("")
            values.append(value_row)
            text.append(text_row)
        # A fixed colour range (0.67x to 1.5x): one outlier cell must not wash out the 1.0-1.3 cells that matter.
        limit = math.log2(1.5)
        figure = go.Figure(go.Heatmap(
            z=values, x=depth_order, y=[f"{kind} | size {size}" for kind, size in row_keys],
            text=text, texttemplate="%{text}", zmin=-limit, zmax=limit, zmid=0,
            colorscale=[[0, VARIANT_COLOUR["rt16blk"]], [0.5, "#f7f7f7"], [1, VARIANT_COLOUR["classicblk"]]],
            colorbar=dict(title="rt16 / classic", tickvals=[-limit, 0, limit],
                          ticktext=[f"{2 ** -limit:.2f} or less (rt16 faster)", "1.00", f"{2 ** limit:.2f} or more (rt16 slower)"]),
            hovertemplate="%{y}, depth %{x}: %{text}<extra></extra>"))
        base_layout(figure, f"rt16 / classic mean latency by type, size and depth, {MIX_LABEL.get(mix, mix)}",
                    height=max(420, 34 * len(row_keys) + 180), width=1000)
        figure.update_xaxes(title_text="book depth (price level from the top)")
        caption = caption_for(
            "Ratio of rt16 to classic mean latency (serialised, set A), median over seeds, per message type x order "
            "size (lots) x depth; queue position is averaged by count. Blue = rt16 faster, orange = rt16 slower; "
            "cells with fewer than 50 samples are not in the data.", len(shared_seeds))
        figures.add("5. Where rt16 wins and loses", f"heatmap_{mix}", figure, caption)


STANDARD_PERCENTILES = [("p50", 0.50), ("p90", 0.90), ("p99", 0.99), ("p99.9", 0.999), ("p99.99", 0.9999)]


def chart_floor(runset, figures):
    for set_name in runset.sets_present():
        for mix in runset.mixes(set_name):
            floor_variant = FLOOR_VARIANT[set_name]
            panels = [(rate, burst) for rate, burst in runset.headline_panels(set_name, mix)
                      if runset.hist(set_name, mix, rate, burst, floor_variant)]
            if not panels:
                continue
            figure = make_subplots(rows=1, cols=len(panels), subplot_titles=[panel_title(set_name, *panel) for panel in panels],
                                   horizontal_spacing=0.08)
            seed_total = 0
            for index, (rate, burst) in enumerate(panels):
                noop_hists = runset.hist(set_name, mix, rate, burst, floor_variant)
                for variant in ("rt16blk", "classicblk"):
                    engine_hists = runset.hist(set_name, mix, rate, burst, variant)
                    seeds = sorted(set(engine_hists) & set(noop_hists))
                    if not seeds:
                        continue
                    seed_total = max(seed_total, len(seeds))
                    ys, upper, lower = [], [], []
                    for _, fraction in STANDARD_PERCENTILES:
                        # Engine percentile minus noop percentile, seed by seed.
                        differences = [engine_hists[seed].quantile(fraction) - noop_hists[seed].quantile(fraction)
                                       for seed in seeds]
                        low, median, high = spread(differences)
                        ys.append(median)
                        upper.append(high - median)
                        lower.append(median - low)
                    figure.add_trace(go.Bar(
                        x=[name for name, _ in STANDARD_PERCENTILES], y=ys, name=VARIANT_LABEL[variant],
                        marker_color=VARIANT_COLOUR[variant], legendgroup=variant, showlegend=index == 0,
                        error_y=dict(type="data", symmetric=False, array=upper, arrayminus=lower, thickness=1.5)),
                        row=1, col=index + 1)
            figure.update_layout(barmode="group")
            figure.update_yaxes(title_text="engine minus noop (ns)", gridcolor="#e6e9ee", col=1)
            figure.update_yaxes(gridcolor="#e6e9ee")
            base_layout(figure, f"Engine minus noop floor, {SET_LABEL[set_name]}, {MIX_LABEL.get(mix, mix)}", height=480)
            caption = caption_for(
                "Per percentile: the engine's value minus the no-engine variant's value from the same seed (the floor is the "
                f"{floor_variant} variant, which runs the same loop shape as the engines in this set); bar = "
                "median over seeds, whisker = min to max. What is left is the book code; the rest (harness, Aeron, "
                "producer, machine) is the floor. A difference of two percentiles is not the percentile of a "
                "difference, so read it as a guide, not an exact split.", seed_total)
            figures.add("6. Engine minus noop floor", f"floor_{set_name}_{mix}", figure, caption)


# ----------------------------------------------------------------- verdicts
def verdict_rows(runset):
    """One row per (set, mix, rate, burst, metric): rt16 vs classic, paired by seed."""
    result = []
    for set_name in runset.sets_present():
        for mix in runset.mixes(set_name):
            for rate, burst in runset.panels(set_name, mix):
                saturated = panel_saturated(runset, set_name, mix, rate, burst)
                # (label, getter, is_percentile): percentile metrics treat a
                # difference under 10 ns as a tie; means do not.
                metrics = []
                if set_name == "A":
                    metrics.append(("ns/msg", lambda variant:
                                    runset.csv_values(set_name, mix, rate, burst, variant, "thr_med"), False))
                    # Per-type means: a mean is not quantised to the 10 ns tick the way a median is.
                    for kind in TYPE_LIST:
                        metrics.append((f"{kind} mean", lambda variant, kind=kind:
                                        runset.csv_values(set_name, mix, rate, burst, variant, f"{kind}_mean"), False))
                for label, fraction, column in (("p50", 0.50, "p50"), ("p99", 0.99, "p99"), ("p99.9", 0.999, "p999")):
                    if set_name == "A":
                        metrics.append((label, lambda variant, fraction=fraction:
                                        runset.hist_values(set_name, mix, rate, burst, variant, fraction), True))
                    else:
                        metrics.append((label, lambda variant, column=column:
                                        runset.csv_values(set_name, mix, rate, burst, variant, column), True))
                for label, getter, is_percentile in metrics:
                    rt16_values, classic_values = getter("rt16blk"), getter("classicblk")
                    if label.endswith("mean"):
                        rt16_values = {seed: value for seed, value in rt16_values.items() if value > 0}
                        classic_values = {seed: value for seed, value in classic_values.items() if value > 0}
                    outcome = decide(rt16_values, classic_values, is_percentile, MIN_PASSES[set_name])
                    if outcome is None:
                        continue
                    if saturated:
                        outcome["verdict"], outcome["direction"] = "saturated", ""
                    result.append({
                        "set": set_name, "mix": mix, "rate": rate, "burst": burst, "metric": label,
                        **outcome,
                    })
    return result


def verdict_text(row):
    if row["verdict"] == "holds":
        return f"{row['direction']} in every pass: holds"
    return row["verdict"]



# ----------------------------------------------------------------- html and markdown
def verdict_table_html(rows):
    if not rows:
        return "<p>No rt16 / classic pairs found.</p>"
    lines = ["<table><thead><tr><th class='left'>set</th><th class='left'>mix</th><th>load</th><th>burst</th>"
             "<th>metric</th><th>classic</th><th>rt16</th><th>rt16 vs classic</th><th>passes</th>"
             "<th class='left'>verdict</th></tr></thead><tbody>"]
    for row in rows:
        verdict = verdict_text(row)
        css = "holds" if row["verdict"] == "holds" else "overlap"
        value = (lambda number: f"{number:.1f} ns/msg" if row["metric"] == "ns/msg" else human_ns(number))
        lines.append(
            f"<tr><td>{row['set']}</td><td class='left'>{html.escape(row['mix'])}</td><td>{human_rate(row['rate'])}</td>"
            f"<td>{row['burst'] or '-'}</td><td>{row['metric']}</td><td>{value(row['classic'])}</td>"
            f"<td>{value(row['rt16'])}</td><td>{row['delta_pct']:+.1f}%</td><td>{row['passes']}</td>"
            f"<td class='left {css}'>{verdict}</td></tr>")
    lines.append("</tbody></table>")
    return "\n".join(lines)


def verdict_table_markdown(rows):
    lines = ["| set | mix | load | burst | metric | classic | rt16 | rt16 vs classic | passes | verdict |",
             "|---|---|---|---|---|---|---|---|---|---|"]
    for row in rows:
        verdict = verdict_text(row)
        value = (lambda number: f"{number:.1f} ns/msg" if row["metric"] == "ns/msg" else human_ns(number))
        lines.append(f"| {row['set']} | {row['mix']} | {human_rate(row['rate'])} | {row['burst'] or '-'} | "
                     f"{row['metric']} | {value(row['classic'])} | {value(row['rt16'])} | "
                     f"{row['delta_pct']:+.1f}% | {row['passes']} | {verdict} |")
    return "\n".join(lines)


def stats_table(runset):
    """(html, markdown) of the D stats: one row per key, one column per mix."""
    if not runset.stats_rows:
        return "", ""
    columns = []
    cells = defaultdict(dict)
    keys = []
    for row in runset.stats_rows:
        column = f"{row['variant']} / {row['mix']} ({row['books']} books)"
        if column not in columns:
            columns.append(column)
        if row["key"] not in keys:
            keys.append(row["key"])
        cells[row["key"]][column] = row["value"]
    head = "".join(f"<th>{html.escape(column)}</th>" for column in columns)
    body = "".join(
        f"<tr><td>{html.escape(key)}</td>" + "".join(f"<td>{html.escape(cells[key].get(column, ''))}</td>" for column in columns)
        + "</tr>" for key in keys)
    table_html = f"<table><thead><tr><th class='left'>counter</th>{head}</tr></thead><tbody>{body}</tbody></table>"
    markdown = ["| counter | " + " | ".join(columns) + " |", "|---|" + "---|" * len(columns)]
    for key in keys:
        markdown.append(f"| {key} | " + " | ".join(cells[key].get(column, "") for column in columns) + " |")
    return table_html, "\n".join(markdown)


def write_images(figures, report_dir):
    png_dir = os.path.join(report_dir, "png")
    svg_dir = os.path.join(report_dir, "svg")
    os.makedirs(png_dir, exist_ok=True)
    os.makedirs(svg_dir, exist_ok=True)
    failures = []
    for _, name, figure, _ in figures.items:
        width = figure.layout.width or 1200
        height = figure.layout.height or 600
        try:
            figure.write_image(os.path.join(png_dir, name + ".png"), width=width, height=height, scale=2)
            figure.write_image(os.path.join(svg_dir, name + ".svg"), width=width, height=height)
        except Exception as error:  # the html report is still worth having
            failures.append((name, str(error).splitlines()[0] if str(error) else repr(error)))
            break
    return failures


# ----------------------------------------------------------------- highlights
# The few charts that matter, with plain sentences under each, built from the same
# data as everything below. Every number in the sentences is read from the data;
# the only fixed text is the reasoning ("why it matters"), which is worded to hold
# whichever way the numbers fall, or is only added when the numbers support it.
HIGHLIGHT_WIDTH = 820


def find_verdict(verdicts, set_name, mix, rate, burst, metric):
    for row in verdicts:
        if (row["set"], row["mix"], row["rate"], row["burst"], row["metric"]) == (set_name, mix, rate, burst, metric):
            return row
    return None


def verdict_phrase(row, unit_ns_per_message=False):
    """'rt16 35.8 ns vs classic 31.0 ns (+15.5%), higher in every pass' for one verdict row."""
    value = (lambda number: f"{number:.1f} ns" if unit_ns_per_message else human_ns(number))
    if row["verdict"] == "holds":
        ending = f"{row['direction'].replace('rt16 ', '')} in every pass"
    elif row["verdict"] == "tie":
        ending = "a tie (under 10 ns apart)"
    elif row["verdict"] == "overlap":
        ending = "the passes overlap, so no clear difference"
    elif row["verdict"] == "saturated":
        ending = "past saturation, so not a service-time comparison"
    else:
        ending = row["verdict"]
    return f"rt16 {value(row['rt16'])} vs classic {value(row['classic'])} ({row['delta_pct']:+.0f}%), {ending}"


def highlight_figure_for_page(figure):
    """A copy that fills its container (phone width) instead of a fixed pixel width."""
    page_copy = go.Figure(figure)
    page_copy.update_layout(width=None, autosize=True)
    return page_copy


def small_layout(figure, title, height):
    base_layout(figure, title, height=height, width=HIGHLIGHT_WIDTH)
    # Legend below the plot: above it, it collides with the panel titles of
    # two-panel highlights such as the sweep chart.
    figure.update_layout(margin=dict(l=60, r=20, t=60, b=110), title=dict(font=dict(size=15)),
                         legend=dict(orientation="h", x=0.5, xanchor="center", y=-0.22, yanchor="top"))


def highlight_cost(runset, verdicts):
    mixes = [mix for mix in runset.mixes("A") if runset.variants("A", mix, 0, 0)]
    if not mixes:
        return None
    figure = go.Figure()
    sentences = []
    seed_total = 0
    for variant in ("classicblk", "rt16blk"):
        xs, ys, up, down = [], [], [], []
        for mix in mixes:
            values = load_point(runset, "A", mix, 0, 0, variant, "thr_med")
            if values:
                seed_total = max(seed_total, len(runset.passes("A", mix, 0, 0, variant)))
                xs.append(MIX_LABEL.get(mix, mix))
                ys.append(values[1])
                up.append(values[2] - values[1])
                down.append(values[1] - values[0])
        figure.add_trace(go.Scatter(x=xs, y=ys, mode="markers", name=VARIANT_LABEL[variant],
                                    marker=dict(size=13, color=VARIANT_COLOUR[variant]),
                                    error_y=dict(type="data", symmetric=False, array=up, arrayminus=down,
                                                 color=VARIANT_COLOUR[variant], thickness=2, width=6)))
    figure.update_yaxes(title_text="ns per message", rangemode="tozero", gridcolor="#e6e9ee")
    small_layout(figure, "Cost per message, back to back", 380)
    for mix in mixes:
        row = find_verdict(verdicts, "A", mix, 0, 0, "ns/msg")
        if row:
            sentences.append(f"{MIX_LABEL.get(mix, mix).capitalize()}: {verdict_phrase(row, unit_ns_per_message=True)}.")
    sentences.append("What it shows: the time the engine takes per message when messages are fed back to back, "
                     "dot = median over seeds, whisker = min to max. Why it matters: this is the most "
                     "each engine can keep up with. It does not settle p50: when messages arrive one at a time there "
                     "is waiting and cache misses to pay for as well, so read p50 from the latency charts.")
    caption = caption_for("Set A throughput pass, no timer in the loop.", seed_total)
    return dict(name="highlight_cost", title="Cost per message", figure=figure, sentences=sentences, caption=caption,
                page="inprocess")


def match_cost_by_sweep(runset, mix):
    """{variant: {sweep_bin: (median over seeds of the count-weighted mean ns, matches)}} from the set A bins."""
    result = {}
    for variant in ENGINE_VARIANTS:
        per_seed = runset.bins_of(mix, variant)
        by_bin = defaultdict(list)
        counts = defaultdict(float)
        for rows in per_seed.values():
            weight = defaultdict(float)
            total = defaultdict(float)
            for row in rows:
                if row["type"] != "match":
                    continue
                count = to_float(row["count"], 0.0)
                weight[row["queue"]] += count
                total[row["queue"]] += count * to_float(row["mean"], 0.0)
            for sweep_bin in weight:
                if weight[sweep_bin] > 0:
                    by_bin[sweep_bin].append(total[sweep_bin] / weight[sweep_bin])
                    counts[sweep_bin] = max(counts[sweep_bin], weight[sweep_bin])
        result[variant] = {sweep_bin: (statistics.median(values), counts[sweep_bin]) for sweep_bin, values in by_bin.items()}
    return result


def highlight_sweep(runset, verdicts):
    sweep_order = ["1", "2-3", "4-7", "8+"]
    panels = []
    for mix in ("mixed", "large"):
        costs = match_cost_by_sweep(runset, mix)
        shared = [sweep_bin for sweep_bin in sweep_order
                  if sweep_bin in costs["rt16blk"] and sweep_bin in costs["classicblk"]]
        if shared:
            panels.append((mix, costs, shared))
    if not panels:
        return None
    figure = make_subplots(rows=1, cols=len(panels), subplot_titles=[MIX_LABEL.get(mix, mix) for mix, _, _ in panels],
                           horizontal_spacing=0.12)
    sentences = []
    for index, (mix, costs, shared) in enumerate(panels):
        for variant in ("classicblk", "rt16blk"):
            figure.add_trace(go.Scatter(
                x=shared, y=[costs[variant][sweep_bin][0] for sweep_bin in shared], mode="lines+markers",
                name=VARIANT_LABEL[variant], legendgroup=variant, showlegend=index == 0,
                line=dict(color=VARIANT_COLOUR[variant], width=2), marker=dict(size=8, color=VARIANT_COLOUR[variant])),
                row=1, col=index + 1)
        figure.update_xaxes(title_text="orders swept by one match", row=1, col=index + 1)
        total = sum(costs["rt16blk"][sweep_bin][1] for sweep_bin in costs["rt16blk"])
        long_share = sum(costs["rt16blk"][sweep_bin][1] for sweep_bin in costs["rt16blk"] if sweep_bin in ("4-7", "8+"))
        first, last = shared[0], shared[-1]
        ratio_first = costs["rt16blk"][first][0] / costs["classicblk"][first][0]
        ratio_last = costs["rt16blk"][last][0] / costs["classicblk"][last][0]
        sentences.append(
            f"{MIX_LABEL.get(mix, mix).capitalize()}: matches sweeping {first} order cost rt16 "
            f"{costs['rt16blk'][first][0]:.0f} ns against classic's {costs['classicblk'][first][0]:.0f} ns "
            f"(x{ratio_first:.2f}); at {last} orders, {costs['rt16blk'][last][0]:.0f} ns against "
            f"{costs['classicblk'][last][0]:.0f} ns (x{ratio_last:.2f}). "
            f"{(long_share / total * 100.0) if total else 0:.0f}% of this mix's matches sweep 4 or more orders.")
    figure.update_yaxes(title_text="mean ns per match", gridcolor="#e6e9ee", col=1)
    figure.update_yaxes(gridcolor="#e6e9ee")
    small_layout(figure, "Match cost by sweep length (set A)", 400)
    sentences.append("What it shows: mean serialised latency of a match against how many resting orders it traded "
                     "with. Why it matters: classic reads one 32-byte order per order swept, rt16 one node per 16, so a "
                     "ratio that falls as the sweep grows is where rt16's design pays; how often long sweeps "
                     "happen depends on the size mix, which is assumed here (see Terms).")
    caption = caption_for("Set A serialised pass, mean latency of match messages, median over seeds; "
                          "count-weighted over order size and book depth.", max(len(runset.bins_of(mix, "rt16blk"))
                                                                              for mix, _, _ in panels))
    return dict(name="highlight_sweep", title="Match cost by sweep length", figure=figure, sentences=sentences,
                caption=caption, page="inprocess")


def highlight_aeron_spectrum(runset, verdicts, mix, counterpoint):
    rate, burst = 10_000_000, 1
    if not runset.variants("C", mix, rate, burst):
        return None
    hists = {variant: runset.hist("C", mix, rate, burst, variant) for variant in runset.variants("C", mix, rate, burst)}
    if not all(hists.get(variant) for variant in ENGINE_VARIANTS):
        return None
    figure = make_subplots(rows=1, cols=1)
    sample_count = 2
    seed_total = 0
    for variant, seed_hists in hists.items():
        if not seed_hists:
            continue
        add_spectrum_traces(figure, 1, 1, seed_hists, variant, show_legend=True)
        sample_count = max(sample_count, min(item.total for item in seed_hists.values()))
        seed_total = max(seed_total, len(seed_hists))
    style_spectrum_axes(figure, 1, 1, sample_count)
    small_layout(figure, f"Aeron end to end, {human_rate(rate)} single, {MIX_LABEL.get(mix, mix)}", 420)
    sentences = []
    lower, higher, unclear = [], [], []
    for metric in ("p50", "p99", "p99.9"):
        row = find_verdict(verdicts, "C", mix, rate, burst, metric)
        if row:
            sentences.append(f"{metric}: {verdict_phrase(row)}.")
            (lower if row["verdict"] == "holds" and row["direction"] == "rt16 lower"
             else higher if row["verdict"] == "holds" else unclear).append(metric)
    summary_parts = []
    if lower:
        summary_parts.append("rt16 is lower at " + ", ".join(lower))
    if higher:
        summary_parts.append("rt16 is higher at " + ", ".join(higher))
    if unclear:
        summary_parts.append("no clear difference at " + ", ".join(unclear))
    if summary_parts:
        sentences.append("In short: " + "; ".join(summary_parts) + ".")
    mix_note = ("this mix has rare long sweeps (a larger buy can sweep dozens of small resting orders)"
                if mix == "mixed" else "in this mix almost every match sweeps one or two orders")
    sentences.append(f"What it shows: latency from a message's arrival tick to its completion, through a real Aeron "
                     f"stream, at {human_rate(rate)}, burst {burst}. Why it matters: {mix_note}; the verdicts above say whether rt16 differs.")
    caption = caption_for(f"Set C (Aeron), {human_rate(rate)}, burst {burst}; line = median, band = min to max over passes.",
                          seed_total)
    return dict(name=f"highlight_aeron_{mix}", title=f"Aeron percentile spectrum, {MIX_LABEL.get(mix, mix)}",
                figure=figure, sentences=sentences, caption=caption, page="aeron")


def highlight_far_tail(runset, verdicts):
    for set_name, rate, burst in (("C", 1_000_000, 1), ("B", 1_000_000, 1), ("A", 0, 0)):
        floor_variant = FLOOR_VARIANT[set_name]
        for mix in ("mixed", "large"):
            wanted = ("rt16blk", "classicblk", floor_variant)
            hists = {variant: runset.hist(set_name, mix, rate, burst, variant) for variant in wanted}
            if all(hists.values()):
                break
        else:
            continue
        break
    else:
        return None
    figure = go.Figure()
    points = ("p99.9", 0.999), ("p99.99", 0.9999), ("max", None)
    medians = {}
    for variant in wanted:
        ys, up, down = [], [], []
        for _, fraction in points:
            values = spread([(histogram.quantile(fraction) if fraction is not None else histogram.maximum())
                             for histogram in hists[variant].values()])
            medians[(variant, fraction)] = values[1]
            ys.append(max(values[1], 1.0))
            up.append(values[2] - values[1])
            down.append(values[1] - values[0])
        figure.add_trace(go.Bar(x=[name for name, _ in points], y=ys, name=VARIANT_LABEL[variant],
                                marker_color=VARIANT_COLOUR[variant], error_y=dict(
                                    type="data", symmetric=False, array=up, arrayminus=down, thickness=1.5)))
    figure.update_layout(barmode="group")
    figure.update_yaxes(type="log", dtick=1, tickformat="~s", title_text="latency (ns)", gridcolor="#e6e9ee")
    small_layout(figure, f"Far tail, {SET_LABEL[set_name].split(':')[0]}: {panel_title(set_name, rate, burst)}, "
                         f"{MIX_LABEL.get(mix, mix)}", 400)
    sentences = []
    for name, fraction in points[1:]:
        sentences.append(f"{name}: rt16 {human_ns(medians[('rt16blk', fraction)])}, classic "
                         f"{human_ns(medians[('classicblk', fraction)])}, no-book floor "
                         f"{human_ns(medians[(floor_variant, fraction)])}.")
    floor_value = medians[(floor_variant, 0.9999)]
    engine_values = [medians[("rt16blk", 0.9999)], medians[("classicblk", 0.9999)]]
    if floor_value > 0 and all(0.5 <= value / floor_value <= 2.0 for value in engine_values):
        sentences.append("Both engines are within a factor of two of the floor at p99.99, so the far tail is mostly "
                         "the machine and the harness, not the book code.")
    elif floor_value > 0:
        sentences.append(f"The engines are x{min(engine_values) / floor_value:.1f} to x{max(engine_values) / floor_value:.1f} "
                         "of the floor at p99.99, so the book code does add to the far tail here.")
    sentences.append("What it shows: the far tail (p99.9, p99.99, max) of each engine next to the same test with no book "
                     "(median over seeds, whisker = min to max). Why it matters: if the floor is as high as the engines, "
                     "a slow max cannot be blamed on, or fixed in, the order book.")
    caption = caption_for(f"{SET_LABEL[set_name]}, {panel_title(set_name, rate, burst)}, {MIX_LABEL.get(mix, mix)}; floor = "
                          f"{floor_variant}.", max(len(item) for item in hists.values()))
    return dict(name="highlight_far_tail", title="The far tail", figure=figure, sentences=sentences, caption=caption,
                page="aeron" if set_name == "C" else "inprocess")


def bottom_line(runset, verdicts):
    parts = []
    cost_rows = [row for row in verdicts if row["set"] == "A" and row["metric"] == "ns/msg"]
    if cost_rows:
        deltas = [row["delta_pct"] for row in cost_rows]
        low, high = min(deltas), max(deltas)
        clear = all(row["verdict"] == "holds" for row in cost_rows)
        unclear = "" if clear else " (not clear in every pass)"
        if low > 0:
            parts.append(f"rt16 is {low:.0f} to {high:.0f}% slower per message than classic{unclear}.")
        elif high < 0:
            parts.append(f"rt16 is {abs(high):.0f} to {abs(low):.0f}% faster per message than classic{unclear}.")
        else:
            parts.append(f"rt16's cost per message against classic ranges from {low:+.0f}% to {high:+.0f}%{unclear}: "
                         "neither engine is consistently cheaper per message.")
    # p50 is counted, not inferred from the cost above: when messages arrive one at a time
    # through Aeron, the engine that is slower back to back can still have the lower p50.
    median_rows = [row for row in verdicts if row["metric"] == "p50" and row["verdict"] in ("holds", "overlap", "tie")]
    if median_rows:
        lower = sum(1 for row in median_rows if row["verdict"] == "holds" and row["direction"] == "rt16 lower")
        higher = sum(1 for row in median_rows if row["verdict"] == "holds" and row["direction"] == "rt16 higher")
        parts.append(f"At p50 rt16 is clearly lower in {lower} of {len(median_rows)} unsaturated comparisons, clearly "
                     f"higher in {higher}, and not separable in {len(median_rows) - lower - higher}.")
    for mix in sorted({row["mix"] for row in verdicts}):
        tail_rows = [row for row in verdicts if row["mix"] == mix and row["metric"] in ("p99", "p99.9")
                     and row["verdict"] in ("holds", "overlap", "tie")]
        wins = sum(1 for row in tail_rows if row["verdict"] == "holds" and row["direction"] == "rt16 lower")
        losses = sum(1 for row in tail_rows if row["verdict"] == "holds" and row["direction"] == "rt16 higher")
        parts.append(f"On the {MIX_LABEL.get(mix, mix)}, across the unsaturated p99 and p99.9 comparisons, rt16 is clearly "
                     f"lower in {wins} of {len(tail_rows)}, clearly higher in {losses}, and not separable in "
                     f"{len(tail_rows) - wins - losses}.")
    if not any(row["set"] == "C" for row in verdicts):
        parts.append("This run has no Aeron results.")
    parts.append("Which mix resembles real flow is not known: the size mixes are assumed, not fitted to real data, "
                 "so the tail comparison should be read as 'it depends on how often long sweeps occur'.")
    return " ".join(parts)


# ----------------------------------------------------------------- replay set
# The replay runs (scripts/replay_runset.sh) are files named
# P<pass>_<window>_<speed>_<variant>, for example P2_busy15_s10_rt16blk.csv with
# its .bins.csv, .hist.csv(.gz) and .txt beside it. One file is one engine
# replaying one window at one speed in one pass.
REPLAY_CAVEAT = "One ES book, hot in cache."
WINDOW_ORDER = ["busy15", "busy1h", "busy15b", "quiet1h"]
WINDOW_SHORT = {"busy15": "busy 15 min, 5 Nov", "busy15b": "busy 15 min, 24 Nov",
                "busy1h": "busy hour, 24 Nov", "quiet1h": "quiet hour, 24 Nov"}
WINDOW_LONG = {
    "busy15": "5 Nov 2026 15:50-16:05 UTC, sell-off day, busiest 15 minutes",
    "busy15b": "24 Nov 2026 14:30-14:45 UTC, typical day, busiest 15 minutes",
    "busy1h": "24 Nov 2026 14:30-15:30 UTC, typical day, busiest hour",
    "quiet1h": "24 Nov 2026 04:00-05:00 UTC, quiet overnight hour",
}
NUMBER_WORDS = ["no", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "ten"]


def count_words(count, noun):
    """3, 'window' -> 'three windows'."""
    word = NUMBER_WORDS[count] if count < len(NUMBER_WORDS) else str(count)
    return f"{word} {noun}{'' if count == 1 else 's'}"


def replay_coverage_text(replay):
    """What the replay covers, counted from the windows that were run (never a fixed claim)."""
    windows = replay.windows()
    days = set()
    for window in windows:
        match = re.match(r"(\d+ \w+ \d{4})", WINDOW_LONG.get(window, ""))
        days.add(match.group(1) if match else window)
    return (f"The replay covers {count_words(len(windows), 'window')} on {count_words(len(days), 'day')}; "
            "other days or contracts may differ.")


SPEED_ORDER = ["s1", "s10", "smax"]
SPEED_LABEL = {"s1": "speed 1 (real time)", "s10": "speed 10", "smax": "back to back"}
REPLAY_VARIANTS = ("classicblk", "rt16blk", "noopblk")
SWEEP_BINS = ["swept_1", "swept_2-3", "swept_4-7", "swept_8-15", "swept_16-31", "swept_32-63", "swept_64+"]
SMALL_SAMPLE = 50  # a bin with fewer samples than this never gets a verdict
REPLAY_MIN_PASSES = 3
# The busiest single millisecond of the ES data held about 2.7 thousand
# messages, about 2.7 million messages a second. This figure was supplied with
# the replay work; this report does not recompute it from the raw feed.
ES_PEAK_RATE = 2.7e6

ORACLE_PATTERN = re.compile(
    r"oracle: (\w+) \(mismatch rate ([\d.]+)%, tolerance ([\d.]+)%\) \| aggressors checked (\d+), "
    r"tainted \(not compared\) (\d+), mismatched (\d+)")
DAY_STREAM_PATTERN = re.compile(r"whole-day fill stream: (\d+) fills, hash (\w+)")
WINDOW_LINE_PATTERN = re.compile(r"window (\S+) UTC: requests \d+\.\.\d+ = (\d+) timed")
SPEED_LINE_PATTERN = re.compile(
    r"speed (\w+), max_gap (\S+): venue span ([\d.]+) s -> wall-clock duration of the timed window ([\d.]+) s")


# Terms that only mean something when a replay set is in the report.
REPLAY_ONLY_TERMS = {"Replay", "Source", "Window", "speed / max_gap", "Oracle", "Behind a big sweep"}


def terms_for(replay):
    """TERMS with the Window entry listing the windows actually in this replay set (from WINDOW_LONG)."""
    if not replay:
        return [(term, meaning) for term, meaning in TERMS if term not in REPLAY_ONLY_TERMS]
    listing = "; ".join(f"{window} = {window_long_text(window)}" for window in replay.windows())
    return [(term, meaning + (f" Here: {listing}." if term == "Window" else "")) for term, meaning in TERMS]


def window_short(window):
    return WINDOW_SHORT.get(window, window)


def sweep_label(group):
    return group.replace("swept_", "")


def human_messages_per_second(rate):
    return f"{rate / 1e6:.1f}M/s"


def compact_count(count):
    if count >= 1e6:
        return f"{count / 1e6:.1f}M"
    if count >= 1e4:
        return f"{count / 1e3:.0f}k"
    if count >= 1e3:
        return f"{count / 1e3:.1f}k"
    return f"{count:.0f}"


class ReplaySet:
    """Everything read from one replay results directory."""

    def __init__(self, replay_dir):
        self.replay_dir = replay_dir
        self.run_log = {}
        self.refused = []  # (file, reason)
        # Each of these is keyed by (window, speed, variant) and then by pass number.
        self.rows = defaultdict(dict)   # the run's csv row
        self.hists = defaultdict(dict)  # Histogram of every message
        self.bins = defaultdict(dict)   # {group: bins row}
        self.oracle = defaultdict(dict)      # (window, variant)[pass] = oracle facts
        self.day_streams = defaultdict(dict)  # (window, variant)[pass] = (fill count, hash)
        self.window_facts = {}  # window -> {"clock": "15:50:00..16:05:00", "timed": messages}
        self.speed_facts = {}   # (window, speed) -> {"max_gap": text, "venue_span": s, "wall": s}
        self.load()

    def load(self):
        info = {"commit": "?", "dirty": "?", "profile": "?", "date": "?", "machine": LAPTOP_MACHINE}
        log_path = os.path.join(self.replay_dir, "run.log")
        if os.path.exists(log_path):
            for line in open(log_path):
                line = line.strip()
                machine = parse_machine_line(line)
                if machine:
                    info["machine"] = machine
                    continue
                match = re.match(r"commit (\S+)\s*(\S*)", line)
                if match:
                    info["commit"], info["dirty"] = match.group(1), match.group(2) or "?"
                elif line.startswith("platform_profile "):
                    info["profile"] = line.split(None, 1)[1]
                elif line.startswith("date "):
                    info["date"] = line.split(None, 1)[1]
        self.run_log = info
        pattern = re.compile(r"^P(\d+)_([A-Za-z0-9]+)_(s\d+|smax)_(\w+)\.csv$")
        for name in sorted(os.listdir(self.replay_dir)):
            match = pattern.match(name)
            if match:
                self.load_run(int(match.group(1)), match.group(2), match.group(3), match.group(4),
                              os.path.join(self.replay_dir, name))

    def load_run(self, pass_number, window, speed, variant, csv_path):
        rows = read_csv_rows(csv_path)
        name = os.path.basename(csv_path)
        if not rows or rows[0].get("ok") != "1":
            self.refused.append((name, "ok=0 (mismatch or failed run)"))
            return
        key = (window, speed, variant)
        self.rows[key][pass_number] = rows[0]
        hist_path = newest_hist_path(csv_path)
        if os.path.exists(hist_path):
            try:
                buckets = [(float(row["bucket_low_ns"]), float(row["bucket_high_ns"]), int(row["count"]))
                           for row in read_csv_rows(hist_path) if row["type"] == "all"]
            except (OSError, EOFError, KeyError, TypeError, ValueError, csv.Error, zlib.error) as error:
                raise InputError(f"{hist_path}: unreadable histogram ({type(error).__name__}: {error})")
            if buckets:
                self.hists[key][pass_number] = Histogram(buckets)
        bins_path = csv_path + ".bins.csv"
        if os.path.exists(bins_path):
            self.bins[key][pass_number] = {row["group"]: row for row in read_csv_rows(bins_path)}
        text_path = re.sub(r"\.csv$", ".txt", csv_path)
        if os.path.exists(text_path):
            self.read_text_facts(text_path, key, pass_number)

    def read_text_facts(self, text_path, key, pass_number):
        window, speed, variant = key
        with open(text_path, errors="replace") as handle:
            text = handle.read()
        oracle = ORACLE_PATTERN.search(text)
        if oracle and variant in ENGINE_VARIANTS:
            self.oracle[(window, variant)][pass_number] = {
                "status": oracle.group(1), "rate": float(oracle.group(2)), "tolerance": float(oracle.group(3)),
                "checked": int(oracle.group(4)), "tainted": int(oracle.group(5)), "mismatched": int(oracle.group(6))}
        stream = DAY_STREAM_PATTERN.search(text)
        if stream and variant in ENGINE_VARIANTS:
            self.day_streams[(window, variant)][pass_number] = (int(stream.group(1)), stream.group(2))
        facts = WINDOW_LINE_PATTERN.search(text)
        if facts:
            self.window_facts[window] = {"clock": facts.group(1), "timed": int(facts.group(2))}
        pace = SPEED_LINE_PATTERN.search(text)
        if pace:
            self.speed_facts[(window, speed)] = {"max_gap": pace.group(2), "venue_span": float(pace.group(3)),
                                                 "wall": float(pace.group(4))}

    # -- queries
    def windows(self):
        seen = {key[0] for key in self.rows}
        known = [window for window in WINDOW_ORDER if window in seen]
        return known + sorted(seen - set(known))

    def speeds(self, window):
        seen = {key[1] for key in self.rows if key[0] == window}
        return [speed for speed in SPEED_ORDER if speed in seen]

    def passes(self, window, speed, variant):
        return sorted(self.rows.get((window, speed, variant), {}))

    def pass_total(self):
        return max((len(per_pass) for per_pass in self.rows.values()), default=0)

    def headline_window(self):
        """The window with the most timed messages: the busiest evidence."""
        windows = self.windows()
        if not windows:
            return None
        return max(windows, key=lambda window: self.window_facts.get(window, {}).get("timed", 0))

    def group_count(self, window, speed, group):
        """Fewest samples any engine saw in this group in any pass (they should all match)."""
        counts = [to_float(per_group[group]["n"], 0.0)
                  for variant in ENGINE_VARIANTS for per_group in self.bins.get((window, speed, variant), {}).values()
                  if group in per_group]
        return min(counts) if counts else None

    def bin_values(self, window, speed, variant, group, column):
        """{pass: number} of one bins column for one group."""
        return {pass_number: to_float(per_group[group][column])
                for pass_number, per_group in self.bins.get((window, speed, variant), {}).items()
                if group in per_group}

    def hist_values(self, window, speed, variant, fraction):
        return {pass_number: histogram.quantile(fraction)
                for pass_number, histogram in self.hists.get((window, speed, variant), {}).items()}

    def csv_values(self, window, speed, variant, column):
        return {pass_number: to_float(row.get(column))
                for pass_number, row in self.rows.get((window, speed, variant), {}).items()}


def decide(rt16_values, classic_values, is_percentile, min_passes):
    """The verdict rule for one metric, paired by pass: {pass: number} for each engine.

    "holds" only if rt16 is below classic in every pass, or above it in every
    pass. A percentile difference under 10 ns counts as a tie
    in that pass. Fewer than min_passes passes: "too few passes". None if there
    is nothing to compare."""
    passes = [pass_number for pass_number in sorted(set(rt16_values) & set(classic_values))
              if not math.isnan(rt16_values[pass_number]) and not math.isnan(classic_values[pass_number])]
    if not passes:
        return None
    signs = []
    for pass_number in passes:
        difference = rt16_values[pass_number] - classic_values[pass_number]
        tie = difference == 0 or (is_percentile and abs(difference) < TICK_NS)
        signs.append(0 if tie else (-1 if difference < 0 else 1))
    if len(passes) < min_passes:
        verdict, direction = "too few passes", ""
    elif all(sign == 0 for sign in signs):
        verdict, direction = "tie", ""
    elif all(sign < 0 for sign in signs):
        verdict, direction = "holds", "rt16 lower"
    elif all(sign > 0 for sign in signs):
        verdict, direction = "holds", "rt16 higher"
    else:
        verdict, direction = "overlap", ""
    rt16_median = statistics.median(rt16_values[pass_number] for pass_number in passes)
    classic_median = statistics.median(classic_values[pass_number] for pass_number in passes)
    return {"verdict": verdict, "direction": direction, "rt16": rt16_median, "classic": classic_median,
            "passes": len(passes),
            "delta_pct": (rt16_median / classic_median - 1.0) * 100.0 if classic_median else float("nan")}


def replay_saturated(replay, window, speed):
    """True if either engine was behind its own schedule for most of the run (queueing, not service time)."""
    if speed == "smax":
        return False
    for variant in ENGINE_VARIANTS:
        late = spread(list(replay.csv_values(window, speed, variant, "late_frac").values()))
        if late and late[1] > LATE_FRACTION_LIMIT:
            return True
    return False


def replay_verdict_rows(replay):
    """One row per (window, speed, metric): rt16 against classic, paired by pass."""
    result = []
    for window in replay.windows():
        for speed in replay.speeds(window):
            saturated = replay_saturated(replay, window, speed)
            # (label, group, is_percentile, unit, getter(variant) -> {pass: number})
            metrics = []
            for label, fraction in (("p50", 0.50), ("p99", 0.99), ("p99.9", 0.999)):
                metrics.append((f"all messages {label}", "all", True, "ns",
                                lambda variant, fraction=fraction: replay.hist_values(window, speed, variant, fraction)))
            for group in SWEEP_BINS:
                for column in ("mean", "p99"):
                    metrics.append((f"sweep {sweep_label(group)} {column}", group, column != "mean", "ns",
                                    lambda variant, group=group, column=column:
                                    replay.bin_values(window, speed, variant, group, column)))
            for label, group in (("behind sweep (time) p99", "behind_big_sweep_time"),
                                 ("behind sweep (next 64) p99", "behind_big_sweep_next64")):
                metrics.append((label, group, True, "ns",
                                lambda variant, group=group: replay.bin_values(window, speed, variant, group, "p99")))
            if speed == "smax":
                metrics.append(("back-to-back rate", "rate", False, "msg/s",
                                lambda variant: replay.csv_values(window, speed, variant, "msg_per_s")))
            for label, group, is_percentile, unit, getter in metrics:
                outcome = decide(getter("rt16blk"), getter("classicblk"), is_percentile, REPLAY_MIN_PASSES)
                if outcome is None:
                    continue
                if group == "all":
                    counts = [histogram.total for variant in ENGINE_VARIANTS
                              for histogram in replay.hists.get((window, speed, variant), {}).values()]
                    sample_count = min(counts) if counts else None
                elif group == "rate":
                    sample_count = None
                else:
                    sample_count = replay.group_count(window, speed, group)
                if saturated:
                    outcome["verdict"], outcome["direction"] = "saturated", ""
                elif sample_count is not None and sample_count < SMALL_SAMPLE:
                    outcome["verdict"], outcome["direction"] = "small sample", ""
                outcome.update({"set": "R", "window": window, "speed": speed, "metric": label, "unit": unit,
                                "n": sample_count})
                result.append(outcome)
    return result


def find_replay_verdict(rows, window, speed, metric):
    for row in rows:
        if (row["window"], row["speed"], row["metric"]) == (window, speed, metric):
            return row
    return None


def replay_value(row, number):
    return human_messages_per_second(number) if row["unit"] == "msg/s" else human_ns(number)


def replay_phrase(row):
    """'rt16 2.9 us vs classic 12.8 us (-77%), lower in every pass' for one replay verdict row."""
    if row["verdict"] == "holds":
        ending = f"{row['direction'].replace('rt16 ', '')} in every pass"
    elif row["verdict"] == "tie":
        ending = "a tie (under 10 ns apart)"
    elif row["verdict"] == "overlap":
        ending = "the passes overlap, so no clear difference"
    elif row["verdict"] == "small sample":
        ending = f"only {row['n']:.0f} samples, too few to compare"
    elif row["verdict"] == "saturated":
        ending = "past saturation, so not a service-time comparison"
    else:
        ending = row["verdict"]
    return (f"rt16 {replay_value(row, row['rt16'])} vs classic {replay_value(row, row['classic'])} "
            f"({row['delta_pct']:+.0f}%), {ending}")


def replay_verdict_text(row):
    if row["verdict"] == "holds":
        return f"{row['direction']} in every pass: holds"
    return row["verdict"]


def oracle_summary(replay):
    """{window: facts} on how well the engines reproduced the venue's fills."""
    result = {}
    for window in replay.windows():
        entries = [entry for variant in ENGINE_VARIANTS for entry in replay.oracle.get((window, variant), {}).values()]
        if not entries:
            continue
        streams = {stream for variant in ENGINE_VARIANTS
                   for stream in replay.day_streams.get((window, variant), {}).values()}
        both_present = all(replay.day_streams.get((window, variant)) for variant in ENGINE_VARIANTS)
        result[window] = {
            "rate_low": min(entry["rate"] for entry in entries), "rate_high": max(entry["rate"] for entry in entries),
            "tolerance": entries[0]["tolerance"], "checked": entries[0]["checked"], "tainted": entries[0]["tainted"],
            "all_ok": all(entry["status"] == "OK" for entry in entries),
            "agree": both_present and len(streams) == 1, "runs": len(entries)}
    return result


def oracle_caveat(oracle):
    """The converter caveat, with the effect the oracle measured in these runs instead of a fixed figure."""
    if not oracle:
        return "The converter does not reproduce every venue detail (see Source); the oracle comparison is not in this run."
    highest = max(facts["rate_high"] for facts in oracle.values())
    return ("The converter does not reproduce every venue detail (see Source); the oracle measures the effect at up to "
            f"{highest:.2f}% of aggressors in these runs.")


def oracle_phrase(facts):
    rate = (f"{facts['rate_low']:.3f}%" if facts["rate_low"] == facts["rate_high"]
            else f"{facts['rate_low']:.3f}-{facts['rate_high']:.3f}%")
    return (f"mismatch rate {rate} of {facts['checked']:,} aggressors (tolerance {facts['tolerance']:.1f}%, "
            f"{'within it' if facts['all_ok'] else 'OVER IT'}); rt16 and classic fill streams "
            f"{'agree' if facts['agree'] else 'DO NOT AGREE'}")


# ----------------------------------------------------------------- replay charts
def replay_pass_note(replay):
    return f"{replay.pass_total()} passes"


def sweep_figure(replay, speed, windows, title, height, small=False):
    """Mean and p99 latency of a match against how many orders it swept, rt16 against classic."""
    columns = (("mean", "mean latency"), ("p99", "p99 latency"))
    titles = []
    for window in windows:
        for _, name in columns:
            titles.append(name if small else f"{window_short(window)}: {name}")
    figure = make_subplots(rows=len(windows), cols=2, subplot_titles=titles,
                           vertical_spacing=0.16 if len(windows) > 1 else 0.1, horizontal_spacing=0.10)
    for row_index, window in enumerate(windows, start=1):
        present = [group for group in SWEEP_BINS
                   if all(replay.bin_values(window, speed, variant, group, "mean") for variant in ENGINE_VARIANTS)]
        if not present:
            continue
        tick_text = []
        for group in present:
            count = replay.group_count(window, speed, group)
            tick_text.append(f"{sweep_label(group)}<br>n={compact_count(count)}" if count is not None else sweep_label(group))
        for column_index, (column, _) in enumerate(columns, start=1):
            for variant in REPLAY_VARIANTS:
                xs, ys, up, down, symbols = [], [], [], [], []
                for group, text in zip(present, tick_text):
                    values = spread(list(replay.bin_values(window, speed, variant, group, column).values()))
                    if not values:
                        continue
                    count = replay.group_count(window, speed, group)
                    xs.append(text)
                    ys.append(max(values[1], 1.0))
                    up.append(values[2] - values[1])
                    down.append(values[1] - values[0])
                    symbols.append("circle-open" if count is not None and count < SMALL_SAMPLE else "circle")
                colour = VARIANT_COLOUR[variant]
                is_floor = variant == FLOOR_VARIANT["B"]
                figure.add_trace(go.Scatter(
                    x=xs, y=ys, mode="lines+markers", name=VARIANT_LABEL[variant], legendgroup=variant,
                    showlegend=row_index == 1 and column_index == 1,
                    line=dict(color=colour, width=1 if is_floor else 2, dash="dot" if is_floor else "solid"),
                    marker=dict(size=6 if is_floor else 9, color=colour, symbol=symbols, line=dict(width=2, color=colour)),
                    error_y=dict(type="data", symmetric=False, array=up, arrayminus=down, color=colour,
                                 thickness=1, width=3),
                    hovertemplate=f"{VARIANT_LABEL[variant]} {column} %{{y:,.0f}} ns, swept %{{x}}<extra></extra>"),
                    row=row_index, col=column_index)
            figure.update_xaxes(categoryorder="array", categoryarray=tick_text, row=row_index, col=column_index,
                                title_text="orders swept by one match" if row_index == len(windows) else None)
    figure.update_yaxes(type="log", dtick=1, tickformat="~s", gridcolor="#e6e9ee")
    figure.update_xaxes(gridcolor="#e6e9ee", tickfont=dict(size=10))
    for row_index in range(1, len(windows) + 1):
        figure.update_yaxes(title_text="latency (ns)", row=row_index, col=1)
    if small:
        small_layout(figure, title, height)
    else:
        base_layout(figure, title, height=height)
    return figure


def behind_figure(replay, speed, windows, title, height, small=False):
    """p50 / p99 / p99.9 of messages behind a 16+ order sweep against all other non-match messages."""
    definitions = (("time", "within 10 us after the sweep"), ("next64", "among the next 64 messages"))
    titles = []
    for window in windows:
        for suffix, text in definitions:
            count = replay.group_count(window, speed, f"behind_big_sweep_{suffix}")
            sample = f", n={count:,.0f}" if count is not None else ""
            titles.append(f"{text}{sample}" if small else f"{window_short(window)}: {text}{sample}")
    figure = make_subplots(rows=len(windows), cols=2, subplot_titles=titles,
                           vertical_spacing=0.16 if len(windows) > 1 else 0.1, horizontal_spacing=0.10)
    percentiles = (("p50", "p50"), ("p99", "p99"), ("p99.9", "p999"))
    for row_index, window in enumerate(windows, start=1):
        for column_index, (suffix, _) in enumerate(definitions, start=1):
            for variant in ENGINE_VARIANTS:
                for group_name, group, pattern in (("behind a big sweep", f"behind_big_sweep_{suffix}", ""),
                                                   ("other non-match messages", f"other_non_match_{suffix}", "/")):
                    ys, up, down = [], [], []
                    for _, column in percentiles:
                        values = spread(list(replay.bin_values(window, speed, variant, group, column).values()))
                        if not values:
                            ys, up, down = [], [], []
                            break
                        ys.append(max(values[1], 1.0))
                        up.append(values[2] - values[1])
                        down.append(values[1] - values[0])
                    if not ys:
                        continue
                    colour = VARIANT_COLOUR[variant]
                    figure.add_trace(go.Bar(
                        x=[name for name, _ in percentiles], y=ys, name=f"{VARIANT_LABEL[variant]}, {group_name}",
                        marker=dict(color=colour if not pattern else colour + "88",
                                    pattern=dict(shape=pattern, fgcolor=colour, bgcolor="white") if pattern else None),
                        legendgroup=f"{variant}{group_name}", showlegend=row_index == 1 and column_index == 1,
                        error_y=dict(type="data", symmetric=False, array=up, arrayminus=down, thickness=1.2),
                        hovertemplate=f"{VARIANT_LABEL[variant]}, {group_name} %{{x}} %{{y:,.0f}} ns<extra></extra>"),
                        row=row_index, col=column_index)
    figure.update_layout(barmode="group")
    figure.update_yaxes(type="log", dtick=1, tickformat="~s", gridcolor="#e6e9ee")
    for row_index in range(1, len(windows) + 1):
        figure.update_yaxes(title_text="latency (ns)", row=row_index, col=1)
    if small:
        small_layout(figure, title, height)
        figure.update_layout(legend=dict(orientation="h", x=0.5, xanchor="center", y=-0.25, yanchor="top"))
    else:
        base_layout(figure, title, height=height)
    return figure


def style_one_spectrum_panel(figure, row, col, sample_count):
    ticks = [(odds, text) for odds, text in PERCENTILE_TICKS if odds <= sample_count / 8]
    figure.update_xaxes(type="log", tickmode="array", tickvals=[odds for odds, _ in ticks] + [sample_count],
                        ticktext=[text for _, text in ticks] + ["max"],
                        range=[math.log10(2) - 0.05, math.log10(sample_count) + 0.12],
                        gridcolor="#e6e9ee", tickfont=dict(size=10), tickangle=0, row=row, col=col)
    figure.update_yaxes(type="log", dtick=1, tickformat="~s", gridcolor="#e6e9ee", tickfont=dict(size=10),
                        title_text="latency (ns)", row=row, col=col)


def replay_spectrum_figure(replay, speed, windows, title, height, small=False):
    """The percentile spectrum of every message, one panel per window, rt16 / classic / noop floor."""
    titles = [f"{window_short(window)}" if not small else SPEED_LABEL[speed] for window in windows]
    figure = make_subplots(rows=len(windows), cols=1, subplot_titles=titles,
                           vertical_spacing=0.10 if len(windows) > 1 else 0.05)
    for row_index, window in enumerate(windows, start=1):
        sample_count = 2
        for variant in ("classicblk", "rt16blk", "noopblk"):
            seed_hists = replay.hists.get((window, speed, variant), {})
            if not seed_hists:
                continue
            add_spectrum_traces(figure, row_index, 1, seed_hists, variant, show_legend=row_index == 1,
                                dashed=variant == "noopblk")
            sample_count = max(sample_count, min(item.total for item in seed_hists.values()))
        style_one_spectrum_panel(figure, row_index, 1, sample_count)
    if small:
        small_layout(figure, title, height)
    else:
        base_layout(figure, title, height=height, width=900)
    return figure


# The floor-subtracted spectrum stops at p99.5 (1 in 200). The no-book floor is
# flat (19 to 31 ns, the same in every pass) up to about p99, then it explodes:
# beyond about p99.5 the floor itself is machine noise, and subtracting one
# harness tail from another says nothing about the book.
FLOOR_SUBTRACTED_MAX_ODDS = 200.0
NOISE_COLOUR = "#9aa1ab"


def floor_subtracted_odds_grid():
    """Odds 1/(1-q) from 2 (p50) to 200 (p99.5), log-spaced, passing exactly through 10 (p90) and 100 (p99).

    The chart and the front-page card both read p99, so p99 must be a grid
    point and not the nearest one (odds 107 would be p99.07)."""
    grid = []
    for low, high, steps in ((2.0, 10.0, 12), (10.0, 100.0, 16), (100.0, FLOOR_SUBTRACTED_MAX_ODDS, 8)):
        for index in range(steps):
            grid.append(low * (high / low) ** (index / steps))
    grid.append(FLOOR_SUBTRACTED_MAX_ODDS)
    return grid


def floor_subtracted_at(replay, window, speed, variant, fraction):
    """What the book adds at one percentile: (low, middle, high, within_noise), or None.

    For each pass that has both the engine and the noop floor (noopblk), take
    the engine's latency at the percentile minus the floor's at the same
    percentile in the SAME pass (pass 3 engine against pass 3 floor), so slow
    machine moments cancel. Example: p50 is 37 ns for the engine and 19 ns for
    the floor in pass 3, so pass 3 says the book adds 18 ns. low, middle and
    high are the min, median and max of those per-pass differences.
    within_noise follows the report's verdict rule: true when the differences
    do not all have the same sign, or any is within 10 ns of zero,
    because then the passes cannot agree the book added (or saved) anything."""
    engine_hists = replay.hists.get((window, speed, variant), {})
    floor_hists = replay.hists.get((window, speed, "noopblk"), {})
    shared_passes = sorted(set(engine_hists) & set(floor_hists))
    if not shared_passes:
        return None
    differences = [engine_hists[pass_number].quantile(fraction) - floor_hists[pass_number].quantile(fraction)
                   for pass_number in shared_passes]
    same_sign = all(difference > 0 for difference in differences) or all(difference < 0 for difference in differences)
    within_noise = not same_sign or any(abs(difference) < TICK_NS for difference in differences)
    return min(differences), statistics.median(differences), max(differences), within_noise


def floor_subtracted_series(replay, window, speed, variant):
    """floor_subtracted_at over the whole grid: (odds_grid, [(low, middle, high, within_noise)]), or None."""
    odds_grid = floor_subtracted_odds_grid()
    series = [floor_subtracted_at(replay, window, speed, variant, 1.0 - 1.0 / odds) for odds in odds_grid]
    if any(point is None for point in series):
        return None
    return odds_grid, series


def replay_floor_subtracted_figure(replay, speed, windows, title, height, small=False):
    """Per window, per engine: the latency the book adds over the no-book floor, p50 to p99.5.

    Line = median over passes of (engine minus floor, same pass), band = min to
    max over passes. Open circles, in the engine's own colour, mark the
    percentiles where the passes do not agree on the sign of the difference (or
    it is within one tick of zero): there the book's cost cannot be told from
    the floor's wobble."""
    titles = [f"{window_short(window)}" if not small else SPEED_LABEL[speed] for window in windows]
    figure = make_subplots(rows=len(windows), cols=1, subplot_titles=titles,
                           vertical_spacing=0.10 if len(windows) > 1 else 0.05)
    for row_index, window in enumerate(windows, start=1):
        for variant in ("rt16blk", "classicblk"):
            result = floor_subtracted_series(replay, window, speed, variant)
            if not result:
                continue
            odds_grid, series = result
            colour = VARIANT_COLOUR[variant]
            label = VARIANT_LABEL[variant]
            figure.add_trace(go.Scatter(x=odds_grid, y=[item[2] for item in series], mode="lines",
                                        line=dict(width=0), hoverinfo="skip", showlegend=False, legendgroup=variant),
                             row=row_index, col=1)
            figure.add_trace(go.Scatter(x=odds_grid, y=[item[0] for item in series], mode="lines",
                                        line=dict(width=0), fill="tonexty", fillcolor=colour + "26",
                                        hoverinfo="skip", showlegend=False, legendgroup=variant),
                             row=row_index, col=1)
            figure.add_trace(go.Scatter(
                x=odds_grid, y=[item[1] for item in series], mode="lines", line=dict(width=2, color=colour),
                name=label, legendgroup=variant, showlegend=row_index == 1,
                customdata=["within floor noise" if item[3] else "" for item in series],
                hovertemplate=label + " adds %{y:,.0f} ns at 1 in %{x:,.0f} %{customdata}<extra></extra>"),
                row=row_index, col=1)
            noisy = [(odds, item[1]) for odds, item in zip(odds_grid, series) if item[3]]
            if noisy:
                figure.add_trace(go.Scatter(
                    x=[odds for odds, _ in noisy], y=[value for _, value in noisy], mode="markers",
                    marker=dict(symbol="circle-open", size=9, color=colour, line=dict(width=1.8, color=colour)),
                    showlegend=False, legendgroup=variant,
                    hovertemplate=label + " %{y:,.0f} ns at 1 in %{x:,.0f}: within floor noise<extra></extra>"),
                    row=row_index, col=1)
        figure.add_hline(y=0, line=dict(color=NOISE_COLOUR, width=1, dash="dot"), row=row_index, col=1)
        ticks = [(odds, text) for odds, text in PERCENTILE_TICKS if odds <= FLOOR_SUBTRACTED_MAX_ODDS]
        figure.update_xaxes(type="log", tickmode="array", tickvals=[odds for odds, _ in ticks],
                            ticktext=[text for _, text in ticks],
                            range=[math.log10(2) - 0.03, math.log10(FLOOR_SUBTRACTED_MAX_ODDS) + 0.03],
                            gridcolor="#e6e9ee", tickfont=dict(size=10), tickangle=0, row=row_index, col=1)
        figure.update_yaxes(gridcolor="#e6e9ee", tickfont=dict(size=10), tickformat="~s", zeroline=False,
                            title_text="book adds (ns)", row=row_index, col=1)
    # One legend entry, last, explaining the open circles (their colour is the engine's).
    figure.add_trace(go.Scatter(x=[None], y=[None], mode="markers", name="within floor noise (open circle)",
                                marker=dict(symbol="circle-open", size=9, color=NOISE_COLOUR, line=dict(width=1.8)),
                                showlegend=True), row=1, col=1)
    if small:
        small_layout(figure, title, height)
    else:
        base_layout(figure, title, height=height, width=900)
    return figure


def throughput_figure(replay, windows, title, height, small=False):
    """Back-to-back messages per second per window, with the ES peak rate drawn across."""
    figure = go.Figure()
    for variant in ("classicblk", "rt16blk", "noopblk"):
        xs, ys, up, down = [], [], [], []
        for window in windows:
            values = spread(list(replay.csv_values(window, "smax", variant, "msg_per_s").values()))
            if values:
                xs.append(window_short(window))
                ys.append(values[1])
                up.append(values[2] - values[1])
                down.append(values[1] - values[0])
        figure.add_trace(go.Scatter(
            x=xs, y=ys, mode="markers", name=VARIANT_LABEL[variant],
            marker=dict(size=13, color=VARIANT_COLOUR[variant]),
            error_y=dict(type="data", symmetric=False, array=up, arrayminus=down, color=VARIANT_COLOUR[variant],
                         thickness=2, width=6),
            hovertemplate=f"{VARIANT_LABEL[variant]} %{{y:,.0f}} messages/s<extra></extra>"))
    figure.add_hline(y=ES_PEAK_RATE, line=dict(color="#b42318", dash="dash", width=1.5),
                     annotation_text="ES busiest millisecond, about 2.7M/s", annotation_position="top left",
                     annotation_font=dict(size=11, color="#b42318"))
    figure.update_yaxes(title_text="messages per second, back to back", rangemode="tozero", gridcolor="#e6e9ee",
                        tickformat="~s")
    figure.update_xaxes(range=[-0.5, len(windows) - 0.5])
    if small:
        small_layout(figure, title, height)
    else:
        base_layout(figure, title, height=height, width=1000)
    return figure


def headroom_table(replay):
    """(html, markdown): each engine's back-to-back rate against the ES peak rate."""
    head = ["window", "engine", "back-to-back rate (min / median / max)", "headroom over the ES peak"]
    body = []
    for window in replay.windows():
        for variant in ENGINE_VARIANTS:
            values = spread(list(replay.csv_values(window, "smax", variant, "msg_per_s").values()))
            if values:
                body.append([window_short(window), VARIANT_LABEL[variant],
                             " / ".join(human_messages_per_second(number) for number in values),
                             f"x{values[1] / ES_PEAK_RATE:.0f} (median)"])
    html_rows = "".join("<tr>" + "".join(f"<td class='left'>{html.escape(cell)}</td>" for cell in row) + "</tr>"
                        for row in body)
    table_html = ("<div class='scroll'><table><thead><tr>" +
                  "".join(f"<th class='left'>{html.escape(name)}</th>" for name in head) +
                  f"</tr></thead><tbody>{html_rows}</tbody></table></div>")
    markdown = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)] + ["| " + " | ".join(row) + " |" for row in body]
    return table_html, "\n".join(markdown)


def windows_table(replay, oracle):
    head = ["window", "when", "timed messages", "venue time", "wall clock at speed 1", "wall clock at speed 10",
            "oracle and engine agreement"]
    body = []
    for window in replay.windows():
        facts = replay.window_facts.get(window, {})
        pace_one = replay.speed_facts.get((window, "s1"))
        pace_ten = replay.speed_facts.get((window, "s10"))
        span = (pace_one or pace_ten or {}).get("venue_span")
        body.append([window_short(window), WINDOW_LONG.get(window, window),
                     f"{facts['timed']:,}" if facts else "?", f"{span:,.0f} s" if span else "?",
                     f"{pace_one['wall']:.1f} s (gaps cut to {pace_one['max_gap']})" if pace_one else "-",
                     f"{pace_ten['wall']:.1f} s (gaps cut to {pace_ten['max_gap']})" if pace_ten else "-",
                     oracle_phrase(oracle[window]) if window in oracle else "?"])
    html_rows = "".join("<tr>" + "".join(f"<td class='left'>{html.escape(cell)}</td>" for cell in row) + "</tr>"
                        for row in body)
    table_html = ("<div class='scroll'><table><thead><tr>" +
                  "".join(f"<th class='left'>{html.escape(name)}</th>" for name in head) +
                  f"</tr></thead><tbody>{html_rows}</tbody></table></div>")
    markdown = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)] + ["| " + " | ".join(row) + " |" for row in body]
    return table_html, "\n".join(markdown)


def health_table(replay):
    """Was the replay keeping up with its schedule? Late-start share and the longest queue, per engine."""
    head = ["window", "speed", "engine", "started late", "longest queue (messages)"]
    body = []
    for window in replay.windows():
        for speed in ("s1", "s10"):
            for variant in REPLAY_VARIANTS:
                late = spread(list(replay.csv_values(window, speed, variant, "late_frac").values()))
                backlog = spread(list(replay.csv_values(window, speed, variant, "max_backlog").values()))
                if late and backlog:
                    body.append([window_short(window), SPEED_LABEL[speed], VARIANT_LABEL[variant],
                                 f"{late[1]:.1%} (max {late[2]:.1%})", f"{backlog[1]:,.0f} (max {backlog[2]:,.0f})"])
    html_rows = "".join("<tr>" + "".join(f"<td class='left'>{html.escape(cell)}</td>" for cell in row) + "</tr>"
                        for row in body)
    return ("<div class='scroll'><table><thead><tr>" + "".join(f"<th class='left'>{html.escape(name)}</th>" for name in head) +
            f"</tr></thead><tbody>{html_rows}</tbody></table></div>")


def replay_caption(replay, what):
    return f"{what} {REPLAY_CAVEAT} {replay_pass_note(replay)}. Machine: {machine_facts(replay.run_log['machine'])['text']}."


SWEEP_CAPTION = ("Latency of a match against how many orders it swept (the venue's own sweep size; n = matches in that "
                 "bin). Dot = median over passes, whisker = min to max over passes; hollow dots have under 50 samples. "
                 "Dotted grey = the noop floor (the harness with no book).")
BEHIND_CAPTION = ("p50, p99 and p99.9 of the non-match messages that follow a match which swept 16 or more orders "
                  "(solid bars) against all other non-match messages (hatched bars). Left: arrived within 10 us after "
                  "the sweep. Right: among the 64 messages after the sweep. Bar = median over passes, whisker = min to max.")


FLOOR_SUBTRACTED_CAPTION = (
    "What the book adds: each engine's latency at the percentile minus the noop floor's (noopblk, same harness, no "
    "book) at the same percentile in the same pass; line = median over passes, band = min to max. p50 to p99.5 only: "
    "beyond about p99.5 the floor itself is machine noise. Open circles = within floor noise: the passes do not all "
    "agree on the sign of the difference, or it is within @TIE_SHORT@ of zero. At speed 1 and 10 the difference "
    "includes queueing behind earlier messages, not only the book's own work. Approximate: percentiles do not "
    "subtract exactly (the p99 of a sum is not the sum of the p99s), so read this as an indication of book cost, not "
    "an exact figure.")


def replay_figures(replay, figures):
    """Add every replay chart to figures; returns the verdict-independent ordering of anchors."""
    windows = replay.windows()
    speeds_present = {speed for window in windows for speed in replay.speeds(window)}
    for speed in ("s10", "s1", "smax"):
        if speed in speeds_present:
            figure = sweep_figure(replay, speed, windows, f"Match latency by sweep size, {SPEED_LABEL[speed]}",
                                  height=330 * len(windows) + 150)
            figures.add("R sweeps", f"replay_sweep_{speed}", figure,
                        replay_caption(replay, SWEEP_CAPTION + (
                            " Back to back there is no queue: this is service time." if speed == "smax" else "")))
    for speed in ("s10", "s1"):
        if speed in speeds_present:
            figure = behind_figure(replay, speed, windows, f"Behind a big sweep, {SPEED_LABEL[speed]}",
                                   height=330 * len(windows) + 150)
            figures.add("R behind", f"replay_behind_{speed}", figure, replay_caption(replay, BEHIND_CAPTION))
    for speed in ("s10", "s1"):
        if speed in speeds_present:
            figure = replay_spectrum_figure(replay, speed, windows, f"Percentile spectrum, {SPEED_LABEL[speed]}",
                                            height=330 * len(windows) + 130)
            figures.add("R spectrum", f"replay_spectrum_{speed}", figure, replay_caption(
                replay, "Latency (completion minus scheduled arrival) of every message at each percentile (x: 1/(1-q), "
                        "log; y: ns, log). Line = median over passes, band = min to max, diamond = the maximum. Each "
                        "percentile is read per pass, never pooled. Grey dashed = the noop floor."))
            figure = replay_floor_subtracted_figure(replay, speed, windows,
                                                    f"Floor-subtracted spectrum, {SPEED_LABEL[speed]}",
                                                    height=300 * len(windows) + 130)
            figures.add("R spectrum", f"replay_floorsub_{speed}", figure, replay_caption(
                replay, tie_text(FLOOR_SUBTRACTED_CAPTION)))
    if "smax" in speeds_present:
        figure = throughput_figure(replay, windows, "Back-to-back throughput", height=470)
        figures.add("R throughput", "replay_throughput", figure, replay_caption(
            replay, "Messages per second with every request already waiting, per window. The loop reads the clock once per message, for both engines, so the true top rates are somewhat higher. Dot = median over "
                    "passes, whisker = min to max. Red dashed line = the ES busiest millisecond (about 2.7M/s, a figure "
                    "supplied with the replay work, not recomputed here)."))


def replay_highlights(replay, rverdicts, oracle):
    """The replay cards for the front page: the headline window at speed 10, plus the throughput."""
    window = replay.headline_window()
    if window is None:
        return []
    speed = "s10" if "s10" in replay.speeds(window) else replay.speeds(window)[0]
    items = []
    # 1. match cost by sweep size
    figure = sweep_figure(replay, speed, [window], f"Match latency by sweep size, {window_short(window)}", 400, small=True)
    sentences = []
    shown = 0
    for group in reversed(SWEEP_BINS):
        for metric in (f"sweep {sweep_label(group)} p99", f"sweep {sweep_label(group)} mean"):
            row = find_replay_verdict(rverdicts, window, speed, metric)
            if row and row["verdict"] != "small sample" and shown < 4:
                sentences.append(f"Sweeps of {sweep_label(group)} orders ({row['n']:,.0f} matches), "
                                 f"{metric.split()[-1]}: {replay_phrase(row)}.")
                shown += 1
    small_bins = [sweep_label(group) for group in SWEEP_BINS
                  if (replay.group_count(window, speed, group) or 0) < SMALL_SAMPLE
                  and replay.group_count(window, speed, group) is not None]
    if small_bins:
        sentences.append(f"Sweeps of {', '.join(small_bins)} orders have under {SMALL_SAMPLE} samples here: drawn as "
                         "hollow dots, no verdict.")
    sentences.append("What it shows: real ES matches grouped by how many resting orders each one traded with, "
                     f"{window_long_text(window)}, {SPEED_LABEL[speed]}. Why it matters: classic reads one order per "
                     "order swept and rt16 one node per 16, so this is where the design should pay if long sweeps "
                     "happen in real flow; the n under each size says how often they do.")
    items.append(dict(name="highlight_replay_sweep", title="Match latency by sweep size (real ES flow)", figure=figure,
                      sentences=sentences, anchor="sweeps",
                      caption=replay_caption(replay, f"{window_long_text(window)}, {SPEED_LABEL[speed]}; mean and p99 per "
                                                     f"sweep size; dot = median over passes, whisker = min to max.")))
    # 2. the percentile spectrum
    figure = replay_spectrum_figure(replay, speed, [window], f"Percentile spectrum, {window_short(window)}", 420, small=True)
    sentences = []
    for label in ("p50", "p99", "p99.9"):
        row = find_replay_verdict(rverdicts, window, speed, f"all messages {label}")
        if row:
            sentences.append(f"{label}: {replay_phrase(row)}.")
    sentences.append("What it shows: the latency of every message (adds, cancels, amends and matches) from its scheduled "
                     "arrival to its completion, at each percentile. Why it matters: most real messages are adds and "
                     "cancels, so this is the figure a client sees; the grey line is the harness with no book.")
    items.append(dict(name="highlight_replay_spectrum", title="All messages: percentile spectrum (real ES flow)",
                      figure=figure, sentences=sentences, anchor="spectrum",
                      caption=replay_caption(replay, f"{window_long_text(window)}, {SPEED_LABEL[speed]}; line = median over "
                                                     f"passes, band = min to max.")))
    # 2b. the same spectrum with the floor subtracted
    figure = replay_floor_subtracted_figure(replay, speed, [window],
                                            f"Floor-subtracted spectrum, {window_short(window)}", 420, small=True)
    sentences = []
    for engine in ("rt16blk", "classicblk"):
        at_p50 = floor_subtracted_at(replay, window, speed, engine, 0.5)
        at_p99 = floor_subtracted_at(replay, window, speed, engine, 0.99)
        if at_p50 and at_p99:
            sentences.append(f"{VARIANT_LABEL[engine]} adds about {at_p50[1]:.0f} ns at p50 and {at_p99[1]:.0f} ns at p99 "
                             f"(median over passes{'; p99 within floor noise' if at_p99[3] else ''}).")
    sentences.append("What it shows: the spectrum above with the no-book floor subtracted percentile by percentile, "
                     "so what is left is roughly what the book adds. Why it matters: the floor is shared by both "
                     "engines, so this is the part rt16 and classic can actually change. Cut at p99.5 because beyond it "
                     "the floor is itself machine noise; at paced speeds it includes queueing. Approximate: "
                     "percentiles do not subtract exactly.")
    items.append(dict(name="highlight_replay_floorsub", title="What the book adds: floor-subtracted spectrum (real ES flow)",
                      figure=figure, sentences=sentences, anchor="spectrum",
                      caption=replay_caption(replay, f"{window_long_text(window)}, {SPEED_LABEL[speed]}; line = median over "
                                                     f"passes of engine minus floor in the same pass, band = min to max; "
                                                     f"open circles = within floor noise; p50 to p99.5; approximate.")))
    # 3. behind a big sweep
    figure = behind_figure(replay, speed, [window], f"Behind a big sweep, {window_short(window)}", 420, small=True)
    sentences = []
    for metric in ("behind sweep (time) p99", "behind sweep (next 64) p99"):
        row = find_replay_verdict(rverdicts, window, speed, metric)
        if row:
            sentences.append(f"{metric.replace('behind sweep', 'Behind a big sweep')}: {replay_phrase(row)}.")
    sentences.append("What it shows: the messages queued just after a match that swept 16 or more orders (solid bars) "
                     "against all other non-match messages (hatched). Why it matters: a long sweep holds the matcher "
                     "for longer, and everything behind it waits; an engine whose sweeps are cheaper should show it here.")
    items.append(dict(name="highlight_replay_behind", title="Behind a big sweep (real ES flow)", figure=figure,
                      sentences=sentences, anchor="behind",
                      caption=replay_caption(replay, f"{window_long_text(window)}, {SPEED_LABEL[speed]}; bar = median over "
                                                     f"passes, whisker = min to max.")))
    # 4. throughput and headroom
    if "smax" in replay.speeds(window):
        figure = throughput_figure(replay, replay.windows(), "Back-to-back throughput", 380, small=True)
        sentences = []
        for each_window in replay.windows():
            row = find_replay_verdict(rverdicts, each_window, "smax", "back-to-back rate")
            if row:
                sentences.append(f"{window_short(each_window)[0].upper() + window_short(each_window)[1:]}: {replay_phrase(row)}; the median rates are "
                                 f"x{row['rt16'] / ES_PEAK_RATE:.0f} (rt16) and x{row['classic'] / ES_PEAK_RATE:.0f} "
                                 f"(classic) the ES peak of about 2.7M/s.")
        headroom_rows = [row for row in (find_replay_verdict(rverdicts, each_window, "smax", "back-to-back rate")
                                         for each_window in replay.windows()) if row]
        slowest = min(min(row["rt16"], row["classic"]) for row in headroom_rows) if headroom_rows else None
        if slowest is None:
            headroom_reading = ""
        elif slowest >= 2 * ES_PEAK_RATE:
            headroom_reading = (f" The slower engine's median rate is x{slowest / ES_PEAK_RATE:.0f} the ES peak at its lowest, "
                                "so on these runs capacity is not the limit and the per-message difference is about latency.")
        else:
            headroom_reading = (f" The slower engine's median rate is only x{slowest / ES_PEAK_RATE:.1f} the ES peak at its "
                                "lowest, so capacity matters here as well as latency.")
        sentences.append("What it shows: how many messages a second each engine gets through when every request is already waiting (one clock read per message included), against "
                         "the busiest millisecond ES produced (a figure supplied with the replay work, not recomputed "
                         "here). Why it matters: it says how much headroom each engine has over the real feed."
                         + headroom_reading)
        items.append(dict(name="highlight_replay_throughput", title="Throughput and headroom (real ES flow)", figure=figure,
                          sentences=sentences, anchor="throughput",
                          caption=replay_caption(replay, "Back-to-back messages per second; dot = median over passes, "
                                                         "whisker = min to max; red line = ES peak.")))
    return items


def window_long_text(window):
    return WINDOW_LONG.get(window, window)


def tally_sentence(label, rows, unit="windows"):
    """'p50 (all messages): rt16 is clearly higher in 3 of 3 windows (+8% to +12%).' from verdict rows."""
    usable = [row for row in rows if row["verdict"] in ("holds", "overlap", "tie")]
    if not usable:
        return None
    lower = sum(1 for row in usable if row["verdict"] == "holds" and row["direction"] == "rt16 lower")
    higher = sum(1 for row in usable if row["verdict"] == "holds" and row["direction"] == "rt16 higher")
    ties = sum(1 for row in usable if row["verdict"] == "tie")
    other = len(usable) - lower - higher - ties
    pieces = []
    if lower:
        pieces.append(f"clearly lower in {lower}")
    if higher:
        pieces.append(f"clearly higher in {higher}")
    if ties:
        pieces.append(f"a tie (under 10 ns) in {ties}")
    if other:
        pieces.append(f"not separable in {other}")
    deltas = [row["delta_pct"] for row in usable]
    return (f"{label}: rt16 is {', '.join(pieces)} of {len(usable)} {unit} "
            f"({min(deltas):+.0f}% to {max(deltas):+.0f}% against classic).")


def classic_ahead_sentence(rverdicts):
    """Two or three plain sentences on where classic is ahead of rt16, from the verdict rows only.

    Example: "On paced real flow (speed 1 and 10), p50 is a tie in all 6 window-speed cases; classic is ahead in
    every pass in 9 of 70 other comparisons and rt16 in 31. Back to back, classic is faster per message (3.1 to
    3.3M msg/s against 2.8 to 3.0M), and its p99 and p99.9 are lower in 4 of 6 cases." Only rows with a verdict of
    holds, tie or overlap are counted (small-sample and saturated rows are not), so the denominators are honest.
    The synthetic-flow comparison has its own pages and is not restated here."""
    decisive = [row for row in rverdicts if row["verdict"] in ("holds", "tie", "overlap")]

    def classic_better(row):
        # For a rate, higher is better; for every latency, lower is better.
        return row["verdict"] == "holds" and row["direction"] == (
            "rt16 lower" if row["unit"] == "msg/s" else "rt16 higher")

    def rt16_better(row):
        return row["verdict"] == "holds" and row["direction"] == (
            "rt16 higher" if row["unit"] == "msg/s" else "rt16 lower")

    def named_classic_wins(rows):
        # A count alone hides what classic won, so up to three wins are named with their numbers,
        # e.g. " (classic's: behind sweep (next 64) p99, busy hour, 24 Nov at speed 10, 929 against 1097 ns)".
        wins = [row for row in rows if classic_better(row)]
        if not wins or len(wins) > 3:
            return ""
        named = [f"{row['metric']}, {WINDOW_SHORT.get(row['window'], row['window'])} at {SPEED_LABEL[row['speed']]}, "
                 f"{row['classic']:.0f} against {row['rt16']:.0f} {row['unit']}" for row in wins]
        return " (classic's: " + "; ".join(named) + ")"

    sentences = []
    paced = [row for row in decisive if row["speed"] in ("s1", "s10")]
    paced_p50 = [row for row in paced if row["metric"] == "all messages p50"]
    paced_other = [row for row in paced if row["metric"] != "all messages p50"]
    if paced_p50:
        if all(row["verdict"] == "tie" for row in paced_p50):
            p50_text = f"p50 is a tie in all {len(paced_p50)} window-speed cases"
        else:
            p50_text = (f"at p50 classic is ahead in every pass in {sum(map(classic_better, paced_p50))} and rt16 in "
                        f"{sum(map(rt16_better, paced_p50))} of {len(paced_p50)} window-speed cases")
        sentences.append(f"On paced real flow (speed 1 and 10), {p50_text}; across the {len(paced_other)} other decisive "
                         f"comparisons classic is ahead in every pass in {sum(map(classic_better, paced_other))} and "
                         f"rt16 in {sum(map(rt16_better, paced_other))}{named_classic_wins(paced_other)}.")
    rate_rows = [row for row in decisive if row["metric"] == "back-to-back rate"]
    if rate_rows:
        tail_rows = [row for row in decisive if row["speed"] == "smax"
                     and row["metric"] in ("all messages p99", "all messages p99.9")]
        text = (f"Back to back, classic does {human_messages_per_second(min(row['classic'] for row in rate_rows))} to "
                f"{human_messages_per_second(max(row['classic'] for row in rate_rows))} and rt16 "
                f"{human_messages_per_second(min(row['rt16'] for row in rate_rows))} to "
                f"{human_messages_per_second(max(row['rt16'] for row in rate_rows))}, with classic ahead in every pass in "
                f"{sum(map(classic_better, rate_rows))} of {len(rate_rows)} windows")
        if tail_rows:
            text += (f", and its p99 and p99.9 are lower in every pass in {sum(map(classic_better, tail_rows))} of "
                     f"{len(tail_rows)} cases")
        sentences.append(text + ".")
    sentences.append("Per-case detail is on the replay verdict page; the synthetic flow is on its own pages.")
    return " ".join(sentences)


def replay_bottom_line(replay, rverdicts, oracle):
    """The bottom line, from the replay only, as a list of paragraphs."""
    if not rverdicts:
        return []
    paragraphs = []
    windows = replay.windows()
    speed = "s10" if any("s10" in replay.speeds(window) for window in windows) else replay.speeds(windows[0])[0]
    paragraphs.append(
        f"Real CME E-mini S&P 500 futures (ES) flow, {len(windows)} windows, {replay_pass_note(replay)} each, rt16 against classic at "
        f"{SPEED_LABEL[speed]}. {REPLAY_CAVEAT}")
    at_speed = [row for row in rverdicts if row["speed"] == speed]
    for label, metric in (("Typical message (p50)", "all messages p50"), ("p99, all messages", "all messages p99"),
                          ("p99.9, all messages", "all messages p99.9")):
        sentence = tally_sentence(label, [row for row in at_speed if row["metric"] == metric])
        if sentence:
            paragraphs.append(sentence)
    for metric_end, label in (("p99", "Matches that swept 16 or more orders, p99"), ("mean", "Matches that swept 16 or more orders, mean")):
        rows = [row for row in at_speed if row["metric"] in
                {f"sweep {sweep_label(group)} {metric_end}" for group in ("swept_16-31", "swept_32-63", "swept_64+")}]
        small = sum(1 for row in rows if row["verdict"] == "small sample")
        sentence = tally_sentence(label, rows, "window-and-size cases")
        if sentence:
            paragraphs.append(sentence + (f" ({small} more had under {SMALL_SAMPLE} samples.)" if small else ""))
    sentence = tally_sentence("Messages behind a big sweep, p99 (both definitions)",
                              [row for row in at_speed if row["metric"].startswith("behind sweep")],
                              "window-and-definition cases")
    if sentence:
        paragraphs.append(sentence)
    rate_rows = [row for row in rverdicts if row["metric"] == "back-to-back rate"]
    if rate_rows:
        rt16_rates = [row["rt16"] for row in rate_rows]
        classic_rates = [row["classic"] for row in rate_rows]
        paragraphs.append(
            f"Back to back, rt16 does {human_messages_per_second(min(rt16_rates))} to "
            f"{human_messages_per_second(max(rt16_rates))} and classic {human_messages_per_second(min(classic_rates))} to "
            f"{human_messages_per_second(max(classic_rates))}; the busiest ES millisecond is about 2.7M messages a second "
            f"(a supplied figure, not recomputed here), so both have x{min(rt16_rates + classic_rates) / ES_PEAK_RATE:.0f} or more headroom.")
    paragraphs.append(classic_ahead_sentence(rverdicts))
    if oracle:
        rates = [facts["rate_low"] for facts in oracle.values()] + [facts["rate_high"] for facts in oracle.values()]
        everything_ok = all(facts["all_ok"] for facts in oracle.values())
        agree = all(facts["agree"] for facts in oracle.values())
        paragraphs.append(
            f"Correctness: both engines reproduce the venue's fills to a mismatch rate of {min(rates):.2f}% to "
            f"{max(rates):.2f}% of aggressors (tolerance {next(iter(oracle.values()))['tolerance']:.0f}%, "
            f"{'all windows within it' if everything_ok else 'OVER IT in some window'}), and their whole-day fill streams "
            f"{'are identical' if agree else 'DIFFER'}.")
    return paragraphs


# ----------------------------------------------------------------- the front-page verdict summary
# One line per question a reader asks first. Each is answered per window from the
# replay verdict rows (speed 10 unless said otherwise).
SUMMARY_QUESTIONS = [
    ("Typical message, p50", "s10", "all messages p50"),
    ("p99, all messages", "s10", "all messages p99"),
    ("p99.9, all messages", "s10", "all messages p99.9"),
    ("A match that sweeps 1 order, mean", "s10", "sweep 1 mean"),
    ("Sweeps of 8-15 orders, p99", "s10", "sweep 8-15 p99"),
    ("Sweeps of 16-31 orders, p99", "s10", "sweep 16-31 p99"),
    ("Sweeps of 32-63 orders, p99", "s10", "sweep 32-63 p99"),
    ("Sweeps of 64+ orders, p99", "s10", "sweep 64+ p99"),
    ("Behind a big sweep (within 10 us), p99", "s10", "behind sweep (time) p99"),
    ("Behind a big sweep (next 64), p99", "s10", "behind sweep (next 64) p99"),
    ("Back-to-back rate", "smax", "back-to-back rate"),
]


def summary_cell(row):
    if row is None:
        return "", "-"
    css = "holds" if row["verdict"] == "holds" else ("small" if row["verdict"] == "small sample" else "overlap")
    word = (row["direction"].replace("rt16 ", "") + ", holds") if row["verdict"] == "holds" else row["verdict"]
    sample = f" (n={row['n']:,.0f})" if row["verdict"] == "small sample" else ""
    return css, (f"rt16 {replay_value(row, row['rt16'])} vs classic {replay_value(row, row['classic'])} "
                 f"({row['delta_pct']:+.0f}%), {word}{sample}")


def replay_summary_table(replay, rverdicts, oracle):
    """(html, markdown) of the compact verdict summary: questions down, windows across."""
    windows = replay.windows()
    head = ["Question"] + [window_short(window) for window in windows]
    html_rows, markdown_rows = [], []
    for label, speed, metric in SUMMARY_QUESTIONS:
        found = [find_replay_verdict(rverdicts, window, speed, metric) for window in windows]
        if not any(found):
            continue
        cells = [summary_cell(row) for row in found]
        html_rows.append(f"<tr><td class='left'>{html.escape(label)}</td>" + "".join(
            f"<td class='left {css}'>{html.escape(cell)}</td>" for css, cell in cells) + "</tr>")
        markdown_rows.append(f"| {label} | " + " | ".join(cell for _, cell in cells) + " |")
    if oracle:
        cells = [oracle_phrase(oracle[window]) if window in oracle else "-" for window in windows]
        html_rows.append("<tr><td class='left'>Oracle: engines against the venue's fills</td>" + "".join(
            f"<td class='left'>{html.escape(cell)}</td>" for cell in cells) + "</tr>")
        markdown_rows.append("| Oracle | " + " | ".join(cells) + " |")
    table_html = ("<div class='scroll'><table><thead><tr>" +
                  "".join(f"<th class='left'>{html.escape(name)}</th>" for name in head) +
                  "</tr></thead><tbody>" + "".join(html_rows) + "</tbody></table></div>")
    markdown = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)] + markdown_rows
    return table_html, "\n".join(markdown)


def replay_verdict_table_html(rows):
    lines = ["<div class='scroll'><table><thead><tr><th class='left'>speed</th><th class='left'>metric</th><th>samples</th>"
             "<th>classic</th><th>rt16</th><th>rt16 vs classic</th><th>passes</th><th class='left'>verdict</th>"
             "</tr></thead><tbody>"]
    for row in rows:
        css = "holds" if row["verdict"] == "holds" else ("small" if row["verdict"] == "small sample" else "overlap")
        samples = f"{row['n']:,.0f}" if row["n"] is not None else "-"
        lines.append(
            f"<tr><td class='left'>{SPEED_LABEL[row['speed']]}</td><td class='left'>{html.escape(row['metric'])}</td>"
            f"<td>{samples}</td><td>{replay_value(row, row['classic'])}</td><td>{replay_value(row, row['rt16'])}</td>"
            f"<td>{row['delta_pct']:+.1f}%</td><td>{row['passes']}</td>"
            f"<td class='left {css}'>{replay_verdict_text(row)}</td></tr>")
    lines.append("</tbody></table></div>")
    return "\n".join(lines)


def replay_verdict_table_markdown(rows):
    lines = ["| speed | metric | samples | classic | rt16 | rt16 vs classic | passes | verdict |",
             "|---|---|---|---|---|---|---|---|"]
    for row in rows:
        samples = f"{row['n']:,.0f}" if row["n"] is not None else "-"
        lines.append(f"| {SPEED_LABEL[row['speed']]} | {row['metric']} | {samples} | {replay_value(row, row['classic'])} | "
                     f"{replay_value(row, row['rt16'])} | {row['delta_pct']:+.1f}% | {row['passes']} | "
                     f"{replay_verdict_text(row)} |")
    return "\n".join(lines)


REPLAY_VERDICT_RULES = (
    "rt16 against classic on each metric: median over passes. \"holds\" only if rt16 is lower in every pass, or "
    "higher in every pass (paired by pass); otherwise \"overlap\". Percentile differences under @TIE@ "
    "count as ties. Fewer than 3 passes: \"too few passes\". A group with under 50 samples is \"small sample\" and "
    "never \"holds\". Runs where the engine was late for more than half of its schedule are \"saturated\". "
    "Metrics: p50, p99 and p99.9 of all messages; mean and p99 per sweep size; p99 of the messages behind a big "
    "sweep by both definitions; back-to-back rate. Speed 10 and 1 measure latency with queueing from the real "
    "arrival pattern; back to back measures service time.")


# ----------------------------------------------------------------- what changed since an earlier replay set
class InputError(Exception):
    """A folder or file named on the command line is missing or malformed."""


CHANGE_METRICS = (("p50", 0.50), ("p99", 0.99), ("p99.9", 0.999), ("worst", None))  # None: the worst message
CHANGE_VARIANTS = ("rt16blk", "classicblk", "noopblk")
CHANGE_LABEL = {"rt16blk": "rt16", "classicblk": "classic", "noopblk": "no book"}
CHANGE_WORDS = {"higher": "every pass higher", "lower": "every pass lower", "tie": "tie (under 10 ns)",
                "overlap": "overlap", "saturated": "saturated", "too few": "too few passes"}
CHANGE_SPEED_LABEL = dict(SPEED_LABEL, smax="flat out")  # one name for it on the change pages
CHANGE_MAX_ODDS = 1e4  # the change charts stop at p99.99
BEFORE_COLOUR = "#a3a9b2"
CHANGE_CAVEAT = ("The two sets were taken on different days with several changes between them, so no single change "
                 "can be credited or blamed for a difference.")


def run_date(replay):
    """'16 Dec 2026' from the set's run.log; InputError when the log has no date."""
    try:
        date = datetime.date.fromisoformat(replay.run_log["date"].split()[0])
    except (ValueError, IndexError):
        raise InputError(f"{os.path.join(replay.replay_dir, 'run.log')}: missing, or has no 'date YYYY-MM-DD' line")
    return f"{date.day} {date:%b %Y}"


def short_date(date):
    """'16 Dec 2026' -> '16 Dec'."""
    return date.rsplit(" ", 1)[0]


def load_before_set(before_dir, after):
    """The earlier replay set, checked to hold every run the later one (after) has."""
    if not os.path.isdir(before_dir):
        raise InputError(f"--before {before_dir}: no such folder")
    try:
        before = ReplaySet(before_dir)
    except (OSError, KeyError, ValueError, csv.Error, EOFError) as error:
        raise InputError(f"--before {before_dir}: cannot read the runs ({type(error).__name__}: {error})")
    if not before.rows:
        raise InputError(f"--before {before_dir}: no replay runs found")
    run_date(before)
    run_date(after)
    for key in sorted(after.rows):
        name = "_".join(key)
        if key[2] not in CHANGE_VARIANTS:
            continue
        if key not in before.rows:
            raise InputError(f"--before {before_dir}: no good run of {name}, which the --replay set has")
        for replay in (before, after):
            missing = sorted(set(replay.rows[key]) - set(replay.hists.get(key, {})))
            if missing:
                csv_path = os.path.join(replay.replay_dir, f"P{missing[0]}_{name}.csv")
                problem = "unreadable histogram" if os.path.exists(newest_hist_path(csv_path)) else "no histogram"
                raise InputError(f"{replay.replay_dir}: {problem} for {name}, pass {missing[0]}")
    for window in after.windows():
        for replay in (before, after):
            if window not in replay.window_facts:
                raise InputError(f"{replay.replay_dir}: no run's .txt file says how many messages window {window} "
                                 "times, so the two sets cannot be checked to be the same work")
        earlier, facts = before.window_facts[window], after.window_facts[window]
        if earlier["timed"] != facts["timed"]:
            raise InputError(f"--before {before_dir}: window {window} times {earlier['timed']} messages there and "
                             f"{facts['timed']} in the --replay set, so they are not the same work")
    return before


def latency_by_pass(replay, window, speed, variant, fraction):
    """{pass: ns} of one percentile (fraction None: the worst message), each from that pass's own histogram."""
    return {pass_number: histogram.maximum() if fraction is None else histogram.quantile(fraction)
            for pass_number, histogram in replay.hists.get((window, speed, variant), {}).items()}


def compare_sets(before_values, after_values, is_percentile):
    """'higher', 'lower', 'tie' or 'overlap': every later pass against every earlier one.

    The passes of two days are not paired, so all pairs are compared, with the verdict tables' tie rule."""
    signs = set()
    for before in before_values:
        for after in after_values:
            difference = after - before
            tie = difference == 0 or (is_percentile and abs(difference) < TICK_NS)
            signs.add("tie" if tie else ("higher" if difference > 0 else "lower"))
    return signs.pop() if len(signs) == 1 else "overlap"


def change_rows(before, after):
    """One row per (window, speed, variant, metric): both medians and how the passes compare."""
    rows = []
    for window in after.windows():
        for speed in after.speeds(window):
            saturated = replay_saturated(before, window, speed) or replay_saturated(after, window, speed)
            for variant in CHANGE_VARIANTS:
                for metric, fraction in CHANGE_METRICS:
                    earlier = list(latency_by_pass(before, window, speed, variant, fraction).values())
                    later = list(latency_by_pass(after, window, speed, variant, fraction).values())
                    if not earlier or not later:
                        continue
                    if saturated:
                        outcome = "saturated"
                    elif min(len(earlier), len(later)) < REPLAY_MIN_PASSES:
                        outcome = "too few"
                    else:
                        outcome = compare_sets(earlier, later, is_percentile=fraction is not None)
                    rows.append(dict(window=window, speed=speed, variant=variant, metric=metric,
                                     before=statistics.median(earlier), after=statistics.median(later),
                                     outcome=outcome))
    return rows


def change_tally(rows, metric, variants, speeds, subject, dates):
    """'p99.9, rt16 and classic: every 22 Dec pass higher in 5 of 6 cases, overlap in 1.' Zero counts are left out."""
    chosen = [row for row in rows if row["metric"] == metric and row["variant"] in variants and row["speed"] in speeds]
    if not chosen:
        return None
    counts = {outcome: sum(1 for row in chosen if row["outcome"] == outcome) for outcome in CHANGE_WORDS}
    name = "Worst message" if metric == "worst" else metric
    start = f"{name}, {subject}: "
    if counts["tie"] == len(chosen):
        return start + f"tie (under 10 ns apart) in all {len(chosen)} cases."
    later = f"every {short_date(dates[1])} pass"
    pieces = []
    for outcome, words in (("higher", f"{later} higher"), ("lower", f"{later} lower"), ("tie", "tie"),
                           ("overlap", "overlap"), ("saturated", "saturated"), ("too few", "too few passes")):
        if not counts[outcome]:
            continue
        if not pieces:
            pieces.append(f"{words} in {counts[outcome]} of {len(chosen)} cases")
        else:
            # After "every 22 Dec pass higher", a bare "lower" reads on.
            short = "lower" if outcome == "lower" and counts["higher"] else words
            pieces.append(f"{short} in {counts[outcome]}")
    return start + ", ".join(pieces) + "."


def change_values_sentence(rows, window, speed, metric, variants):
    """'busy 15 min, 5 Nov: rt16 66 to 93 ns, classic 62 to 94 ns.' from the two medians."""
    parts = []
    for variant in variants:
        for row in rows:
            if (row["window"], row["speed"], row["variant"], row["metric"]) == (window, speed, variant, metric):
                parts.append(f"{CHANGE_LABEL[variant]} {row['before']:,.0f} to {row['after']:,.0f} ns")
    name = window_short(window)
    return f"{name[0].upper() + name[1:]}: {', '.join(parts)}."


def add_change_traces(figure, row, col, replay, window, speed, variant, colour, dash, name, show_legend):
    """One set's median line and lowest-to-highest-pass band on one panel, p50 to p99.99."""
    histograms = list(replay.hists.get((window, speed, variant), {}).values())
    if not histograms:
        return []
    odds_grid = quantile_grid(min(CHANGE_MAX_ODDS, min(item.total for item in histograms)))
    bands = [spread([item.quantile(1.0 - 1.0 / odds) for item in histograms]) for odds in odds_grid]
    group = name
    for edge, fill in ((2, None), (0, "tonexty")):
        figure.add_trace(go.Scatter(
            x=odds_grid, y=[max(band[edge], 1.0) for band in bands], mode="lines",
            line=dict(width=0.6, color=colour, shape="hv"), fill=fill, fillcolor=colour + "30" if fill else None,
            hoverinfo="skip", showlegend=False, legendgroup=group), row=row, col=col)
    figure.add_trace(go.Scatter(
        x=odds_grid, y=[max(band[1], 1.0) for band in bands], mode="lines",
        line=dict(width=2.2, color=colour, dash=dash, shape="hv"), name=name, legendgroup=group,
        showlegend=show_legend, hovertemplate=name + " %{y:,.0f} ns at 1 in %{x:,.0f}<extra></extra>"),
        row=row, col=col)
    return [max(value, 1.0) for band in bands for value in (band[0], band[2])]


def log_ticks(low, high):
    """1-2-5 tick values covering low..high, for a log axis whose range is under a few decades."""
    ticks = [digit * 10 ** power for power in range(0, 9) for digit in (1, 2, 5)]
    return [tick for tick in ticks if low <= tick <= high]


def change_figure(before, after, speed, variants, title, height, small=False):
    """Small multiples: a row per variant, a column per window, the earlier set against the later one."""
    windows = [window for window in after.windows() if speed in after.speeds(window)]
    dates = (run_date(before), run_date(after))
    titles = [f"{CHANGE_LABEL[variant]}: {window_short(window)}" for variant in variants for window in windows]
    figure = make_subplots(rows=len(variants), cols=len(windows), subplot_titles=titles,
                           vertical_spacing=0.34 / (len(variants) + 0.5), horizontal_spacing=0.035,
                           shared_yaxes=True)
    # One y range for the engine rows, so they compare, and another for the no-book row: one of its
    # passes can be far slower than any engine's and would flatten the rows above.
    values = defaultdict(list)  # is it the no-book row -> the lowest and highest values drawn
    # The legend names the earlier set once (grey dashed, the same in every row) and then each row's colour.
    for row_index, variant in enumerate(variants, start=1):
        for col_index, window in enumerate(windows, start=1):
            drawn = values[variant == "noopblk"]
            drawn += add_change_traces(figure, row_index, col_index, before, window, speed, variant, BEFORE_COLOUR,
                                        "dash", f"before, {short_date(dates[0])}", row_index == 1 and col_index == 1)
            drawn += add_change_traces(figure, row_index, col_index, after, window, speed, variant,
                                        VARIANT_COLOUR[variant], "solid",
                                        f"after, {short_date(dates[1])}: {CHANGE_LABEL[variant]}", col_index == 1)
    for row_index, variant in enumerate(variants, start=1):
        drawn = values[variant == "noopblk"]
        low, high = min(drawn) / 1.15, max(drawn) * 1.15
        figure.update_yaxes(type="log", range=[math.log10(low), math.log10(high)], tickmode="array",
                            tickvals=log_ticks(low, high), ticktext=[f"{tick:,}" for tick in log_ticks(low, high)],
                            gridcolor="#e6e9ee", tickfont=dict(size=10), row=row_index)
        figure.update_yaxes(title_text="latency (ns)", row=row_index, col=1)
    ticks = [(odds, text) for odds, text in PERCENTILE_TICKS if odds <= CHANGE_MAX_ODDS]
    figure.update_xaxes(type="log", tickmode="array", tickvals=[odds for odds, _ in ticks],
                        ticktext=[text for _, text in ticks],
                        range=[math.log10(2) - 0.12, math.log10(CHANGE_MAX_ODDS) + 0.2],
                        gridcolor="#e6e9ee", tickfont=dict(size=9), tickangle=-45)
    if small:
        small_layout(figure, title, height)
        figure.update_layout(margin=dict(l=60, r=15, t=70, b=100), legend=dict(y=-60.0 / (height - 170)))
    else:
        base_layout(figure, title, height=height)
    figure.update_annotations(font=dict(size=12))
    return figure


def passes_phrase(replay, windows, speed, variants):
    """'3', or '2 to 3' when the cases of one chart do not all have the same number of passes."""
    counts = [len(replay.hists.get((window, speed, variant), {})) for window in windows for variant in variants
              if speed in replay.speeds(window)]
    low, high = min(counts), max(counts)
    return str(low) if low == high else f"{low} to {high}"


def change_caption(before, after, speed, variants, what):
    windows = after.windows()
    return (f"{what} Line = median over passes, band = lowest to highest pass (passes per case: "
            f"{passes_phrase(before, windows, speed, variants)} on {run_date(before)}, "
            f"{passes_phrase(after, windows, speed, variants)} on {run_date(after)}). Grey dashed = {run_date(before)}, "
            f"colour = {run_date(after)}. Each percentile is read per pass, never pooled. The worst message is read from "
            f"the histogram too, so it is within about 1% of the exact maximum. {REPLAY_CAVEAT} "
            f"Machine: {machine_facts(after.run_log['machine'])['text']}.")


def too_few_note(rows):
    """What "too few passes" means, only when some row says it."""
    if not any(row["outcome"] == "too few" for row in rows):
        return ""
    return f" \"Too few passes\" means one day has fewer than {REPLAY_MIN_PASSES} passes, so nothing is claimed."


def machine_change_note(before, after):
    """A warning sentence when the two sets were not measured on the same machine and core, else ''."""
    if tuple(before.run_log["machine"]) == tuple(after.run_log["machine"]):
        return ""
    return (f" They were also measured on different machines or cores: {machine_facts(before.run_log['machine'])['text']} "
            f"and then {machine_facts(after.run_log['machine'])['text']}.")


def change_highlight(before, after, rows):
    """The front-page card: rt16 and classic flat out, before against after."""
    speed = "smax"
    windows = [window for window in after.windows() if speed in after.speeds(window)]
    if not windows:
        raise InputError("--before: the --replay set has no flat-out (smax) runs to compare")
    dates = (run_date(before), run_date(after))
    figure = change_figure(before, after, speed, ENGINE_VARIANTS,
                           f"Flat out: {short_date(dates[0])} against {short_date(dates[1])}", 560, small=True)
    engines = "rt16 and classic"
    sentences = [f"What it shows: the time for one message at each percentile with every request already waiting "
                 f"(flat out), on real ES flow. p99.9, say, is the time that 999 messages in 1,000 finish within. "
                 f"Lower is better. \"Higher\" or \"lower\" means every {short_date(dates[1])} pass is above (or below) every "
                 f"{short_date(dates[0])} pass, by at least 10 ns for a percentile; \"tie\" means all are within 10 ns; "
                 "\"overlap\" is anything else." + too_few_note(rows)]
    sentences += [change_tally(rows, metric, ENGINE_VARIANTS, (speed,), engines, dates)
                  for metric, _ in CHANGE_METRICS]
    sentences.append(f"p99.9, median of the passes, {short_date(dates[0])} to {short_date(dates[1])}. " +
                     " ".join(change_values_sentence(rows, window, speed, "p99.9", ENGINE_VARIANTS)
                              for window in windows))
    floor = change_tally(rows, "p99.9", ("noopblk",), (speed,), "no book, the harness alone with no engine", dates)
    if floor:
        sentences.append(floor)
    sentences.append(CHANGE_CAVEAT + machine_change_note(before, after))
    return dict(name="highlight_change_smax", title=f"What changed since {short_date(dates[0])}", figure=figure,
                sentences=[sentence for sentence in sentences if sentence],
                caption=change_caption(before, after, speed, ENGINE_VARIANTS, "Flat out."))


def change_figures(before, after, figures):
    """The detail page's charts, one per speed, with "no book" as a third row."""
    dates = (run_date(before), run_date(after))
    for speed in reversed(SPEED_ORDER):
        if not any(speed in after.speeds(window) for window in after.windows()):
            continue
        figure = change_figure(before, after, speed, CHANGE_VARIANTS,
                               f"{short_date(dates[0])} against {short_date(dates[1])}, {CHANGE_SPEED_LABEL[speed]}",
                               800)
        figures.add(speed, f"change_{speed}", figure, change_caption(
            before, after, speed, CHANGE_VARIANTS,
            f"{CHANGE_SPEED_LABEL[speed].capitalize()}. The no-book row has its own y scale."))


def change_table_cells(row):
    return [window_short(row["window"]), CHANGE_LABEL[row["variant"]],
            "worst message" if row["metric"] == "worst" else row["metric"],
            human_ns(row["before"]), human_ns(row["after"]), CHANGE_WORDS[row["outcome"]]]


def change_table_head(dates):
    return ["window", "variant", "percentile", f"{short_date(dates[0])} median", f"{short_date(dates[1])} median",
            f"{short_date(dates[1])} passes against {short_date(dates[0])}"]


def change_table_html(rows, dates):
    head = "".join(f"<th class='left'>{html.escape(name)}</th>" for name in change_table_head(dates))
    body = "".join("<tr>" + "".join(f"<td class='left'>{html.escape(cell)}</td>"
                                    for cell in change_table_cells(row)) + "</tr>" for row in rows)
    return f"<div class='scroll'><table><thead><tr>{head}</tr></thead><tbody>{body}</tbody></table></div>"


def change_table_markdown(rows, dates):
    head = change_table_head(dates)
    lines = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    lines += ["| " + " | ".join(change_table_cells(row)) + " |" for row in rows]
    return "\n".join(lines)


def change_notes(before, after, rows):
    """The opening paragraphs of changes.html (also in details.md), built from the rows."""
    dates = (run_date(before), run_date(after))
    speeds = tuple(speed for speed in SPEED_ORDER if any(row["speed"] == speed for row in rows))
    notes = [f"The same real ES replay run on {dates[0]} (before) and on {dates[1]} (after). {CHANGE_CAVEAT}"
             + machine_change_note(before, after),
             f"Each table row compares every {short_date(dates[1])} pass with every {short_date(dates[0])} pass. "
             "\"Every pass higher\" or \"lower\" means all of them are, by 10 ns or more for a percentile. \"Tie\" means "
             "all are within 10 ns. \"Overlap\" is anything else. \"Saturated\" means an engine was behind its "
             "schedule for most of a run, so the time is mostly queueing. \"No book\" is the harness alone, with no "
             "engine." + too_few_note(rows)]
    for metric, _ in CHANGE_METRICS:
        notes.append(change_tally(rows, metric, CHANGE_VARIANTS, speeds,
                                  "all windows, speeds and variants (no book included)", dates))
    for speed in reversed(speeds):
        for variants, subject in ((ENGINE_VARIANTS, "rt16 and classic"), (("noopblk",), "no book")):
            notes.append(change_tally(rows, "p99.9", variants, (speed,), f"{subject}, {CHANGE_SPEED_LABEL[speed]}", dates))
    return [note for note in notes if note]


def changes_sections(before, after, rows, figures):
    """[(anchor, heading, body_html)] of changes.html: the notes, then a chart and a table for each speed."""
    dates = (run_date(before), run_date(after))
    notes = "".join(f"<p>{html.escape(note)}</p>" for note in change_notes(before, after, rows))
    sections = [("summary", "Summary", f"<div class='card bottom-line'>{notes}</div>")]
    for speed, _, figure, caption in figures.items:
        chosen = [row for row in rows if row["speed"] == speed]
        sections.append((speed, CHANGE_SPEED_LABEL[speed].capitalize(),
                         figure_card(figure, caption) + f"<div class='card'>{change_table_html(chosen, dates)}</div>"))
    return sections


# ----------------------------------------------------------------- Rattle against the C++ engines
# A --rattle folder holds the output of rattle/replay/run.sh, two files for each workload. The flat file has
# a header line, one "pass N NAME: RESULT ..." line per run, its own min/median/max table and a line saying
# whether the runs' hashes agree. The latency file (LAT=1, each request timed alone) has a "=== pass N NAME"
# block per run: "LAT label count= mean= p50= p99= p99.9= max=" lines and one RESULT line.
# The engines a --rattle folder can hold, in the order they are shown: the variant key used in the files, then
# how each is named and drawn. Blue is rt in C++ and green is rt in Rattle, the lighter shade being 32-bit; a
# filled marker and a solid line are 16-bit (and classic), a hollow marker and a dotted line 32-bit.
def engine_style(label, colour, symbol, dash="solid", required=True):
    return dict(label=label, colour=colour, symbol=symbol, dash=dash, required=required)


RATTLE_ENGINES = {
    "cpp_rt16": engine_style("rt16", VARIANT_COLOUR["rt16blk"], "circle"),
    "cpp_rt32": engine_style("rt32", "#5aa9f0", "circle-open", "dot", required=False),
    "rattle": engine_style("Rattle rt16", "#0f8a6d", "diamond"),
    "rattle_rt32": engine_style("Rattle rt32", "#4cbf9c", "diamond-open", "dot", required=False),
    "cpp_classic": engine_style("classic", VARIANT_COLOUR["classicblk"], "square"),
}
RATTLE_BASELINE = "cpp_classic"
RATTLE_CPP_TWIN = {"rattle": "cpp_rt16", "rattle_rt32": "cpp_rt32"}  # Rattle engine -> the C++ engine of its width


def rattle_workload(name, stem, data, keys=None, required=None, optional=False):
    """One workload's two files (STEM.txt and STEM_lat.txt). data: what the file name of the data in their header
    line must match; keys: variant name in them -> engine of RATTLE_ENGINES; required: the engines they must hold;
    optional: the workload may be left out (both files or neither)."""
    keys = keys or {engine: engine for engine in RATTLE_ENGINES}
    required = required or tuple(engine for engine, style in RATTLE_ENGINES.items() if style["required"])
    return dict(name=name, flat_name=f"{stem}.txt", lat_name=f"{stem}_lat.txt", keys=keys, required=required,
                optional=optional, data=data)


# The third workload is the 500-book stream with every order size multiplied to be above 65,535 lots. rt16 there
# is a build that accepts such orders (cpp_rt16_wide in the files), and Rattle rt16 cannot take them.
RATTLE_BIG_KEYS = {"cpp_rt16_wide": "cpp_rt16", "cpp_rt32": "cpp_rt32", "rattle_rt32": "rattle_rt32",
                   "cpp_classic": "cpp_classic"}
RATTLE_WORKLOADS = (
    rattle_workload("real ES", "es", data=r"es_.+"),
    rattle_workload("500 books", "books500", data=r"books1"),
    rattle_workload("500 books, big sizes", "big500", data=r"books1big", keys=RATTLE_BIG_KEYS,
                    required=tuple(RATTLE_BIG_KEYS.values()), optional=True),
)
RATTLE_SIZE_FACTOR_PATTERN = re.compile(
    r"\b(?:size_factor=|size_mult=|size_scale=|sizes? (?:multiplied by|times) )(\d[\d,]*\d|\d)")
RATTLE_NARROW_LIMIT = "Rattle rt16 takes at most 4,095 lots"
RATTLE_SIZES = ("1", "2-3", "4-7", "8-15", "16-31", "32-63", "64+")  # orders swept by one match
RATTLE_LONG_SIZES = ("16-31", "32-63", "64+")
# A group with fewer samples than this has under 10 messages above its p99: its p99 is shown but carries no headline.
RATTLE_P99_SAMPLES = 1000
RATTLE_LEVEL_PERCENT = 2.0  # medians closer than this are "level", whatever the passes say
RATTLE_SHORT_SIZES = ("1", "2-3", "4-7")
RATTLE_CHART_WIDTH = 1000  # wider than the other highlights: two or three panels side by side
RATTLE_TYPES = ("add", "cancel", "amend")
RATTLE_STATS = ("mean", "p50", "p99", "p99.9")
RATTLE_LABELS = tuple(f"swept={size}" for size in RATTLE_SIZES) + tuple(f"type={kind}" for kind in RATTLE_TYPES)
RATTLE_HASHES_AGREE = "hashes: all variants agree"
RATTLE_LAT_HASHES_PATTERN = re.compile(r"^hashes: all variants and passes agree \(window_hash=(\w+)\)$", re.MULTILINE)
RATTLE_WHOLE_DAY = "00:00:00..24:00:00"
RATTLE_BUILD_PATTERN = re.compile(r"^building \S*replay_twin-\S+: (\S+)", re.MULTILINE)  # group: the C++ compiler
RATTLE_HEADER_PATTERN = re.compile(r"^core (\d+), (\d+) passes, data (\S+), window (\S+), blk (\d+)", re.MULTILINE)
RATTLE_RUN_PATTERN = re.compile(r"^pass (\d+) (\w+): RESULT (.*)$", re.MULTILINE)
RATTLE_TABLE_PATTERN = re.compile(r"^(\w+) +(\d+) +([\d.]+) +([\d.]+) +([\d.]+)", re.MULTILINE)
RATTLE_BLOCK_PATTERN = re.compile(r"^=== pass (\d+) (\w+)$")
RATTLE_LAT_PATTERN = re.compile(
    r"^LAT (.+?) +count=(\d+) mean=([\d.]+) p50=(\d+) p99=(\d+) p99\.9=(\d+) max=(\d+)$")
RATTLE_STAMP_PATTERN = re.compile(r"\blog \S*run-(\d{8}-\d{6})\.log")  # in the header: when the file was made
RATTLE_CLOCK_PATTERN = re.compile(r"^LAT empty_pair clock=(\S+)", re.MULTILINE)
RATTLE_EMPTY_PATTERN = re.compile(r"^LAT empty_pair .* mean=([\d.]+) min=")


def rattle_bad(path, reason):
    raise InputError(f"{path}: {reason}")


def read_rattle_text(path):
    """The file's text and its header line's facts."""
    if not os.path.isfile(path):
        rattle_bad(path, "no such file")
    with open(path, errors="replace") as handle:
        text = handle.read()
    header = RATTLE_HEADER_PATTERN.search(text)
    if not header:
        rattle_bad(path, "no 'core N, N passes, data ..., window ..., blk N' line")
    return text, header


def rattle_stamp(text):
    """When run.sh started the run that wrote this file, from its log's name, or None."""
    found = RATTLE_STAMP_PATTERN.search(text)
    return datetime.datetime.strptime(found.group(1), "%Y%m%d-%H%M%S") if found else None


def parse_rattle_result(path, where, result):
    """The fields of one RESULT line, which must be OK and carry both hashes."""
    fields = dict(re.findall(r"(\w+)=(\S+)", result))
    if " OK " not in result or not {"requests", "window_hash", "day_hash"} <= set(fields):
        rattle_bad(path, f"{where}: the RESULT line is not OK or lacks a field")
    return fields


def parse_rattle_file(path, workload):
    """One flat-out output, checked against itself: {"times": {variant: {pass: ns per message}}, header facts}."""
    text, header = read_rattle_text(path)
    if RATTLE_HASHES_AGREE not in text.splitlines():
        rattle_bad(path, f"no '{RATTLE_HASHES_AGREE}' line: the variants did not give the same results, or the run "
                         "did not finish")
    passes = int(header.group(2))
    if passes < REPLAY_MIN_PASSES:
        rattle_bad(path, f"has {passes} passes; at least {REPLAY_MIN_PASSES} are needed")
    times, hashes, requests = defaultdict(dict), set(), set()
    for run in RATTLE_RUN_PATTERN.finditer(text):
        pass_number, variant = int(run.group(1)), run.group(2)
        fields = parse_rattle_result(path, f"pass {pass_number} {variant}", run.group(3))
        if "ns_per_msg" not in fields:
            rattle_bad(path, f"pass {pass_number} {variant}: the RESULT line has no ns_per_msg")
        times[variant][pass_number] = to_float(fields["ns_per_msg"])
        hashes.add((fields["window_hash"], fields["day_hash"]))
        requests.add(fields["requests"])
    if len(hashes) != 1 or len(requests) != 1:
        rattle_bad(path, "the RESULT lines do not all have the same hashes and request count")
    table = {row.group(1): row.groups()[1:] for row in RATTLE_TABLE_PATTERN.finditer(text)}
    engines = rattle_engines_in(path, times, workload)
    for variant in [key for key in workload["keys"] if key in times]:
        if sorted(times[variant]) != list(range(1, passes + 1)):
            rattle_bad(path, f"{variant}: expected RESULT lines for passes 1 to {passes}")
    for variant, per_pass in times.items():
        values = list(per_pass.values())
        computed = (str(len(values)),) + tuple(f"{number:.2f}" for number in spread(values))
        if table.get(variant) != computed:
            rattle_bad(path, f"{variant}: the summary table says {table.get(variant)}, the RESULT lines give {computed}")
    day = re.search(r"(\d{4}-\d{2}-\d{2})$", header.group(3))
    build = RATTLE_BUILD_PATTERN.search(text)
    return dict(times=dict(times), data=header.group(3), stamp=rattle_stamp(text), engines=engines, core=header.group(1), passes=passes, window=header.group(4),
                block=int(header.group(5)), hashes=hashes.pop(), requests=int(requests.pop()),
                compiler=build.group(1) if build else None,
                day=datetime.date.fromisoformat(day.group(1)) if day else None)


def split_rattle_blocks(path, text):
    """{(pass, variant): that run's lines} from a latency file."""
    blocks, current = {}, None
    for line in text.splitlines():
        start = RATTLE_BLOCK_PATTERN.match(line)
        if start:
            key = (int(start.group(1)), start.group(2))
            if key in blocks:
                rattle_bad(path, f"two blocks for pass {key[0]} {key[1]}")
            current = blocks[key] = []
        elif current is not None:
            current.append(line)
    return blocks


def parse_rattle_block(path, where, lines):
    """({label: (count, {stat: ns})}, empty clock pair mean, RESULT fields) of one run's lines."""
    table, empty, result = {}, None, None
    for line in lines:
        clock = RATTLE_EMPTY_PATTERN.match(line)
        row = RATTLE_LAT_PATTERN.match(line)
        if clock:
            empty = float(clock.group(1))
        elif row:
            values = dict(zip(RATTLE_STATS, (float(text) for text in row.groups()[2:6])))
            table[row.group(1)] = (int(row.group(2)), values)
        elif line.startswith("LAT "):
            rattle_bad(path, f"{where}: cannot read the line '{line[:60]}'")
        elif line.startswith("RESULT "):
            result = parse_rattle_result(path, where, line)
    missing = [label for label in RATTLE_LABELS if label not in table]
    if missing or empty is None or result is None:
        lacks = missing[0] if missing else ("the empty_pair line" if empty is None else "a RESULT line")
        rattle_bad(path, f"{where}: lacks {lacks}")
    return table, empty, result


def parse_rattle_lat(path, workload):
    """One latency output: {"values": {(variant, label, stat): {pass: ns}}, "count": {label: n}, header facts}."""
    text, header = read_rattle_text(path)
    agreed = RATTLE_LAT_HASHES_PATTERN.search(text)
    if not agreed:
        rattle_bad(path, "no 'hashes: all variants and passes agree' line: the variants did not give the same "
                         "results, or the run did not finish")
    passes = int(header.group(2))
    blocks = split_rattle_blocks(path, text)
    found = {variant for _, variant in blocks}
    engines = rattle_engines_in(path, found, workload)
    keys = [key for key in workload["keys"] if key in found]
    wanted = {(number, key) for number in range(1, passes + 1) for key in keys}
    if passes < REPLAY_MIN_PASSES or not wanted <= set(blocks):
        rattle_bad(path, f"expected at least {REPLAY_MIN_PASSES} passes, each with blocks for {', '.join(keys)}")
    values, counts, empties, hashes, requests = defaultdict(dict), {}, defaultdict(list), set(), set()
    for pass_number, variant in sorted(wanted):
        where = f"pass {pass_number} {variant}"
        table, empty, result = parse_rattle_block(path, where, blocks[(pass_number, variant)])
        empties[variant].append(empty)
        hashes.add((result["window_hash"], result["day_hash"]))
        requests.add(result["requests"])
        for label in RATTLE_LABELS:
            count, stats = table[label]
            if counts.setdefault(label, count) != count:
                rattle_bad(path, f"{where}: {label} has {count} samples where another run has {counts[label]}")
            for stat, number in stats.items():
                values[(variant, label, stat)][pass_number] = number
    if len(hashes) != 1 or len(requests) != 1 or next(iter(hashes))[0] != agreed.group(1):
        rattle_bad(path, "the RESULT lines do not all have the same hashes and request count")
    return dict(values=dict(values), data=header.group(3), stamp=rattle_stamp(text), engines=engines, count=counts, passes=passes, core=header.group(1), window=header.group(4),
                hashes=hashes.pop(), requests=int(requests.pop()),
                empty={variant: statistics.median(numbers) for variant, numbers in empties.items()})


def rattle_engines_in(path, found, workload):
    """The engines one file holds, after checking it has the workload's required ones."""
    missing = [key for key, engine in workload["keys"].items() if engine in workload["required"] and key not in found]
    if missing:
        rattle_bad(path, f"has no runs of {', '.join(missing)}")
    present = {engine for key, engine in workload["keys"].items() if key in found}
    return tuple(engine for engine in RATTLE_ENGINES if engine in present)


def check_same_engines(engines_by_file):
    """The optional (32-bit) engines must be in all of the usual workloads' files or in none, and come as a pair."""
    optional = [variant for variant, style in RATTLE_ENGINES.items() if not style["required"]]
    seen = {variant for engines in engines_by_file.values() for variant in engines if variant in optional}
    for path, engines in engines_by_file.items():
        lacks = [variant for variant in optional if variant not in engines]
        if seen and lacks:
            rattle_bad(path, f"has no runs of {', '.join(lacks)}, though other runs have 32-bit engines: they must "
                             "be in all four files or in none")


def keyed_by_engine(facts, workload):
    """A parsed file with the variant names of the files replaced by the engines they stand for."""
    keys = workload["keys"]
    if "times" in facts:
        facts["times"] = {keys[key]: runs for key, runs in facts["times"].items() if key in keys}
    else:
        facts["values"] = {(keys[key], label, stat): runs
                           for (key, label, stat), runs in facts["values"].items() if key in keys}
        facts["empty"] = {keys[key]: number for key, number in facts["empty"].items() if key in keys}
    return facts


def size_factor_in(paths):
    """The size multiplier if the files state one, else None."""
    found = set()
    for path in paths:
        with open(path, errors="replace") as handle:
            found |= {int(match.replace(",", "")) for match in RATTLE_SIZE_FACTOR_PATTERN.findall(handle.read())}
    if len(found) > 1:
        rattle_bad(paths[0], f"the files state different size factors: {sorted(found)}")
    return found.pop() if found else None


def load_rattle_panel(rattle_dir, workload):
    """One workload's two files, checked against each other: {name, title, flat, lat, engines, ...}."""
    flat_path = os.path.join(rattle_dir, workload["flat_name"])
    lat_path = os.path.join(rattle_dir, workload["lat_name"])
    flat = keyed_by_engine(parse_rattle_file(flat_path, workload), workload)
    lat = keyed_by_engine(parse_rattle_lat(lat_path, workload), workload)
    for path, facts in ((flat_path, flat), (lat_path, lat)):
        if not re.fullmatch(workload["data"], os.path.basename(facts["data"])):
            rattle_bad(path, f"was run on {facts['data']}, which is not the {workload['name']} data")
    if (flat["hashes"], flat["requests"]) != (lat["hashes"], lat["requests"]):
        rattle_bad(lat_path, f"its hashes or request count differ from {workload['flat_name']}'s, so it is not the "
                             "same work")
    title = workload["name"]
    if title == "real ES":
        for path, facts in ((flat_path, flat), (lat_path, lat)):
            if facts["window"] != RATTLE_WHOLE_DAY:
                rattle_bad(path, f"window is {facts['window']}, not the whole day ({RATTLE_WHOLE_DAY})")
        title += ", whole day"
        if flat["day"]:
            title += f" ({flat['day'].day} {flat['day']:%b %Y})"
    return dict(name=workload["name"], title=title, flat=flat, lat=lat, engines=lat["engines"],
                files=(flat_path, lat_path), big=workload["optional"],
                size_factor=size_factor_in((flat_path, lat_path)) if workload["optional"] else None)


# A run.log in the folder has, for each file NAME.txt, a "before NAME DATE TIME KERNEL ... gov G no_turbo N
# throttle T ..." line, a "NAME exit STATUS" line and an "after NAME ..." line; T is the timing core's
# thermal-throttle count since boot. A line may also say mitigations=on or mitigations=off.
RATTLE_LOG_PATTERN = re.compile(
    r"^(before|after) (\S+) (\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}) (\S+) (.*)$", re.MULTILINE)
RATTLE_EXIT_PATTERN = re.compile(r"^(\S+) exit (\d+)$", re.MULTILINE)


def parse_run_log(path):
    """([{when: before|after, name, time, kernel, rest}], {name: exit status}, mitigations words or None)."""
    with open(path, errors="replace") as handle:
        text = handle.read()
    entries = [dict(when=when, name=name, time=datetime.datetime.fromisoformat(time), kernel=kernel, rest=rest)
               for when, name, time, kernel, rest in RATTLE_LOG_PATTERN.findall(text)]
    if not entries:
        rattle_bad(path, "no 'before NAME DATE TIME KERNEL ...' line")
    exits = {name: int(status) for name, status in RATTLE_EXIT_PATTERN.findall(text)}
    mitigations = sorted(set(re.findall(r"\bmitigations=(off|on)\b", text)))
    return entries, exits, " and ".join(mitigations) or None


def check_log_covers(path, entries, panels):
    """Each file must have its before and after lines, and have been written between them."""
    for panel in panels:
        for file_path, facts in zip(panel["files"], (panel["flat"], panel["lat"])):
            name = os.path.splitext(os.path.basename(file_path))[0]
            times = {entry["when"]: entry["time"] for entry in entries if entry["name"] == name}
            if set(times) != {"before", "after"}:
                rattle_bad(path, f"has no 'before {name}' and 'after {name}' lines, so it is not this run's log")
            if facts["stamp"] and not times["before"] <= facts["stamp"] <= times["after"]:
                rattle_bad(path, f"{name}.txt was made at {facts['stamp']}, outside the log's times for it, so it is "
                                 "not this run's log")


def log_field(entries, name):
    """The distinct values of 'name VALUE' over the log's lines."""
    found = [re.search(rf"\b{name} (\S+)", entry["rest"]) for entry in entries]
    return list(dict.fromkeys(match.group(1) for match in found if match))


def rattle_run_note(rattle_dir, panels):
    """(date, kernel, throttling and anything amiss as words; the CPU mitigations state) from the folder's run.log,
    each None where it does not say."""
    path = os.path.join(rattle_dir, "run.log")
    if not os.path.isfile(path):
        return None, None
    entries, exits, mitigations = parse_run_log(path)
    check_log_covers(path, entries, panels)
    days = sorted({entry["time"].date() for entry in entries})
    dates = " and ".join(f"{day.day} {day:%b %Y}" for day in days)
    kernels = " and ".join(dict.fromkeys(entry["kernel"] for entry in entries))
    counts = [int(count) for count in log_field(entries, "throttle")]
    grown = max(counts) - counts[0] if counts else None
    if grown is None:
        throttle = "it does not give the thermal-throttle count"
    elif grown:
        throttle = (f"the CPU's thermal-throttle count grew by {grown} (it slowed itself to stay cool, so some runs may "
                    "read high)")
    else:
        throttle = "the CPU's thermal-throttle count did not grow"
    note = f"Run log: {dates}, kernel {kernels}; {throttle}"
    if mitigations:
        note += f"; CPU mitigations {mitigations}"
    failed = [f"{name} exit {status}" for name, status in exits.items() if status]
    if failed:
        note += f". WARNING: a run did not end cleanly ({', '.join(failed)})"
    governors = [value for value in log_field(entries, "gov") if value != "performance"]
    turbo = [value for value in log_field(entries, "no_turbo") if value != "0"]
    if governors:
        note += f". WARNING: governor {' and '.join(governors)}, not performance"
    if turbo:
        note += f". WARNING: no_turbo {' and '.join(turbo)}, not 0"
    return note + ".", mitigations


def load_rattle(rattle_dir):
    """A panel for each workload of a --rattle folder."""
    if not os.path.isdir(rattle_dir):
        raise InputError(f"--rattle {rattle_dir}: no such folder")
    panels = []
    for workload in RATTLE_WORKLOADS:
        names = (workload["flat_name"], workload["lat_name"])
        if not workload["optional"] or any(os.path.exists(os.path.join(rattle_dir, name)) for name in names):
            panels.append(load_rattle_panel(rattle_dir, workload))
    check_same_engines({path: facts["engines"] for panel in panels if not panel["big"]
                        for path, facts in zip(panel["files"], (panel["flat"], panel["lat"]))})
    note, mitigations = rattle_run_note(rattle_dir, panels)
    for panel in panels:
        panel["run_note"], panel["mitigations"] = note, mitigations
    return panels


# -- which engines, and the comparisons made between them
def engines_of(panels):
    """Every engine any workload holds, in display order."""
    return tuple(engine for engine in RATTLE_ENGINES if any(engine in panel["engines"] for panel in panels))


def engine_label(variant):
    return RATTLE_ENGINES[variant]["label"]


def panel_pairs(panel):
    """The comparisons made on one workload: each rt engine against classic, each Rattle engine against the C++
    engine of its width, and any the workload adds."""
    engines = panel["engines"]
    pairs = [(variant, RATTLE_BASELINE) for variant in engines if variant != RATTLE_BASELINE]
    pairs += [(variant, RATTLE_CPP_TWIN[variant]) for variant in engines if variant in RATTLE_CPP_TWIN]
    pairs.append(("cpp_rt32", "cpp_rt16"))
    return [(first, second) for first, second in pairs if first in engines and second in engines]


def all_pairs(panels):
    """The comparisons of every workload, each once: against classic first, then the rest."""
    pairs = dict.fromkeys(pair for panel in panels for pair in panel_pairs(panel))
    return sorted(pairs, key=lambda pair: pair[1] != RATTLE_BASELINE)


def listed(words):
    """['a', 'b', 'c'] -> 'a, b and c'."""
    return words[0] if len(words) == 1 else f"{', '.join(words[:-1])} and {words[-1]}"


def engines_not_run(panels):
    return [engine_label(variant) for variant in RATTLE_ENGINES if variant not in engines_of(panels)]


def not_run_sentence(panels):
    """Engines that are absent altogether or from one of the workloads, so that no gap goes unexplained."""
    sentences = []
    missing = engines_not_run(panels)
    if missing:
        sentences.append(f"{listed(missing)} were not run, so they are not here.")
    for panel in panels:
        gaps = [variant for variant in engines_of(panels) if variant not in panel["engines"]]
        if panel["big"] and "rattle" in gaps:
            gaps.remove("rattle")  # big_sizes_sentence says why
        if gaps:
            names = listed([engine_label(variant) for variant in gaps])
            sentences.append(f"{names} {'were' if len(gaps) > 1 else 'was'} not run on {panel['name']}.")
    return "".join(" " + sentence for sentence in sentences)


def big_sizes_sentence(panels):
    """What the big-size workload is, or nothing without it."""
    sentences = []
    for panel in panels:
        if panel["big"]:
            factor = panel["size_factor"]
            sizes = (f"every order size multiplied by {factor:,}, so all are above 65,535 lots" if factor
                     else "every order above 65,535 lots")
            sentences.append(f" \"{panel['name']}\" is the 500-book stream with {sizes}; it shows what rt32 is for. "
                             "rt16 there is rt16 built to accept orders above 65,535 lots, each in a node of its own. "
                             f"{RATTLE_NARROW_LIMIT}, so it was not run there.")
    return "".join(sentences)


def side_by_side_title(panels):
    if not engines_not_run(panels):
        return "rt16 and rt32, in C++ and Rattle, against classic"
    order = sorted(engines_of(panels), key=lambda variant: variant in RATTLE_CPP_TWIN)  # C++ engines first
    return f"{listed([engine_label(variant) for variant in order])} side by side"


def front_page_title(panels):
    if not engines_not_run(panels):
        return f"Latency run set: {side_by_side_title(panels)}"
    return "Latency run set: rt16 vs classic vs Rattle"


def engines_sentence(panels):
    """What each engine shown is, in plain words."""
    text = "classic is the usual linked-list order book, the one to beat. "
    if "cpp_rt32" in engines_of(panels):
        text += ("rt16 and rt32 are the new design with 16-bit and 32-bit size totals. rt16, rt32 and classic are "
                 "written in C++; Rattle rt16 and Rattle rt32 are the same two designs written in Rattle, another "
                 "programming language.")
    else:
        text += ("rt16 is the new design. rt16 and classic are written in C++; Rattle rt16 is rt16 written in "
                 "Rattle, another programming language.")
    return text + " \"500 books\" is a generated workload of 500 instruments. Lower is better." + big_sizes_sentence(panels) + not_run_sentence(panels)


def side_by_side_intro(panels):
    """The lines above the three cards: what the engines are, what is missing and why, and the run log."""
    widths = "rt16/rt32: the new design with 16/32-bit size totals" if "cpp_rt32" in engines_of(panels) else \
        "rt16: the new design"
    lines = [f"classic: the usual linked-list order book. {widths}, in C++. Rattle: the same designs written in Rattle, "
             "another programming language. Per size and per message verdicts are on the detail page."]
    gaps = (big_sizes_sentence(panels) + not_run_sentence(panels)).strip()
    if gaps:
        lines.append(gaps)
    if panels[0]["run_note"]:
        lines.append(panels[0]["run_note"])
    return lines


def two_engine_note(panels):
    others = [name for name, variant in (("rt32", "cpp_rt32"), ("Rattle", "rattle")) if variant in engines_of(panels)]
    verb = "have" if len(others) > 1 else "has"
    return (f"{listed(others)} {verb} no paced replay, Aeron or load test runs yet, so what follows compares rt16 and "
            "classic (both C++) only.")


def legend_swatches(panels, skip=()):
    return "".join(f"<span><span class='swatch' style='background:{RATTLE_ENGINES[variant]['colour']}'></span>"
                   f"{engine_label(variant)}</span> &nbsp; " for variant in engines_of(panels) if variant not in skip)


# -- comparisons. Everything below reads the parsed values through these.
def rattle_outcome(first, second, count):
    """'lower' or 'higher' (every pass agrees), 'level' (medians within RATTLE_LEVEL_PERCENT), 'overlap' or
    'small sample': first against second, {pass: number} each, paired by pass."""
    if count is not None and count < SMALL_SAMPLE:
        return "small sample"
    if abs(percent_against(statistics.median(first.values()), statistics.median(second.values()))) < RATTLE_LEVEL_PERCENT:
        return "level"
    passes = sorted(set(first) & set(second))
    if all(first[number] < second[number] for number in passes):
        return "lower"
    if all(first[number] > second[number] for number in passes):
        return "higher"
    return "overlap"


def lat_values(panel, variant, label, stat):
    return panel["lat"]["values"][(variant, label, stat)]


def lat_median(panel, variant, label, stat):
    return statistics.median(lat_values(panel, variant, label, stat).values())


def lat_outcome(panel, variant, other, label, stat):
    return rattle_outcome(lat_values(panel, variant, label, stat), lat_values(panel, other, label, stat),
                          panel["lat"]["count"][label])


def flat_outcome(panel, variant, other):
    times = panel["flat"]["times"]
    return rattle_outcome(times[variant], times[other], None)


def percent_against(value, other):
    return (value / other - 1.0) * 100.0


RATTLE_OUTCOME_WORDS = (("lower", "lower in every pass"), ("higher", "higher in every pass"),
                        ("level", "level (within 2%)"), ("overlap", "passes overlap"),
                        ("small sample", "too few samples"))


def thin_p99(panel, label, stat):
    return stat == "p99" and panel["lat"]["count"][label] < RATTLE_P99_SAMPLES


def clear_cases(panels, variant, other, labels, stat):
    """(cases, {"lower": [percent], "higher": [percent]}) over the workloads that have both engines; only cases
    clear in every pass give a percentage, and a p99 on too few samples is not a case."""
    cells = [(panel, label) for panel in panels if {variant, other} <= set(panel["engines"]) for label in labels
             if not thin_p99(panel, label, stat)]
    clear = {"lower": [], "higher": []}
    for panel, label in cells:
        outcome = lat_outcome(panel, variant, other, label, stat)
        if outcome in clear:
            clear[outcome].append(abs(percent_against(lat_median(panel, variant, label, stat),
                                                      lat_median(panel, other, label, stat))))
    return len(cells), clear


def span(percents):
    low, high = round(min(percents)), round(max(percents))
    return f"{low}%" if low == high else f"{low}-{high}%"


def clear_words(panels, variant, other, labels, stat):
    """'8-41% lower (6 of 6 clear)', from the cases that are clear in every pass."""
    cases, clear = clear_cases(panels, variant, other, labels, stat)
    parts = [f"{span(percents)} {side} ({len(percents)} of {cases} clear)" for side, percents in clear.items() if percents]
    return ", ".join(parts) if parts else f"no clear difference (0 of {cases} clear)"


def long_labels():
    return [f"swept={size}" for size in RATTLE_LONG_SIZES]


def type_labels():
    return [f"type={kind}" for kind in RATTLE_TYPES]


def usual_panels(panels):
    return [panel for panel in panels if not panel["big"]]


def long_match_share(panel):
    """The percentage of matches that swept 16 orders or more."""
    counts = panel["lat"]["count"]
    matches = sum(counts[f"swept={size}"] for size in RATTLE_SIZES)
    return 100.0 * sum(counts[label] for label in long_labels()) / matches


def sizes_words(sizes):
    """'1-7' for a run of sweep sizes from 1 ('1', '2-3', '4-7'), else the sizes listed."""
    if len(sizes) > 1 and tuple(sizes) == RATTLE_SHORT_SIZES[:len(sizes)]:
        return f"1-{sizes[-1].split('-')[-1]}"
    return ", ".join(sizes)


def short_sweeps(panels, side):
    """'1-7 orders on real ES, 1-3 on 500 books': where rt16's mean is on this side of classic's in every pass."""
    parts = []
    for panel in panels:
        sizes = [size for size in RATTLE_SHORT_SIZES
                 if lat_outcome(panel, "cpp_rt16", RATTLE_BASELINE, f"swept={size}", "mean") == side]
        if sizes:
            parts.append(f"{sizes_words(sizes)}{'' if parts else ' orders'} on {panel['name']}")
    return ", ".join(parts)


def split_note(panels, labels):
    """Says where rt16's mean and p99 name different winners against classic, or nothing."""
    found = [f"{panel['name']} {label.split('=')[1]}" for panel in panels for label in labels
             if not thin_p99(panel, label, "p99")
             and {lat_outcome(panel, "cpp_rt16", RATTLE_BASELINE, label, stat) for stat in ("mean", "p99")}
             == {"lower", "higher"}]
    return f" Mean and p99 disagree at {listed(found)}." if found else ""


# The bottom line's table: (heading, latency label and statistic; None for flat out).
RATTLE_MEASURES = (("cancel p99", "type=cancel", "p99"), ("add p99", "type=add", "p99"),
                   ("16-31 mean", "swept=16-31", "mean"), ("16-31 p99", "swept=16-31", "p99"),
                   ("32-63 mean", "swept=32-63", "mean"), ("32-63 p99", "swept=32-63", "p99"),
                   ("flat ns/msg", None, None))


def measure_value(panel, variant, label, stat):
    if label is None:
        return statistics.median(panel["flat"]["times"][variant].values())
    return lat_median(panel, variant, label, stat)


def measure_outcome(panel, variant, other, label, stat):
    return flat_outcome(panel, variant, other) if label is None else lat_outcome(panel, variant, other, label, stat)


def measure_cells(panel, label, stat):
    """{engine: (text, best)} for one column of one workload; best marks the lowest and any within 2% of it."""
    values = {variant: measure_value(panel, variant, label, stat) for variant in panel["engines"]}
    thin = label is not None and thin_p99(panel, label, stat)
    lowest = min(values.values())
    decimals = 2 if label is None else (1 if stat == "mean" else 0)
    return {variant: (f"{value:,.{decimals}f}{'*' if thin else ''}",
                      not thin and percent_against(value, lowest) < RATTLE_LEVEL_PERCENT)
            for variant, value in values.items()}


def bottom_table(panels):
    """{head, blocks: [(workload, rows: [(engine label, [(text, best)])])]}: the numbers side by side."""
    blocks = []
    for panel in panels:
        columns = [measure_cells(panel, label, stat) for _, label, stat in RATTLE_MEASURES]
        rows = [(engine_label(variant), [column.get(variant, ("-", False)) for column in columns])
                for variant in engines_of(panels)]
        blocks.append((capitalised(panel["name"]), rows))
    mitigations = panels[0]["mitigations"]
    note = BOTTOM_TABLE_NOTE + (f" CPU mitigations {mitigations} for these runs." if mitigations else "")
    return dict(head=["ns", *(heading for heading, _, _ in RATTLE_MEASURES)], blocks=blocks, note=note)


BOTTOM_TABLE_NOTE = ("Bold: fastest in its column, with any within 2%. * p99 of under 1,000 samples, so not marked. "
                     "- not run. These come from a different harness (test program): do not compare them with the other "
                     "charts. Sweep and message times are one request timed alone; flat out is total time over messages.")


def bottom_table_html(table):
    head = "".join(f"<th>{html.escape(name)}</th>" for name in table["head"])
    body = ""
    for workload, rows in table["blocks"]:
        body += f"<tr><th class='left' colspan='{len(table['head'])}'>{html.escape(workload)}</th></tr>"
        for engine, cells in rows:
            body += f"<tr><td class='left'>{html.escape(engine)}</td>" + "".join(
                f"<td><b>{html.escape(text)}</b></td>" if best else f"<td>{html.escape(text)}</td>"
                for text, best in cells) + "</tr>"
    return (f"<div class='scroll'><table><thead><tr>{head}</tr></thead><tbody>{body}</tbody></table></div>"
            f"<div class='caption'>{html.escape(table['note'])}</div>")


def bottom_table_markdown(table):
    lines = ["| " + " | ".join(table["head"]) + " |", "|" + "---|" * len(table["head"])]
    for workload, rows in table["blocks"]:
        lines.append(f"| **{workload}** |" + " |" * (len(table["head"]) - 1))
        lines += ["| " + " | ".join([engine] + [f"**{text}**" if best else text for text, best in cells]) + " |"
                  for engine, cells in rows]
    return "\n".join(lines + ["", table["note"]])


def clear_sides(panels, labels, stats):
    """Which of 'lower' and 'higher' any clear case of rt16 against classic shows."""
    return {side for stat in stats
            for side, percents in clear_cases(panels, "cpp_rt16", RATTLE_BASELINE, labels, stat)[1].items() if percents}


def rt_wins_sentence(panels):
    usual = usual_panels(panels)
    mean, p99 = (clear_words(usual, "cpp_rt16", RATTLE_BASELINE, long_labels(), stat) for stat in ("mean", "p99"))
    sides = clear_sides(usual, long_labels(), ("mean", "p99"))
    if sides == {"lower"}:
        start = f"rt16 wins 16+ order sweeps: mean {mean}, p99 {p99}."
    elif sides == {"higher"}:
        start = f"Classic wins 16+ order sweeps: rt16 mean {mean}, p99 {p99}."
    else:
        start = f"16+ order sweeps, rt16 against classic: mean {mean}, p99 {p99}."
    shares = ", ".join(f"{long_match_share(panel):.1f}% on {panel['name']}" for panel in usual)
    return f"{start} Matches that long: {shares}."


def classic_wins_sentence(panels):
    """Adds, cancels, amends and the short sweeps."""
    usual = usual_panels(panels)
    words = clear_words(usual, "cpp_rt16", RATTLE_BASELINE, type_labels(), "p99")
    sides = clear_sides(usual, type_labels(), ("p99",))
    slower, faster = short_sweeps(usual, "higher"), short_sweeps(usual, "lower")
    split = split_note(usual, [f"swept={size}" for size in RATTLE_SHORT_SIZES])
    if sides == {"higher"} and not faster:
        also = f"; also sweeps of {slower}" if slower else ""
        return f"Classic wins add, cancel and amend p99: rt16 {words}{also}.{split}"
    if sides == {"lower"} and not slower:
        also = f"; also sweeps of {faster}" if faster else ""
        return f"rt16 wins add, cancel and amend p99: {words}{also}.{split}"
    text = f"Add, cancel and amend p99, rt16 against classic: {words}."
    if slower:
        text += f" rt16 is slower sweeping {slower}."
    if faster:
        text += f" rt16 is faster sweeping {faster}."
    return text + split


def rt32_against_rt16_words(panels):
    """'slower on 12 of 13 measures (8-33% more time)', from the table's measures on these workloads."""
    percents, total = {"lower": [], "higher": []}, 0
    for panel in panels:
        for _, label, stat in RATTLE_MEASURES:
            if label is not None and thin_p99(panel, label, stat):
                continue
            total += 1
            outcome = measure_outcome(panel, "cpp_rt32", "cpp_rt16", label, stat)
            if outcome in percents:
                percents[outcome].append(abs(percent_against(measure_value(panel, "cpp_rt32", label, stat),
                                                             measure_value(panel, "cpp_rt16", label, stat))))
    parts = [f"{speed} on {len(percents[side])} of {total} measures ({span(percents[side])} {amount} time)"
             for side, speed, amount in (("higher", "slower", "more"), ("lower", "faster", "less")) if percents[side]]
    return " and ".join(parts) if parts else f"not clearly different on any of {total} measures"


def rt32_sentence(panels):
    """What rt32 costs or saves against rt16, at normal sizes and above 65,535 lots."""
    with_rt32 = [panel for panel in panels if {"cpp_rt32", "cpp_rt16"} <= set(panel["engines"])]
    if not with_rt32:
        return "rt32 was not run."
    parts = []
    usual, big = usual_panels(with_rt32), [panel for panel in with_rt32 if panel["big"]]
    if usual:
        parts.append(f"at normal sizes it is {rt32_against_rt16_words(usual)}")
    parts.append(f"above 65,535 lots it is {rt32_against_rt16_words(big)}" if big else "big sizes were not run")
    return f"rt32 against rt16: {'; '.join(parts)}."


def bottom_sentences(panels):
    return [rt_wins_sentence(panels), classic_wins_sentence(panels), rt32_sentence(panels)]


def fastest_flat(panel):
    """'real ES Rattle rt16 and classic': the fastest engine flat out, with any not clearly slower."""
    medians = {variant: statistics.median(panel["flat"]["times"][variant].values()) for variant in panel["engines"]}
    best = min(medians, key=medians.get)
    close = [variant for variant in panel["engines"]
             if variant == best or flat_outcome(panel, variant, best) in ("level", "overlap")]
    return f"{panel['name']} {listed([engine_label(variant) for variant in sorted(close, key=medians.get)])}"


# -- charts
def rattle_trace(figure, row, col, variant, xs, per_point, show_legend, lines=True, size=9):
    """One engine on one panel: median markers with a lowest-to-highest-pass whisker."""
    middles = [statistics.median(values.values()) for values in per_point]
    style = RATTLE_ENGINES[variant]
    label, colour = style["label"], style["colour"]
    figure.add_trace(go.Scatter(
        x=xs, y=middles, mode="lines+markers" if lines else "markers", name=label, legendgroup=variant,
        showlegend=show_legend, line=dict(color=colour, width=1.5, dash=style["dash"]),
        marker=dict(size=size, color=colour, symbol=style["symbol"], line=dict(width=1.6, color=colour)),
        error_y=dict(type="data", symmetric=False, color=colour, thickness=1.2, width=4,
                     array=[max(values.values()) - middle for values, middle in zip(per_point, middles)],
                     arrayminus=[middle - min(values.values()) for values, middle in zip(per_point, middles)]),
        hovertemplate=label + " %{y:,.1f} ns<extra></extra>"), row=row, col=col)


def class_offsets(engines, width):
    """{engine: how far its marker sits from the middle of its class}, so that the engines do not hide each other."""
    step = width / max(1, len(engines) - 1)
    return {variant: -width / 2 + index * step for index, variant in enumerate(engines)}


def panel_heading(panel, engines, stat=None, narrow=False):
    """A subplot title; on a big-size panel it says which rt16 that is and why Rattle rt16 is missing."""
    heading = f"{panel['name']}: {stat}" if stat else panel["title"]
    if panel["big"]:
        missing = "; no Rattle rt16 (4,095 lots at most)" if "rattle" in engines else ""
        if narrow and missing:
            missing = "<br>no Rattle rt16 (4,095 lots at most)"
        heading += f"<br>rt16 = wide-order build{missing}"
    return heading


def first_showing(panels, index, variant):
    """Whether this cell (panels: the workload of each cell) is the first to draw the engine, so that the legend names it once."""
    return not any(variant in panel["engines"] for panel in panels[:index])


def sweep_tick(panel, size, stat):
    count = panel["lat"]["count"][f"swept={size}"]
    star = "*" if stat == "p99" and count < RATTLE_P99_SAMPLES else ""
    return f"{size}<br>n={compact_count(count)}{star}"


def rattle_sweep_figure(panels):
    """Time of a match by how many orders it swept: a row per workload, mean and p99 side by side."""
    stats, engines = ("mean", "p99"), engines_of(panels)
    cells = [(panel, stat) for panel in panels for stat in stats]
    rows, columns, crowded = len(panels), len(stats), len(engines) > 3
    figure = make_subplots(rows=rows, cols=columns, vertical_spacing=0.3 / rows, horizontal_spacing=0.07,
                           subplot_titles=[panel_heading(panel, engines, stat) for panel, stat in cells])
    offsets = class_offsets(engines, 0.66 if crowded else 0.4)
    drawn = []
    for index, (panel, stat) in enumerate(cells):
        row, col = index // columns + 1, index % columns + 1
        for variant in panel["engines"]:
            per_point = [lat_values(panel, variant, f"swept={size}", stat) for size in RATTLE_SIZES]
            xs = [position + offsets[variant] for position in range(len(RATTLE_SIZES))]
            rattle_trace(figure, row, col, variant, xs, per_point,
                         first_showing([cell[0] for cell in cells], index, variant), lines=False,
                         size=6 if crowded else 8)
            drawn += [number for values in per_point for number in values.values()]
        figure.update_xaxes(row=row, col=col, tickmode="array", tickvals=list(range(len(RATTLE_SIZES))),
                            ticktext=[sweep_tick(panel, size, stat) for size in RATTLE_SIZES],
                            range=[-0.5, len(RATTLE_SIZES) - 0.5], tickfont=dict(size=9), tickangle=0, showgrid=False,
                            zeroline=False, title_text="orders swept by one match" if row == rows else None)
    low, high = min(drawn) / 1.15, max(drawn) * 1.15
    figure.update_yaxes(type="log", range=[math.log10(low), math.log10(high)], tickmode="array",
                        tickvals=log_ticks(low, high), ticktext=[f"{tick:,}" for tick in log_ticks(low, high)],
                        gridcolor="#e6e9ee", tickfont=dict(size=10))
    for row in range(1, rows + 1):
        figure.update_yaxes(title_text="ns", row=row, col=1)
    height = 160 + 300 * rows
    small_layout(figure, "Match time by sweep size in ns: mean and p99", height)
    figure.update_layout(width=RATTLE_CHART_WIDTH, legend=dict(y=-95.0 / (height - 170)))
    figure.update_annotations(font=dict(size=12))
    return figure


RATIO_TICKS = (0.25, 0.33, 0.5, 0.67, 0.8, 1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 8.0)


def ratio_trace(figure, row, col, panel, variant, stat, show_legend, offset):
    """One engine's time over classic's, pass by pass, at each sweep size. The lines run through the same x for every
    engine; only the markers are moved aside by offset, so that equal ratios do not hide each other."""
    style = RATTLE_ENGINES[variant]
    label, colour = style["label"], style["colour"]
    middles, above, below, times = [], [], [], []
    for size in RATTLE_SIZES:
        own = lat_values(panel, variant, f"swept={size}", stat)
        base = lat_values(panel, RATTLE_BASELINE, f"swept={size}", stat)
        ratios = [own[number] / base[number] for number in own]
        middle = statistics.median(ratios)
        middles.append(middle)
        above.append(max(ratios) - middle)
        below.append(middle - min(ratios))
        times.append(statistics.median(own.values()))
    line = dict(color=colour, width=1.8, dash=style["dash"])
    marker = dict(size=8, color=colour, symbol=style["symbol"], line=dict(width=1.6, color=colour))
    positions = list(range(len(RATTLE_SIZES)))
    figure.add_trace(go.Scatter(x=positions, y=middles, mode="lines", line=line, legendgroup=variant,
                                showlegend=False, hoverinfo="skip"), row=row, col=col)
    if show_legend:  # a key showing both the line and the marker
        figure.add_trace(go.Scatter(x=[None], y=[None], mode="lines+markers", name=label, legendgroup=variant,
                                    line=line, marker=marker), row=row, col=col)
    figure.add_trace(go.Scatter(
        x=[position + offset for position in positions], y=middles, customdata=times, mode="markers", name=label,
        legendgroup=variant, showlegend=False, marker=marker,
        error_y=dict(type="data", symmetric=False, color=colour, thickness=1.2, width=4, array=above, arrayminus=below),
        hovertemplate=label + " %{y:.2f} x classic (%{customdata:,.1f} ns)<extra></extra>"), row=row, col=col)
    return [middle + up for middle, up in zip(middles, above)] + [middle - down for middle, down in zip(middles, below)]


def rattle_ratio_figure(panels):
    """Match time over classic's by orders swept: a row per workload (its own y range), mean and p99 side by side."""
    stats, engines = ("mean", "p99"), engines_of(panels)
    cells = [(panel, stat) for panel in panels for stat in stats]
    rows, columns = len(panels), len(stats)
    figure = make_subplots(rows=rows, cols=columns, vertical_spacing=0.3 / rows, horizontal_spacing=0.07,
                           subplot_titles=[panel_heading(panel, engines, stat) for panel, stat in cells])
    drawn = defaultdict(list)
    offsets = class_offsets([variant for variant in engines if variant != RATTLE_BASELINE], 0.3)
    offsets[RATTLE_BASELINE] = 0.0
    for index, (panel, stat) in enumerate(cells):
        row, col = index // columns + 1, index % columns + 1
        for variant in panel["engines"]:
            drawn[row] += ratio_trace(figure, row, col, panel, variant, stat,
                                      first_showing([cell[0] for cell in cells], index, variant), offsets[variant])
        figure.update_xaxes(row=row, col=col, tickmode="array", tickvals=list(range(len(RATTLE_SIZES))),
                            ticktext=[sweep_tick(panel, size, stat) for size in RATTLE_SIZES],
                            range=[-0.45, len(RATTLE_SIZES) - 0.55], tickfont=dict(size=9), tickangle=0, showgrid=False,
                            zeroline=False, title_text="orders swept by one match" if row == rows else None)
    for row, ratios in drawn.items():
        low, high = min(ratios) / 1.08, max(ratios) * 1.08
        ticks = [tick for tick in RATIO_TICKS if low <= tick <= high]
        figure.update_yaxes(row=row, type="log", range=[math.log10(low), math.log10(high)], tickmode="array",
                            tickvals=ticks, ticktext=[f"{tick:g}x" for tick in ticks], gridcolor="#e6e9ee",
                            tickfont=dict(size=10))
        figure.update_yaxes(row=row, col=1, title_text="time over classic's")
    height = 160 + 300 * rows
    small_layout(figure, "Match time against classic (below the classic line = faster)", height)
    figure.update_layout(width=RATTLE_CHART_WIDTH, legend=dict(y=-95.0 / (height - 170)))
    figure.update_annotations(font=dict(size=12))
    return figure


def rattle_types_figure(panels):
    """Time of adds, cancels and amends, axis from zero: a row per workload, p99 first, then p50 and p99.9."""
    stats, engines = ("p99", "p50", "p99.9"), engines_of(panels)
    cells = [(panel, stat) for panel in panels for stat in stats]
    rows, columns, crowded = len(panels), len(stats), len(engines) > 3
    figure = make_subplots(rows=rows, cols=columns, vertical_spacing=0.3 / rows, horizontal_spacing=0.06,
                           subplot_titles=[panel_heading(panel, engines, stat, narrow=True) for panel, stat in cells])
    offsets = class_offsets(engines, 0.66 if crowded else 0.44)
    for index, (panel, stat) in enumerate(cells):
        row, col = index // columns + 1, index % columns + 1
        for variant in panel["engines"]:
            per_point = [lat_values(panel, variant, f"type={kind}", stat) for kind in RATTLE_TYPES]
            xs = [position + offsets[variant] for position in range(len(RATTLE_TYPES))]
            rattle_trace(figure, row, col, variant, xs, per_point,
                         first_showing([cell[0] for cell in cells], index, variant), lines=False,
                         size=7 if crowded else 9)
        figure.update_xaxes(row=row, col=col, tickmode="array", tickvals=list(range(len(RATTLE_TYPES))),
                            ticktext=list(RATTLE_TYPES), range=[-0.5, len(RATTLE_TYPES) - 0.5],
                            tickfont=dict(size=10), showgrid=False, zeroline=False)
    for row in range(1, rows + 1):
        figure.update_yaxes(title_text="ns", row=row, col=1)
    figure.update_yaxes(rangemode="tozero", gridcolor="#e6e9ee", tickfont=dict(size=10))
    height = 140 + 280 * rows
    small_layout(figure, "Time by message type: p99, p50, p99.9", height)
    figure.update_layout(width=RATTLE_CHART_WIDTH, legend=dict(y=-45.0 / (height - 140)), margin=dict(b=80))
    figure.update_annotations(font=dict(size=12))
    return figure


def rattle_figure(panels):
    """ns per message flat out, one panel per workload: bar = median, a short line = each pass, axis from zero."""
    engines = engines_of(panels)
    figure = make_subplots(rows=1, cols=len(panels), shared_yaxes=True, horizontal_spacing=0.03,
                           subplot_titles=[panel_heading(panel, engines) for panel in panels])
    few = len(engines) <= 3
    for column, panel in enumerate(panels, start=1):
        for variant in panel["engines"]:
            values = list(panel["flat"]["times"][variant].values())
            style = RATTLE_ENGINES[variant]
            label, colour = style["label"], style["colour"]
            place = label.replace(" ", "<br>")
            middle = statistics.median(values)
            figure.add_trace(go.Bar(
                x=[place], y=[middle], marker=dict(
                    color=colour + "99", line=dict(color=colour, width=1.5),
                    pattern=dict(shape="/", fgcolor=colour, bgcolor="white") if style["dash"] != "solid" else None),
                text=[f"{middle:.2f}" if few else f"{middle:.1f}"], textposition="inside", insidetextanchor="middle",
                textangle=0, textfont=dict(color="#111111", size=13 if few else 11), showlegend=False,
                hovertemplate=label + " median %{y:.2f} ns per message<extra></extra>"), row=1, col=column)
            figure.add_trace(go.Scatter(
                x=[place] * len(values), y=values, mode="markers", showlegend=False,
                marker=dict(symbol="line-ew-open", size=26 if few else 18, color="#1f2933", line=dict(width=1)),
                hovertemplate=label + " one pass: %{y:.2f} ns<extra></extra>"), row=1, col=column)
    figure.update_xaxes(tickfont=dict(size=12 if few else 10), tickangle=0)
    figure.update_yaxes(rangemode="tozero", gridcolor="#e6e9ee")
    figure.update_yaxes(title_text="ns per message", row=1, col=1)
    if len(panels) > 2:
        figure.update_annotations(font=dict(size=11))
    small_layout(figure, "Flat out", 420)
    figure.update_layout(margin=dict(b=60), bargap=0.25)
    return figure


# -- cards
def rattle_compiler_sentence(panels):
    """Who compiled what, taking the C++ compiler from the files' "building" lines where they have one."""
    compilers = sorted({os.path.basename(panel["flat"]["compiler"]) for panel in panels if panel["flat"]["compiler"]})
    if compilers and all("clang" in compiler for compiler in compilers):
        return f"Rattle and the C++ ({', '.join(compilers)}) are both compiled through LLVM."
    source_words = ", ".join(compilers) if compilers else "run.sh's default; the files do not record it"
    return f"Rattle is compiled by LLVM and the C++ by GCC ({source_words}), so part of a gap may be the compiler."


def run_sentence(panels):
    """What is known of when and where: the run.log's line, or that the files do not say."""
    note = panels[0]["run_note"]
    return note if note else "The files give no run date."


def clock_sentence(panels):
    """What the latency clock waits for, from the clock named in the files; they must all name the same one."""
    clocks = set()
    for panel in panels:
        with open(panel["files"][1]) as latency_file:
            clocks.update(RATTLE_CLOCK_PATTERN.findall(latency_file.read()))
    if len(clocks) > 1:
        sys.exit(f"the latency files were timed with different clocks: {', '.join(sorted(clocks))}")
    waits_for_writes = any(clock.startswith("mfence") for clock in clocks)
    return ("A time ends when the request's writes have reached the cache." if waits_for_writes
            else "A time ends when the request's instructions are done; its last writes may still be on their way to the cache.")


def rattle_latency_caption(panels, what):
    empties = [panel["lat"]["empty"][variant] for panel in panels for variant in panel["engines"]]
    passes = " and ".join(sorted({str(panel["lat"]["passes"]) for panel in panels}))
    return (f"{what} Median of {passes} passes, whisker lowest to highest. Each request timed alone; the clock's "
            f"{min(empties):.1f}-{max(empties):.1f} ns is included (Rattle reads slightly high). {clock_sentence(panels)} A different harness: "
            "do not compare with the other charts.")


def capitalised(text):
    return text[0].upper() + text[1:]


def thin_p99_sentence(panels):
    """Which sweep sizes are too thin for their p99 to mean much, with the counts."""
    thin = dict.fromkeys(f"{panel['name']} {size}: {panel['lat']['count'][f'swept={size}']:,}" for panel in panels
                         for size in RATTLE_SIZES if panel["lat"]["count"][f"swept={size}"] < RATTLE_P99_SAMPLES)
    return f"* = p99 of under {RATTLE_P99_SAMPLES:,} samples ({'; '.join(thin)})." if thin else ""


def rattle_sweep_card(panels):
    usual = usual_panels(panels)
    sentences = [
        "Match time by orders swept, as a multiple of classic's: below the classic line is faster.",
        f"rt16 at 16+ orders: mean {clear_words(usual, 'cpp_rt16', RATTLE_BASELINE, long_labels(), 'mean')}; p99 "
        f"{clear_words(usual, 'cpp_rt16', RATTLE_BASELINE, long_labels(), 'p99')}.{split_note(usual, long_labels())}"]
    return dict(name="highlight_rattle_sweep", title="Match time by sweep size", figure=rattle_ratio_figure(panels),
                detail_figure=rattle_sweep_figure(panels), sentences=sentences,
                caption=rattle_latency_caption(panels, "y is log. Each point is the median of the per-pass ratios to "
                                                       "classic, so it can differ slightly from the table's medians. "
                                                       f"{thin_p99_sentence(panels)}"),
                detail_caption=rattle_latency_caption(panels, f"y is log. {thin_p99_sentence(panels)}"))


def rattle_types_card(panels):
    usual = usual_panels(panels)
    sentences = [
        "Time to add, cancel or amend one order: p99 (99 in 100 finish within), p50, p99.9.",
        f"rt16 against classic: p99 {clear_words(usual, 'cpp_rt16', RATTLE_BASELINE, type_labels(), 'p99')}; mean "
        f"{clear_words(usual, 'cpp_rt16', RATTLE_BASELINE, type_labels(), 'mean')}.{split_note(usual, type_labels())}"]
    return dict(name="highlight_rattle_types", title="Time by message type", figure=rattle_types_figure(panels),
                sentences=sentences, caption=rattle_latency_caption(panels, "Axis from zero."))


def rattle_flat_card(panels):
    sentences = ["Average time per message with every request already waiting.",
                 f"Fastest: {'; '.join(fastest_flat(panel) for panel in panels)}."]
    passes = " and ".join(sorted({str(panel["flat"]["passes"]) for panel in panels}))
    caption = (f"No p99: total time over messages. Median of {passes} passes, one short line each; axis from zero. A "
               f"different harness: do not compare with the other charts. {rattle_compiler_sentence(panels)}")
    return dict(name="highlight_rattle", title="Flat out", figure=rattle_figure(panels), sentences=sentences,
                caption=caption)


def rattle_cards(panels):
    """The front page's three cards, long sweeps first."""
    return [rattle_sweep_card(panels), rattle_types_card(panels), rattle_flat_card(panels)]


# -- the detail page's tables
def rattle_table_head(engines, pairs, first):
    return ([first, "n", "time", *(f"{engine_label(variant)} ns" for variant in engines)]
            + [f"{engine_label(variant)} against {engine_label(other)}" for variant, other in pairs])


def rattle_lat_rows(panel, items, label_of):
    rows = []
    for item in items:
        label = label_of.format(item)
        for stat in RATTLE_STATS:
            star = "*" if stat in ("p99", "p99.9") and panel["lat"]["count"][label] < RATTLE_P99_SAMPLES else ""
            rows.append([item, f"{panel['lat']['count'][label]:,}", stat,
                         *(f"{lat_median(panel, variant, label, stat):,.1f}{star}" for variant in panel["engines"]),
                         *(dict(RATTLE_OUTCOME_WORDS)[lat_outcome(panel, variant, other, label, stat)]
                           for variant, other in panel_pairs(panel))])
    return rows


def rattle_flat_rows(panels):
    """One row per workload, with a dash where it does not have the engine or the comparison."""
    rows = []
    for panel in panels:
        times = panel["flat"]["times"]
        rows.append([panel["name"], f"{panel['flat']['requests']:,}", "ns per message",
                     *(f"{statistics.median(times[variant].values()):.2f}" if variant in times else "-"
                       for variant in engines_of(panels)),
                     *(dict(RATTLE_OUTCOME_WORDS)[flat_outcome(panel, *pair)] if pair in panel_pairs(panel) else "-"
                       for pair in all_pairs(panels))])
    return rows


def rattle_tables(panels):
    """[(anchor, heading, head, rows)] for rattle.html and details.md."""
    tables = []
    for panel in panels:
        engines, pairs = panel["engines"], panel_pairs(panel)
        tables.append((slug(f"{panel['name']} sweeps"), f"{panel['name'][0].upper() + panel['name'][1:]}: by orders swept",
                       rattle_table_head(engines, pairs, "orders swept"),
                       rattle_lat_rows(panel, RATTLE_SIZES, "swept={}")))
        tables.append((slug(f"{panel['name']} types"), f"{panel['name'][0].upper() + panel['name'][1:]}: by message type",
                       rattle_table_head(engines, pairs, "message"),
                       rattle_lat_rows(panel, RATTLE_TYPES, "type={}")))
    tables.append(("flat-out", "Flat out", rattle_table_head(engines_of(panels), all_pairs(panels), "workload"),
                   rattle_flat_rows(panels)))
    return tables


def rattle_table_html(head, rows):
    head_html = "".join(f"<th class='left'>{html.escape(name)}</th>" for name in head)
    body = "".join("<tr>" + "".join(f"<td class='left'>{html.escape(cell)}</td>" for cell in row) + "</tr>"
                   for row in rows)
    return f"<div class='scroll'><table><thead><tr>{head_html}</tr></thead><tbody>{body}</tbody></table></div>"


def rattle_table_markdown(head, rows):
    lines = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    return "\n".join(lines + ["| " + " | ".join(row) + " |" for row in rows])


TWO_ENGINE_HEADING = "rt16 against classic, both C++, in more detail"
RATTLE_P99_RULE = ("* p99 of under 1,000 samples a pass rests on fewer than 10 messages (p99.9 on one or none): read "
                   "it with care.")
RATTLE_TABLE_RULES = ("Times are medians over the passes. \"Lower\" or \"higher in every pass\" compares two engines "
                      "pass by pass; medians within 2% are \"level\"; otherwise the passes overlap; groups with under "
                      "50 samples get no verdict.")


def rattle_sections(panels, cards):
    """[(anchor, heading, body_html)] of rattle.html: the three charts, then the tables."""
    charts = "".join(figure_card(card.get("detail_figure", card["figure"]),
                                 card.get("detail_caption", card["caption"])) for card in cards)
    notes = [engines_sentence(panels), RATTLE_TABLE_RULES, RATTLE_P99_RULE] + ([panels[0]["run_note"]] if panels[0]["run_note"] else [])
    sections = [("charts", "Charts", f"<p class='caption'>{html.escape(' '.join(notes))}</p>{charts}")]
    sections += [(anchor, heading, f"<div class='card'>{rattle_table_html(head, rows)}</div>")
                 for anchor, heading, head, rows in rattle_tables(panels)]
    return sections


# ----------------------------------------------------------------- pages
PAGE_FILES = [
    ("index.html", "Front page"), ("rattle.html", "Engines side by side"), ("replay.html", "Replay charts"), ("replay_verdicts.html", "Replay verdicts"),
    ("changes.html", "What changed"),
    ("synthetic_inprocess.html", "Synthetic: in-process"), ("synthetic_aeron.html", "Synthetic: Aeron"),
    ("counters.html", "Counters"), ("terms.html", "Terms and method"), ("refused.html", "Refused rows"),
]


def slug(text):
    return re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")


def legend_html(labels):
    """The colour key in a page's header line: {variant: name} -> swatches."""
    return "".join(f"<span><span class='swatch' style='background:{VARIANT_COLOUR[variant]}'></span>"
                   f"{labels[variant]}</span> &nbsp; " for variant in ("rt16blk", "classicblk", "noopblk"))


def figure_card(figure, caption):
    div = highlight_figure_for_page(figure).to_html(
        full_html=False, include_plotlyjs=False, config={"displaylogo": False, "responsive": True})
    return f"<div class='card'>{div}<div class='caption'>{html.escape(caption)}</div></div>"


def highlight_card(item, detail_link=None):
    div = highlight_figure_for_page(item["figure"]).to_html(
        full_html=False, include_plotlyjs=False, config={"displaylogo": False, "responsive": True})
    link = f"<a class='details' href='{detail_link}'>Details &rarr;</a>" if detail_link else ""
    return (f"<div class='card highlight'><h3>{html.escape(item['title'])}</h3>{div}"
            + "".join(f"<p>{html.escape(sentence)}</p>" for sentence in item["sentences"])
            + f"<div class='caption'>{html.escape(item['caption'])}</div>{link}</div>")


def render_page(title, filename, pages_present, sections, meta_html, lead_html=""):
    """One page: nav bar, a small table of contents, then the sections [(anchor, heading, body_html)]."""
    nav = "".join(
        (f"<a class='current' href='{name}'>{html.escape(label)}</a>" if name == filename
         else f"<a href='{name}'>{html.escape(label)}</a>") for name, label in PAGE_FILES if name in pages_present)
    toc = ""
    if len(sections) > 1:
        toc = "<div class='toc'>On this page: " + "".join(
            f"<a href='#{anchor}'>{html.escape(heading)}</a>" for anchor, heading, _ in sections) + "</div>"
    body = "".join(
        f"<h2 id='{anchor}'{' class=\"first\"' if index == 0 else ''}>{html.escape(heading)}</h2>{content}"
        for index, (anchor, heading, content) in enumerate(sections))
    return (f"<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">"
            f"<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
            f"<title>{html.escape(title)}</title><style>{PAGE_STYLE}</style>"
            f"<script src=\"plotly.min.js\"></script></head>\n<body><main>\n"
            f"<nav class=\"topnav\">{nav}</nav>\n<h1>{html.escape(title)}</h1>\n<div class=\"meta\">{meta_html}</div>\n"
            f"{lead_html}{toc}\n{body}\n</main></body></html>")


def broken_links(report_dir):
    """Every relative href and src in the report's pages (and summary.md and details.md) that does not resolve."""
    from html.parser import HTMLParser

    class Collector(HTMLParser):
        def __init__(self):
            super().__init__()
            self.targets = []
            self.anchors = set()

        def handle_starttag(self, tag, attributes):
            attributes = dict(attributes)
            if attributes.get("id"):
                self.anchors.add(attributes["id"])
            for name in ("href", "src"):
                if attributes.get(name):
                    self.targets.append(attributes[name])

    pages = {}
    for name in sorted(os.listdir(report_dir)):
        if name.endswith(".html"):
            collector = Collector()
            collector.feed(open(os.path.join(report_dir, name), errors="replace").read())
            pages[name] = collector
    problems = []

    def check(source, target):
        if re.match(r"^(https?:|mailto:|data:|javascript:)", target) or not target:
            return
        path, _, fragment = target.partition("#")
        path = path or source
        if not os.path.exists(os.path.join(report_dir, path)):
            problems.append((source, target, "file missing"))
        elif fragment and path.endswith(".html") and path in pages and fragment not in pages[path].anchors:
            problems.append((source, target, "anchor missing"))

    for name, collector in pages.items():
        for target in collector.targets:
            check(name, target)
    for name in ("summary.md", "details.md"):
        path = os.path.join(report_dir, name)
        if os.path.exists(path):
            for target in re.findall(r"\]\(([^)\s]+)\)", open(path).read()):
                check(name, target)
    return problems


def synthetic_summary_lines(runset, verdicts):
    """A few plain lines about the synthetic sets, for the front page."""
    lines = []
    for mix in runset.mixes("A"):
        row = find_verdict(verdicts, "A", mix, 0, 0, "ns/msg")
        if row:
            lines.append(f"In-process cost per message, {MIX_LABEL.get(mix, mix)}: {verdict_phrase(row, unit_ns_per_message=True)}.")
    for metric in ("p50", "p99", "p99.9"):
        row = find_verdict(verdicts, "C", "mixed", 10_000_000, 1, metric)
        if row:
            lines.append(f"Aeron end to end, 10M messages/s, mixed-size mix, {metric}: {verdict_phrase(row)}.")
    return lines


def build_report(results_dir, replay_dir=None, before_dir=None, rattle_dir=None):
    runset = RunSet(results_dir)
    replay = ReplaySet(replay_dir) if replay_dir else None
    if replay and not replay.rows:
        print(f"no replay runs found in {replay_dir}")
        replay = None
    # The optional inputs are read and checked before anything is written.
    if before_dir and not replay:
        raise InputError(f"--before needs replay runs to compare with, and {replay_dir} has none")
    before = load_before_set(before_dir, replay) if before_dir else None
    rattle_panels = load_rattle(rattle_dir) if rattle_dir else None
    figures = Figures()
    chart_spectrum(runset, figures)
    chart_load(runset, figures)
    chart_per_type(runset, figures)
    chart_cost(runset, figures)
    chart_heatmap(runset, figures)
    chart_floor(runset, figures)
    verdicts = verdict_rows(runset)
    synthetic_cards = [item for item in (
        highlight_cost(runset, verdicts), highlight_sweep(runset, verdicts),
        highlight_aeron_spectrum(runset, verdicts, "mixed", False),
        highlight_aeron_spectrum(runset, verdicts, "large", True), highlight_far_tail(runset, verdicts)) if item]
    for number, item in enumerate(synthetic_cards, start=1):
        item["title"] = f"{number}. {item['title']}"
    synthetic_bottom = bottom_line(runset, verdicts)
    stats_html, stats_markdown = stats_table(runset)

    replay_figs = Figures()
    rverdicts, oracle, replay_cards, replay_bottom = [], {}, [], []
    if replay:
        rverdicts = replay_verdict_rows(replay)
        oracle = oracle_summary(replay)
        replay_figures(replay, replay_figs)
        replay_cards = replay_highlights(replay, rverdicts, oracle)
        replay_bottom = replay_bottom_line(replay, rverdicts, oracle)

    changes, change_card, change_figs = [], None, Figures()
    if before:
        changes = change_rows(before, replay)
        change_card = change_highlight(before, replay, changes)
        change_figures(before, replay, change_figs)
    side_cards = rattle_cards(rattle_panels) if rattle_panels else []
    # With the three engines on the front page, what changed is only linked from it.
    if side_cards:
        extra_cards = side_cards
    else:
        extra_cards = [change_card] if change_card else []

    report_dir = os.path.join(results_dir, "report")
    os.makedirs(report_dir, exist_ok=True)
    # Plotly's script is written once; every page loads it by relative path.
    from plotly.offline import get_plotlyjs
    with open(os.path.join(report_dir, "plotly.min.js"), "w") as handle:
        handle.write(get_plotlyjs())
    highlight_figures = Figures()
    for item in extra_cards + replay_cards + synthetic_cards:
        highlight_figures.add("Highlights", item["name"], item["figure"], item["caption"])
    image_failures = (write_images(figures, report_dir) + write_images(replay_figs, report_dir)
                      + write_images(change_figs, report_dir) + write_images(highlight_figures, report_dir))

    info = runset.run_log
    if replay and tuple(replay.run_log["machine"]) != tuple(info["machine"]):
        print(f"WARNING: the replay set was measured on {replay.run_log['machine']}, the synthetic set on "
              f"{info['machine']}; the report names the synthetic set's machine")
    settings = (f"profile {info['profile']}, AC {info['ac']}" if MACHINE_IS_LAPTOP else
                f"governor {info['governor']}, no_turbo {info['no_turbo']}, nohz_full {info['nohz_full']}")
    settings_parts = ([("power profile", info["profile"]), ("AC", info["ac"])] if MACHINE_IS_LAPTOP else
                      [("governor", info["governor"]), ("no_turbo", info["no_turbo"]),
                       ("nohz_full", info["nohz_full"])])
    # The side-by-side page says so in words where a run log named no commit (others keep "?", as before).
    def commit_words(log):
        if rattle_panels and log["commit"] == "?":
            return "not recorded"
        return f"{log['commit']} ({log['dirty']})"

    meta_parts = [("commit", commit_words(info))] + settings_parts + [
                  ("CPU", info["cpu"]), ("date", info["date"]),
                  ("books", ", ".join(sorted(runset.books_seen)) or "?")]
    fact_parts = run_facts(runset)
    meta = "".join(f"<span>{label} <b>{html.escape(str(value))}</b></span>" for label, value in meta_parts + fact_parts)
    if replay:
        replay_info = replay.run_log
        if tuple(replay_info["machine"]) != tuple(info["machine"]):
            meta += f"<span>replay machine <b>{html.escape(machine_facts(replay_info['machine'])['text'])}</b></span>"
        meta += (f"<span>replay commit <b>{html.escape(commit_words(replay_info))}</b></span>"
                 f"<span>replay date <b>{html.escape(replay_info['date'])}</b></span>")
    legend = legend_html(VARIANT_LABEL)
    run_meta = (f"<span>commit <b>{html.escape(commit_words(info))}</b></span>"
                f"<span>date <b>{html.escape(info['date'])}</b></span>")
    detail_meta = f"{run_meta}<span>{legend}</span>"

    extra_note = ""
    if "SMOKE" in info.get("extra", ""):
        extra_note = "<p class='note'>This is smoke-test data (small, untimed). The numbers are meaningless.</p>"
    failure_html = ""
    if image_failures:
        failure_html = ("<p class='note'>PNG/SVG export failed (" +
                        html.escape("; ".join(f"{name}: {reason}" for name, reason in image_failures)) + ").</p>")

    refused_all = [(name, reason) for name, reason in runset.refused] + \
                  [(f"replay {name}", reason) for name, reason in (replay.refused if replay else [])] + \
                  [(f"before replay {name}", reason) for name, reason in (before.refused if before else [])]
    inprocess_sets = ("A", "B")
    aeron_sets = ("C",)

    def figure_set(name):
        return name.split("_")[1] if name.split("_")[0] in ("spectrum", "load", "pertype", "floor") else "A"

    def synthetic_sections(sets, page_key, verdict_set_names):
        cards = [item for item in synthetic_cards if item["page"] == page_key]
        sections = []
        if cards:
            sections.append(("highlights", "Highlights", "".join(highlight_card(item) for item in cards)))
        current, content = None, []
        wanted = [item for item in figures.items if figure_set(item[1]) in sets]
        for section, name, figure, caption in wanted:
            if section != current:
                if current is not None:
                    sections.append((slug(current), current, "".join(content)))
                current, content = section, []
            content.append(figure_card(figure, caption))
        if current is not None:
            sections.append((slug(current), current, "".join(content)))
        rows = [row for row in verdicts if row["set"] in verdict_set_names]
        if rows:
            sections.append(("verdicts", "Verdicts", "<div class='card'><p class='caption'>rt16 against classic on each "
                             "key metric: median over passes. \"holds\" only if rt16 is lower in every pass, or higher in "
                             "every pass (paired by seed); otherwise \"overlap\". Percentile differences under "
                             f"{tie_phrase()} count as ties. Needs at least 3 passes (5 for Aeron), else \"too few passes\"; "
                             f"panels past saturation are \"saturated\" and never \"holds\". Machine: {html.escape(MACHINE)}."
                             f"</p><div class='scroll'>{verdict_table_html(rows)}</div></div>"))
        return sections

    pages = {}
    inprocess_sections = synthetic_sections(inprocess_sets, "inprocess", inprocess_sets) if any(
        name in runset.sets_present() for name in inprocess_sets) else []
    aeron_sections = synthetic_sections(aeron_sets, "aeron", aeron_sets) if "C" in runset.sets_present() else []
    clamp_note = ""
    if runset.clamped_samples:
        clamp_note = ("<p class='note'>Aeron completion stamps that came out before their arrival tick were recorded as "
                      f"0 ticks: {runset.clamped_total:.0f} of {runset.clamped_samples:.0f} samples in the accepted rows "
                      f"(worst {runset.worst_negative:.0f} ticks early). An Aeron row with more than "
                      f"{CLAMP_REFUSE_FRACTION:.1%} clamped is refused.</p>")
    synthetic_lead = ("<p class='note'>Synthetic workload: one-sided flow with assumed size mixes, not fitted to real "
                      "data. The replay page has the real-data evidence.</p>")
    present = set(["index.html", "terms.html"])
    if replay:
        present |= {"replay.html", "replay_verdicts.html"}
    if before:
        present.add("changes.html")
    if side_cards:
        present.add("rattle.html")
    if inprocess_sections:
        present.add("synthetic_inprocess.html")
    if aeron_sections:
        present.add("synthetic_aeron.html")
    if stats_html:
        present.add("counters.html")
    if refused_all:
        present.add("refused.html")

    # -- replay pages
    if replay:
        windows_html, windows_markdown = windows_table(replay, oracle)
        headroom_html, headroom_markdown = headroom_table(replay)
        sections = [("windows", "Windows and oracle", "<div class='card'>" + windows_html +
                     "<p class='caption'>The windows timed in this replay. Each is replayed by rt16, classic and the noop "
                     f"floor, {replay_pass_note(replay)} each, at speed 1, speed 10 and back to back. The oracle compares every "
                     "aggressor's fills with the venue's own (see Terms).</p></div>")]
        for anchor, heading, section_name, intro in (
                ("sweeps", "Match latency by sweep size", "R sweeps",
                 "The headline chart: does a long sweep cost rt16 less than it costs classic? Speed 10 first (latency with "
                 "queueing), then speed 1, then back to back (service time, no queue)."),
                ("behind", "Behind a big sweep", "R behind",
                 "Do the messages queued after a 16+ order sweep wait longer? Two definitions, both in the Terms."),
                ("spectrum", "Percentile spectrum", "R spectrum",
                 "Every message, at each percentile. The grey dashed line is the noop floor. Each raw chart is followed "
                 "by the same data with the floor subtracted.")):
            content = "".join(figure_card(figure, caption) for section, _, figure, caption in replay_figs.items
                              if section == section_name)
            if content:
                sections.append((anchor, heading, f"<p class='caption'>{html.escape(intro)}</p>" + content))
        throughput_cards = "".join(figure_card(figure, caption) for section, _, figure, caption in replay_figs.items
                                   if section == "R throughput")
        if throughput_cards:
            sections.append(("throughput", "Throughput and headroom", throughput_cards +
                             "<div class='card'>" + headroom_html +
                             "<p class='caption'>The ES figure (about 2.7 thousand messages in the busiest millisecond, "
                             "about 2.7M messages a second) was supplied with the replay work and is not recomputed "
                             "here. Headroom is the engine's median back-to-back rate divided by it.</p></div>"))
        sections.append(("health", "Did the replay keep up?", "<div class='card'>" + health_table(replay) +
                         "<p class='caption'>Share of messages that started after their scheduled arrival, and the "
                         "longest queue. A run that is late most of the time measures queueing; such runs get no "
                         "verdict.</p></div>"))
        pages["replay.html"] = render_page("Real ES replay: charts", "replay.html", present, sections, detail_meta,
                                           f"<p class='caption'>{html.escape(REPLAY_CAVEAT)} {replay_pass_note(replay)}. "
                                           f"Every chart takes percentiles per pass and then the min, median and max over "
                                           f"passes; passes are never pooled.</p>")
        sections = [("rules", "Rules and oracle", "<div class='card'><p class='caption'>" + html.escape(tie_text(REPLAY_VERDICT_RULES)) +
                     "</p></div><div class='card'><ul>" + "".join(
                         f"<li><b>{html.escape(window_short(window))}</b>: {html.escape(oracle_phrase(facts))}</li>"
                         for window, facts in oracle.items()) + "</ul></div>")]
        for window in replay.windows():
            rows = [row for row in rverdicts if row["window"] == window]
            sections.append((slug(window), window_short(window)[0].upper() + window_short(window)[1:],
                             f"<p class='caption'>{html.escape(WINDOW_LONG.get(window, window))}</p>"
                             f"<div class='card'>{replay_verdict_table_html(rows)}</div>"))
        pages["replay_verdicts.html"] = render_page("Real ES replay: verdicts", "replay_verdicts.html", present, sections,
                                                    detail_meta)
    if before:
        pages["changes.html"] = render_page(change_card["title"], "changes.html", present,
                                            changes_sections(before, replay, changes, change_figs),
                                            f"{run_meta}<span>{legend_html(CHANGE_LABEL)}</span>")
    if side_cards:
        pages["rattle.html"] = render_page(side_by_side_title(rattle_panels), "rattle.html", present,
                                           rattle_sections(rattle_panels, side_cards),
                                           f"<span>{legend_swatches(rattle_panels)}</span>")
    if inprocess_sections:
        pages["synthetic_inprocess.html"] = render_page(
            "Synthetic workload: in-process (sets A and B)", "synthetic_inprocess.html", present, inprocess_sections,
            detail_meta, synthetic_lead)
    if aeron_sections:
        pages["synthetic_aeron.html"] = render_page(
            "Synthetic workload: Aeron end to end (set C)", "synthetic_aeron.html", present, aeron_sections, detail_meta,
            synthetic_lead + clamp_note)
    if stats_html:
        pages["counters.html"] = render_page("Engine counters (set D)", "counters.html", present, [(
            "counters", "Engine counters", "<div class='card'><p class='note'>Separate untimed run (set D, stats=1, "
            f"{MACHINE_SPARE_CORES}): the counters are not a latency measurement and nothing else in this report uses this run."
            f"</p><div class='scroll'>{stats_html}</div><div class='caption'>"
            f"{html.escape(caption_for('Counters from a second pass over the workload: warm-up message by message, the timed part through process() in blocks.', 1))}"
            "</div></div>")], detail_meta)
    method = [
        "Histograms: every latency picture comes from histograms (1 ns buckets below 100 ns, then 1% wide, the same "
        "edges in every file). A percentile is read from ONE pass's histogram and the report takes the min, median "
        "and max of it over the passes. Histograms are never pooled, because a pooled p99.9 hides the pass-to-pass "
        "spread that says whether a difference is real.",
        "Clock: " + clock_step_phrases()["method"],
        "Verdicts: \"holds\" only if the sign of rt16 minus classic is the same in every pass (paired by pass or "
        "seed). At least 3 passes (5 for Aeron); saturated panels and groups under 50 samples never hold.",
        "Refused rows: runs with ok=0, rows with the engine's counters on, and Aeron rows with over 0.1% of completion "
        "stamps before their arrival tick are not used as latency and are listed on the Refused page.",
    ]
    if replay:
        method.append("Replay: latency = completion minus scheduled arrival (open loop), so a slow message delays the ones "
                      "behind it. Speed 1 and 10 are real arrival patterns (gaps capped by max_gap); back to back is "
                      "service time.")
    if replay and tuple(replay.run_log["machine"]) != tuple(info["machine"]):
        replay_facts = machine_facts(replay.run_log["machine"])
        machine_caveat = (f"The synthetic sets were measured on {MACHINE} ({MACHINE_FAMILY or 'family not known'}) and the "
                          f"replay on {replay_facts['text']} ({replay_facts['family'] or 'family not known'}): two machines "
                          "and two CPUs, so the two parts cannot be compared with each other directly. Results from one "
                          "CPU did not carry over to another in earlier work.")
    else:
        machine_caveat = (f"Everything was measured on one machine and one CPU (core {MACHINE_CORE}"
                          f"{', ' + MACHINE_FAMILY if MACHINE_FAMILY else ''}). Results from one CPU did not carry "
                          "over to another in earlier work.")
    caveats = []
    if replay:
        caveats += [REPLAY_CAVEAT + " A larger multi-book or cache-cold setting is not measured here.",
                    replay_coverage_text(replay),
                    "The ES peak rate (about 2.7M messages a second in the busiest millisecond) was supplied with the "
                    "replay work and is not recomputed by this report.",
                    oracle_caveat(oracle)]
    caveats += ["The synthetic workload is one-sided with assumed size mixes; which mix resembles real flow is not known.",
                machine_caveat]
    pages["terms.html"] = render_page("Terms, method and caveats", "terms.html", present, [
        ("terms", "Terms", "<div class='card'><dl class='terms'>" + "".join(
            f"<dt>{html.escape(term)}</dt><dd>{html.escape(meaning)}</dd>" for term, meaning in terms_for(replay)) + "</dl></div>"),
        ("method", "Method", "<div class='card'><ul>" + "".join(f"<li>{html.escape(item)}</li>" for item in method) +
         "</ul></div>"),
        ("caveats", "Caveats", "<div class='card'><ul>" + "".join(f"<li>{html.escape(item)}</li>" for item in caveats) +
         "</ul></div>")], detail_meta)
    if refused_all:
        pages["refused.html"] = render_page("Refused rows", "refused.html", present, [(
            "refused", "Refused rows", "<div class='card'><ul>" + "".join(
                f"<li>{html.escape(name)}: {html.escape(reason)}</li>" for name, reason in refused_all) + "</ul></div>")],
            detail_meta)

    # -- front page
    summary_html, summary_markdown = ("", "")
    if replay:
        summary_html, summary_markdown = replay_summary_table(replay, rverdicts, oracle)
    front_sections = []
    if replay_bottom:
        lead, rest = replay_bottom[0], replay_bottom[1:]
        bottom_html = (f"<div class='card bottom-line'><p><b>{html.escape(lead)}</b></p>" +
                       "".join(f"<p>{html.escape(paragraph)}</p>" for paragraph in rest) + "</div>")
    else:
        bottom_html = f"<div class='card bottom-line'><p>{html.escape(synthetic_bottom)}</p></div>"
    side_table = bottom_table(rattle_panels) if side_cards else None
    side_lines = bottom_sentences(rattle_panels) if side_cards else []
    side_intro = side_by_side_intro(rattle_panels) if side_cards else []
    scope_note = ""
    if side_cards:
        first = "<div class='card bottom-line'>"
        added = bottom_table_html(side_table) + "".join(f"<p>{html.escape(line)}</p>" for line in side_lines)
        added += f"<details><summary><b>{html.escape(TWO_ENGINE_HEADING)}</b></summary>"
        bottom_html = bottom_html.replace(first, first + added, 1)
        last = bottom_html.rindex("</div>")
        bottom_html = bottom_html[:last] + "</details>" + bottom_html[last:]
        scope_note = f"<p class='note'>{html.escape(two_engine_note(rattle_panels))}</p>"
    front_sections.append(("bottom-line", "Bottom line", bottom_html))
    if side_cards:
        intro = "".join(f"<p class='note'>{html.escape(line)}</p>" for line in side_intro)
        front_sections.append(("side-by-side", side_by_side_title(rattle_panels),
                               intro + "".join(highlight_card(item, "rattle.html") for item in side_cards)))
    elif change_card:
        front_sections.append(("changes", change_card["title"], highlight_card(change_card, "changes.html")))
    if replay:
        cards = "".join(highlight_card(item, f"replay.html#{item['anchor']}") for item in replay_cards)
        front_sections.append(("highlights", "Highlights: real CME ES flow", scope_note + cards))
        lines = synthetic_summary_lines(runset, verdicts)
        links = []
        if inprocess_sections:
            links.append("<a class='details' href='synthetic_inprocess.html'>In-process details &rarr;</a>")
        if aeron_sections:
            links.append("<a class='details' href='synthetic_aeron.html'>Aeron details &rarr;</a>")
        front_sections.append(("synthetic", "Synthetic workload (assumed size mixes)",
                               "<div class='card highlight'>" + "".join(f"<p>{html.escape(line)}</p>" for line in lines) +
                               f"<p>{html.escape(synthetic_bottom)}</p>" + "".join(links) + "</div>"))
        front_sections.append(("verdict-summary", "Verdict summary", "<div class='card'><p class='caption'>Real ES flow, "
                               "rt16 against classic, one question per row and one window per column. \"holds\" means the "
                               "same direction in every pass. Speed 10 for latency, back to back for the rate. "
                               "Every row of every window and speed is on the "
                               "<a href='replay_verdicts.html'>replay verdicts page</a>.</p>" + summary_html + "</div>"))
    else:
        cards = "".join(highlight_card(item, f"synthetic_{item['page']}.html#highlights") for item in synthetic_cards)
        front_sections.append(("highlights", "Highlights: synthetic workload (assumed size mixes)",
                               scope_note + cards))
    front_lead = extra_note + failure_html
    front_title = front_page_title(rattle_panels) if side_cards else "Latency run set: rt16 vs classic"
    front_legend = legend + (legend_swatches(rattle_panels, skip=("cpp_rt16", "cpp_classic")) if side_cards else "")
    if side_cards and change_card:
        anchor, heading, content = front_sections[-1]
        link = f"<p><a class='details' href='changes.html'>{html.escape(change_card['title'])} &rarr;</a></p>"
        front_sections[-1] = (anchor, heading, content + link)
    pages["index.html"] = render_page(front_title, "index.html", present, front_sections,
                                      meta + f"<span>{front_legend}</span>", front_lead)

    for name, content in pages.items():
        with open(os.path.join(report_dir, name), "w") as handle:
            handle.write(content)

    # -- markdown: summary.md mirrors the front page, details.md carries the rest as text
    summary = ["# Latency run set summary", "",
               f"commit {commit_words(info)}, {settings}, "
               f"CPU {info['cpu']}, date {info['date']}", f"Machine: {MACHINE}.", ""]
    if "SMOKE" in info.get("extra", ""):
        summary += ["**Smoke-test data: small and untimed, the numbers are meaningless.**", ""]
    summary += ["Run details: " + "; ".join(f"{label} {value}" for label, value in fact_parts) + ".", ""]
    summary += ["Pages: " + ", ".join(f"[{label}]({name})" for name, label in PAGE_FILES if name in present and name != "index.html"),
                "Full text of the verdict tables, terms and chart list: [details.md](details.md).", ""]
    two_engine_heading = [f"### {TWO_ENGINE_HEADING}", ""] if side_cards else []
    side_table_lines = [bottom_table_markdown(side_table), ""] if side_cards else []
    summary += ["## Bottom line", ""] + side_table_lines + [line + "\n" for line in side_lines] + two_engine_heading + \
               [paragraph + "\n" for paragraph in (replay_bottom or [synthetic_bottom])]
    if side_cards:
        summary[0] = "# " + front_page_title(rattle_panels).replace("run set:", "run set summary:")
        summary += [f"## {side_by_side_title(rattle_panels)}", ""] + [line + "\n" for line in side_intro]
    for item in extra_cards:
        summary += [f"{'###' if side_cards else '##'} {item['title']}", "",
                    f"![{item['title']}](png/{item['name']}.png)", ""] + \
                   [sentence + "\n" for sentence in item["sentences"]] + [item["caption"], "",
                    f"[Details]({'rattle.html' if side_cards else 'changes.html'})", ""]
    if side_cards:
        summary += [two_engine_note(rattle_panels), ""]
    if replay:
        summary += ["## Highlights: real CME ES flow", ""]
        for item in replay_cards:
            summary += [f"### {item['title']}", "", f"![{item['title']}](png/{item['name']}.png)", ""] + \
                       [sentence + "\n" for sentence in item["sentences"]] + \
                       [f"[Details](replay.html#{item['anchor']})", ""]
        summary += ["## Synthetic workload (assumed size mixes)", ""] + \
                   [line + "\n" for line in synthetic_summary_lines(runset, verdicts)] + [synthetic_bottom, ""]
        summary += ["## Verdict summary", "", summary_markdown, "",
                    "Every row: [replay verdicts](replay_verdicts.html).", ""]
    else:
        summary += ["## Highlights: synthetic workload (assumed size mixes)", ""]
        for item in synthetic_cards:
            summary += [f"### {item['title']}", "", f"![{item['title']}](png/{item['name']}.png)", ""] + \
                       [sentence + "\n" for sentence in item["sentences"]]
    if side_cards and change_card:
        summary += [f"[{change_card['title']}](changes.html)", ""]
    with open(os.path.join(report_dir, "summary.md"), "w") as handle:
        handle.write("\n".join(summary))

    details = ["# Latency run set: details", "", "Front page text: [summary.md](summary.md).", ""]
    if replay:
        windows_html_unused, windows_markdown = windows_table(replay, oracle)
        details += ["## Replay: windows", "", windows_markdown, "", "## Replay: headroom over the ES peak", "",
                    headroom_markdown, "", "## Replay verdicts", "", tie_text(REPLAY_VERDICT_RULES), ""]
        for window in replay.windows():
            details += [f"### {window_short(window)}", "",
                        replay_verdict_table_markdown([row for row in rverdicts if row["window"] == window]), ""]
    if before:
        dates = (run_date(before), run_date(replay))
        details += [f"## {change_card['title']}", ""] + [note + "\n" for note in change_notes(before, replay, changes)]
        for speed, _, _, _ in change_figs.items:
            details += [f"### {CHANGE_SPEED_LABEL[speed].capitalize()}", "",
                        change_table_markdown([row for row in changes if row["speed"] == speed], dates), ""]
    if side_cards:
        details += [f"## {side_by_side_title(rattle_panels)}", ""] + [line + "\n" for line in side_intro]
        details += [bottom_table_markdown(side_table), ""] + [line + "\n" for line in side_lines]
        for item in side_cards:
            details += [f"### {item['title']}", ""] + [sentence + "\n" for sentence in item["sentences"]] + \
                       [item["caption"], ""]
        details += [f"{RATTLE_TABLE_RULES} {RATTLE_P99_RULE}", ""]
        for _, heading, head, rows in rattle_tables(rattle_panels):
            details += [f"### {heading}", "", rattle_table_markdown(head, rows), ""]
    details += ["## Synthetic verdicts", "",
                'rt16 vs classic, median over passes; "holds" only if the sign of the difference is the same in every pass '
                "(ties under 10 ns for percentiles, at least 3 passes, 5 for Aeron, saturated panels excluded).", "",
                verdict_table_markdown(verdicts), ""]
    if stats_markdown:
        details += ["## Engine counters (separate untimed run, not a timing)", "", stats_markdown, ""]
    details += ["## Terms", ""] + [f"- **{term}**: {meaning}" for term, meaning in terms_for(replay)] + [""]
    extra_charts = [("What changed", item[1]) for item in change_figs.items] + \
                   [("Front page", item["name"]) for item in extra_cards]
    details += ["## Charts", ""] + [f"- [{name}](png/{name}.png) ({section})"
                                    for section, name, _, _ in figures.items + replay_figs.items] + \
               [f"- [{name}](png/{name}.png) ({section})" for section, name in extra_charts] + [""]
    if refused_all:
        details += ["## Refused rows", ""] + [f"- {name}: {reason}" for name, reason in refused_all] + [""]
    with open(os.path.join(report_dir, "details.md"), "w") as handle:
        handle.write("\n".join(details))

    problems = broken_links(report_dir)
    for source, target, reason in problems:
        print(f"BROKEN LINK in {source}: {target} ({reason})")
    sizes = ", ".join(f"{name} {os.path.getsize(os.path.join(report_dir, name)) / 1024:.0f} KB"
                      for name in sorted(os.listdir(report_dir)) if name.endswith((".html", ".js", ".md")))
    chart_count = len(figures.items) + len(replay_figs.items) + len(change_figs.items) + len(extra_cards)
    print(f"wrote {report_dir}: {chart_count} charts, {len(verdicts)} synthetic and "
          f"{len(rverdicts)} replay verdict rows, {len(problems)} broken links"
          f"{', image export FAILED' if image_failures else ''}")
    print(sizes)
    return 0


def main(argv):
    arguments = argv[1:]
    options = {"--replay": None, "--before": None, "--rattle": None}
    for option in options:
        if option in arguments:
            position = arguments.index(option)
            if position + 1 >= len(arguments) or arguments[position + 1].startswith("--"):
                print(__doc__)
                return 2
            options[option] = arguments[position + 1]
            del arguments[position:position + 2]
    if len(arguments) != 1:
        print(__doc__)
        return 2
    try:
        if options["--before"] and not options["--replay"]:
            raise InputError("--before needs --replay")
        return build_report(arguments[0], options["--replay"], options["--before"], options["--rattle"])
    except InputError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
