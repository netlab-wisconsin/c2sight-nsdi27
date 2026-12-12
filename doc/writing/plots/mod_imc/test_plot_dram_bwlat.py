"""Pin the `dram_bwlat` figure set to its frozen data and to the style rules.

What this catches, and why each is the check that matters:

  the frozen data still says what the prose says
      caption.md and writing.tex quote the four unloaded baselines and the
      eight top-rung numbers. A re-extraction from a different run would move
      them silently; here they are asserted against data/.
  the figure draws every point it has, and no others
      dram_bwlat_preview_points.csv is derived from the summary on the same
      pass that draws the canvas. If the two ever disagree, the table is
      describing a figure that was not drawn.
  the vocabulary the design spec froze
      `SS`/`SD`/`DS`/`DD` must appear nowhere a reader can see, and `Same` must
      never stand without `IMC` -- the sibling experiment uses the same two
      English words for a CHA relation.
  the two style rules that are silent when broken
      a PDF whose page is not 117.648 x 93.6 pts is being rescaled by LaTeX,
      and a Type 3 font is a USENIX reject. Both are checked on the real files
      when the tools are present, and skipped (not passed) when they are not.

pytest only. Drawing is NOT re-run here: matplotlib must not become a test
dependency, so the tests read what plot_dram_bwlat.py already wrote.
"""

import csv
import json
import math
import pathlib
import re
import shutil
import subprocess

import pytest

HERE = pathlib.Path(__file__).resolve().parent
DATA = HERE / "data"
POINTS = HERE / "dram_bwlat_preview_points.csv"

PANELS = ["IntraC", "InterC", "InterD", "InterC/D"]
ARMS = ["Same IMC", "Different IMC"]
RUNGS = ["parked", "0.10", "0.25", "0.50", "0.70", "0.85", "0.95"]

# caption.md and writing.tex quote these. If a re-extraction moves one, the
# prose is wrong and this test is what says so.
UNLOADED_NS = {"IntraC": 99.0, "InterC": 156.8, "InterD": 397.5,
               "InterC/D": 450.0}
TOP_SAME_NS = {"IntraC": 172.6, "InterC": 212.1, "InterD": 130.0,
               "InterC/D": 77.5}
TOP_DIFF_NS = {"IntraC": 6.5, "InterC": 0.05, "InterD": -3.8, "InterC/D": -1.3}

# The combined figure is on the 6.6 x 3.55 in DESIGN canvas (ws_residency's),
# NOT at print size: it is included at \columnwidth and LaTeX shrinks it by
# 3.335/6.6 = 0.5053, which is why its type and ink are drawn at ~2x.
PDF_PAGE_COMBINED = "475.2 x 255.6 pts"  # 6.6 x 3.55 in, the design canvas

# The registered per-path hues (../PLOT_STYLE.md section C2). They are shared with
# ws_residency and path1_bw_saturation, so a change here is a change to three
# figures at once and must go through PLOT_STYLE.md Part B first.
PATH_HUES = {"IntraC": "#236292", "InterC": "#924239",
             "InterD": "#468f63", "InterCD": "#bd8a20"}

# One FPGA clock at 400 MHz. A device reading can only move in steps of this,
# so a device panel's "flat" band cannot be tighter than a few of them: InterD's
# parked rung reads -2.50 ns (one cycle) and its worst rung -5.00 ns (two), and
# calling that an excursion would be calling the instrument's resolution a
# result. The host panels are TSC-timed and get no such floor.
DEV_CYCLE_NS = 2.5
DEV_PANELS = ("InterD", "InterC/D")


def points():
    with open(POINTS, newline="") as f:
        return list(csv.DictReader(f))


def summary():
    with open(DATA / "summary_dram_bwlat.csv", newline="") as f:
        return list(csv.DictReader(f))


def test_the_frozen_run_is_the_one_the_prose_names():
    prov = json.load(open(DATA / "provenance.json"))
    assert prov["run"] == "log/dram_bwlat/formal_20260828_053332"
    assert prov["counts"]["admitted_ladder_cells"] == 155
    assert prov["counts"]["summary_rows"] == 56
    # The construction the caption describes.
    m = prov["manifest"]
    assert m["imc_box_m"] == 2 and m["imc_box_d_resolved"] == 0
    assert m["common_cha_n_s0"] == 16 and m["common_cha_n_s1"] == 16
    assert m["press_worker_n"] == 16
    assert m["probe_freq_pinned"] is True


