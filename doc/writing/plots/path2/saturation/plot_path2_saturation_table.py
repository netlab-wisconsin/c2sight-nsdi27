#!/usr/bin/env python3
"""P2 saturation, the PAPER cut: host curves in the left box, the device table
beside it -- Path 1's cut (plot_path1_saturation_table.py), redrawn for Path 2
on 2026-09-18.

This is a thin entry point: it hands Path 2 to the shared engine
`plot_saturation_tables.draw()`, which draws the table with
`saturation_payload_table.py`.  The key sits in a strip above the box
(PLOT_STYLE.md s5c): no inset shape clears at the family size beside the
table.  `plot_path2_saturation.py` draws the other cut (device as rules in
the box, `*_devrules.*`) and owns the loaders, palette and PATHS.

Data:    data/host_selfload.csv, data/device_op_saturation.csv,
         data/partial_write_saturation.csv
Output:  path2_bw_saturation.{pdf,png}, ../../saturation_table_report.json
Run:     python3 plot_path2_saturation_table.py [--path 4]
"""

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))   # doc/writing/plots
import plot_saturation_tables as tables                     # noqa: E402


def draw(key="2", out_stem=None):
    """Render Path 2 (or its twin Path 4).  @out_stem is for layout trials
    only -- never the published name."""
    report = tables.draw(key, tables.profiles()[key], out_stem=out_stem)
    if out_stem is None:
        tables.write_report([report])
    return report


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--path", choices=("2", "4"), default="2")
    draw(ap.parse_args().path)
