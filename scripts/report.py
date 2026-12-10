#!/usr/bin/env python3
"""Report on a latency run set (see scripts/latency_runset.sh).

    .venv/bin/python scripts/report.py RESULTS_DIR

Reads RESULTS_DIR (run.log, A_*, B_*, C_*, D_* files) and writes
RESULTS_DIR/report/: index.html (self-contained), png/, svg/, summary.md.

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
  panels, and counts a difference under one RDTSC tick (10 ns) as a tie.

Standard library plus plotly and kaleido only.
"""
import bisect
import csv
import gzip
import html
import math
import os
import re
import statistics
import sys
from collections import defaultdict

# Chrome (for the PNG and SVG export) inherits this: keep the whole report off
# the benchmark cores, the Zen 5 cores 0-3 and 12-15.
if hasattr(os, "sched_setaffinity"):
    try:
        os.sched_setaffinity(0, set(range(4, 12)) | set(range(16, 24)))
    except OSError:
        pass

import plotly.graph_objects as go
from plotly.subplots import make_subplots

MACHINE = "ThinkPad P14s Gen 6, Ryzen AI 9 HX PRO 370, core 2"
VARIANT_COLOUR = {"rt16blk": "#1f6fd0", "classicblk": "#e8800c", "noop": "#6b7280", "noopblk": "#6b7280"}
VARIANT_LABEL = {"rt16blk": "rt16", "classicblk": "classic", "noop": "noop floor", "noopblk": "noop floor"}
VARIANT_ORDER = ["rt16blk", "classicblk", "noop", "noopblk"]
# The no-book floor that matches each set's harness: the serialised pass and
# the Aeron matcher use the plain noop, the in-process load loop (block shaped
# like the engines) uses noopblk.
FLOOR_VARIANT = {"A": "noop", "B": "noopblk", "C": "noop"}
ENGINE_VARIANTS = ("rt16blk", "classicblk")
TICK_NS = 10.0  # one RDTSC tick on this CPU: smaller differences are ties
MIN_PASSES = {"A": 3, "B": 3, "C": 5}

# Words the charts use, defined once at the top of the report, for readers who
# have not seen the workload generator. "Sweep" in particular means something
# specific here: one match trading through several resting orders.
TERMS = [
    ("Workload", "One-sided: sells rest on the book; buys arrive as IOC orders that only trade. "
     "Cancels and amends (amends are 20% of steps) hit resting sells."),
    ("Match", "One incoming IOC buy. It trades against resting sells, best price first and oldest first "
     "within a price, until it is filled or runs out of price; any rest is cancelled."),
    ("Sweep", "What one match does: walk the resting sells in time order, trading with each in turn. "
     "\"A sweep of 8 orders\" means one buy traded with 8 resting orders. A sweep can cross several "
     "price levels (\"levels swept\") and, in rt16, several 64-byte nodes of up to 16 orders each "
     "(\"nodes read\"). Classic reads one 32-byte order per order swept; rt16 reads one node per "
     "16 and finds how many it fills with one compare on the running totals, which is why rt16's "
     "match cost grows far more slowly with sweep length."),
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
]

CLAMP_REFUSE_FRACTION = 0.001
SATURATED_COLOUR = "#c4c8cf"
STEP_BELOW_NS = 200.0  # RDTSC ticks in ~10 ns steps here: draw lower values as steps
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
        self.clamped_total = self.clamped_samples = self.worst_negative = 0.0
        self.load()

    # -- run.log
    def read_run_log(self):
        path = os.path.join(self.results_dir, "run.log")
        info = {"commit": "?", "dirty": "?", "profile": "?", "ac": "?", "cpu": "?", "date": "?"}
        if os.path.exists(path):
            for line in open(path):
                line = line.strip()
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
        self.run_log = info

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
        hist_path = csv_path + ".hist.csv"
        if not os.path.exists(hist_path) and os.path.exists(hist_path + ".gz"):
            hist_path += ".gz"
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


