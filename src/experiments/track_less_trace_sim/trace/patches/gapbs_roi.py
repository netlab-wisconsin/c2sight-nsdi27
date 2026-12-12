#!/usr/bin/env python3
"""gapbs_roi.py -- put the TLT ROI markers around one kernel trial in GAPBS.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 8 Step 1.

src/benchmark.h holds the trial loop that every GAPBS kernel driver runs.  The
single `auto result = kernel(g);` line inside that loop IS one trial, so a
marker pair around it makes the ROI exactly one kernel run: no graph load, no
verification, no timer bookkeeping.

Idempotent: a benchmark.h that already carries a marker is left untouched, so
the script can be re-run over an existing checkout.  A missing or duplicated
anchor is a loud failure, never a silent no-op.

Usage: gapbs_roi.py <in benchmark.h> <out benchmark.h>   (in == out is fine)
"""
import sys

if len(sys.argv) != 3:
    sys.exit(f"usage: {sys.argv[0]} <src/benchmark.h> <out benchmark.h>")
src, out = sys.argv[1:3]

with open(src) as f:
    t = f.read()

if "TLT_ROI_BEGIN" in t:
    print(f"gapbs_roi: {src} already patched, nothing to do")
    sys.exit(0)

anchor = "    auto result = kernel(g);\n"
n = t.count(anchor)
if n != 1:
    sys.exit(f"gapbs_roi: anchor {anchor!r} found {n} times, expected 1")

t = t.replace(anchor, "    TLT_ROI_BEGIN();\n" + anchor + "    TLT_ROI_END();\n")
t = '#include "tlt_marker.h"\n' + t

with open(out, "w") as f:
    f.write(t)
print(f"gapbs_roi: markers inserted around the kernel(g) trial -> {out}")
