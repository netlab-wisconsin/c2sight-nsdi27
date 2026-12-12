"""Plot-time tests for the eight probe_dir x pressure_dir panels (ds s11.5).

File:   doc/writing/plots/mod_imc/test_plot_probe_pressure.py
Author: Peichen Guo <pguo36@wisc.edu>

These run under `make check` and need NEITHER matplotlib NOR numpy: they read
the frozen CSVs and the provenance JSON as text.  What they defend is the gap
between "the extractor produced files" and "the files say what the figure
claims" -- a gap that is otherwise only closed by a person looking at a PDF.

THE ONE THING THESE TESTS EXIST FOR.  rev 2 has two direction axes, and every
failure mode of a two-axis figure is silent: filter on the wrong one and you
get a smooth, plausible, wrong curve.  So the panel identity is checked from
three independent directions -- the filename, the `panel_id` column, and the
(probe_dir, pressure_dir) pair -- and they must all agree.
"""
import csv
import json
import os

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))

FIGURES = ("path2", "path4")
DIRS = ("read", "write")
PANELS = [(f, pd, sd) for f in FIGURES for pd in DIRS for sd in DIRS]

FIG_LINES = {
    "path2": {"IntraC-same", "IntraC-diff", "InterD-same", "InterD-diff"},
    "path4": {"InterC-same", "InterC-diff", "InterCD-same", "InterCD-diff"},
}
RUNGS = ["parked", "0.10", "0.25", "0.50", "0.70", "0.85", "0.95"]

PROV = os.path.join(HERE, "probe_pressure_provenance.json")

# ds s11.5: not one of these may appear in a label, a caption or a CSV.
# `WrCur` is here because this CXL 1.1/2.0 IP cannot emit that CXL 3.0 opcode
# at all (doc/fpga_spec.md 4.7), so an artifact naming it would be
# mislabelling the wire.  `traffic_dir` is rev 1's one ambiguous column name.
# `LS-HDM` / `RS-HDM` are the 2026-09-05 socket-rename spellings of `LH-HDM` /
# `RH-HDM`.  Both spellings stay on the list: a guard that covers the old name
# and the new one cannot be defeated by a re-label.
FORBIDDEN = ["LH-HDM", "RH-HDM", "LS-HDM", "RS-HDM", "D-HB", "d_hdm_hb",
             "mixed", "soft_ops", "imc_placement", "traffic_dir", "WrCur"]

# The extractor checks these too, but the provenance frozen before the
# 2026-09-05 rename does not list them yet; they drop out of here on the next
# re-freeze.
NOT_IN_FROZEN_PROVENANCE = {"LS-HDM", "RS-HDM"}


def points_path(figure, probe_dir, pressure_dir):
    return os.path.join(HERE, figure, "data",
                        "probe_%s_pressure_%s_points.csv"
                        % (probe_dir, pressure_dir))


def frozen_exists():
    return all(os.path.exists(points_path(*p)) for p in PANELS)


needs_data = pytest.mark.skipif(
    not frozen_exists(),
    reason="the eight panels are not frozen yet (run extract_probe_pressure.py)")


def load(figure, probe_dir, pressure_dir):
    with open(points_path(figure, probe_dir, pressure_dir)) as f:
        return list(csv.DictReader(f))


