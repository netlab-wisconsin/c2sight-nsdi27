#!/usr/bin/env python3
"""Path 4 breakdown, the PAPER cut: breakdown_resid_p4 as vertical stacks of
breakdown_resid_p1's five device requests.  The drawing lives in
breakdown/render_far_vertical.py (shared with Path 3); this script owns
the outputs beside it.

Run:     python3 render_p4_breakdown.py (from any directory)
"""
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]/"breakdown"))
import render_far_vertical  # noqa: E402

if __name__ == "__main__":
    render_far_vertical.main(4, HERE)
