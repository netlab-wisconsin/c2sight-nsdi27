#!/usr/bin/env python3
"""Path 2 breakdown, the PAPER cut: four device writes as proportional
vertical stacks (breakdown_resid_p2), matching Path 1.

The model chains, the shared BUCKET table and the TOR residencies come from
breakdown/path24/plot_gdir_lat_breakdown.py.  This cut rewrites each chain
into fewer drawn blocks (paper_chain), drops some side strips and uses the
paper palette.  Canvas, bar geometry, TOR marks, key packing and the size walk
are shared with Path 1 in paperstyle.py (PART 7, BD_*).

Output:  breakdown_resid_p2.{png,pdf}, gdir_breakdown_layout.json,
         gdir_breakdown_data.json
Run:     python3 render_gdir_breakdown.py (from any directory)
"""
from __future__ import annotations

from copy import deepcopy
import json
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

HERE = Path(__file__).resolve().parent
PLOTS = HERE.parents[1]                                      # doc/writing/plots
SOURCE = PLOTS / "breakdown/path24/plot_gdir_lat_breakdown.py"
sys.path.insert(0, str(PLOTS))
from paperstyle import (BREAKDOWN_PAPER_HUE, WRITE_ABBREVIATIONS,  # noqa: E402
                        FIG_W_DESIGN, FS_D_TICK, INK, RESIDUAL,
                        BD_FIG_H, BD_Y_MIN, BD_BAR_W, BD_STRIP_W, BD_STRIP_GAP,
                        BD_TOR_OFFSET, BD_TICK_GAP_PT, BD_TICK_RIGHT_PT,
                        BD_PNG_DPI, bd_load_renderer, bd_new_panel,
                        bd_digit_font, bd_segment, bd_strip, bd_tor_mark,
                        bd_legend, bd_push_ticks_inside, bd_check_digits,
                        bd_check_legend, bd_check_ink, bd_render_walking_sizes)

# ════ parameters: edit here ══════════════════════════════════════════════════

# The bars, left to right; the host NTW bar was dropped on 2026-09-16. [C1]
OPERATIONS = ("ItoMWr", "WOWrInvF", "WrInv", "WOWrInv")

# The drawn blocks (paper_chain): each merged name takes this bucket's hue. [C2]
PAPER_HUE = {"CHA": "tor", "UPI RT": "upi", "MemWr": "mem_wr"}
PAPER_RENAME = {"gdir": "MemRd"}           # single-member blocks renamed
# Side strips not drawn: LDirLkup, Routing, RDirLkup. [C3]
PAPER_DROP_STRIPS = ("uncore", "data_fwd", "rdir")
PAPER_LEGEND = ("CHA", "DevOp", "MemRd", "UPI RT", "CXLCross", "MemWr")

Y_MAX = BD_Y_MIN + 560                     # y axis top, ns [C5]
X_LIM = (-.7, 7.1)
POSITIONS = tuple(0.0 + i*6.2/3 for i in range(4))   # four bars, evenly spread [C6]
# The digit height may pass its box by this much (26 pt digits in 22 ns boxes). [C9]
SEG_H_BLEED_PT = 4.0
RESIDUAL_MIN_NS = 25                       # a partial-write residual above this is drawn as "?"
# The in-plot omission note is off (it is in the caption); set a string for an A/B. [C7]
OMISSION_NOTE = ""
NOTE_XY = (.533, .97)                      # its top-left corner, axes fractions
NOTE_RIGHT_OF_KEY = 0.04                   # its least distance right of the key, axes fraction


# ════ the paper cut's blocks and strips ══════════════════════════════════════

def paper_chain(segs):
    """Rewrite a model chain into the paper's drawn blocks:
    [(display name or None, members)], members being the (key, ns) segments
    each block stands for.  None = the shared table's own name. [C4]
    """
    out, i, n = [], 0, len(segs)
    while i < n:
        key, ns = segs[i]
        if (key == "upi" and i+2 < n
                and segs[i+1][0] == "tor" and segs[i+2][0] == "upi"):
            out.append(("UPI RT", list(segs[i:i+3])))
            i += 3
        elif key == "tor":
            out.append(("CHA", [segs[i]]))
            i += 1
        elif key == "comp":
            if i+1 < n and segs[i+1][0] == "mem_wr":
                out.append(("MemWr", [segs[i], segs[i+1]]))
                i += 2
            elif out and out[-1][0] == "MemWr" and len(out[-1][1]) == 1:
                out[-1][1].append(segs[i])          # mem_wr · comp
                i += 1
            else:
                out.append(("CHA", [segs[i]]))
                i += 1
        elif key == "mem_wr":
            out.append(("MemWr", [segs[i]]))
            i += 1
        else:
            out.append((None, [segs[i]]))
            i += 1
    return out


