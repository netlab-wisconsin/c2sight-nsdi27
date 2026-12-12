#!/usr/bin/env python3
"""Path 1 breakdown, the PAPER cut: five device requests as proportional
vertical stacks (breakdown_resid_p1).

The model chains, the shared BUCKET table and the TOR residencies come from
breakdown/path13/plot_path1_breakdown.py.  This cut merges some categories into
fewer drawn blocks (PAPER_MERGE) and uses the paper palette.  Canvas, bar
geometry, TOR marks, key packing and the size walk are shared with Path 2 in
paperstyle.py (PART 7, BD_*).

Output:  breakdown_resid_p1.{png,pdf}, ldir_breakdown_layout.json,
         ldir_breakdown_data.json
Run:     python3 render_ldir_breakdown.py (from any directory) [C1]
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

HERE = Path(__file__).resolve().parent
PLOTS = HERE.parents[1]                                      # doc/writing/plots
SOURCE = PLOTS / "breakdown/path13/plot_path1_breakdown.py"
sys.path.insert(0, str(PLOTS))
from paperstyle import (BREAKDOWN_PAPER_HUE, FIG_W_DESIGN, FS_D_TICK, INK,  # noqa: E402
                        BD_FIG_H, BD_Y_MIN, BD_BAR_W, BD_STRIP_W, BD_STRIP_GAP,
                        BD_TOR_OFFSET, BD_TICK_GAP_PT, BD_PNG_DPI,
                        bd_load_renderer, bd_new_panel, bd_digit_font,
                        bd_segment, bd_strip, bd_tor_mark, bd_legend,
                        bd_push_ticks_inside, bd_check_digits, bd_check_legend,
                        bd_check_ink, bd_render_walking_sizes)

# ════ parameters: edit here ══════════════════════════════════════════════════

# The bars, left to right (WOWrInvF before WrInv since 2026-09-16).
OPERATIONS = ("RdShared", "RdCurr", "ItoMWr", "WOWrInvF", "WrInv")

# Merged categories: name -> (member bucket keys, bucket whose hue it takes).
# Adjacent members draw as ONE block whose digit is their sum. [C2]
PAPER_MERGE = {
    "CHA":   (("tor", "snp"), "tor"),
    "MemWr": (("comp", "mem_wr", "dirty_wb", "partial_wr"), "mem_wr"),
}
PAPER_NAME = {key: name for name, (keys, _) in PAPER_MERGE.items() for key in keys}
# The key, checked: these names in this order. [C3]
PAPER_LEGEND = ("CHA", "DevOp", "CXLCross", "MemWr", "MemRd")

Y_MAX = BD_Y_MIN + 540       # y axis top, ns [C7]
X_LIM = (-.72, 6.85)
FIRST_X = 0.0                # the first bar centre; the last sits at 6.20 [C6]
LAST_X = 6.20
# The in-plot omission note is off (it is in the caption); set a string for an A/B. [C8]
OMISSION_NOTE = ""
NOTE_X, NOTE_TOP_MAX, NOTE_BELOW_KEY = .025, .72, 0.03   # axes fractions


# ════ the paper cut's blocks ═════════════════════════════════════════════════

def paper_bucket(renderer):
    """The shared BUCKET table with the merged categories and the paper palette
    laid over it."""
    bucket = dict(renderer.BUCKET)
    for name, (keys, hue_of) in PAPER_MERGE.items():
        _, color, hatch, ink = renderer.BUCKET[hue_of]
        for key in keys:
            bucket[key] = (name, color, hatch, ink)
    for key, (name, color, hatch, ink) in bucket.items():
        if name in BREAKDOWN_PAPER_HUE:
            bucket[key] = (name, BREAKDOWN_PAPER_HUE[name], hatch, ink)
    return bucket


def merged_blocks(segs):
    """Group a chain into drawn blocks: [(members, total_ns)], where members
    is the list of (key, ns) a block stands for, in chain order. [C4]
    """
    blocks = []
    for key, ns in segs:
        name = PAPER_NAME.get(key)
        if blocks and name is not None and blocks[-1][1] == name:
            blocks[-1][0].append((key, ns))
        else:
            blocks.append(([(key, ns)], name))
    return [(members, sum(v for _, v in members)) for members, _ in blocks]


def legend_handles(renderer, bucket, used):
    """One Patch per drawn name, in the shared LEGEND_TOP + LEGEND_BOT order."""
    handles, seen = [], set()
    for key in renderer.LEGEND_TOP + renderer.LEGEND_BOT:
        if key not in used:
            continue
        name, color, hatch, _ = bucket[key]
        identity = (name, color, hatch)
        if identity not in seen:
            handles.append(Patch(label=name, facecolor=color, hatch=hatch,
                                 edgecolor="white", linewidth=.5))
            seen.add(identity)
    # The merge is a checked contract: a drift in the shared table fails here.
    assert tuple(h.get_label() for h in handles) == PAPER_LEGEND, \
        [h.get_label() for h in handles]
    return handles


# ════ drawing ════════════════════════════════════════════════════════════════

def draw_bar(ax, renderer, bucket, font, x, bar, tick_x, drawn):
    """One bar: its merged blocks, its side strips and its TOR mark.  Appends
    the artists to `drawn` and returns the bar's audit row."""
    bottom, segments, strips = 0., [], []
    for members, ns in merged_blocks(bar["segs"]):
        spec = bucket[members[0][0]]
        patch, text, ink = bd_segment(ax, font, x, BD_Y_MIN+bottom, ns,
                                      spec[1], spec[2], text_color=spec[3])
        drawn["labels"].append((text, patch, ink))
        drawn["patches"].append(patch)
        drawn["used"].update(k for k, _ in members)
        # Each member keeps its own frame, so the TOR mark hangs off the
        # TORPipe member, not the merged block. [C11] [C12]
        member_frames, start = [], bottom
        for k, v in members:
            member_frames.append(dict(bucket=k, start_ns=start, height_ns=v))
            start += v
        segments.append(dict(bucket=spec[0], keys=[k for k, _ in members],
                             start_ns=bottom, height_ns=ns,
                             members=member_frames))
        bottom += ns
    assert bottom == bar["model"]
    for index, key, ns in bar.get("beside", []):
        start = sum(v for _, v in bar["segs"][:index-1])
        strips.append((key, start, ns))
    for key, start, ns in strips:
        drawn["patches"].append(bd_strip(ax, x+BD_BAR_W/2+BD_STRIP_GAP+BD_STRIP_W/2,
                                         BD_Y_MIN+start, ns, bucket[key][1]))
        drawn["used"].add(key)
    key = renderer.label(bar)
    tor = bar.get("tor_prq_ns", renderer.TOR_RES.get(key, ((None,),))[0][0])
    tor_start = next(m["start_ns"]+m["height_ns"]/2
                     for s in segments for m in s["members"]
                     if m["bucket"] == "tor")
    if tor is not None:
        drawn["markers"] += bd_tor_mark(ax, x-BD_BAR_W/2-BD_TOR_OFFSET,
                                        BD_Y_MIN+tor_start, BD_Y_MIN+tor_start+tor)
    return dict(corner=bar["corner"], center_x=x,
                tick_x=tick_x, orientation="vertical",
                height_scale="linear_ns", model_ns=bottom,
                bar_width=BD_BAR_W, segments=segments,
                strips=[dict(bucket=k, start_ns=s, height_ns=n)
                        for k, s, n in strips],
                tor_start_ns=tor_start, tor_residency_ns=tor)


