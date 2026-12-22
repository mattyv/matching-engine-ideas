#!/usr/bin/env python3
"""Erase the proof declarations from the engine's checked copy.

Usage: strip_contracts.py FILE... (rewrites in place).
"""
import re
import sys


PROOF_BLOCK = re.compile(
    r"^[ \t]*(?:"
    r"(?P<clause>requires|ensures)\b[^{\n]*"
    r"|ghost\b[^{\n]*"
    r"|impl(?:<[^{}]*?>)?\s+Model for [^{]*"
    r")\{",
    re.M,
)
PROOF_LINE = re.compile(
    r"^[ \t]*(?:use (?:core|std)::marker::Model;|#!\[total\]|#\[partial\])[ \t]*\n",
    re.M,
)
BLOCK_END = re.compile(r"(?P<punctuation>[,;])?[ \t]*\n?")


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
    # In these sources, proof blocks start on their own lines and may span several lines.
    out = []
    at = 0
    while True:
        found = PROOF_BLOCK.search(text, at)
        if not found:
            out.append(text[at:])
            break
        out.append(text[at:found.start()])
        end = matching_brace(text, found.end() - 1)
        suffix = BLOCK_END.match(text, end + 1)
        if found.group("clause") and suffix.group("punctuation") == ";":
            # Keep the terminator of a trait method with no body.
            out.append(";\n")
        at = suffix.end()
    return PROOF_LINE.sub("", "".join(out))


for path in sys.argv[1:]:
    with open(path) as handle:
        source = handle.read()
    with open(path, "w") as handle:
        handle.write(strip(source))
