#!/usr/bin/env python3
"""P1 saturation, the PAPER cut: host curves in the left box, the device table
beside it.

This is a thin entry point: it hands Path 1 to the shared engine
`plot_saturation_tables.draw()`, which draws the table with
`saturation_payload_table.py`.  `plot_path1_saturation.py` draws the other cut
(device as rules in the box, `*_devrules.*`).

Data:    data/host_curves*.csv, data/device_op_saturation.csv,
         data/partial_write_saturation.csv
Output:  path1_bw_saturation.{pdf,png}, ../../saturation_table_report.json
Run:     python3 plot_path1_saturation_table.py [C1]
"""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))   # doc/writing/plots
import plot_saturation_tables as tables                     # noqa: E402


def draw(out_stem=None):
    """Render Path 1. @out_stem is for layout trials only -- never the
    published name."""
    report = tables.draw("1", tables.profiles()["1"], out_stem=out_stem)
    if out_stem is None:
        tables.write_report([report])
    return report


if __name__ == "__main__":
    draw()
