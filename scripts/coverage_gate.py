#!/usr/bin/env python3
"""Merges the line coverage of several runs of the header tests and gates it.

Input: for each mode (a build of the fuzz test, such as normal or forced AVX2) a directory holding
one `<header>.hpp.cov.txt` per header (a `/` in the header name becomes `_`), each the output of `llvm-cov show` for that header. A line
counts as never executed when at least one mode instrumented it and no mode ran it. Two builds can
differ: the AVX-512 node operations exist only in the normal build, the AVX2 ones only in the
forced build, and each is judged from the build that has it.

Output, in the record directory (tracked, so a change in coverage shows up in a diff):
  uncovered_<header>.txt  one `line: source text` per never-executed line, no counts
  summary.txt             per header: lines instrumented, never executed, percent

Gate: every never-executed line must be listed in accepted.md, matched by its source text (white
space squeezed, a trailing `...` in an entry matches any line starting with the entry), never by
line number. Lines with no letters or digits, and a bare `else`, are ignored: they only close or
open a block whose real lines are judged. Exit status 1 if a line is neither covered nor accepted.

Usage: coverage_gate.py RECORD_DIR ACCEPTED_MD HEADER[,HEADER...] MODE_DIR [MODE_DIR ...]
"""
import re
import sys
from pathlib import Path

NOISE = re.compile(r"^(?:[^A-Za-z0-9]*|\}?\s*else\s*\{?)$")


def squeeze(text):
    return " ".join(text.split())


def read_modes(header, mode_dirs):
    """Returns {line: (text, executed_in_any_mode)} over the lines any mode instrumented."""
    merged = {}
    for mode_dir in mode_dirs:
        path = Path(mode_dir) / f"{header.replace('/', '_')}.hpp.cov.txt"
        if not path.exists() or path.stat().st_size == 0:
            continue
        for raw in path.read_text(errors="replace").splitlines():
            parts = raw.split("|", 2)
            if len(parts) != 3 or not parts[0].strip().isdigit():
                continue
            line, count, text = int(parts[0]), parts[1].strip(), parts[2]
            if count == "" or text.strip() == "" or text.strip().startswith("//"):
                continue  # not instrumented in this build, or a blank or comment line
            executed = count != "0"
            previous = merged.get(line)
            merged[line] = (text, executed or (previous is not None and previous[1]))
    return merged


def read_accepted(path):
    """Returns {header: [(text, is_prefix, reason)]} from the `## header` sections."""
    accepted, header = {}, None
    for raw in Path(path).read_text().splitlines():
        heading = re.match(r"^##\s+(\S+?)(?:\.hpp)?\s*$", raw)
        if heading:
            header = heading.group(1)
            accepted.setdefault(header, [])
            continue
        entry = re.match(r"^- `(.*?)`\s+--\s+(.+)$", raw)
        if entry and header:
            text = squeeze(entry.group(1))
            prefix = text.endswith("...")
            accepted[header].append((text[:-3].rstrip() if prefix else text, prefix, entry.group(2)))
    return accepted


def main():
    record_dir, accepted_path, headers = Path(sys.argv[1]), sys.argv[2], sys.argv[3].split(",")
    mode_dirs = sys.argv[4:]
    record_dir.mkdir(parents=True, exist_ok=True)
    accepted = read_accepted(accepted_path)
    summary = [f"{'header':<16}{'instrumented':>14}{'never executed':>16}{'covered %':>11}"]
    failures, used = [], set()
    for header in headers:
        lines = read_modes(header, mode_dirs)
        never = sorted(line for line, (_, executed) in lines.items() if not executed)
        (record_dir / f"uncovered_{header.replace('/', '_')}.txt").write_text(
            "".join(f"{line}: {squeeze(lines[line][0])}\n" for line in never))
        percent = 100.0 * (len(lines) - len(never)) / len(lines) if lines else 100.0
        summary.append(f"{header + '.hpp':<16}{len(lines):>14}{len(never):>16}{percent:>10.1f}%")
        for line in never:
            text = squeeze(lines[line][0])
            if NOISE.match(text):
                continue
            hit = next((index for index, (entry, prefix, _) in enumerate(accepted.get(header, []))
                        if (text.startswith(entry) if prefix else text == entry)), None)
            if hit is None:
                failures.append(f"{header}.hpp:{line}: {text}")
            else:
                used.add((header, hit))
    (record_dir / "summary.txt").write_text("\n".join(summary) + "\n")
    print("\n".join(summary))
    for header, entries in accepted.items():
        for index, (entry, _, _) in enumerate(entries):
            if (header, index) not in used:
                print(f"NOTE: accepted entry matches no uncovered line in {header}.hpp: `{entry}`")
    if failures:
        print(f"{len(failures)} never-executed line(s) not covered and not in {accepted_path}:")
        print("\n".join("  " + failure for failure in failures))
        return 1
    return 0


sys.exit(main())
