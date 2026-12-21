#!/usr/bin/env python3
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
"""Merges the line coverage of several runs of the header tests and gates it.

Input: for each mode (a build of the fuzz test, such as normal or forced AVX2) a directory holding
one `<header>.hpp.cov.txt` per header (a `/` in the header name becomes `_`), each the output of `llvm-cov show` for that header. A line
counts as never executed when at least one mode instrumented it and no mode ran it. Two builds can
differ: the AVX-512 node operations exist only in the normal build, the AVX2 ones only in the
forced build, and each is judged from the build that has it.

Output, in the record directory (tracked, so a change in coverage shows up in a diff):
  uncovered_<header>.txt  one `line: source text` per never-executed line, no counts
  summary.txt             per header: lines instrumented, never executed, percent

A report with no instrumented line, in any one mode, is also a failure.

Gate: every never-executed line must be listed in accepted.md, matched by its source text (white
space squeezed, a trailing `...` in an entry matches any line starting with the entry), never by
line number. An entry accepts at most as many lines as its count: one, unless it is written
``- `text` x3 -- reason``. So a second unexecuted `break;` somewhere else is not excused by the
entry written for the first. An entry that does not accept exactly its count of lines is itself a
failure (it would wait there to excuse a future line). Lines with no letters or digits, and a bare `else`, are
ignored: they only close or open a block whose real lines are judged.

The gate also fails when its input is missing: a mode with no report for a header (or an empty
one), or a header with no instrumented line in any mode (a wrong path, a failed llvm-cov, a build
without coverage). Without that, no data would read as 100% covered.

Exit status 1 if a line is neither covered nor accepted, or the input is missing, or an entry is
not used exactly as many times as its count (fewer is as much a failure as more: an entry
written for three lines must not excuse a different line once one of the three is gone).

Usage: coverage_gate.py RECORD_DIR ACCEPTED_MD HEADER[,HEADER...] MODE_DIR [MODE_DIR ...]
"""
import re
import sys
from pathlib import Path

NOISE = re.compile(r"^(?:[^A-Za-z0-9]*|\}?\s*else\s*\{?)$")


def squeeze(text):
    return " ".join(text.split())


def parse_cov_line(raw):
    """Read the llvm-cov line number, count and source text for a counted source line."""
    parts = raw.split("|", 2)
    if len(parts) != 3 or not parts[0].strip().isdigit():
        return None
    line, count, text = int(parts[0]), parts[1].strip(), parts[2]
    source = text.strip()
    if not count or not source or source.startswith("//"):
        return None  # not instrumented in this build, or a blank or comment line
    return line, count, text


def read_modes(header, mode_dirs, missing):
    """Returns {line: (text, executed_in_any_mode)} over the lines any mode instrumented."""
    merged = {}
    for mode_dir in mode_dirs:
        path = Path(mode_dir) / f"{header.replace('/', '_')}.hpp.cov.txt"
        if not path.exists() or path.stat().st_size == 0:
            missing.append(f"{header}.hpp: no coverage report in {mode_dir}")
            continue
        instrumented_here = 0
        for raw in path.read_text(errors="replace").splitlines():
            parsed = parse_cov_line(raw)
            if parsed is None:
                continue
            line, count, text = parsed
            instrumented_here += 1
            executed = count != "0"
            previous = merged.get(line)
            merged[line] = (text, executed or (previous is not None and previous[1]))
        if instrumented_here == 0:
            # A report with text but no counted line (an error message, a cut-off file): the
            # other mode's data would hide that this mode's own lines are missing from the gate.
            missing.append(f"{header}.hpp: no instrumented line in the report of {mode_dir}")
    return merged


def read_accepted(path):
    """Returns {header: [(text, is_prefix, count, reason)]} from the `## header` sections."""
    accepted, header = {}, None
    for raw in Path(path).read_text().splitlines():
        heading = re.match(r"^##\s+(\S+?)(?:\.hpp)?\s*$", raw)
        if heading:
            header = heading.group(1)
            accepted.setdefault(header, [])
            continue
        entry = re.match(r"^- `(.*?)`(?:\s+x(\d+))?\s+--\s+(.+)$", raw)
        if entry and header:
            text = squeeze(entry.group(1))
            prefix = text.endswith("...")
            accepted[header].append((text[:-3].rstrip() if prefix else text, prefix,
                                     int(entry.group(2) or 1), entry.group(3)))
    return accepted


def main():
    record_dir, accepted_path, headers = Path(sys.argv[1]), sys.argv[2], sys.argv[3].split(",")
    mode_dirs = sys.argv[4:]
    record_dir.mkdir(parents=True, exist_ok=True)
    accepted = read_accepted(accepted_path)
    summary = [f"{'header':<16}{'instrumented':>14}{'never executed':>16}{'covered %':>11}"]
    failures, used, missing = [], {}, []
    for header in headers:
        lines = read_modes(header, mode_dirs, missing)
        if not lines:
            missing.append(f"{header}.hpp: no instrumented line in any mode")
        never = sorted(line for line, (_, executed) in lines.items() if not executed)
        (record_dir / f"uncovered_{header.replace('/', '_')}.txt").write_text(
            "".join(f"{line}: {squeeze(lines[line][0])}\n" for line in never))
        percent = 100.0 * (len(lines) - len(never)) / len(lines) if lines else 100.0
        summary.append(f"{header + '.hpp':<16}{len(lines):>14}{len(never):>16}{percent:>10.1f}%")
        for line in never:
            text = squeeze(lines[line][0])
            if NOISE.match(text):
                continue
            hit = next((index for index, (entry, prefix, count, _) in enumerate(accepted.get(header, []))
                        if (text.startswith(entry) if prefix else text == entry)
                        and used.get((header, index), 0) < count), None)
            if hit is None:
                failures.append(f"{header}.hpp:{line}: {text}")
            else:
                used[(header, hit)] = used.get((header, hit), 0) + 1
    (record_dir / "summary.txt").write_text("\n".join(summary) + "\n")
    print("\n".join(summary))
    unused = []
    for header, entries in accepted.items():
        for index, (entry, _, count, _) in enumerate(entries):
            times = used.get((header, index), 0)
            if times != count:
                unused.append(f"{header}.hpp: accepted entry `{entry}` is written for {count} line(s) "
                              f"but matches {times} (fix the count or delete it)")
    status = 0
    if missing:
        print(f"{len(missing)} missing coverage input(s):")
        print("\n".join("  " + item for item in missing))
        status = 1
    if unused:
        print(f"{len(unused)} accepted entr(y/ies) not used exactly as often as written (fix the count or delete them):")
        print("\n".join("  " + item for item in unused))
        status = 1
    if failures:
        print(f"{len(failures)} never-executed line(s) not covered and not (or no longer) in {accepted_path}:")
        print("\n".join("  " + failure for failure in failures))
        status = 1
    return status


sys.exit(main())
