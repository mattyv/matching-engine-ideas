#!/usr/bin/env python3
"""Removes what the Rust dialect cannot carry from a proved crate's source: `requires` and `ensures` clauses, the ghost field of a
struct, `ghost { ... };` lines, `use core::marker::Model;` and `impl ... Model for ... { ... }` blocks. What is left is the code
that runs, which the checked build compiles with #![dialect(Rust)]. Usage: strip_contracts.py FILE... (rewrites in place)."""
import re
import sys


def matching_brace(text, open_at):
    depth = 0
    for at in range(open_at, len(text)):
        if text[at] == "{":
            depth += 1
        elif text[at] == "}":
            depth -= 1
            if depth == 0:
                return at
    raise SystemExit("unbalanced braces")


def strip(text):
    # `requires { ... }`, `requires name { ... }`, `ensures { ... }` (a clause may span lines)
    out = []
    at = 0
    clause = re.compile(r"^[ \t]*(requires|ensures)\b[^{\n]*\{", re.M)
    while True:
        found = clause.search(text, at)
        if not found:
            out.append(text[at:])
            break
        out.append(text[at:found.start()])
        end = matching_brace(text, found.end() - 1)
        at = end + 1
        if text[at:at + 1] == "\n":
            at += 1
    text = "".join(out)
    text = re.sub(r"^[ \t]*ghost \w+: \{.*\},?\n", "", text, flags=re.M)
    text = re.sub(r"^[ \t]*ghost \{.*\};\n", "", text, flags=re.M)
    text = re.sub(r"^use core::marker::Model;\n\n?", "", text, flags=re.M)
    while True:
        found = re.search(r"^impl<[^\n]*> Model for [^\n]*\{\n", text, re.M)
        if not found:
            break
        end = matching_brace(text, found.end() - 2)
        text = text[:found.start()] + text[end + 1:].lstrip("\n")
    return text


for path in sys.argv[1:]:
    with open(path) as handle:
        source = handle.read()
    with open(path, "w") as handle:
        handle.write(strip(source))
