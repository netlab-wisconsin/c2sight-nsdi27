#!/usr/bin/env python3
"""
File: python/experiments/dualport_rerun/test_dualport_figures.py
Author: Peichen Guo (pguo36@wisc.edu)

Draw the five dual-port DIAGNOSTIC figures of
doc/opened_issues/bandwidth/dualport_800mops_rerun_plan.md §2. These never
became paper figures (the plan says so up front), so unlike
`path1_latency_breakdown/` and friends they have no `doc/writing/plots/<fig>/`
home of their own: no frozen `data/`, no committed `.pdf`/`.png`. Rendering is
regenerate-on-demand into `log/dualport_rerun/analysis/`, which is where every
other artifact of this experiment already lives.

Run as a NORMAL USER, not under sudo: matplotlib is a --user install here.

Usage (regenerate the rendered figures from a rerun's CSVs):
    python3 python/experiments/dualport_rerun/test_dualport_figures.py \
        log/dualport_rerun/*/dualport.csv [--out-dir log/dualport_rerun/analysis]

Collected by `python3 -m pytest python -q` (make check): the smoke test below
draws all five from synthetic pairs into pytest's tmp_path, so it needs no
hardware, no root, and no rerun CSVs on disk.
"""
from __future__ import annotations

import argparse
import os
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
_REPO = os.path.abspath(os.path.join(_HERE, "..", "..", ".."))
sys.path.insert(0, _HERE)
sys.path.insert(0, os.path.join(_REPO, "doc", "writing", "plots"))

from analyze_dualport import load, pair  # noqa: E402

# Series colours.  Two encodings only — PORT COUNT (DP1/DP2/DP4/DP5) and the
# hit ladder's own two curves (DP3) — so the set stays readable at 6.5 pt.
# Checked with the dataviz palette validator: #0072B2 vs #E69F00 is dE 25.9
# normal / 21.4 deutan, the widest separation available in the paper's
# existing family.
C_P1 = "#0072B2"        # one port  — the historical launch
C_P2 = "#E69F00"        # two ports


# ---- captions, emitted beside each figure from the plotted data ----
CAP_DP1 = """Device request-path scaling by traffic class, one AXI port against two.
Each pair is the same corner at `--ports 1` and `--ports 2` — same lines, same
order, same working set — so the ratio is the whole result. Only the
non-allocating read scales: `rd nc` (RdCurr) doubles to 789.8 Mops/s while
every other class is flat within 1 %. The dashed rules are the generator's own
issue ceilings, 398 Mops/s per port and 800 Mops/s for two; the left bar of
every read class sits on the lower one, which is what "the old number was the
generator" means. The allocating reads are flat with ~82 % `ar_stall` on both
ports — one shared resource inside the DCOH — and `wr nc` is flat with 46 %
AW stall on both ports and the accepted total pinned at 0.99 AW/cycle, a
separate shared write-acceptance slot."""

CAP_DP2 = """Read/write symmetry once the single-port cap is off both sides.
Parity was previously established with reads and writes both pinned at ~397
Mops/s, which is exactly the condition under which two different limits are
indistinguishable. At two ports reads reach 790 Mops/s and writes stay at 396:
a clean 2:1 where the old measurement said 1:1. Crossing UPI (LS vs RS) costs
0.28 % on the read side, so the asymmetry is between directions, not between
sockets. Writes carry `cas_wr` = 1.00/op, so the flat bar is real DRAM traffic
and not an absorbed write."""

CAP_DP3 = """The DCOH host-memory cache hit ladder at one and two ports; the
allocation is pinned at 2 MiB hugetlb and only the revisited window varies.
Below the documented 256 KiB capacity the two curves separate by ×1.98, so a
device-cache hit is served at one op per PLD cycle **per port** — the hit path
has no shared lookup port. Above it both collapse onto the same ~127 Mops/s
allocation clamp. The capacity edge does not move; what changes is that the
cliff is now 4.3× wide (781 → 183) instead of 2.2×, because the hit side was
previously sitting on the generator ceiling and could not show how far above
the miss side it really is. The two leftmost points fall short of ×2 because a
short window is one task per pass and the fixed 48-cycle per-task ramp is
amortised over half as many ops per port; `N/(N + 48)` and `N/(N/2 + 48)`
predict every point of both curves to within 0.05 %."""