def render_vertical(renderer, bars, seg_pt=None, leg_pt=None):
    """Draw actual ns heights; text never changes segment geometry.  Raises
    BdSegmentTooSmall / BdLegendTooBig when a size does not fit."""
    step = (LAST_X-FIRST_X)/(len(bars)-1)
    positions = tuple(FIRST_X+i*step for i in range(len(bars)))
    assert len(positions) == len(bars)
    fig, ax = bd_new_panel(X_LIM, Y_MAX, positions, [
        (b.get("tick") or renderer.OPCODE_DISPLAY[b["opcode"]]).replace("-", "-\n", 1)
        for b in bars])
    seg_pt = FS_D_TICK if seg_pt is None else seg_pt
    leg_pt = FS_D_TICK if leg_pt is None else leg_pt
    font = bd_digit_font(seg_pt)
    bucket = paper_bucket(renderer)
    drawn = dict(used=set(), patches=[], labels=[], markers=[])
    audit = [draw_bar(ax, renderer, bucket, font, x, bar, x, drawn)
             for x, bar in zip(positions, bars)]

    legend = bd_legend(ax, legend_handles(renderer, bucket, drawn["used"]), leg_pt)
    # The note hangs under the key, measured. [C13]
    fig.canvas.draw()
    leg_ax = legend.get_window_extent(fig.canvas.get_renderer()).transformed(
        ax.transAxes.inverted())
    note = ax.text(NOTE_X, min(NOTE_TOP_MAX, leg_ax.y0 - NOTE_BELOW_KEY),
                   OMISSION_NOTE, transform=ax.transAxes,
                   ha="left", va="top", fontsize=leg_pt,
                   color=INK, linespacing=1.1) if OMISSION_NOTE else None
    fig.canvas.draw()
    # Keep every opcode label inside the canvas at the fixed type size. [C14]
    tick_positions = bd_push_ticks_inside(fig, ax, positions)
    for row, tick_x in zip(audit, tick_positions):
        row["tick_x"] = tick_x
    fig.canvas.draw()

    # ── checks: each failure makes the size walk try one point smaller ──────
    draw = fig.canvas.get_renderer()
    bd_check_digits(fig, drawn["labels"], seg_pt)
    bd_check_legend(fig, legend, note, drawn["patches"], drawn["markers"], leg_pt)
    ticks = [tick.get_window_extent(draw) for tick in ax.get_xticklabels()]
    for i, (a, b) in enumerate(zip(ticks, ticks[1:])):
        assert a.x1 + BD_TICK_GAP_PT*fig.dpi/72 <= b.x0, ("Adjacent corner labels overlap", i, a, b)
    bd_check_ink(fig, leg_pt)
    # One affine transform for every segment, including 22 ns.
    scales = [p.get_window_extent(draw).height/p.get_height() for p in drawn["patches"]]
    assert max(scales)-min(scales) < 1e-10

    for extension in ("png", "pdf"):
        fig.savefig(HERE/f"breakdown_resid_p1.{extension}", dpi=BD_PNG_DPI)
    plt.close(fig)
    (HERE/"ldir_breakdown_layout.json").write_text(json.dumps(dict(
        canvas_inches=[FIG_W_DESIGN, BD_FIG_H], segment_font_pt=seg_pt,
        furniture_font_pt=FS_D_TICK, legend_font_pt=leg_pt,
        y_min_ns=BD_Y_MIN, y_max_ns=Y_MAX,
        segment_frame="model ns; drawn at y_min_ns + start_ns",
        paper_merge={name: list(keys) for name, (keys, _) in PAPER_MERGE.items()},
        legend=list(PAPER_LEGEND),
        points_per_ns=scales[0]*72/fig.dpi,
        strip_width=BD_STRIP_W,
        omission_note=OMISSION_NOTE,
        png_dpi=BD_PNG_DPI, layout_checks="PASS",
        bars=audit), indent=2)+"\n")
    print(f"Vertical proportional layout: {len(bars)} bars, furniture "
          f"{FS_D_TICK:g} pt, segment digits {seg_pt:g} pt, key and note {leg_pt:g} pt, "
          "all labels fit; legend/note/ticks/ink checks PASS")