@needs_data
def test_exactly_eight_panels_are_frozen():
    """Eight files, and no ninth.

    A stray file in data/ is how a withdrawn panel comes back: it would be
    picked up by a glob somewhere and drawn beside the live ones.
    """
    for figure in FIGURES:
        d = os.path.join(HERE, figure, "data")
        got = sorted(n for n in os.listdir(d)
                     if n.startswith("probe_") and n.endswith("_points.csv"))
        want = sorted("probe_%s_pressure_%s_points.csv" % (pd, sd)
                      for pd in DIRS for sd in DIRS)
        assert got == want, "%s/data carries %s, wants %s" % (figure, got, want)


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_panel_identity_agrees_three_ways(figure, probe_dir, pressure_dir):
    """The filename, the panel_id column and the two direction columns agree.

    THIS IS THE TEST THAT MATTERS FOR rev 2.  With two direction axes, the
    cheapest possible bug is an extractor that filters on pressure_dir alone
    and stacks the read-probe and write-probe cells of one column onto one
    curve.  The result is a plausible, smooth, WRONG panel, and nothing else
    in the pipeline would notice.  Three independent spellings of the same
    identity have to match.
    """
    rows = load(figure, probe_dir, pressure_dir)
    assert rows, "empty panel"
    want_id = "%s_probe_%s_pressure_%s" % (figure, probe_dir, pressure_dir)
    for r in rows:
        assert r["panel_id"] == want_id, (
            "panel_id %r does not match the filename's %r"
            % (r["panel_id"], want_id))
        assert r["figure"] == figure
        assert r["probe_dir"] == probe_dir, (
            "a %s-probe row is in the %s-probe panel" % (r["probe_dir"],
                                                         probe_dir))
        assert r["pressure_dir"] == pressure_dir, (
            "a %s-pressure row is in the %s-pressure panel"
            % (r["pressure_dir"], pressure_dir))


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_four_lines_of_seven_rungs(figure, probe_dir, pressure_dir):
    """4 x 7 = 28 rows, no more and no fewer (ds s3.1, s7.3)."""
    rows = load(figure, probe_dir, pressure_dir)
    assert len(rows) == 28, "%d rows, not 28" % len(rows)
    assert {r["line_id"] for r in rows} == FIG_LINES[figure]
    for line in FIG_LINES[figure]:
        got = [r["rate_level"] for r in rows if r["line_id"] == line]
        assert got == RUNGS, "%s carries rungs %s" % (line, got)


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_x_witness_follows_the_pressure_direction(figure, probe_dir,
                                                  pressure_dir):
    """x comes from the PRESSURE's counter, never the probe's (ds s5.4).

    This is the other half of the two-axis trap: a panel whose x_witness
    followed probe_dir would plot the write-pressure column against read CAS
    and label it correctly, because the label is derived from the same wrong
    variable.
    """
    want = "imc_cas_rd" if pressure_dir == "read" else "imc_cas_wr"
    got = {r["x_witness"] for r in load(figure, probe_dir, pressure_dir)}
    assert got == {want}, (
        "x_witness is %s; a %s-pressure panel's x must come from %s"
        % (sorted(got), pressure_dir, want))


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_probe_opcode_matches_the_probe_direction(figure, probe_dir,
                                                  pressure_dir):
    """The opcode is the PROBE's, and it is never WrCur.

    A host read is a load and a host write is a CLFLUSH-triggered writeback; a
    device read is RdCurr and a device write is WOWrInvF.  `WrCur` is a CXL 3.0
    opcode this CXL 1.1/2.0 IP cannot emit (doc/fpga_spec.md 4.7), so no
    capture can ever observe it and no artifact may name it.
    """
    want = {
        ("IntraC", "read"): "load", ("InterC", "read"): "load",
        ("IntraC", "write"): "clflush_writeback",
        ("InterC", "write"): "clflush_writeback",
        ("InterD", "read"): "RdCurr", ("InterCD", "read"): "RdCurr",
        ("InterD", "write"): "WOWrInvF", ("InterCD", "write"): "WOWrInvF",
    }
    for r in load(figure, probe_dir, pressure_dir):
        exp = want[(r["probe_path"], probe_dir)]
        assert r["probe_opcode"] == exp, (
            "%s %s probe says opcode %r, expected %r"
            % (r["probe_path"], probe_dir, r["probe_opcode"], exp))
        assert "WrCur" not in r["probe_opcode"]


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_the_parked_rung_sits_at_zero_bandwidth(figure, probe_dir,
                                                pressure_dir):
    """A parked cell issues no pressure op, so its x is 0 BY CONSTRUCTION."""
    for r in load(figure, probe_dir, pressure_dir):
        if r["rate_level"] == "parked" and r["bw_med_gbps"] not in ("", None):
            assert abs(float(r["bw_med_gbps"])) < 1e-9, (
                "the parked rung of %s carries x = %s" % (r["line_id"],
                                                          r["bw_med_gbps"]))


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_unadmitted_rungs_say_why_and_zero_reps_say_nothing(figure, probe_dir,
                                                            pressure_dir):
    """Two different states, and only one of them means "no number".

    `admitted` is the REP-FLOOR verdict: a rung whose reps did not all survive
    is flagged 0, keeps the median of the reps that did, and is drawn as a
    HOLLOW marker excluded from the connecting line (rw_panel._draw_series).
    That is deliberate -- the point is on the record and visibly not
    load-bearing -- so an unadmitted rung is required to carry a REASON, not to
    be blank.

    `n_admitted == 0` is the other state: nobody passed, so there is no number
    to report, and the stat columns must be EMPTY. A 0 there would be a
    fabrication that draws as a real point at zero, which is exactly the shape
    a healthy write probe has.
    """
    stat_cols = ("bw_med_gbps", "dlat_med_ns", "solo_med_ns", "loaded_med_ns")
    for r in load(figure, probe_dir, pressure_dir):
        if r["admitted"] == "0":
            assert r["reject_reason"], (
                "%s %s is unadmitted and does not say why"
                % (r["line_id"], r["rate_level"]))
        if int(r["n_admitted"]) == 0:
            for c in stat_cols:
                assert r[c] == "", (
                    "%s %s had NO admitted rep but carries %s = %r -- an "
                    "unmeasured value must be EMPTY, never 0"
                    % (r["line_id"], r["rate_level"], c, r[c]))


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_the_withdrawn_vocabulary_is_absent(figure, probe_dir, pressure_dir):
    text = open(points_path(figure, probe_dir, pressure_dir)).read()
    hits = [t for t in FORBIDDEN if t.lower() in text.lower()]
    assert hits == [], "the frozen CSV carries %s" % hits


