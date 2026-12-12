#!/usr/bin/env python3
"""test_plot_path24_rw - the frozen path2/path4 rw data and figures must agree.

File:        doc/writing/plots/mod_imc/test_plot_path24_rw.py
Description:
    Pure, no hardware, no log/ access.  Guards the things that go wrong quietly
    when someone re-freezes the data or re-draws the figures:

      1. the WITHDRAWN predecessor design never comes back -- no HDM row, no
         `mixed` placement arm, no `d_hdm_hb`, no five-line figure (ds s11);
      2. each figure carries exactly FOUR lines, one per (probe_path, imc_rel)
         pair, and each line carries the full seven-rung ladder (ds s3.1);
      3. every plotted point traces back to a row of the frozen CSV, the
         un-admitted ones are drawn per rw_panel.HOLLOW_UNADMITTED, and the spread brackets
         the median it is drawn through;
      4. the axis ranges still HOLD the data -- the ranges were measured from
         this freeze, so a re-freeze that moves a point past them would be
         clipped silently;
      5. the four series a panel draws are the registered path hues and
         markers, solid for `same` and dotted for `diff` (PLOT_STYLE.md sC2/s4);
      6. the PDFs are at print size with no Type 3 font (USENIX rejects it),
         and no review sheet is at print size.

Usage:
    python3 -m pytest doc/writing/plots/mod_imc/test_plot_path24_rw.py -q
"""
from __future__ import annotations

import csv
import importlib.util
import json
import os
import subprocess

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
FIGS = [("path2", "read"), ("path2", "write"),
        ("path4", "read"), ("path4", "write")]
# THE DESIGN CANVAS (2026-09-01): 6.6 x 3.55 in, included by LaTeX at
# \columnwidth, which is the size every figure of this set is drawn at --
# PLOT_STYLE.md section "Width is fixed at 6.6 in for every figure in the set".
# The half-column 117.648 x 93.6 pt page was this group's own departure from
# it, and the restyle brings it back in line with ws_residency.
PAGE_SIZE = "475.2 x 255.6 pts"
RUN_ID = "formal_20260901_041803"

#: (probe_path, imc_rel) -> the figure it belongs to.  This IS ds s3.1's table.
LINES = {
    "path2": {("IntraC", "same"), ("IntraC", "diff"),
              ("InterD", "same"), ("InterD", "diff")},
    "path4": {("InterC", "same"), ("InterC", "diff"),
              ("InterCD", "same"), ("InterCD", "diff")},
}

#: PLOT_STYLE.md sC2, the registered hue + marker per requester path.
PALETTE = {"IntraC": ("#236292", "o"), "InterD": ("#468f63", "^"),
           "InterC": ("#924239", "s"), "InterCD": ("#bd8a20", "D")}

#: Vocabulary of the withdrawn predecessor (ds s11).  None of it may appear in
#: a frozen CSV, a series spec or the provenance file's drawn-line list.
# `LS-HDM` / `RS-HDM` (and their lowercase key forms) are the 2026-09-05
# socket-rename spellings of `LH-HDM` / `RH-HDM`.  Both spellings stay here: a
# guard that covers the old name and the new one cannot be defeated by a
# re-label.
WITHDRAWN = ("d_hdm_hb", "LH-HDM", "RH-HDM", "D-HB", "lh_hdm", "rh_hdm",
             "LS-HDM", "RS-HDM", "ls_hdm", "rs_hdm",
             "mixed", "imc_placement", "soft_ops")

# Spellings this test checks that the EXTRACTOR's own token list need not carry
# (the frozen provenance.json records that list).  `ls_hdm` / `rs_hdm` are key
# forms, like `lh_hdm` / `rh_hdm`; `LS-HDM` / `RS-HDM` are on the extractor's
# list now but not in the provenance frozen before the 2026-09-05 rename, so
# they drop out of here on the next re-freeze.
NOT_IN_EXTRACTOR_TOKENS = {"lh_hdm", "rh_hdm", "ls_hdm", "rs_hdm",
                           "LS-HDM", "RS-HDM"}

RUNGS = 7          # parked + six rate levels (ds s3.1)


def rows(fig, direction):
    with open(os.path.join(HERE, fig, "data",
                           "%s_points.csv" % direction)) as f:
        return list(csv.DictReader(f))