def test_every_panel_has_both_arms_and_every_rung():
    rows = points()
    assert len(rows) == 56, f"{len(rows)} points, expected 4 x 2 x 7"
    for panel in PANELS:
        for arm in ARMS:
            sel = [r for r in rows if r["panel"] == panel
                   and r["curve"].endswith(arm)]
            assert len(sel) == 7, f"{panel} / {arm}: {len(sel)} points"
            assert {r["rate_level"] for r in sel} == set(RUNGS)


def test_the_points_table_matches_the_frozen_summary():
    """The table must be a projection of data/, not a second reduction."""
    csv_by_key = {(r["probe_path"], r["imc_rel"], r["rate_level"]): r
                  for r in summary()}
    label = {"IntraC": "IntraC", "InterC": "InterC", "InterD": "InterD",
             "InterC/D": "InterCD"}
    arm_of = {"Same IMC": "same_imc", "Different IMC": "different_imc"}
    for r in points():
        arm = next(a for a in ARMS if r["curve"].endswith(a))
        src = csv_by_key[(label[r["panel"]], arm_of[arm], r["rate_level"])]
        for a, b in (("x_gbps_med", "x_gbps_med"),
                     ("delta_ns_med", "delta_ns_med"),
                     ("delta_ns_p25", "delta_ns_p25"),
                     ("delta_ns_p75", "delta_ns_p75")):
            assert math.isclose(float(r[a]), float(src[b]), rel_tol=1e-3,
                                abs_tol=1e-3), f"{r['curve']} {r['rate_level']} {a}"


def test_a_parked_point_sits_at_x_zero():
    """No pressure op was issued, so any bandwidth that window measured was
    somebody else's. It belongs at 0 with the residual recorded."""
    for r in points():
        if r["rate_level"] == "parked":
            assert float(r["x_gbps_med"]) == 0.0, r["curve"]
            assert r["parked_residual_gbps"] != ""


def test_the_numbers_the_prose_quotes():
    rows = points()
    for panel in PANELS:
        top = max((r for r in rows if r["panel"] == panel
                   and r["curve"].endswith("Same IMC")),
                  key=lambda r: float(r["x_gbps_med"]))
        assert math.isclose(float(top["solo_ns_med"]), UNLOADED_NS[panel],
                            abs_tol=0.1), f"{panel} unloaded baseline moved"
        assert math.isclose(float(top["delta_ns_med"]), TOP_SAME_NS[panel],
                            abs_tol=0.1), f"{panel} Same IMC top rung moved"
        dif = max((r for r in rows if r["panel"] == panel
                   and r["curve"].endswith("Different IMC")),
                  key=lambda r: float(r["x_gbps_med"]))
        assert math.isclose(float(dif["delta_ns_med"]), TOP_DIFF_NS[panel],
                            abs_tol=0.1), f"{panel} Different IMC top rung moved"


def test_the_different_imc_arm_stays_flat():
    """The claim writing.tex makes, and only that claim.

    NOT `every point is inside the parked scatter` -- that is false, and the
    first version of this test caught the prose saying it. IntraC's arm reaches
    6.5 ns at the top rung, which is outside its own parked band; the results
    document treats that residual as an open question, not as noise. What IS
    true everywhere is that the arm stays inside 10 ns while the Same IMC arm
    of the same panel reaches 78 to 212 ns.
    """
    rows = points()
    for r in rows:
        if not r["curve"].endswith("Different IMC"):
            continue
        assert abs(float(r["delta_ns_med"])) <= 10.0, (
            f"{r['curve']} at {r['rate_level']} is {r['delta_ns_med']} ns")
    for panel in PANELS:
        same = max((r for r in rows if r["panel"] == panel
                    and r["curve"].endswith("Same IMC")),
                   key=lambda r: float(r["x_gbps_med"]))
        diff = max((r for r in rows if r["panel"] == panel
                    and r["curve"].endswith("Different IMC")),
                   key=lambda r: float(r["x_gbps_med"]))
        ratio = float(same["delta_ns_med"]) / max(abs(float(diff["delta_ns_med"])),
                                                  0.05)
        assert ratio >= 10.0, f"{panel}: same/diff is only {ratio:.1f}x"


