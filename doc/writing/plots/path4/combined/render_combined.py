#!/usr/bin/env python3
"""Compose the published three-panel Path 4 / RSF figure from original vector PDFs."""
from io import BytesIO
import hashlib
import json
from pathlib import Path
import subprocess
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from pypdf import PdfReader, PdfWriter, Transformation

HERE = Path(__file__).resolve().parent
PLOTS = HERE.parents[1]
sys.path.insert(0, str(PLOTS))
import paperstyle as style

W, H = 13.47, 8.23
STEM = HERE / "path4_rsf"
CHECK_NAME = "composition_checks.json"
PANELS = [
    ("a", "path1/queue_bar/selfload_pair_path4.pdf", .135, 4.65),
    ("b", "mod_rsf/ws_bwlat/rsf_bw_lat.pdf", 0, .52),
    ("c", "mod_rsf/ws_bwlat/rsf_ws_bw_lat_b_p95.pdf", 6.87, .52),
]


def main():
    style.apply_design_rc()
    fig = plt.figure(figsize=(W, H))
    labels = [
        (W / 2, 4.30, "(a) Latency under self-load and queueing breakdowns."),
        (3.3, .17, "(b) Lat./BW varying working set."),
        (10.17, .17, "(c) P95 growth varying BW load."),
    ]
    for x, y, text in labels:
        fig.text(x / W, y / H, text, ha="center", va="center", fontsize=22,
                 fontfamily="DejaVu Serif", fontweight="bold")
    fig.canvas.draw()
    overflow = style.ink_overflow(fig)
    assert not overflow, overflow
    buffer = BytesIO()
    fig.savefig(buffer, format="pdf")
    plt.close(fig)
    buffer.seek(0)
    page = PdfReader(buffer).pages[0]
    sources = []
    for label, relative, x, y in PANELS:
        path = PLOTS / relative
        source = PdfReader(path)
        assert len(source.pages) == 1, relative
        panel = source.pages[0]
        w, h = float(panel.mediabox.width) / 72, float(panel.mediabox.height) / 72
        assert 0 <= x and 0 <= y and x + w <= W and y + h <= H, relative
        # Translation only: preserve the original vector drawing at 1:1 size.
        page.merge_transformed_page(panel, Transformation().translate(x * 72, y * 72))
        sources.append(dict(panel=label, source=relative, size_in=[w, h],
                            position_in=[x, y], scale=1,
                            sha256=hashlib.sha256(path.read_bytes()).hexdigest()))
    writer = PdfWriter()
    writer.add_page(page)
    writer.add_metadata({"/Title": "Path 4 and RSF: three-panel figure"})
    with STEM.with_suffix(".pdf").open("wb") as out:
        writer.write(out)
    result = PdfReader(STEM.with_suffix(".pdf"))
    assert len(result.pages) == 1
    text = result.pages[0].extract_text()
    for label in ("(a)", "(b)", "(c)"):
        assert text.count(label) == 1, label
    assert "(d)" not in text and "(e)" not in text
    subprocess.run(["pdftoppm", "-singlefile", "-png", "-r", "160",
                    str(STEM.with_suffix(".pdf")), str(STEM)], check=True)
    (HERE / CHECK_NAME).write_text(json.dumps(dict(
        canvas_in=[W, H], panel_count=3, sources=sources,
        label_ink_overflow=overflow, panel_bounds_checked=True), indent=2) + "\n")
    print(f"Wrote {STEM}.pdf/.png; three original vector panels at 1:1 scale")


if __name__ == "__main__":
    main()