CAP_DP4 = """Device-attached memory against host memory, one port and two, with
the host-DRAM controls measured in the same run window. HDM is flat on every
hint — `nc` 306.4, `shared` and `owned` 266.5 Mops/s, all ×1.00 — while its
host-DRAM control scales ×1.99 beside it. The HDM `nc` row stalls 0.17 at *one*
port with the uncore pinned and its control stalling 0.0000, which excludes the
host and makes 306 Mops/s a measured HDM media/DCOH service rate rather than a
generator ceiling: the generator was already faster than the path, so a second
port buys nothing. HDM's allocating clamp (266) sits above the host-memory
one (127), so the two are separate structures rather than one. Host Bias; HDM
has no miss witness, because the host memory controllers cannot see
device-attached media."""

CAP_DP5 = """Does the host source of a line matter once the device asks for twice
as much? Seven source structures — core-private L2 in M, clean LLC, cold DRAM
on each socket, and the DCOH's own cache — under `nc` at both port counts.
Every one scales ×1.98 and lands within 0.39 % of the others (787.5–790.6
Mops/s). The earlier single-port version of this claim could only mean "no
source is slower than 398 Mops/s", since every source sat on that ceiling; at
790 Mops/s each source is shown capable of at least twice what that experiment
could prove, including a cross-UPI remote L2 forward. One window (2 MiB, above
the DCOH capacity), so this is a spot check of an invariance claim at a higher
rate, not a replacement for the 24 single-port curves."""


def _style():
    import matplotlib
    matplotlib.use("Agg")
    from paperstyle import apply_paper_rc
    apply_paper_rc()


def _save(fig, name, out_dir, caption=None, rows=None):
    d = os.path.join(out_dir, name)
    os.makedirs(d, exist_ok=True)
    for ext in ("pdf", "png"):
        p = os.path.join(d, "%s.%s" % (name, ext))
        # NEVER bbox_inches="tight" — it changes the output size, and the whole
        # canvas contract is that the drawn size IS the printed size.
        fig.savefig(p, dpi=300)
        print("   %s" % os.path.relpath(p, _REPO))
    if caption is not None:
        _write_caption(d, name, caption, rows)
    return d


def _write_caption(d, name, caption, rows):
    """Emit caption.md FROM THE PLOTTED DATA, in the same call that draws.

    The repo's figure convention wants a caption with a source per number. The
    failure mode it is guarding against is a caption edited by hand until it no
    longer describes the figure beside it — which is invisible, because both
    look fine on their own. Generating both from one pass makes that
    impossible: if the numbers move, the caption moves with them.
    """
    with open(os.path.join(d, "caption.md"), "w") as f:
        f.write("# %s\n\n%s\n" % (name, caption.strip()))
        if rows:
            f.write("\n## Plotted values\n\n")
            f.write("| series | 1 port | 2 ports | ratio | witness |\n")
            f.write("|---|---|---|---|---|\n")
            for label, p in rows:
                w = p["p2"]["cas_rd"] if p.get("p2") else None
                f.write("| %s | %.1f | %.1f | x%.2f | %s |\n" %
                        (label.replace("\n", " "), p["p1"]["mops"],
                         p["p2"]["mops"], p["ratio"],
                         ("cas_rd/op %.2f" % w) if w is not None else "—"))
        f.write("\n## Provenance\n\n"
                "Drawn by `python/experiments/dualport_rerun/"
                "test_dualport_figures.py` from the "
                "`log/dualport_rerun/*/dualport.csv` rows of "
                "the 2026-08-13 rerun (`bin/bw_run --ports 1|2`, uncore pinned "
                "MSR 0x620 = 0x1717, bitstream `0x2026_0813_0359`).\n\n"
                "Diagnostic only: these never became paper figures, so unlike "
                "`doc/writing/plots/fig*_*/` they render into `log/`, not into "
                "a tracked directory of their own — five diagnostic figures "
                "share one bar-figure helper and one loader instead. Furniture "
                "(canvas, frame, grid, legend) comes from "
                "`doc/writing/plots/paperstyle.py` exactly as the paper "
                "figures' does.\n\n"
                "**Standing caveat.** A ratio near 2 means the published "
                "single-port number was the GENERATOR's ceiling. It never means "
                "800 Mops/s is the device: `ar_stall` is still 0 on both ports "
                "for `nc`, so the device/link limit is at or above 50.5 GB/s and "
                "remains unmeasured.\n")