def paper_spec(renderer, name, key):
    """(display name, colour, hatch, digit colour) for a drawn block or strip,
    in the paper palette."""
    if name is None:
        spec = renderer.BUCKET[key]
        name = PAPER_RENAME.get(key, spec[0])
        _, color, hatch, ink = spec
    else:
        _, color, hatch, ink = renderer.BUCKET[PAPER_HUE[name]]
    return (name, BREAKDOWN_PAPER_HUE.get(name, color), hatch, ink)


def parallel_strips(bar):
    """Preserve the source branches in model ns, packing overlaps to the right."""
    starts = [0.]
    for _, ns in bar["segs"]:
        starts.append(starts[-1] + ns)
    strips = []

    def put(key, start, height, first_level=0):
        level = first_level
        while any(s["level"] == level and start < s["start_ns"]+s["height_ns"]
                  and start+height > s["start_ns"] for s in strips):
            level += 1
        strips.append(dict(bucket=key, start_ns=start, height_ns=height, level=level))
        return level

    visits = [i for i, (key, _) in enumerate(bar["segs"]) if key == "tor"]
    assert len(visits) == len(bar["par"])
    for index, (key, ns) in zip(visits, bar["par"]):
        put(key, starts[index], ns/2)
    for seq, key, ns in bar.get("under", []):
        assert ns == bar["segs"][seq-1][1]/2
        put(key, starts[seq-1]+ns, ns)
    hidden = []
    for fork, legs in bar.get("hidden_groups", []):
        start = starts[fork]
        # Keep all legs of one branch in the same lane.
        level = 0
        end = start + sum(ns for _, ns in legs)
        while any(s["level"] == level and start < s["start_ns"]+s["height_ns"]
                  and end > s["start_ns"] for s in strips):
            level += 1
        for key, ns in legs:
            put(key, start, ns, level)
            hidden.append((start, level))
            start += ns
    for seq, key, ns in bar.get("beside", []):
        put(key, starts[seq-1], ns)
    for index, key, ns in bar.get("beside_hidden", []):
        start, level = hidden[index-1]
        put(key, start, ns, level+1)
    return strips


def legend_handles(used):
    """One Patch per drawn name, in PAPER_LEGEND order (checked). [C11]"""
    assert {u[0] for u in used} == set(PAPER_LEGEND), sorted(used)
    handles = []
    for name in PAPER_LEGEND:
        (_, color, hatch), = [u for u in used if u[0] == name]
        handles.append(Patch(label=name, facecolor=color, hatch=hatch,
                             edgecolor="white", linewidth=.5))
    return handles


# ════ drawing ════════════════════════════════════════════════════════════════

def draw_bar(ax, renderer, font, x, bar, drawn):
    """One bar: its blocks, a residual block if any, its strips (dropped ones
    removed, lanes renumbered) and its TOR mark.  Returns the audit row."""
    bottom, segments = 0., []
    for name, members in paper_chain(bar["segs"]):
        spec = paper_spec(renderer, name, members[0][0])
        ns = sum(v for _, v in members)
        patch, text, ink = bd_segment(ax, font, x, BD_Y_MIN+bottom, ns,
                                      spec[1], spec[2], text_color=spec[3])
        drawn["patches"].append(patch)
        drawn["labels"].append((text, patch, ink))
        drawn["used"].add(spec[:3])
        # Every member keeps its own frame (the TOR anchor is a member's midpoint).
        frames, start = [], bottom
        for key, v in members:
            frames.append(dict(bucket=key, start_ns=start, height_ns=v))
            start += v
        segments.append(dict(bucket=spec[0], keys=[k for k, _ in members],
                             start_ns=bottom, height_ns=ns, members=frames))
        bottom += ns
    assert bottom == bar["model"]
    residual = -bar["resid"] if bar.get("partial_write") and -bar["resid"] > RESIDUAL_MIN_NS else 0.
    if residual:
        patch, text, ink = bd_segment(ax, font, x, BD_Y_MIN+bottom, residual,
                                      RESIDUAL, number="?")
        drawn["patches"].append(patch)
        drawn["labels"].append((text, patch, ink))
    packed = parallel_strips(bar)
    strips = [dict(s) for s in packed if s["bucket"] not in PAPER_DROP_STRIPS]
    dropped = [s for s in packed if s["bucket"] in PAPER_DROP_STRIPS]
    lanes = sorted({s["level"] for s in strips})
    for s in strips:
        s["packed_level"], s["level"] = s["level"], lanes.index(s["level"])
    for strip in strips:
        key, start, ns, level = (strip[k] for k in
                                ("bucket", "start_ns", "height_ns", "level"))
        sx = x+BD_BAR_W/2+BD_STRIP_GAP+BD_STRIP_W/2+level*(BD_STRIP_W+BD_STRIP_GAP)
        sspec = paper_spec(renderer, None, key)
        drawn["patches"].append(bd_strip(ax, sx, BD_Y_MIN+start, ns, sspec[1]))
        drawn["used"].add(sspec[:3])
    tor = bar.get("tor_prq_ns", renderer.TOR_RES.get(renderer.label(bar), ((None,),))[0][0])
    tor_start = next(m["start_ns"]+m["height_ns"]/2
                     for s in segments for m in s["members"]
                     if m["bucket"] == "tor")
    if tor is not None:
        start = BD_Y_MIN+tor_start
        drawn["markers"].extend(bd_tor_mark(ax, x-BD_BAR_W/2-BD_TOR_OFFSET,
                                            start, start+tor))
    return dict(corner=bar["corner"], opcode=bar["opcode"], center_x=x,
                orientation="vertical", height_scale="linear_ns",
                model_ns=bottom, residual_drawn_ns=residual,
                total_height_ns=bottom+residual, bar_width=BD_BAR_W,
                segments=segments, strips=strips, strips_dropped=dropped,
                tor_start_ns=tor_start,
                tor_residency_ns=tor)


