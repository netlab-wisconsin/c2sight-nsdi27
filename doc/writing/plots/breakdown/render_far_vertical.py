#!/usr/bin/env python3
"""Path 3 and Path 4 breakdowns, the PAPER cut: the same five device requests
as breakdown_resid_p1, drawn as proportional vertical stacks with the far
side's UPI legs as their own blocks (breakdown_resid_p3 / _p4).

The model chains, the shared BUCKET table and the TOR residencies come from
breakdown/path13 (Path 3) and breakdown/path24 (Path 4).  Canvas, bar
geometry, TOR marks and the size walk are shared with Path 1 / 2 in
paperstyle.py (PART 7, BD_*).  The thin scripts path3/breakdown/ and
path4/breakdown/ call `main(path)` and own the outputs. [C1]
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

PLOTS = Path(__file__).resolve().parents[1]                 # doc/writing/plots
sys.path.insert(0, str(PLOTS))
from paperstyle import (BREAKDOWN_PAPER_HUE, FIG_W_DESIGN, FS_D_TICK,  # noqa: E402
                        BD_FIG_H, BD_Y_MIN, BD_BAR_W, BD_STRIP_W, BD_STRIP_GAP,
                        BD_TOR_OFFSET, BD_TICK_GAP_PT, BD_PNG_DPI, BD_LEGEND_KW,
                        bd_load_renderer, bd_new_panel, bd_digit_font,
                        bd_segment, bd_strip, bd_tor_mark, frame_legend_design,
                        bd_push_ticks_inside, bd_check_digits, bd_check_legend,
                        bd_check_ink, bd_render_walking_sizes)

# ════ parameters: edit here ══════════════════════════════════════════════════

# The bars, left to right: breakdown_resid_p1's five (author 2026-09-18). [C2]
OPERATIONS = ("RdShared", "RdCurr", "ItoMWr", "WOWrInvF", "WrInv")
REQUESTER = "InterC/D"

# The paper cut's block names, by bucket key.  `comp` joins MemWr when a
# memory write sits next to it, and is CHA otherwise. [C3]
PAPER_NAME = {
    "tor": "CHA", "snp": "CHA", "data_fwd": "CHA", "comp": "CHA",   # comp: see paper_chain
    "upi": "UPI",
    "link": "CXLCross",
    "gdir": "MemRd", "rmw_rd": "MemRd",
    "mem_wr": "MemWr", "gdir_upd": "MemWr", "dirty_wb": "MemWr", "partial_wr": "MemWr",
    "push": "DevOp", "hmc_fill": "DevOp", "hmc_install": "DevOp",
    "extcmp": "DevOp", "partial_prep": "DevOp", "go_retire": "DevOp",
}
MEM_WRITE_KEYS = ("mem_wr", "gdir_upd", "dirty_wb", "partial_wr")
# Adjacent members of these names fuse into one block (CHA 22+38 = 60). [C4]
PAPER_FUSE = ("CHA", "MemWr", "UPI")
# A far-side snoop between the two UPI legs is drawn inside one UPI block
# (32+38+32 = 102, author 2026-09-18). [C14]
UPI_SANDWICH_KEYS = ("snp",)
# The key, in this order (checked). [C5]
PAPER_LEGEND = ("CHA", "DevOp", "CXLCross", "UPI", "MemRd", "MemWr")
LEGEND_NCOL = 2               # two columns so the key clears the first bar [C6]
# Side strips not drawn: LDirLkup, Routing, RDirLkup (Path 4 only has them). [C7]
PAPER_DROP_STRIPS = ("uncore", "data_fwd", "rdir")

SOURCES = {3: PLOTS/"breakdown/path13/plot_path1_breakdown.py",
           4: PLOTS/"breakdown/path24/plot_gdir_lat_breakdown.py"}
Y_MAX = BD_Y_MIN + 600        # y axis top, ns; the tallest bar is WrInv 483 [C8]
X_LIM = (-.72, 6.85)          # Path 1's frame [C9]
FIRST_X, LAST_X = 0.0, 6.20
SEG_H_BLEED_PT = 4.0          # digits may pass a 22 ns box by this much [C10]
DIGIT_MIN_NS = 20             # a shorter block (Path 4's 15 ns Routing) has no digit [C13]


# ════ the paper cut's blocks and strips ══════════════════════════════════════

def paper_chain(segs):
    """Rewrite a model chain into drawn blocks [(name, members)], members
    being the (key, ns) segments a block stands for. [C3] [C4]"""
    out = []
    for i, (key, ns) in enumerate(segs):
        prev_key = segs[i-1][0] if i else None
        next_key = segs[i+1][0] if i+1 < len(segs) else None
        if key == "comp":
            name = "MemWr" if prev_key in MEM_WRITE_KEYS or next_key in MEM_WRITE_KEYS else "CHA"
        elif key in UPI_SANDWICH_KEYS and prev_key == "upi" and next_key == "upi":
            name = "UPI"                                   # [C14]
        else:
            name = PAPER_NAME[key]
        if out and name in PAPER_FUSE and out[-1][0] == name:
            out[-1][1].append((key, ns))
        else:
            out.append((name, [(key, ns)]))
    return out


def paper_spec(renderer, key, name=None):
    """(display name, colour, hatch, digit colour) for a block or strip."""
    _, color, hatch, ink = renderer.BUCKET[key]
    name = PAPER_NAME[key] if name is None else name
    return (name, BREAKDOWN_PAPER_HUE[name], hatch, ink)


def parallel_strips(bar):
    """Path 4's side branches in model ns, packed to the right (the Path 2
    paper cut's rule); Path 3 bars carry only `beside`. [C11]"""
    starts = [0.]
    for _, ns in bar["segs"]:
        starts.append(starts[-1]+ns)
    strips = []

    def put(key, start, height, first_level=0):
        level = first_level
        while any(s["level"] == level and start < s["start_ns"]+s["height_ns"]
                  and start+height > s["start_ns"] for s in strips):
            level += 1
        strips.append(dict(bucket=key, start_ns=start, height_ns=height, level=level))
        return level

    if bar.get("par"):
        visits = [i for i, (key, _) in enumerate(bar["segs"]) if key == "tor"]
        assert len(visits) == len(bar["par"])
        for index, (key, ns) in zip(visits, bar["par"]):
            put(key, starts[index], ns/2)
    for seq, key, ns in bar.get("under") or []:
        put(key, starts[seq-1]+ns, ns)
    hidden = []
    groups = bar.get("hidden_groups") or []
    if bar.get("hidden"):                     # Path 3's one-group spelling
        groups = groups+[(bar["fork_after"], bar["hidden"])]
    for fork, legs in groups:
        start, level = starts[fork], 0
        end = start+sum(ns for _, ns in legs)
        while any(s["level"] == level and start < s["start_ns"]+s["height_ns"]
                  and end > s["start_ns"] for s in strips):
            level += 1
        for key, ns in legs:
            put(key, start, ns, level)
            hidden.append((start, level))
            start += ns
    for seq, key, ns in bar.get("beside") or []:
        put(key, starts[seq-1], ns)
    for index, key, ns in bar.get("beside_hidden") or []:
        start, level = hidden[index-1]
        put(key, start, ns, level+1)
    return strips