def test_the_known_exception_is_still_the_only_one():
    """IntraC is the ONE panel whose Different IMC arm leaves the parked band.

    If a second panel ever joins it, the open question in
    doc/opened_issues/dram_bwlat/README.md section 4 has a different shape and
    the prose has to be rewritten -- so the test names the exception rather
    than widening the band until nothing fails.
    """
    rows = points()
    outside = []
    for panel in PANELS:
        parked = next(r for r in rows if r["panel"] == panel
                      and r["curve"].endswith("Different IMC")
                      and r["rate_level"] == "parked")
        floor = 3.0 * DEV_CYCLE_NS if panel in DEV_PANELS else 4.0
        band = max(floor, 3.0 * (float(parked["delta_ns_p75"])
                                 - float(parked["delta_ns_p25"])))
        for r in rows:
            if r["panel"] != panel or not r["curve"].endswith("Different IMC"):
                continue
            if abs(float(r["delta_ns_med"])) > band:
                outside.append(panel)
                break
    assert outside == ["IntraC"], f"panels outside their parked band: {outside}"


@pytest.mark.parametrize("path", ["caption.md", "writing.tex", "log.md",
                                  "dram_bwlat_preview_points.md"])
def test_no_sibling_experiment_vocabulary(path):
    """`SS`/`SD`/`DS`/`DD` belong to cha_imc_bottleneck. The design spec
    forbids them anywhere a reader of THIS figure can see them."""
    text = (HERE / path).read_text()
    # A comment may NAME the forbidden tokens -- that is how the rule is
    # written down. Only what a reader of the paper sees is checked: LaTeX `%`
    # lines and the HTML comment block at the top of a .md are stripped first.
    text = re.sub(r"<!--.*?-->", "", text, flags=re.S)
    body = [l for l in text.splitlines() if not l.lstrip().startswith("%")]
    for line in body:
        for bad in (" SS ", " SD ", " DS ", " DD "):
            assert bad not in f" {line} ", line


def test_same_never_stands_without_imc():
    """The sibling experiment uses `same`/`diff` for a CHA relation. In this
    figure the word must always carry `IMC`."""
    plot = (HERE / "plot_dram_bwlat.py").read_text()
    assert '"Same IMC"' in plot and '"Different IMC"' in plot
    assert '"Same"' not in plot and '"Diff"' not in plot
    for r in points():
        assert r["curve"].endswith("Same IMC") or \
               r["curve"].endswith("Different IMC"), r["curve"]


def test_the_combined_figure_exists():
    for ext in ("pdf", "png"):
        f = HERE / f"dram_bwlat_combined.{ext}"
        assert f.exists() and f.stat().st_size > 0, f


def test_the_combined_figure_uses_the_registered_hues():
    """The four hues are shared with two other figures. Changing one here
    changes the set, so the script must carry exactly the registered values."""
    plot = (HERE / "plot_dram_bwlat.py").read_text()
    for path, hue in PATH_HUES.items():
        assert f'"{path}":' in plot and hue in plot, f"{path} -> {hue}"
    # And the per-path marker, which is what makes a protan separation of 8.0
    # between the green and the brown legal at all (PLOT_STYLE.md section C2.1).
    assert "PATH_MARKER" in plot
    for m in ('"o"', '"s"', '"^"', '"D"'):
        assert m in plot, f"marker {m} missing: the palette needs all four"


def test_the_combined_figure_encoding_is_documented_everywhere():
    """Colour is the PATH here and the ARM in the split panels. Every document
    that a reader of either figure might hold has to say which."""
    for name in ("caption.md", "writing.tex", "log.md",
                 "caption_combined.tex"):
        text = (HERE / name).read_text()
        assert "olour is the" in text or "颜色" in text or "olour = " in text, name


def test_the_clipped_points_are_counted_and_disclosed():
    """The combined figure's y floor is exactly 0, so 15 null readings fall off
    the bottom. The number must be in the caption, not only in the console."""
    below = [r for r in points() if float(r["delta_ns_med"]) < 0.0]
    assert len(below) == 15, f"{len(below)} points below 0, caption says 15"
    assert min(float(r["delta_ns_med"]) for r in below) >= -5.01
    for name in ("caption.md", "caption_combined.tex", "log.md"):
        assert "15" in (HERE / name).read_text(), name