def main():
    renderer = bd_load_renderer("ldir_breakdown_source", SOURCE)
    bars = renderer.add_path_bars(renderer.all_bars((1,)), (1,), "paper",
                                  regime_dict=True)
    by_opcode = {bar["opcode"]: bar for bar in bars if bar["name"] == "InterD"}
    bars = [by_opcode[opcode] for opcode in OPERATIONS]
    assert len(bars) == 5
    assert tuple(bar["opcode"] for bar in bars) == OPERATIONS
    for bar in bars:
        if bar.get("partial_write"):
            assert bar["event_reconstruction"]
            assert bar["model"] == 517 and bar["meas"]["GDir"] == 540
            assert bar["tor_prq_ns"] == bar["source_record"]["prq_mean_ns"]
    bd_render_walking_sizes(render_vertical, renderer, bars)

    audit = []
    for bar in bars:
        audit.append({
            "opcode": bar["opcode"], "corner": bar["corner"],
            "measured_ns": bar["meas_full"]["GDir"],
            "omitted_ns": bar["dropped_ns"], "model_ns": bar["model"],
            "residual_ns": -bar["resid"]["GDir"],
            "segments": bar["segs"],
            "source_run": bar.get("source_run", renderer.SOURCE_RUN.get(renderer.label(bar))),
        })
        if bar.get("event_reconstruction"):
            revision = bar["source_record"]
            audit[-1].update(
                model_full_ns=revision["model_ns"],
                model_source="doc/writing/plots/breakdown/partial_writes/data/path1_ncp_revision.json",
                model_status=revision["kind"],
                tor_prq_ns=revision["prq_mean_ns"],
                tor_scope=revision["prq_scope"],
                tor_anchor=revision["prq_model_anchor"],
                limitations=revision["limitations"],
            )
    (HERE / "ldir_breakdown_data.json").write_text(json.dumps(audit, indent=2) + "\n")


if __name__ == "__main__":
    main()