def legend_handles(used):
    """One Patch per drawn name, in PAPER_LEGEND order (checked). [C5]"""
    assert {u[0] for u in used} == set(PAPER_LEGEND), sorted(used)
    handles = []
    for name in PAPER_LEGEND:
        (_, color, hatch), = [u for u in used if u[0] == name]
        handles.append(Patch(label=name, facecolor=color, hatch=hatch,
                             edgecolor="white", linewidth=.5))
    return handles


# ════ drawing ════════════════════════════════════════════════════════════════

def draw_bar(ax, renderer, font, x, bar, drawn):
    """One bar: its blocks, its strips (dropped ones removed, lanes
    renumbered) and its TOR mark.  Returns the audit row."""
    bottom, segments = 0., []
    for name, members in paper_chain(bar["segs"]):
        spec = paper_spec(renderer, members[0][0], name)
        ns = sum(v for _, v in members)
        patch, text, ink = bd_segment(ax, font, x, BD_Y_MIN+bottom, ns,
                                      spec[1], spec[2], text_color=spec[3])
        drawn["patches"].append(patch)
        if ns >= DIGIT_MIN_NS:
            drawn["labels"].append((text, patch, ink))
        else:
            text.remove()
        drawn["used"].add(spec[:3])
        frames, start = [], bottom
        for key, v in members:
            frames.append(dict(bucket=key, start_ns=start, height_ns=v))
            start += v
        segments.append(dict(bucket=name, keys=[k for k, _ in members],
                             start_ns=bottom, height_ns=ns, members=frames))
        bottom += ns
    assert bottom == bar["model"]
    packed = parallel_strips(bar)
    strips = [dict(s) for s in packed if s["bucket"] not in PAPER_DROP_STRIPS]
    dropped = [s for s in packed if s["bucket"] in PAPER_DROP_STRIPS]
    lanes = sorted({s["level"] for s in strips})
    for s in strips:
        s["packed_level"], s["level"] = s["level"], lanes.index(s["level"])
        sx = (x+BD_BAR_W/2+BD_STRIP_GAP+BD_STRIP_W/2
              + s["level"]*(BD_STRIP_W+BD_STRIP_GAP))
        sspec = paper_spec(renderer, s["bucket"])
        drawn["patches"].append(bd_strip(ax, sx, BD_Y_MIN+s["start_ns"],
                                         s["height_ns"], sspec[1]))
        drawn["used"].add(sspec[:3])
    # The requester-side residency only (the first TOR_RES value). [C12]
    tor = bar.get("tor_prq_ns",
                  renderer.TOR_RES.get(renderer.label(bar), ((None,),))[0][0])
    tor_start = next(m["start_ns"]+m["height_ns"]/2
                     for s in segments for m in s["members"] if m["bucket"] == "tor")
    if tor is not None:
        start = BD_Y_MIN+tor_start
        drawn["markers"].extend(bd_tor_mark(ax, x-BD_BAR_W/2-BD_TOR_OFFSET,
                                            start, start+tor))
    return dict(corner=bar["corner"], opcode=bar["opcode"], center_x=x,
                orientation="vertical", height_scale="linear_ns",
                model_ns=bottom, bar_width=BD_BAR_W, segments=segments,
                strips=strips, strips_dropped=dropped,
                tor_start_ns=tor_start, tor_residency_ns=tor)