def place_note(fig, ax, legend, leg_pt):
    """The omission note right of the key, pulled back if it passes the
    canvas edge; None when OMISSION_NOTE is empty. [C12] [C13]
    """
    fig.canvas.draw()
    leg_ax = legend.get_window_extent(fig.canvas.get_renderer()).transformed(
        ax.transAxes.inverted())
    note_x = max(NOTE_XY[0], leg_ax.x1 + NOTE_RIGHT_OF_KEY)
    note = ax.text(note_x, NOTE_XY[1], OMISSION_NOTE, transform=ax.transAxes,
                   ha="left", va="top", fontsize=leg_pt,
                   color=INK, linespacing=1.1) if OMISSION_NOTE else None
    fig.canvas.draw()
    if note is not None:
        nb = note.get_window_extent(fig.canvas.get_renderer())
        over_px = nb.x1 - (fig.bbox.x1 - BD_TICK_RIGHT_PT*fig.dpi/72)
        if over_px > 0:
            note.set_x(note_x - over_px / ax.get_window_extent(fig.canvas.get_renderer()).width)
    return note


def render_vertical(renderer, bars, seg_pt=None, leg_pt=None):
    """Draw actual ns heights; text never changes segment geometry.  Raises
    BdSegmentTooSmall / BdLegendTooBig when a size does not fit."""
    positions = POSITIONS
    assert len(positions) == len(bars)
    fig, ax = bd_new_panel(X_LIM, Y_MAX, positions, [
        WRITE_ABBREVIATIONS.get(b["opcode"], b["opcode"]).replace("-", "-\n", 1)
        for b in bars])
    seg_pt = FS_D_TICK if seg_pt is None else seg_pt
    leg_pt = FS_D_TICK if leg_pt is None else leg_pt
    font = bd_digit_font(seg_pt)
    drawn = dict(used=set(), patches=[], labels=[], markers=[])
    audit = [draw_bar(ax, renderer, font, x, bar, drawn)
             for x, bar in zip(positions, bars)]

    legend = bd_legend(ax, legend_handles(drawn["used"]), leg_pt)
    note = place_note(fig, ax, legend, leg_pt)
    fig.canvas.draw()
    draw = fig.canvas.get_renderer()
    # Fit opcode labels at the same fixed type size within the page margins.
    tick_positions = bd_push_ticks_inside(fig, ax, positions)
    for row, tick_x in zip(audit, tick_positions):
        row["tick_x"] = tick_x
    fig.canvas.draw()

    # ── checks: each failure makes the size walk try one point smaller ──────
    bd_check_digits(fig, drawn["labels"], seg_pt, bleed_pt=SEG_H_BLEED_PT)
    bd_check_legend(fig, legend, note, drawn["patches"], drawn["markers"], leg_pt)
    gap = BD_TICK_GAP_PT*fig.dpi/72
    ticks = [tick.get_window_extent(draw) for tick in ax.get_xticklabels()]
    assert all(a.x1+gap-.01 <= b.x0 for a, b in zip(ticks, ticks[1:]))
    bd_check_ink(fig, leg_pt)
    scales = [p.get_window_extent(draw).height/p.get_height() for p in drawn["patches"]]
    assert max(scales)-min(scales) < 1e-10
    # The audit rows are in the 0-based model frame; the axis holds Y_MAX-BD_Y_MIN.
    assert all(max(row["total_height_ns"],
                   row["tor_start_ns"]+(row["tor_residency_ns"] or 0)) < Y_MAX-BD_Y_MIN
               for row in audit)

    for extension in ("png", "pdf"):
        fig.savefig(HERE/f"breakdown_resid_p2.{extension}", dpi=BD_PNG_DPI)
    plt.close(fig)
    (HERE/"gdir_breakdown_layout.json").write_text(json.dumps(dict(
        canvas_inches=[FIG_W_DESIGN, BD_FIG_H], segment_font_pt=seg_pt,
        furniture_font_pt=FS_D_TICK, legend_font_pt=leg_pt,
        y_min_ns=BD_Y_MIN, y_max_ns=Y_MAX,
        segment_frame="model ns; drawn at y_min_ns + start_ns",
        paper_chain={"CHA": "first TORPipe 22; any Routing 30 not next to a memory write",
                     "UPI RT": "upi 32 + tor 22 + upi 32",
                     "MemWr": "Routing 30 + memory write 30, either order",
                     "MemRd": "the shared table's gdir 67, renamed"},
        strips_dropped=list(PAPER_DROP_STRIPS),
        legend=list(PAPER_LEGEND),
        points_per_ns=scales[0]*72/fig.dpi,
        strip_width=BD_STRIP_W, omission_note=OMISSION_NOTE,
        png_dpi=BD_PNG_DPI, layout_checks="PASS",
        bars=audit), indent=2)+"\n")
    print(f"Vertical proportional layout: {len(bars)} bars, furniture {FS_D_TICK:g} pt, segment digits {seg_pt:g} pt, key and note {leg_pt:g} pt; "
          "segment/legend/note/tick/ink checks PASS")