def add_spectrum_traces(figure, row, col, seed_hists, variant, show_legend, name_suffix=""):
    """One variant's median line, min-max band and max marker on one panel."""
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
        figure.add_trace(go.Scatter(x=xs, y=mids, mode="lines", line=dict(width=2, color=colour, shape=shape),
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
                "histograms are never pooled. Below 200 ns the line is drawn as steps because the TSC moves in "
                "about 10 ns ticks. Values under 1 ns are drawn at 1 ns. Burst sizes are separate panels with their "
                "own axes.", seed_total)
            figures.add("1. Percentile spectrum", f"spectrum_{set_name}_{mix}", figure, caption)


def load_point(runset, set_name, mix, rate, burst, variant, column):
    """(min, median, max) over passes of one csv column."""
    rows = runset.rows.get((set_name, mix, rate, burst, variant), {})
    return spread([to_float(row.get(column)) for row in rows.values()])


def late_start_fraction(row, burst):
    """Fraction of arrival groups whose first message started late, from the harness's late_frac.

    The harness counts every message of a block except the first as late (it has
    already arrived when the block starts), so with bursts of N the raw late_frac
    sits at (N-1)/N even when the engine keeps up. Taking that baseline off and
    scaling by N leaves the fraction of bursts that began before the previous
    one had been finished. For burst 1 this is the raw late_frac."""
    late = to_float(row.get("late_frac"))
    size = max(burst, 1)
    return max(0.0, late * size - (size - 1.0))


def is_saturated(runset, set_name, mix, rate, burst, variant):
    """True if this (panel, variant) is past saturation: its latency is queueing, not service time."""
    rows = runset.rows.get((set_name, mix, rate, burst, variant), {})
    if set_name == "B":  # median over passes
        late = spread([late_start_fraction(row, burst) for row in rows.values()])
        backlog = spread([to_float(row.get("max_backlog")) for row in rows.values()])
        return bool((late and late[1] > LATE_FRACTION_LIMIT) or (backlog and backlog[1] > BACKLOG_LIMIT))
    if set_name == "C":  # any pass
        return any(to_float(row.get("backpressure"), 0.0) > 0 for row in rows.values())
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
                        pass_count = max(pass_count, len(runset.rows.get((set_name, mix, rates[0], burst, variant), {})))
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
                        late_points = [(rate, spread([late_start_fraction(row, burst) for row in
                                                                      runset.rows.get((set_name, mix, rate, burst, variant), {}).values()]))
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
            rows = runset.rows.get(("A", mix, 0, 0, variant), {})
            seed_total = max(seed_total, len(rows))
            colour = VARIANT_COLOUR[variant]
            label = VARIANT_LABEL[variant]
            per_message = spread([to_float(row.get("thr_med")) for row in rows.values()])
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
                values = spread([to_float(row.get(f"{kind}_mean")) for row in rows.values()])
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
            "(means, not medians, because RDTSC ticks in ~10 ns steps).", seed_total)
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
        rt16 = runset.bins.get((mix, "rt16blk"), {})
        classic = runset.bins.get((mix, "classicblk"), {})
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
                # difference under one clock tick as a tie; means do not.
                metrics = []
                if set_name == "A":
                    metrics.append(("ns/msg", lambda variant: {
                        seed: to_float(row.get("thr_med"))
                        for seed, row in runset.rows.get((set_name, mix, rate, burst, variant), {}).items()}, False))
                    # Per-type means: a mean is not quantised to the 10 ns tick the way a median is.
                    for kind in TYPE_LIST:
                        metrics.append((f"{kind} mean", lambda variant, kind=kind: {
                            seed: to_float(row.get(f"{kind}_mean"))
                            for seed, row in runset.rows.get((set_name, mix, rate, burst, variant), {}).items()}, False))
                for label, fraction, column in (("p50", 0.50, "p50"), ("p99", 0.99, "p99"), ("p99.9", 0.999, "p999")):
                    if set_name == "A":
                        metrics.append((label, lambda variant, fraction=fraction: {
                            seed: histogram.quantile(fraction)
                            for seed, histogram in runset.hist(set_name, mix, rate, burst, variant).items()}, True))
                    else:
                        metrics.append((label, lambda variant, column=column: {
                            seed: to_float(row.get(column))
                            for seed, row in runset.rows.get((set_name, mix, rate, burst, variant), {}).items()}, True))
                for label, getter, is_percentile in metrics:
                    rt16_values, classic_values = getter("rt16blk"), getter("classicblk")
                    seeds = sorted(set(rt16_values) & set(classic_values))
                    seeds = [seed for seed in seeds
                             if not math.isnan(rt16_values[seed]) and not math.isnan(classic_values[seed])
                             and (not label.endswith("mean") or (rt16_values[seed] > 0 and classic_values[seed] > 0))]
                    if not seeds:
                        continue
                    differences = [rt16_values[seed] - classic_values[seed] for seed in seeds]
                    signs = [0 if (is_percentile and abs(difference) < TICK_NS) or difference == 0
                             else (-1 if difference < 0 else 1) for difference in differences]
                    rt16_median = statistics.median(rt16_values[seed] for seed in seeds)
                    classic_median = statistics.median(classic_values[seed] for seed in seeds)
                    if saturated:
                        verdict, direction = "saturated", ""
                    elif len(seeds) < MIN_PASSES[set_name]:
                        verdict, direction = "too few passes", ""
                    elif all(sign == 0 for sign in signs):
                        verdict, direction = "tie", ""
                    elif all(sign < 0 for sign in signs):
                        verdict, direction = "holds", "rt16 lower"
                    elif all(sign > 0 for sign in signs):
                        verdict, direction = "holds", "rt16 higher"
                    else:
                        verdict, direction = "overlap", ""
                    result.append({
                        "set": set_name, "mix": mix, "rate": rate, "burst": burst, "metric": label,
                        "classic": classic_median, "rt16": rt16_median, "passes": len(seeds),
                        "delta_pct": (rt16_median / classic_median - 1.0) * 100.0 if classic_median else float("nan"),
                        "verdict": verdict, "direction": direction,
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
            rows = runset.rows.get(("A", mix, 0, 0, variant), {})
            values = spread([to_float(row.get("thr_med")) for row in rows.values()])
            if values:
                seed_total = max(seed_total, len(rows))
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
                     "dot = median over seeds, whisker = min to max. Why it matters: this per-message cost is what "
                     "sets p50 in every other chart here, so the engine that is slower per message trails at the "
                     "median whatever it does in the tail.")
    caption = caption_for("Set A throughput pass, no timer in the loop.", seed_total)
    return dict(name="highlight_cost", title="Cost per message", figure=figure, sentences=sentences, caption=caption)


def match_cost_by_sweep(runset, mix):
    """{variant: {sweep_bin: (median over seeds of the count-weighted mean ns, matches)}} from the set A bins."""
    result = {}
    for variant in ENGINE_VARIANTS:
        per_seed = runset.bins.get((mix, variant), {})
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
                          "count-weighted over order size and book depth.", max(len(runset.bins.get((mix, "rt16blk"), {}))
                                                                              for mix, _, _ in panels))
    return dict(name="highlight_sweep", title="Match cost by sweep length", figure=figure, sentences=sentences,
                caption=caption)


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
    if not counterpoint:
        sentences.append("What it shows: latency from a message's arrival tick to its completion, through a real Aeron "
                         "stream, at 10M messages/s. Why it matters: this mix has rare long sweeps, which are expensive "
                         "for classic and set its tail; if real flow looks like this, the tail is where rt16 helps.")
    else:
        sentences.append("What it shows: the same test with the large mix, where almost every match sweeps one or two "
                         "orders. Why it matters: with short sweeps rt16's node reads buy nothing, so what remains is "
                         "its higher per-message cost; this is the counterpoint to the mixed-mix chart.")
    caption = caption_for(f"Set C (Aeron), {human_rate(rate)}, burst {burst}; line = median, band = min to max over passes.",
                          seed_total)
    return dict(name=f"highlight_aeron_{mix}", title=f"Aeron percentile spectrum, {MIX_LABEL.get(mix, mix)}",
                figure=figure, sentences=sentences, caption=caption)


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
    return dict(name="highlight_far_tail", title="The far tail", figure=figure, sentences=sentences, caption=caption)


def bottom_line(runset, verdicts):
    parts = []
    cost_rows = [row for row in verdicts if row["set"] == "A" and row["metric"] == "ns/msg"]
    if cost_rows:
        deltas = [row["delta_pct"] for row in cost_rows]
        low, high = min(deltas), max(deltas)
        clear = all(row["verdict"] == "holds" for row in cost_rows)
        direction = "slower" if low > 0 else "faster" if high < 0 else "different"
        parts.append(f"rt16 is {low:.0f} to {high:.0f}% {direction} per message than classic"
                     f"{'' if clear else ' (not clear in every pass)'}, which is why its p50 trails.")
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


def build_highlights(runset, verdicts):
    items = [highlight_cost(runset, verdicts), highlight_sweep(runset, verdicts),
             highlight_aeron_spectrum(runset, verdicts, "mixed", False),
             highlight_aeron_spectrum(runset, verdicts, "large", True), highlight_far_tail(runset, verdicts)]
    items = [item for item in items if item]
    for number, item in enumerate(items, start=1):
        item["title"] = f"{number}. {item['title']}"
    return items, bottom_line(runset, verdicts)


def build_report(results_dir):
    runset = RunSet(results_dir)
    figures = Figures()
    chart_spectrum(runset, figures)
    chart_load(runset, figures)
    chart_per_type(runset, figures)
    chart_cost(runset, figures)
    chart_heatmap(runset, figures)
    chart_floor(runset, figures)
    verdicts = verdict_rows(runset)
    highlights, bottom_text = build_highlights(runset, verdicts)
    highlight_figures = Figures()
    for item in highlights:
        highlight_figures.add("Highlights", item["name"], item["figure"], item["caption"])
    stats_html, stats_markdown = stats_table(runset)

    report_dir = os.path.join(results_dir, "report")
    os.makedirs(report_dir, exist_ok=True)
    image_failures = write_images(figures, report_dir) + write_images(highlight_figures, report_dir)

    info = runset.run_log
    meta = "".join(f"<span>{label} <b>{html.escape(str(value))}</b></span>" for label, value in (
        ("commit", f"{info['commit']} ({info['dirty']})"), ("power profile", info["profile"]),
        ("AC", info["ac"]), ("CPU", info["cpu"]), ("date", info["date"]),
        ("books", ", ".join(sorted(runset.books_seen)) or "?")))
    legend = "".join(f"<span><span class='swatch' style='background:{VARIANT_COLOUR[variant]}'></span>"
                     f"{VARIANT_LABEL[variant]}</span> &nbsp; " for variant in VARIANT_ORDER)
    # Highlights come first in the page, so the plotly script is carried by the first of them.
    include_js = True
    highlight_html = []
    for item in highlights:
        div = highlight_figure_for_page(item["figure"]).to_html(
            full_html=False, include_plotlyjs="inline" if include_js else False,
            config={"displaylogo": False, "responsive": True})
        include_js = False
        highlight_html.append(
            f"<div class='card highlight'><h3>{html.escape(item['title'])}</h3>{div}"
            + "".join(f"<p>{html.escape(sentence)}</p>" for sentence in item["sentences"])
            + f"<div class='caption'>{html.escape(item['caption'])}</div></div>")
    if highlights:
        highlight_html.append(f"<div class='card bottom-line'><h3>Bottom line</h3><p>{html.escape(bottom_text)}</p></div>")
    sections = []
    current = None
    for section, name, figure, caption in figures.items:
        if section != current:
            sections.append(f"<h2 id='{re.sub(r'[^a-z0-9]+', '-', section.lower())}'>{html.escape(section)}</h2>")
            current = section
        div = figure.to_html(full_html=False, include_plotlyjs="inline" if include_js else False,
                             config={"displaylogo": False, "responsive": True})
        include_js = False
        sections.append(f"<div class='card'>{div}<div class='caption'>{html.escape(caption)}</div></div>")
    if stats_html:
        sections.append("<h2 id='7-stats'>7. Engine counters</h2><div class='card'>"
                        "<p class='note'>Separate untimed run (set D, stats=1, compact cores): the counters are "
                        "not a latency measurement and nothing above uses this run.</p>" + stats_html +
                        f"<div class='caption'>{html.escape(caption_for('Counters from a second pass over the workload: warm-up message by message, the timed part through process() in blocks.', 1))}</div></div>")
    refused_html = ""
    if runset.refused:
        refused_html = ("<h2>Refused rows</h2><div class='card'><ul>" +
                        "".join(f"<li>{html.escape(name)}: {html.escape(reason)}</li>" for name, reason in runset.refused) +
                        "</ul></div>")
    failure_html = ""
    if image_failures:
        failure_html = ("<p class='note'>PNG/SVG export failed (" +
                        html.escape("; ".join(f"{name}: {reason}" for name, reason in image_failures)) + ").</p>")
    clamp_note = ""
    if runset.clamped_samples:
        clamp_note = ("<p class='note'>Aeron completion stamps that came out before their arrival tick were recorded as "
                      f"0 ticks: {runset.clamped_total:.0f} of {runset.clamped_samples:.0f} samples in the accepted rows "
                      f"(worst {runset.worst_negative:.0f} ticks early). An Aeron row with more than "
                      f"{CLAMP_REFUSE_FRACTION:.1%} clamped is refused.</p>")
    extra_note = ""
    if "SMOKE" in info.get("extra", ""):
        extra_note = "<p class='note'>This is smoke-test data (small, untimed). The numbers are meaningless.</p>"
    page = f"""<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Latency run set report</title><style>{PAGE_STYLE}</style></head>
<body><main>
<h1>Latency run set: rt16 vs classic</h1>
<div class="meta">{meta}</div>
<div class="meta">{legend}</div>
{"<h2 id='highlights'>Highlights</h2>" + "".join(highlight_html) if highlights else ""}
<h2 id="terms">Terms</h2>
<div class="card"><dl class="terms">{"".join(f"<dt>{html.escape(term)}</dt><dd>{html.escape(meaning)}</dd>" for term, meaning in TERMS)}</dl></div>
{extra_note}{clamp_note}{failure_html}
<nav>{"".join(f"<a href='#{re.sub(r'[^a-z0-9]+', '-', section.lower())}'>{html.escape(section)}</a>" for section in dict.fromkeys(item[0] for item in figures.items))}</nav>
<h2 id="verdicts">Verdicts</h2>
<div class="card">
<p class="caption">rt16 against classic on each key metric: median over passes. "holds" only if rt16 is lower in every
pass, or higher in every pass (paired by seed); otherwise "overlap". Percentile differences under one clock tick
(10 ns) count as ties ("tie" if every pass is one). Needs at least 3 passes (5 for Aeron), else "too few passes";
panels past saturation are labelled "saturated" and never "holds".
Machine: {html.escape(MACHINE)}.</p>
{verdict_table_html(verdicts)}</div>
{"".join(sections)}
{refused_html}
</main></body></html>"""
    with open(os.path.join(report_dir, "index.html"), "w") as handle:
        handle.write(page)

    summary = [f"# Latency run set summary", "",
               f"commit {info['commit']} ({info['dirty']}), profile {info['profile']}, AC {info['ac']}, "
               f"CPU {info['cpu']}, date {info['date']}", f"Machine: {MACHINE}.", ""]
    if "SMOKE" in info.get("extra", ""):
        summary += ["**Smoke-test data: small and untimed, the numbers are meaningless.**", ""]
    if highlights:
        summary += ["## Highlights", ""]
        for item in highlights:
            summary += [f"### {item['title']}", "", f"![{item['title']}](png/{item['name']}.png)", ""] + \
                       [sentence + "\n" for sentence in item["sentences"]]
        summary += ["### Bottom line", "", bottom_text, ""]
    summary += ["## Terms", ""] + [f"- **{term}**: {meaning}" for term, meaning in TERMS] + [""]
    summary += ["## Verdicts", "",
                'rt16 vs classic, median over passes; "holds" only if the sign of the difference is the same in every pass (ties under 10 ns for percentiles, at least 3 passes, 5 for Aeron, saturated panels excluded).',
                "", verdict_table_markdown(verdicts), ""]
    if stats_markdown:
        summary += ["## Engine counters (separate untimed run, not a timing)", "", stats_markdown, ""]
    summary += ["## Charts", ""] + [f"- [{name}](png/{name}.png) ({section})" for section, name, _, _ in figures.items] + [""]
    if runset.refused:
        summary += ["## Refused rows", ""] + [f"- {name}: {reason}" for name, reason in runset.refused] + [""]
    with open(os.path.join(report_dir, "summary.md"), "w") as handle:
        handle.write("\n".join(summary))
    print(f"wrote {report_dir}: {len(figures.items)} charts, {len(verdicts)} verdict rows"
          f"{', image export FAILED' if image_failures else ''}")
    return 0


def main(argv):
    if len(argv) != 2:
        print(__doc__)
        return 2
    return build_report(argv[1])


if __name__ == "__main__":
    sys.exit(main(sys.argv))