def render_vertical(renderer, bars, out_dir, stem, seg_pt=None, leg_pt=None):
    """Draw actual ns heights; text never changes segment geometry.  Raises
    BdSegmentTooSmall / BdLegendTooBig when a size does not fit."""
    step = (LAST_X-FIRST_X)/(len(bars)-1)
    positions = tuple(FIRST_X+i*step for i in range(len(bars)))
    fig, ax = bd_new_panel(X_LIM, Y_MAX, positions, [
        (b.get("tick") or renderer.OPCODE_DISPLAY[b["opcode"]]).replace("-", "-\n", 1)
        for b in bars])
    seg_pt = FS_D_TICK if seg_pt is None else seg_pt
    leg_pt = FS_D_TICK if leg_pt is None else leg_pt
    font = bd_digit_font(seg_pt)
    drawn = dict(used=set(), patches=[], labels=[], markers=[])
    audit = [draw_bar(ax, renderer, font, x, bar, drawn)
             for x, bar in zip(positions, bars)]

    legend = ax.legend(handles=legend_handles(drawn["used"]), fontsize=leg_pt,
                       **{**BD_LEGEND_KW, "ncol": LEGEND_NCOL})
    frame_legend_design(legend)
    fig.canvas.draw()
    tick_positions = bd_push_ticks_inside(fig, ax, positions)
    for row, tick_x in zip(audit, tick_positions):
        row["tick_x"] = tick_x
    fig.canvas.draw()

    # ── checks: each failure makes the size walk try one point smaller ──────
    draw = fig.canvas.get_renderer()
    bd_check_digits(fig, drawn["labels"], seg_pt, bleed_pt=SEG_H_BLEED_PT)
    bd_check_legend(fig, legend, None, drawn["patches"], drawn["markers"], leg_pt)
    gap = BD_TICK_GAP_PT*fig.dpi/72
    ticks = [tick.get_window_extent(draw) for tick in ax.get_xticklabels()]
    assert all(a.x1+gap-.01 <= b.x0 for a, b in zip(ticks, ticks[1:]))
    bd_check_ink(fig, leg_pt)
    scales = [p.get_window_extent(draw).height/p.get_height() for p in drawn["patches"]]
    assert max(scales)-min(scales) < 1e-10
    assert all(max(row["model_ns"], row["tor_start_ns"]+(row["tor_residency_ns"] or 0))
               < Y_MAX-BD_Y_MIN for row in audit)

    for extension in ("png", "pdf"):
        fig.savefig(out_dir/f"{stem}.{extension}", dpi=BD_PNG_DPI)
    plt.close(fig)
    (out_dir/f"{stem}_layout.json").write_text(json.dumps(dict(
        canvas_inches=[FIG_W_DESIGN, BD_FIG_H], segment_font_pt=seg_pt,
        furniture_font_pt=FS_D_TICK, legend_font_pt=leg_pt,
        y_min_ns=BD_Y_MIN, y_max_ns=Y_MAX,
        segment_frame="model ns; drawn at y_min_ns + start_ns",
        paper_name=PAPER_NAME, paper_fuse=list(PAPER_FUSE),
        comp_rule="MemWr next to a memory write, else CHA",
        upi_rule="a snp between two upi legs joins one UPI block",
        strips_dropped=list(PAPER_DROP_STRIPS), digit_min_ns=DIGIT_MIN_NS,
        legend=list(PAPER_LEGEND),
        legend_ncol=LEGEND_NCOL, points_per_ns=scales[0]*72/fig.dpi,
        strip_width=BD_STRIP_W, png_dpi=BD_PNG_DPI, layout_checks="PASS",
        bars=audit), indent=2)+"\n")
    print(f"{stem}: vertical proportional layout, {len(bars)} bars, furniture "
          f"{FS_D_TICK:g} pt, segment digits {seg_pt:g} pt, key {leg_pt:g} pt; "
          "segment/legend/tick/ink checks PASS")