def main():
    renderer = bd_load_renderer("gdir_breakdown_source", SOURCE)
    bars = renderer.add_path_bars(renderer.load_bars((2,)), (2,), "paper",
                                  regime_dict=False)
    by_opcode = {bar["opcode"]: bar for bar in bars}
    bars = [by_opcode[opcode] for opcode in OPERATIONS]
    # Paper selection: WOWrInv takes WOWrInvF's full-line parallel branch
    # (same initial CXL45/TOR22; strips add no model time).
    assert by_opcode["WOWrInv"]["segs"][:2] == by_opcode["WOWrInvF"]["segs"][:2]
    for key in ("hidden", "hidden_groups", "fork_after", "beside_hidden"):
        by_opcode["WOWrInv"][key] = deepcopy(by_opcode["WOWrInvF"][key])
    tor_source = json.loads((HERE/"data/partial_tor_residency.json").read_text())
    assert tor_source["mask"] == "lo63" and tor_source["timing_mode"] == "fenced"
    for opcode, observation in tor_source["bars"].items():
        reps = observation["replicates"]
        assert len(reps) == 3 and all(r["windows"] == 30 for r in reps)
        assert abs(observation["mean_ns"]-sum(r["mean_ns"] for r in reps)/3) < 1e-9
        by_opcode[opcode].update(tor_prq_ns=observation["mean_ns"],
                                 tor_scope=tor_source["scope"],
                                 tor_anchor=tor_source["anchor"],
                                 tor_source_run=tor_source["source_run"])
    bd_render_walking_sizes(render_vertical, renderer, bars)

    audit = [{
        "label": renderer.label(bar), "opcode": bar["opcode"],
        "corner": bar["corner"], "measured_ns": bar["meas_full"],
        "omitted_ns": bar["dropped_ns"], "model_ns": bar["model"],
        "residual_ns": -bar["resid"], "segments": bar["segs"],
        "source_run": bar.get("source_run"),
    } for bar in bars]
    for bar, row in zip(bars, audit):
        if "tor_prq_ns" in bar:
            row.update(tor_prq_ns=bar["tor_prq_ns"], tor_scope=bar["tor_scope"],
                       tor_anchor=bar["tor_anchor"], tor_source_run=bar["tor_source_run"],
                       tor_source="doc/writing/plots/path2/breakdown/data/partial_tor_residency.json")
        if bar.get("chain_revision"):
            row.update(
                model_full_ns=bar["source_record"]["model_ns"],
                model_source="doc/writing/plots/breakdown/partial_writes/data/path2_ncp_revision.json",
                model_status=bar["status"],
            )
    (HERE / "gdir_breakdown_data.json").write_text(
        json.dumps(audit, indent=2) + "\n")


if __name__ == "__main__":
    main()