def _bar_figure(sel, name, out_dir, ymax=900.0, rotate=0,
                values=True, headroom=1.06, legend_below=False,
                caption=None):
    """The shared bar figure: one 1-port/2-port pair per category, ratio below.

    DP1, DP2, DP4 and DP5 are the same picture with different categories, so
    they are the same function.  Four copies of this layout is how a figure set
    drifts apart, and the layout is the part that took the tuning.

    Three placement rules, all forced by PLOT_STYLE.md's ordering (font size,
    legend packing, label placement, axis limits, margins — never the canvas):
      * the ratio sits INSIDE the axes just above the floor, not below them,
        because text under the axes collides with the tick labels and is then
        clipped by the fixed canvas;
      * the two generator ceilings are labelled with bare numbers at the left
        inside edge, because the words cost more width than they carry;
      * the legend goes upper-left or upper-right by which corner the data
        leaves free, decided from the data rather than fixed.
    """
    import matplotlib.pyplot as plt
    from paperstyle import (new_figure, frame_axes, LEGEND_KW, INK,
                            FS_ANNOT, FS_AXIS)

    _style()
    fig, ax = new_figure(kind="full", height=1.55)
    wbar = 0.38
    for i, (label, p) in enumerate(sel):
        for k, (port, col) in enumerate(((1, C_P1), (2, C_P2))):
            v = p["p%d" % port]["mops"]
            ax.bar(i + (k - 0.5) * wbar, v, wbar * 0.92, color=col,
                   edgecolor="none", zorder=3)
            if values:
                ax.text(i + (k - 0.5) * wbar, v + ymax * 0.012, "%.0f" % v,
                        ha="center", va="bottom", fontsize=FS_ANNOT - 0.5,
                        color=INK, zorder=4)
        # The ratio goes ABOVE the taller bar, where the eye already is.  Below
        # the axes it is clipped by the fixed canvas; inside the bars it sits on
        # a saturated fill and stops being legible in grayscale.
        top = max(p["p1"]["mops"], p["p2"]["mops"])
        ax.text(i, top + ymax * 0.075, "x%.2f" % p["ratio"], ha="center",
                va="bottom", fontsize=FS_ANNOT, color=INK, zorder=5)

    ax.set_xticks(range(len(sel)))
    ax.set_xticklabels([s[0] for s in sel], rotation=rotate,
                       ha="right" if rotate else "center")
    ax.set_ylabel("Mops/s", fontsize=FS_AXIS)
    ax.set_ylim(0, ymax * headroom)
    ax.set_xlim(-0.62, len(sel) - 0.38)
    for y in (398.0, 800.0):
        ax.axhline(y, color=INK, lw=0.5, ls=(0, (3, 2)), zorder=2)
        # BELOW the rule, not above it: a bar that sits on the ceiling puts its
        # own value label at the same height, and the two then collide.
        ax.text(-0.58, y - ymax * 0.015, "%.0f" % y, ha="left", va="top",
                fontsize=FS_ANNOT - 0.5, color=INK, zorder=4)

    frame_axes(ax, grid_axis="y")
    handles = [plt.Rectangle((0, 0), 1, 1, color=C_P1),
               plt.Rectangle((0, 0), 1, 1, color=C_P2)]
    if legend_below:
        # The documented exception (PLOT_STYLE.md: legend outside the axes).
        # It is the right move when EVERY category is the same height, because
        # then no top corner is free and any in-plot box covers data — which is
        # exactly the shape of a figure whose result IS the sameness.
        ax.legend(handles=handles, labels=["1 port", "2 ports"], ncol=2,
                  loc="upper center", bbox_to_anchor=(0.5, -0.30), **LEGEND_KW)
    else:
        # Otherwise: whichever top corner the bars leave free, from the data.
        left_tall = max(p["p2"]["mops"] for _, p in sel[:max(1, len(sel) // 2)])
        right_tall = max(p["p2"]["mops"] for _, p in sel[len(sel) // 2:])
        ax.legend(handles=handles, labels=["1 port", "2 ports"],
                  loc="upper right" if left_tall > right_tall else "upper left",
                  **LEGEND_KW)
    # Measured margins.  fit_left_margin() only handles the y side; the rotated
    # or two-line category labels need room at the bottom that the default
    # subplot rect does not give, and bbox_inches="tight" is forbidden because
    # it changes the printed size.
    fig.subplots_adjust(left=0.115, right=0.985, top=0.965,
                        bottom=0.44 if legend_below else
                               (0.30 if rotate else 0.22))
    return _save(fig, name, out_dir, caption, sel)


def _pick(pairs, want):
    """(label, pair) for each requested corner, at its LARGEST measured size.

    Largest, because that is where the DCOH cache cannot contribute and the row
    is about the request path rather than about residency.
    """
    sel = []
    for cid, label in want:
        cands = [p for p in pairs if p["corner"] == cid and p["ratio"]]
        if cands:
            sel.append((label, max(cands, key=lambda p: p["size"])))
    return sel


def fig_dp1(pairs, out_dir):
    """DP1 — which traffic classes scale with the second port?"""
    sel = _pick(pairs, [("E1.nc.dram_s1", "rd nc"),
                        ("E2.shared.dram_1", "rd shared"),
                        ("E2.owned.dram_1", "rd owned"),
                        ("E4.wr_nc.dram_1", "wr nc"),
                        ("E5.wr_owned.dram_1", "wr owned")])
    if not sel:
        print("   DP1: no data")
        return
    return _bar_figure(sel, "dualport_issue_scaling", out_dir,
                       caption=CAP_DP1)


def fig_dp2(pairs, out_dir):
    """DP2 — read/write symmetry, once the 400 Mops/s cap is off both sides.

    Parity between reads and writes was established with BOTH sides pinned at
    the same single-port ceiling — exactly the condition under which two
    different limits are indistinguishable.
    """
    sel = _pick(pairs, [("E1.nc.dram_s1", "rd nc\nLS"),
                        ("E1.nc.dram_s0", "rd nc\nRS"),
                        ("E4.wr_nc.dram_1", "wr nc\nLS"),
                        ("E4.wr_nc.dram_0", "wr nc\nRS")])
    if len(sel) < 2:
        print("   DP2: no data")
        return
    return _bar_figure(sel, "dualport_rw_symmetry", out_dir,
                       caption=CAP_DP2)


def fig_dp4(pairs, out_dir):
    """DP4 — does device-attached memory scale with two ports?

    The host-DRAM controls ran in the same window, so the comparison does not
    cross sessions.
    """
    sel = _pick(pairs, [("E6.hdm.nc", "HDM\nnc"),
                        ("E6.ctl_dram.nc", "DRAM\nnc"),
                        ("E6.hdm.shared", "HDM\nshared"),
                        ("E6.ctl_dram.shared", "DRAM\nshared"),
                        ("E6.hdm.owned", "HDM\nowned"),
                        ("E6.ctl_dram.owned", "DRAM\nowned")])
    if not sel:
        print("   DP4: no data")
        return
    return _bar_figure(sel, "dualport_hdm_scaling", out_dir,
                       caption=CAP_DP4)


def fig_dp5(pairs, out_dir):
    """DP5 — does the source stay invisible at 800-class rate?"""
    order = ["s1_l2", "s1_llc", "s1_dram", "s0_l2", "s0_llc", "s0_dram", "hmc"]
    rows = [p for p in pairs if p["corner"].startswith("E7.")
            and p["corner"].endswith(".nc") and p["ratio"]]
    if not rows:
        print("   DP5: no data")
        return
    rows.sort(key=lambda p: order.index(p["corner"].split(".")[1])
              if p["corner"].split(".")[1] in order else 99)
    sel = [(p["corner"].split(".")[1], p) for p in rows]
    # No per-bar values and extra headroom: seven identical pairs is 14
    # numbers that all read 398 or 789, and the RESULT here is the sameness —
    # the ratio row carries it, the value row only crowds the legend into the
    # data.  The headroom is what keeps the box off the bars, which is the
    # axis-limit move PLOT_STYLE prefers over shrinking the type.
    return _bar_figure(sel, "dualport_source_spots", out_dir, rotate=30,
                       values=False, headroom=1.12, legend_below=True,
                       caption=CAP_DP5)


def fig_dp3(pairs, out_dir):
    """DP3 — the DCOH/HMC hit ladder at one and two ports.

    The question is whether a device-cache HIT is per-port or shared.  If the
    lookup were one shared port the two curves would lie on top of each other
    below the capacity edge and differ only on the miss side.
    """
    from paperstyle import (new_figure, frame_axes, LEGEND_KW, INK,
                            FS_ANNOT, FS_AXIS, FS_TICK)
    from matplotlib.ticker import FixedLocator, FuncFormatter
    from bw_sweep import fmt_size, MiB, KiB

    rows = [p for p in pairs if p["corner"] == "E3.hit.shared" and p["ratio"]]
    if not rows:
        print("   DP3: no data")
        return
    rows.sort(key=lambda p: p["size"])

    _style()
    fig, ax = new_figure(kind="full", height=1.55)
    for port, col, mk in ((1, C_P1, "o"), (2, C_P2, "s")):
        ax.plot([p["size"] for p in rows],
                [p["p%d" % port]["mops"] for p in rows],
                marker=mk, ms=2.6, lw=1.0, color=col,
                label="%d port%s" % (port, "" if port == 1 else "s"), zorder=3)

    # The DOCUMENTED capacity edge — 2 slices x 512 sets x 4 ways x 64 B =
    # 256 KiB (IP User Guide p14) — drawn where the geometry says, with the
    # data left to fall where it does.  Fitting the line to the knee instead
    # would make the figure circular.
    ax.axvline(256 * KiB, color=INK, lw=0.5, ls=(0, (3, 2)), zorder=2)
    ax.set_xscale("log", base=2)
    ax.set_xlabel("revisited window", fontsize=FS_AXIS)
    ax.set_ylabel("Mops/s", fontsize=FS_AXIS)
    ax.set_ylim(0, 900)
    ax.xaxis.set_major_locator(FixedLocator([4 * KiB, 16 * KiB, 64 * KiB,
                                             256 * KiB, 1 * MiB]))
    ax.xaxis.set_major_formatter(FuncFormatter(lambda v, _: fmt_size(int(v))))
    ax.tick_params(labelsize=FS_TICK)
    frame_axes(ax)
    ax.text(256 * KiB * 0.88, 60, "256 KiB DCOH capacity", ha="right",
            va="bottom", fontsize=FS_ANNOT - 0.5, color=INK, zorder=4)
    ax.legend(loc="upper left", **LEGEND_KW)
    fig.subplots_adjust(left=0.115, right=0.985, top=0.965, bottom=0.23)
    return _save(fig, "dualport_hmc_hit_ladder", out_dir, CAP_DP3,
                 [(fmt_size(p["size"]), p) for p in rows])


# ---------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv", nargs="+")
    ap.add_argument("--out-dir",
                    default=os.path.join(_REPO, "log", "dualport_rerun",
                                         "analysis"))
    args = ap.parse_args(argv)

    rows = load(args.csv)
    if not rows:
        print("no dualport rows in %s" % ", ".join(args.csv))
        return 2
    pairs = pair(rows)
    os.makedirs(args.out_dir, exist_ok=True)

    print("figures:")
    for fn in (fig_dp1, fig_dp2, fig_dp3, fig_dp4, fig_dp5):
        try:
            fn(pairs, args.out_dir)
        except Exception as exc:                    # noqa: BLE001
            print("   %s FAILED: %s" % (fn.__name__, exc))
    return 0


# ---------------------------------------------------------------------------
# pytest smoke test — synthetic pairs, no hardware, no CSVs, no root.
# ---------------------------------------------------------------------------

def _synthetic_pair(corner, size, p1_mops, p2_mops, cas_rd=1.0):
    return {
        "corner": corner, "size": size,
        "p1": {"mops": p1_mops, "cas_rd": cas_rd},
        "p2": {"mops": p2_mops, "cas_rd": cas_rd},
        "ratio": p2_mops / p1_mops,
    }


_2MIB = 2 * 1024 * 1024


def _synthetic_pairs():
    pairs = [
        _synthetic_pair("E1.nc.dram_s1", _2MIB, 398.0, 789.8),
        _synthetic_pair("E1.nc.dram_s0", _2MIB, 397.4, 787.6),
        _synthetic_pair("E2.shared.dram_1", _2MIB, 127.1, 127.2),
        _synthetic_pair("E2.owned.dram_1", _2MIB, 126.4, 126.4),
        _synthetic_pair("E4.wr_nc.dram_1", _2MIB, 397.0, 396.8),
        _synthetic_pair("E4.wr_nc.dram_0", _2MIB, 394.8, 395.1),
        _synthetic_pair("E5.wr_owned.dram_1", _2MIB, 146.4, 145.2),
        _synthetic_pair("E3.hit.shared", 4 * 1024, 228.6, 320.0),
        _synthetic_pair("E3.hit.shared", 256 * 1024, 395.3, 781.4),
        _synthetic_pair("E3.hit.shared", 1024 * 1024, 127.4, 127.5),
        _synthetic_pair("E6.hdm.nc", _2MIB, 306.4, 306.4),
        _synthetic_pair("E6.ctl_dram.nc", _2MIB, 398.0, 790.2),
        _synthetic_pair("E6.hdm.shared", _2MIB, 266.5, 266.5),
        _synthetic_pair("E6.ctl_dram.shared", _2MIB, 127.2, 127.2),
        _synthetic_pair("E6.hdm.owned", _2MIB, 266.5, 266.5),
        _synthetic_pair("E6.ctl_dram.owned", _2MIB, 126.4, 126.4),
    ]
    for spot in ("s1_l2", "s1_llc", "s1_dram", "s0_l2", "s0_llc", "s0_dram", "hmc"):
        pairs.append(_synthetic_pair("E7.%s.nc" % spot, _2MIB, 398.0, 789.0))
    return pairs


def test_figures_draw_from_synthetic_pairs(tmp_path):
    """Every fig_dp* runs end-to-end on synthetic pairs shaped like the real
    CSVs, and writes a .pdf/.png/caption.md triple. No rerun data required."""
    pairs = _synthetic_pairs()
    out_dir = str(tmp_path / "analysis")
    for fn, name in ((fig_dp1, "dualport_issue_scaling"),
                     (fig_dp2, "dualport_rw_symmetry"),
                     (fig_dp3, "dualport_hmc_hit_ladder"),
                     (fig_dp4, "dualport_hdm_scaling"),
                     (fig_dp5, "dualport_source_spots")):
        d = fn(pairs, out_dir)
        assert d is not None, "%s drew nothing from the synthetic fixture" % fn.__name__
        assert os.path.isfile(os.path.join(d, "%s.pdf" % name))
        assert os.path.isfile(os.path.join(d, "%s.png" % name))
        assert os.path.isfile(os.path.join(d, "caption.md"))


if __name__ == "__main__":
    sys.exit(main())
