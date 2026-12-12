#!/usr/bin/env python3
"""stream_roi.py -- insert the TLT ROI markers into STREAM 5.10 stream.c.

Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 8 Step 1.

Three variants, all placed strictly INSIDE the mysecond() timer calls, so no
timer call brackets the ROI from outside:

  copy  : around the Copy loop             (between the two times[0][k] lines)
  triad : around the Triad loop            (between the two times[3][k] lines)
  iter  : one whole Copy..Triad iteration  (times[0][k] start .. times[3][k] stop)

`copy` and `triad` hold one kernel and nothing else -- no timer call, no
gettimeofday syscall.  `iter` is different by construction: it spans four
kernels, so the six mysecond() calls at the three kernel boundaries fall INSIDE
its ROI.  That is intended and pre-registered (section 0.9 expects
`syscalls_in_roi` to hold only 96/228 and at most 8 of them); those calls are
what gate G-T2's SYS_OK allow-list exists for.

The anchors are the literal source lines of STREAM 5.10, tab-indented.  If the
downloaded stream.c differs, this script exits non-zero and prints the anchor it
could not find exactly once -- it never silently patches nothing.

Usage: stream_roi.py <stream.c> <copy|triad|iter> <out.c>
"""
import sys

VARIANTS = ("copy", "triad", "iter")

if len(sys.argv) != 4 or sys.argv[2] not in VARIANTS:
    sys.exit(f"usage: {sys.argv[0]} <stream.c> <{'|'.join(VARIANTS)}> <out.c>")
src, variant, out = sys.argv[1:4]

with open(src) as f:
    t = f.read()


def once(anchor):
    n = t.count(anchor)
    if n != 1:
        sys.exit(f"stream_roi: anchor {anchor!r} found {n} times, expected 1")


BEGIN0, END0 = "\ttimes[0][k] = mysecond();\n", "\ttimes[0][k] = mysecond() - times[0][k];\n"
BEGIN3, END3 = "\ttimes[3][k] = mysecond();\n", "\ttimes[3][k] = mysecond() - times[3][k];\n"
for a in (BEGIN0, END0, BEGIN3, END3):
    once(a)

b, e = {"copy": (BEGIN0, END0), "triad": (BEGIN3, END3), "iter": (BEGIN0, END3)}[variant]
t = t.replace(b, b + "\tTLT_ROI_BEGIN();\n").replace(e, "\tTLT_ROI_END();\n" + e)
t = '#include "tlt_marker.h"\n' + t

# Safety net: the two replacements above must each have fired exactly once.
for macro, want in (("TLT_ROI_BEGIN();", 1), ("TLT_ROI_END();", 1)):
    n = t.count(macro)
    if n != want:
        sys.exit(f"stream_roi: {macro} appears {n} times in the output, expected {want}")

with open(out, "w") as f:
    f.write(t)
print(f"stream_roi: {src} + {variant} markers -> {out}")