@pytest.mark.skipif(shutil.which("pdfinfo") is None, reason="poppler-utils")
def test_combined_page_size_is_the_design_canvas():
    """The combined figure must stay on the frozen 6.6 x 3.55 in canvas.

    A different page size means either bbox_inches="tight" crept back in or
    someone resized the canvas to fix a layout -- and a resize changes the
    include scale, so every point size drawn inside it silently changes on
    paper. Layout is fixed with type size, legend packing, label positions,
    axis range and margins, in that order; never with the canvas.
    """
    out = subprocess.run(["pdfinfo", str(HERE / "dram_bwlat_combined.pdf")],
                         capture_output=True, text=True).stdout
    line = next(l for l in out.splitlines() if l.startswith("Page size"))
    assert PDF_PAGE_COMBINED in line, line


def test_the_combined_figure_draws_no_error_bars():
    """The I-bars came off the combined figure on 2026-08-28 (user).

    The spread did NOT go away -- p25/p75 are still in the frozen summary and
    in dram_bwlat_preview_points.csv, and the SPLIT panels still draw them.
    This pins the combined figure only, so that a later edit cannot put them
    back without also deciding to.
    """
    plot = (HERE / "plot_dram_bwlat.py").read_text()
    body = plot[plot.index("def draw_combined("):plot.index("def _report_legend_fit(")]
    assert "errorbar" not in body, "the combined figure is drawing I-bars again"
    assert "yerr" not in body
    # and the split panels still do
    split = plot[plot.index("def draw_panel("):plot.index("# The annotated render")]
    assert "errorbar" in split and "yerr" in split


def test_the_combined_figure_uses_the_design_canvas_furniture():
    """It has to match ws_residency: same canvas, type, ink, marks."""
    plot = (HERE / "plot_dram_bwlat.py").read_text()
    body = plot[plot.index("def draw_combined("):plot.index("def _report_legend_fit(")]
    for token in ("apply_design_rc()", 'new_figure("design"',
                  "frame_axes_design(ax)", "frame_legend_design(leg)",
                  "FS_D_X_AXIS", "FS_D_Y_AXIS", "D_DATA_LW"):
        assert token in body, f"{token} missing from draw_combined"
    assert "COMBINED_H_IN = FIG_H_PAIR" in plot


def test_the_retired_split_panels_are_not_written_again():
    """The four per-path PDFs are RETIRED (2026-09-01, user: "dram_bwlat_4_figs
    可以删掉不生成了 那些图过时了"), and so is their tray and their caption.

    This is a test and not just a deletion because a retired figure comes back
    by accident: someone restores the loop, the tray reappears with four fresh
    PDFs, and nothing says they are from a superseded campaign. The per-path
    view still exists -- as panels of dram_bwlat_preview, which is a review
    sheet the paper does not cite.

    figs/ is a DIFFERENT tray and is not checked here: it belongs
    to the 2026-09-01 rev-2 campaign and test_plot_probe_pressure.py owns it.
    """
    assert not (HERE / "dram_bwlat_4_figs").exists(), (
        "dram_bwlat_4_figs/ is back; the four split panels are retired")
    assert not (HERE / "caption_4figs.tex").exists(), (
        "caption_4figs.tex is back; it captioned the retired four")
    plot = (HERE / "plot_dram_bwlat.py").read_text()
    assert "def draw_one(" not in plot, (
        "draw_one() is back; it existed only to write the four split PDFs")


@pytest.mark.skipif(shutil.which("pdffonts") is None, reason="poppler-utils")
def test_fonts_are_embedded_and_not_type3():
    """USENIX rejects Type 3, which is matplotlib's default. It is avoided by
    pdf.fonttype = 42 inside apply_paper_rc().

    It checks dram_bwlat_combined.pdf, which is what this script still writes
    for the paper. It used to check only the four split panels; when those were
    retired the check was RETARGETED rather than deleted, because dropping it
    would have left the surviving paper figure with no Type 3 guard at all.
    """
    out = subprocess.run(["pdffonts", str(HERE / "dram_bwlat_combined.pdf")],
                         capture_output=True, text=True).stdout
    assert "Type 3" not in out, f"combined: Type 3 font\n{out}"
    assert "CID TrueType" in out, f"combined: no embedded font\n{out}"