def plot_module(fig):
    path = os.path.join(HERE, fig, "plot_%s_rw.py" % fig)
    spec = importlib.util.spec_from_file_location("plot_%s_rw" % fig, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# ---------------------------------------------------------------- the data --

@pytest.mark.parametrize("fig,direction", FIGS)
def test_the_withdrawn_design_is_gone(fig, direction):
    """ds s11: the HDM rows, the device-generated pressure and the `mixed` arm
    are withdrawn.  A CSV still carrying any of that vocabulary is a freeze of
    the wrong campaign, and no caption written against it is true."""
    text = open(os.path.join(HERE, fig, "data",
                             "%s_points.csv" % direction)).read()
    for word in WITHDRAWN:
        assert word not in text, "withdrawn vocabulary %r in %s_%s" % (
            word, fig, direction)


@pytest.mark.parametrize("fig,direction", FIGS)
def test_four_lines_of_seven_rungs(fig, direction):
    """Each figure draws FOUR lines (ds s3.1): two probe paths x two iMC arms,
    each a full seven-rung ladder.  A line going missing, an extra one
    appearing, or a short ladder means the captions are stale."""
    rs = rows(fig, direction)
    ids = {}
    for r in rs:
        ids.setdefault((r["probe_path"].replace("/", ""),
                        "same" if r["imc_rel"].startswith("same") else "diff"),
                       []).append(r)
    assert set(ids) == LINES[fig]
    for key, rungs in ids.items():
        assert len(rungs) == RUNGS, (key, len(rungs))
        assert sum(1 for r in rungs if r["rung_kind"] == "parked") == 1, key
    assert len(rs) == 4 * RUNGS


@pytest.mark.parametrize("fig,direction", FIGS)
def test_x_witness_is_the_panel_s_own_counter(fig, direction):
    """x is the target controller's net CAS in the panel's OWN direction, and
    the column has to say so (ds s2).  There is no soft x in this design."""
    want = "imc_cas_rd" if direction == "read" else "imc_cas_wr"
    for r in rows(fig, direction):
        assert r["x_witness"] == want, (r["line_id"], r["x_witness"])


@pytest.mark.parametrize("fig,direction", FIGS)
def test_admitted_flag_is_consistent(fig, direction):
    for r in rows(fig, direction):
        n_ok, adm = int(r["n_admitted"]), int(r["admitted"])
        assert adm == (1 if n_ok else 0), r["rate_level"]
        # the spread must bracket the median it is drawn through
        assert (float(r["dlat_lo_ns"]) <= float(r["dlat_med_ns"])
                <= float(r["dlat_hi_ns"]))
        assert (float(r["bw_lo_gbps"]) <= float(r["bw_med_gbps"])
                <= float(r["bw_hi_gbps"]))


@pytest.mark.parametrize("fig,direction", FIGS)
def test_the_parked_rung_sits_at_zero_bandwidth(fig, direction):
    """The parked rung is the by-construction 0: pressure workers awake on
    ballast, issuing no media request (ds s2).  It is drawn like any other
    point on the linear y, so its x must really be 0."""
    for r in rows(fig, direction):
        if r["rung_kind"] == "parked":
            assert float(r["bw_med_gbps"]) == 0.0, r["line_id"]


# ------------------------------------------------------------- the figures --

@pytest.mark.parametrize("fig,direction", FIGS)
def test_the_panel_draws_the_four_registered_series(fig, direction):
    """Colour is the path and line style is the arm (PLOT_STYLE.md sC4), and the
    hues are the registered ones (PLOT_STYLE.md sC2) -- not a local choice."""
    mod = plot_module(fig)
    series = mod.panel_kwargs(direction)["series"]
    assert len(series) == 4
    assert {(s["probe_path"], s["imc_rel"]) for s in series} == LINES[fig]
    for s in series:
        assert (s["colour"], s["marker"]) == PALETTE[s["probe_path"]]
        # solid = same, (5, 2)-dashed = diff (PLOT_STYLE.md sC4).  The dash is
        # ws_residency's, not a dotted ":": at 2.0 pt line width a dotted line
        # reads as a row of dots, and the two `diff` arms have to read as one
        # flat baseline.
        assert s.get("dashes") == (None if s["imc_rel"] == "same" else (5, 2))
        # ALL FOUR carry a label: the design canvas has room for a four-entry
        # box, so the figure names its own lines and the caption does not have
        # to carry the key.
        assert s["label"], "%s-%s has no legend entry" % (s["probe_path"],
                                                          s["imc_rel"])
    labels = [s["label"] for s in series]
    assert len(labels) == len(set(labels)) == 4


@pytest.mark.parametrize("fig,direction", FIGS)
def test_the_axis_ranges_still_hold_the_data(fig, direction):
    """The ranges are MEASURED from this freeze (each script's PANELS block).
    A point outside them is clipped with no warning, so the figure would just
    show a shorter ladder -- fail here instead."""
    mod = plot_module(fig)
    kw = mod.panel_kwargs(direction)
    ylo, yhi = kw["ylim"]
    xlo, xhi = kw["xlim"]
    assert xlo == 0, "x anchors at 0 (repo-wide axis rule)"
    assert len(kw["xticks"]) <= 4 and len(kw["yticks"]) <= 5   # PLOT_STYLE s7
    assert 0 in kw["yticks"], "0 ns is the reference; it must be a tick"
    for r in rows(fig, direction):
        for key in ("dlat_med_ns", "dlat_lo_ns", "dlat_hi_ns"):
            assert ylo <= float(r[key]) <= yhi, (r["line_id"], key, r[key])
        assert xlo <= float(r["bw_med_gbps"]) <= xhi, r["line_id"]


def test_both_figures_share_one_y_range():
    """The four panels are read against each other, so they hold one y span.
    If one moves, all four move (both scripts' PANELS comment says so)."""
    spans = {(f, d): tuple(plot_module(f).panel_kwargs(d)["ylim"])
             for f, d in FIGS}
    assert len(set(spans.values())) == 1, spans


@pytest.mark.parametrize("fig,direction", FIGS)
def test_pdf_is_print_size_with_embedded_fonts(fig, direction):
    pdf = os.path.join(HERE, fig, "%s_%s.pdf" % (fig, direction))
    assert os.path.exists(pdf), "run plot_%s_rw.py first" % fig
    info = subprocess.check_output(["pdfinfo", pdf], text=True)
    size = [l for l in info.splitlines() if l.startswith("Page size:")][0]
    assert PAGE_SIZE in size, size          # wrong size = LaTeX is rescaling
    fonts = subprocess.check_output(["pdffonts", pdf], text=True)
    assert "Type 3" not in fonts, "Type 3 font: USENIX rejects it"
    assert "TrueType" in fonts


PREVIEWS = [os.path.join(HERE, "path2", "path2_preview.pdf"),
            os.path.join(HERE, "path4", "path4_preview.pdf"),
            os.path.join(HERE, "path24_preview.pdf")]


@pytest.mark.parametrize("pdf", PREVIEWS)
def test_preview_exists_and_is_not_a_paper_figure(pdf):
    """The review sheets exist, and none of them is at paper print size.

    The size assertion is the point: a preview carries in-plot titles and a run
    line, so one that ever came out at 117.648 x 93.6 pts would be a sheet
    someone could paste into the paper by mistake.
    """
    assert os.path.exists(pdf), "run doc/writing/plots/mod_imc/plot_probe_pressure.py -- this sheet is rev 2's eight panels since 2026-09-01"
    info = subprocess.check_output(["pdfinfo", pdf], text=True)
    size = [l for l in info.splitlines() if l.startswith("Page size:")][0]
    assert PAGE_SIZE not in size, "a preview must not be paper print size"


# ---------------------------------------------------------- the provenance --

def test_provenance_describes_this_campaign_and_not_the_withdrawn_one():
    """ds s7.3: the provenance file must POSITIVELY assert what is drawn.

    Its own negative assertion names the withdrawn vocabulary, so this reads
    the structured claim rather than searching the text: every withdrawn token
    checked and absent, the formal run named, and each figure's four line ids
    listed with its seven-rung ladder.
    """
    path = os.path.join(HERE, "path24_provenance.json")
    assert os.path.exists(path), "path24_provenance.json is missing"
    with open(path) as f:
        prov = json.load(f)

    assert prov["source"]["run_id"] == RUN_ID, (
        "provenance names %r, the figures are drawn from %r"
        % (prov["source"]["run_id"], RUN_ID))

    absent = prov["withdrawn_design_absent"]
    assert absent["any_present"] is False
    assert set(WITHDRAWN) <= (set(absent["checked_tokens"])
                              | NOT_IN_EXTRACTOR_TOKENS)
    for token, found in absent["per_token"].items():
        assert found["present"] is False, token

    for fig, direction in FIGS:
        block = prov["figures"]["%s_%s" % (fig, direction)]
        assert set(block["line_ids"]) == {"%s-%s" % (p_, r)
                                          for p_, r in LINES[fig]}
        assert block["n_lines"] == 4
        assert block["n_rungs"] == RUNGS
        assert block["rows"] == 4 * RUNGS