@needs_data
def test_paired_panels_share_a_target_and_a_ladder():
    """ds s4.0: the two probe_dir rows of one column are a PAIR.

    They must have aimed at the same absolute bandwidth -- the ceiling is a
    property of the pressure alone and may not be re-picked per probe_dir. If
    the two rows' achieved bandwidth at the same rung diverges, the pairing
    the whole revision rests on is gone, and the two rows are no longer
    answering the same question at the same load.
    """
    for figure in FIGURES:
        for sd in DIRS:
            a = {(r["line_id"], r["rate_level"]): r
                 for r in load(figure, "read", sd)}
            b = {(r["line_id"], r["rate_level"]): r
                 for r in load(figure, "write", sd)}
            assert set(a) == set(b), "%s %s: the two rows differ in shape" % (
                figure, sd)
            for k in a:
                if a[k]["admitted"] != "1" or b[k]["admitted"] != "1":
                    continue
                if k[1] == "parked":
                    continue
                xa, xb = float(a[k]["bw_med_gbps"]), float(b[k]["bw_med_gbps"])
                if max(xa, xb) < 1.0:
                    continue
                rel = abs(xa - xb) / max(xa, xb)
                assert rel <= 0.25, (
                    "%s %s %s %s: the read-probe row reached %.2f GB/s and the "
                    "write-probe row %.2f -- the two rows of a column must aim "
                    "at ONE ladder (ds s4.0)"
                    % (figure, sd, k[0], k[1], xa, xb))


@pytest.mark.skipif(not os.path.exists(PROV), reason="not frozen yet")
def test_provenance_describes_this_campaign():
    prov = json.load(open(PROV))
    src = prov["source"]
    assert src["experiment"] == "dram_rw_bwlat.p24.v4", (
        "the provenance names %r; rev 2's panels come from p24.v4 only"
        % src["experiment"])
    assert int(src["rw_schema_version"]) >= 5
    assert len(prov["figures"]) == 8, (
        "%d panels in the provenance, not 8" % len(prov["figures"]))
    # The positive assertion, not a silence.
    assert prov["withdrawn_design_absent"]["any_present"] is False
    for t in FORBIDDEN:
        if t in NOT_IN_FROZEN_PROVENANCE:
            continue
        assert t in prov["withdrawn_design_absent"]["per_token"], (
            "%r was never checked for" % t)
    # Every panel names its own two directions and its own opcodes.
    for pid, f in prov["figures"].items():
        assert f["probe_dir"] in DIRS and f["pressure_dir"] in DIRS
        assert pid.endswith("probe_%s_pressure_%s"
                            % (f["probe_dir"], f["pressure_dir"]))
        assert not any("WrCur" in o for o in f["probe_opcode"])


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_the_p25_p75_band_brackets_the_median_it_is_drawn_through(
        figure, probe_dir, pressure_dir):
    """`dlat_p25_ns` <= `dlat_med_ns` <= `dlat_p75_ns`, on every rung with data.

    These two columns are the ONLY real percentiles this campaign has, and they
    are not the lo/hi pair: `dlat_lo_ns` / `dlat_hi_ns` are the min and max over
    the two or three REPS, which at n = 3 is min/max wearing a quantile's name
    (path2/log.md section 356). p25/p75 are quantiles of the within-cell
    distribution -- 4096 timed probe samples per rep.

    The order can only break if the extractor stops using ONE baseline for all
    three: each is (loaded quantile - the same matched-solo median), so p25 <=
    p50 <= p75 inside a rep survives the median over reps. Swap in a
    quantile-matched baseline (loaded_p25 - solo_p25) and the band inverts
    wherever load NARROWS the distribution, which draws as an upside-down bar.
    """
    for r in load(figure, probe_dir, pressure_dir):
        if r["dlat_med_ns"] == "":
            continue
        lo, med, hi = (float(r["dlat_p25_ns"]), float(r["dlat_med_ns"]),
                       float(r["dlat_p75_ns"]))
        assert lo <= med <= hi, (
            "%s %s: p25/p50/p75 = %s/%s/%s is not in order"
            % (r["line_id"], r["rate_level"], lo, med, hi))