def load_bars(path):
    """The paper-cut bars of `path` (3 or 4), in OPERATIONS order."""
    renderer = bd_load_renderer(f"far_breakdown_source_p{path}", SOURCES[path])
    if path == 3:
        bars = renderer.add_path_bars(renderer.all_bars((3,)), (3,), "paper",
                                      regime_dict=True)
    else:
        bars = renderer.add_path_bars(renderer.load_bars((4,)), (4,), "paper",
                                      regime_dict=False)
    by_opcode = {bar["opcode"]: bar for bar in bars if bar["name"] == REQUESTER}
    bars = [by_opcode[opcode] for opcode in OPERATIONS]
    assert tuple(bar["opcode"] for bar in bars) == OPERATIONS
    return renderer, bars


def main(path, out_dir):
    renderer, bars = load_bars(path)
    stem = f"breakdown_resid_p{path}"
    bd_render_walking_sizes(render_vertical, renderer, bars, out_dir, stem)
    audit = []
    for bar in bars:
        meas = bar["meas_full"]
        resid = bar["resid"]
        audit.append({
            "label": renderer.label(bar), "opcode": bar["opcode"],
            "corner": bar["corner"],
            "measured_ns": meas["GDir"] if isinstance(meas, dict) else meas,
            "omitted_ns": bar["dropped_ns"], "model_ns": bar["model"],
            "residual_ns": -(resid["GDir"] if isinstance(resid, dict) else resid),
            "segments": bar["segs"],
            "source_run": bar.get("source_run",
                                  renderer.SOURCE_RUN.get(renderer.label(bar))
                                  if isinstance(renderer.SOURCE_RUN, dict)
                                  else renderer.SOURCE_RUN),
        })
    (out_dir/f"{stem}_data.json").write_text(json.dumps(audit, indent=2)+"\n")


if __name__ == "__main__":
    path = int(sys.argv[1])
    main(path, PLOTS/f"path{path}/breakdown")
