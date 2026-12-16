#!/usr/bin/env bash
# Copyright (c) 2026 Matt Varendorff. All rights reserved.
# Turns the HTML report into one PDF that reads well on a phone.
#
# Usage: scripts/report_pdf.sh [REPORT_DIR]   (default results/latency_local/report)
# Writes REPORT_DIR/report.pdf: the front page first, then each linked page in reading order.
#
# Each page is printed by headless Chrome (the copy Kaleido already uses for chart images),
# after its Plotly charts have drawn. A narrow page size (A5 portrait) is injected into a
# scratch copy of each page so the text stays readable on a phone without zooming; the report
# itself is not changed. pdfunite joins the pages.
set -euo pipefail

report_dir=${1:-results/latency_local/report}
pages=(index replay replay_verdicts synthetic_inprocess synthetic_aeron counters terms)

chrome=${CHROME:-$HOME/.local/share/choreographer/deps/chrome-linux64/chrome}
if [[ ! -x $chrome ]]; then
    echo "no Chrome at $chrome (set CHROME=...); kaleido_get_chrome installs one" >&2
    exit 1
fi
command -v pdfunite >/dev/null || { echo "pdfunite not found (poppler-utils)" >&2; exit 1; }

scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
# The copy keeps the relative paths (plotly.min.js, svg/, png/) the pages load.
cp -r "$report_dir"/. "$scratch"/

print_style='<style>@page { size: 148mm 210mm; margin: 8mm; }
body { max-width: none !important; } .js-plotly-plot, figure { break-inside: avoid; }
div:has(> table) { overflow: visible !important; }
table { font-size: 6.5pt !important; width: 100% !important; } th, td { padding: 2px 3px !important; }
tr { break-inside: avoid; }</style>'

printed=()
for page in "${pages[@]}"; do
    source_page="$scratch/$page.html"
    [[ -f $source_page ]] || { echo "skipping missing $page.html" >&2; continue; }
    python3 - "$source_page" "$print_style" <<'EOF'
import sys
path, style = sys.argv[1], sys.argv[2]
text = open(path, encoding="utf-8").read()
open(path, "w", encoding="utf-8").write(text.replace("</head>", style + "</head>", 1))
EOF
    "$chrome" --headless=new --no-sandbox --disable-gpu --hide-scrollbars \
        --run-all-compositor-stages-before-draw --virtual-time-budget=20000 \
        --no-pdf-header-footer --print-to-pdf="$scratch/$page.pdf" \
        "file://$source_page" 2>/dev/null
    printed+=("$scratch/$page.pdf")
done

pdfunite "${printed[@]}" "$report_dir/report.pdf"
echo "wrote $report_dir/report.pdf ($(du -h "$report_dir/report.pdf" | cut -f1), ${#printed[@]} pages of HTML)"