@needs_data
@pytest.mark.parametrize("figure,probe_dir,pressure_dir", PANELS)
def test_a_rung_with_no_admitted_rep_carries_no_band_either(
        figure, probe_dir, pressure_dir):
    """`n_admitted == 0` must leave the band columns EMPTY, like every other
    stat column. A 0 there would draw a zero-height bar at y = 0, which reads
    as a rung measured to be perfectly tight -- the opposite of the truth."""
    for r in load(figure, probe_dir, pressure_dir):
        if int(r["n_admitted"]) == 0:
            for c in ("dlat_p25_ns", "dlat_p75_ns"):
                assert r[c] == "", (
                    "%s %s had NO admitted rep but carries %s = %r"
                    % (r["line_id"], r["rate_level"], c, r[c]))


@needs_data
def test_the_fill_rule_matches_what_the_panels_actually_draw():
    """The marker-fill convention is a DECISION, so it is pinned here.

    Since 2026-09-01 `rw_panel.HOLLOW_UNADMITTED` is False by user instruction:
    a rung the rep floor rejected is drawn filled and connected like any other,
    trading the visible warning for a cleaner panel. That is only defensible
    while the caption says which rungs rest on one rep, so this test names them.
    If the list changes -- a re-freeze rejects a different rung -- the test
    fails and the caption has to be updated with it.

    Flip HOLLOW_UNADMITTED back to True and this test asks for the hollow
    convention instead; either way, figure and caption cannot drift apart.
    """
    import importlib.util

    spec = importlib.util.spec_from_file_location(
        "rw_panel", os.path.join(HERE, "rw_panel.py"))
    rw = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(rw)

    filled_but_thin = []
    for figure, pd_, sd in PANELS:
        for r in load(figure, pd_, sd):
            if r["admitted"] == "0" and int(r["n_admitted"]) > 0:
                filled_but_thin.append(
                    ("%s/%s/%s" % (figure, pd_, sd), r["line_id"],
                     r["rate_level"], int(r["n_admitted"])))

    want = [("path2/write/read", "IntraC-diff", "0.10", 1),
            ("path2/write/write", "IntraC-diff", "0.10", 1),
            ("path4/write/write", "InterCD-same", "0.25", 1)]
    assert sorted(filled_but_thin) == sorted(want), (
        "the set of rungs below the rep floor changed to %s; the caption names "
        "the old set" % sorted(filled_but_thin))

    if rw.HOLLOW_UNADMITTED:
        pytest.skip("the hollow convention is back on; these three draw hollow")


@needs_data
def test_the_sheet_and_the_paper_pdfs_draw_the_same_panel():
    """One spread setting, not two.

    The p25/p75 bar was on the review sheet alone for about an hour on
    2026-09-01 and the user asked why the individual PDF had no bar. A sheet
    whose panels differ from the panels being reviewed is reviewing something
    else, so the two are one setting now. This test is what stops them from
    drifting apart again.
    """
    import importlib.util

    spec = importlib.util.spec_from_file_location(
        "rw_panel", os.path.join(HERE, "rw_panel.py"))
    rw = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(rw)

    plot = open(os.path.join(HERE, "plot_probe_pressure.py")).read()
    assert "SHEET_SPREAD = SPREAD_DEFAULT" in plot, (
        "the sheet has its own spread setting again; it must follow "
        "rw_panel.SPREAD_DEFAULT")
    assert "axis_ranges(all_rows, spread=SPREAD_DEFAULT)" in plot, (
        "the y range must be measured over whatever the panels actually draw")
    assert rw.SPREAD_DEFAULT is True, (
        "the panels draw the p25/p75 bar (user, 2026-09-01); if that is "
        "reversed, the caption's spread sentence has to change with it")


TRAY = os.path.join(HERE, "figs")


@pytest.mark.skipif(not os.path.isdir(TRAY), reason="the tray is not rendered yet")
def test_the_hand_off_tray_holds_the_eight_pdfs_and_nothing_else():
    """`figs/` is a hand-off tray, not a figure directory.

    The user copies straight out of it into the paper's `figures/`, so anything
    that is not a file the paper includes is a file that can be copied in by
    mistake. Two failure modes, and this test names both:

      MISSING or STALE -- `plot_probe_pressure.copy_pdfs()` runs inside every
      render precisely so the tray cannot fall behind ("这个是程序上的"). If a
      panel is absent here, someone rendered without it.

      NOT A PDF -- the same rule `plots/mod_sf/bwlat/sfb_4_figs/` follows, and
      that rev 1's own `dram_bwlat_4_figs/` followed until it was retired
      (dram_bwlat/log.md 12). A PNG or a caption in a tray is clutter at the
      one moment the user is least able to check.

    This is now the figure group's ONLY tray, so a `dram_bwlat_*.pdf` appearing
    in it is a retired figure coming back, not a neighbour.
    """
    got = sorted(os.listdir(TRAY))
    want = sorted("%s_probe_%s_pressure_%s.pdf" % (f, pd_, sd)
                  for f, pd_, sd in PANELS)
    assert got == want, (
        "the tray holds %s; it must hold exactly the eight panel PDFs" % got)
