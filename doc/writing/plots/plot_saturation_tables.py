#!/usr/bin/env python3
"""The saturation PAPER cut: host bandwidth curves in a box on the left, the
device's operating points in a table on the right.

Draws Path 1, Path 3, Path 2 and Path 4 (Host Bias stayed archived).  The host
curves, palette and loaders come from path1/saturation/plot_path1_saturation.py
(P1/P3) and path2/saturation/plot_path2_saturation.py (P2/P4), so the cuts
cannot drift apart; the table comes from saturation_payload_table.py.

Output:  <group>/saturation/<stem>.{pdf,png}, saturation_table_report.json
Run:     python3 plot_saturation_tables.py [--path 1 2 3 4] [C50]
"""

import argparse
import csv
import itertools
import json
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import FixedLocator, FuncFormatter
import numpy as np

import paperstyle as style
import saturation_payload_table as spt

HERE = Path(__file__).resolve().parent

# ── parameters: edit here ────────────────────────────────────────────────────
FS = style.FS_D_TICK          # every text on the figure
PAD_IN = 0.06                 # canvas edge -> outermost ink (bottom, left)
TOP_IN, BOTTOM_IN, LEFT = 0.15, 0.70, 0.15   # first-guess margins; bottom and left are then measured
Y_TITLE = "Achieved BW (GB/s)"
GAP_PT = 1.5                  # least white between a label and a curve / another label
LEGEND_GAP_PT = 8.0           # a maximum label keeps this from the legend frame (2026-09-16)
LEG_HANDLE_PT = 38.4          # = path2/bwlat/plot_gdir_bwlat.py LEG_HANDLE_PT
LEG_HANDLE_PAD = 0.30         # handletextpad [C56]
# y-limit growth steps tried until the legend and the maximum labels fit (0.02
# steps, 2026-09-16). [C59]
HEADROOM = tuple(round(1.0 + 0.02 * i, 2) for i in range(31))
BAND_ALPHA = 0.17             # the fill of a curve's band, if it has one
STRIP_NCOL = 2                # P2/P4: columns of the key strip above the box; 3 overflows the canvas [C68]
DROP_KERNELS = {"2": ("wb",), "4": ("wb",)}  # P2/P4 draw no host W curve (user 2026-09-18) [C70]
# Box height as a fraction of FIG_H_PAIR (user 2026-09-18: "reduce the height
# a little bit"): P2/P4 10 % shorter, P3 4 % -- its inset key fits no lower. [C71]
H_SCALE = {"2": 0.90, "3": 0.96, "4": 0.90}

# The legacy freeze's row keys. The display splits NCP/NC into partial/full.
LABELS = ["RdS", "RdC", "RdO", "RdOND", "NCP", "NC"]


def series(label, points, color, marker, filled, band=None, peak=True):
    """peak=False: the curve is drawn but its maximum is not labelled. [C69]"""
    return dict(label=label, points=points, color=color, marker=marker,
                filled=filled, band=band, peak=peak)


def device_rows(data_dir, figure, placement):
    """The device column of one figure, from the frozen campaign file.  Keyed
    by placement too: P1/P3 hold both `shard` and `split`, which differ. [C51]
    """
    path = Path(data_dir) / "device_op_saturation.csv"
    rows = [r for r in csv.DictReader(open(path))
            if r["figure"] == figure and r["placement"] == placement]
    if len(rows) != len(LABELS):
        raise SystemExit(f"{path}: figure {figure} placement {placement} has "
                         f"{len(rows)} rows, expected {len(LABELS)}")
    if [r["label"] for r in rows] != LABELS:
        raise SystemExit(f"{path}: figure {figure} rows are "
                         f"{[r['label'] for r in rows]}, expected {LABELS}")
    return [(r["label"], float(r["gbs_median"])) for r in rows]


def profiles():
    """{path key: everything draw() needs for that figure}."""
    p13 = style.load_module("sat_p13", HERE / "path1/saturation/plot_path1_saturation.py")
    p24 = style.load_module("sat_p24", HERE / "path2/saturation/plot_path2_saturation.py")
    # Host Bias left this engine on 2026-09-16 (archived); P2/P4 came back
    # 2026-09-18 with the paper's own figures. [C52]
    out = {}
    # P1 and P3 share one renderer module. [C53]
    for key, group in (("1", "path1"), ("3", "path3")):
        cfg = p13.PATHS[key]
        h = cfg["host"]
        out[key] = dict(
            group=group, stem=cfg["stem"], source=p13, prefix=None,
            height_in=style.FIG_H_PAIR * H_SCALE.get(key, 1.0),
            xlim=p13.X_LIM, xticks=[0, 4, 8, 12, 16], xlabel="Thread (#)",
            ylim=cfg["y_lim"], yticks=cfg["y_ticks"],
            curves=[series(f"{h} R", p13.load_host()[h], cfg["c_host_r"], "o", True),
                    series(f"{h} W", p13.load_host_wr()[0][h], p13.C_HOST_W, "s", False)],
            table=spt.path_spec(device_rows(p13.DATA, key, "shard"),
                                spt.load_partial(p13.DATA, key)),
            sources=[str(Path(p13.DATA) / name) for name in
                     ("host_curves.csv", "host_curves_wr.csv", "device_op_saturation.csv",
                      "partial_write_saturation.csv")],
        )
    # P2 and P4 share the other renderer module.
    assert p24.HOST_SOURCE == "selfload"
    host = p24.read_csv(str(Path(p24.DATA) / "host_selfload.csv"))
    for key in ("2", "4"):
        cfg = p24.PATHS[key]
        arm = cfg["arm"]
        h = cfg["host"]
        curves = [series(f"{h} R", p24.host_rows(host, arm), cfg["c_host_r"],
                         "o", True, p24.host_band(host, arm))]
        # NT W carries no maximum label: above its peak it can only hit the
        # R curve, and the y limit that clears it empties half the box. [C69]
        curves.extend(series(f"{h} {suffix}", p24.host_wr_rows(host, arm, kernel),
                             color, marker, False, peak=(kernel != "nt"))
                      for kernel, suffix, color, marker in p24.host_wr_kernels()
                      if kernel not in DROP_KERNELS.get(key, ()))
        # Labelled like P1 ("IntraC R"), key in a strip above the box: no inset
        # shape clears at 26 pt beside the table (2026-09-18). [C68]
        out[key] = dict(
            group=cfg["group"], stem=cfg["stem"], source=p24, prefix=None,
            strip_ncol=STRIP_NCOL, height_in=style.FIG_H_PAIR * H_SCALE.get(key, 1.0),
            xlim=p24.X_LIM, xticks=[0, 8, 16, 24, 31], xlabel="Thread (#)",
            ylim=cfg["y_lim"], yticks=cfg["y_ticks"], curves=curves,
            table=spt.path_spec(device_rows(p24.DATA, key, "none"),
                                spt.load_partial(p24.DATA, key)),
            sources=[str(Path(p24.DATA) / name) for name in
                     ("host_selfload.csv", "device_op_saturation.csv",
                      "partial_write_saturation.csv")],
        )
    return out


# ── box geometry ─────────────────────────────────────────────────────────────
def separated(a, b, gap):
    return max(a.x0 - b.x1, b.x0 - a.x1, a.y0 - b.y1, b.y0 - a.y1) >= gap


def contained(outer, inner, pad=0, tol=0.01):
    """`inner` lies inside `outer` less `pad`; `tol` absorbs rounding. [C54]"""
    return (outer.x0 + pad - tol <= inner.x0 and inner.x1 <= outer.x1 - pad + tol
            and outer.y0 + pad - tol <= inner.y0 and inner.y1 <= outer.y1 - pad + tol)


# ── the maximum labels and the legend ────────────────────────────────────────
def peak_candidates(fig, ax, curve, clearance, blocked):
    """Measure same-size label candidates around the actual maximum point."""
    x, y = max(curve["points"], key=lambda point: point[1])
    text = ax.annotate(f"{y:.1f}", (x, y), xytext=(0, 8),
                       textcoords="offset points", fontsize=FS, color=curve["color"])
    renderer = fig.canvas.get_renderer()
    axes_box = ax.get_window_extent(renderer)
    gap_px = style.pt_to_px(fig, GAP_PT)
    candidates = []
    # Above the maximum only, close enough to need no leader (2026-09-16). [C55]
    for dy, dx, ha in itertools.product(
        (8, 7, 12, 18),
        (0, -8, 8, -16, 16),
        ("center", "left", "right"),
    ):
        va = "bottom" if dy > 0 else "top"
        text.xyann = (dx, dy)
        text.set_ha(ha)
        text.set_va(va)
        box = text.get_window_extent(renderer).frozen()
        if not contained(axes_box, box, gap_px):
            continue
        if any(not separated(box, other, style.pt_to_px(fig, LEGEND_GAP_PT)) for other in blocked):
            continue
        if clearance([box]) * 72 < GAP_PT:
            continue
        cost = (dx * dx + dy * dy) ** 0.5
        # Prefer labels centered above a peak when all else is equal.
        cost += 0 if ha == "center" else 1
        candidates.append(dict(cost=cost, offset=(dx, dy), ha=ha, va=va,
                               box=box, peak=(x, y)))
    text.remove()
    return sorted(candidates, key=lambda c: c["cost"])[:100]


def choose_peaks(fig, candidates):
    """The cheapest set of one candidate per curve with no two overlapping
    (branch and bound).  None if no set works."""
    gap_px = style.pt_to_px(fig, GAP_PT)
    order = sorted(range(len(candidates)), key=lambda i: len(candidates[i]))
    best = None
    best_cost = float("inf")

    def visit(depth, chosen, cost):
        nonlocal best, best_cost
        if depth == len(order):
            best, best_cost = chosen.copy(), cost
            return
        index = order[depth]
        for candidate in candidates[index]:
            new_cost = cost + candidate["cost"]
            if new_cost >= best_cost:
                break
            if any(not separated(candidate["box"], c["box"], gap_px) for c in chosen.values()):
                continue
            chosen[index] = candidate
            visit(depth + 1, chosen, new_cost)
            del chosen[index]

    if all(candidates):
        visit(0, {}, 0)
    return best


def place_peaks(fig, ax, profile, clearance, blocked):
    """Every curve's maximum label, clear of `blocked` boxes.  Returns
    (annotations, chosen) or None when no set of labels fits."""
    labelled = [c for c in profile["curves"] if c.get("peak", True)]
    candidates = [peak_candidates(fig, ax, c, clearance, blocked) for c in labelled]
    chosen = choose_peaks(fig, candidates)
    if chosen is None:
        return None
    annotations = []
    for i, curve in enumerate(labelled):
        c = chosen[i]
        annotation = ax.annotate(
            f"{c['peak'][1]:.1f}", c["peak"], xytext=c["offset"],
            textcoords="offset points", ha=c["ha"], va=c["va"],
            fontsize=FS, color=curve["color"], zorder=6,
        )
        annotations.append(annotation)
        print(f"  {curve['label']}: maximum {c['peak'][1]:.4f} GB/s at {c['peak'][0]} threads; label {c['offset']}")
    return annotations, chosen


def place_legend_and_peaks(fig, ax, profile, drawn, legend=None):
    """Try each legend corner; keep the first where the legend clears the data
    and every curve's maximum label finds a spot.  Raises RuntimeError if none.
    With `legend` given (a strip above the box) only the labels are placed."""
    clearance = style.polyline_clearance(fig, ax, drawn, samples=384)
    if legend is not None:
        placed = place_peaks(fig, ax, profile, clearance, [])
        if placed is None:
            raise RuntimeError(f"No maximum-label layout for {profile['group']}")
        return legend, placed[0], placed[1], clearance
    prefix = profile["prefix"]
    options = [("upper left", 1, None), ("upper right", 1, None)]
    if prefix:
        options = [("upper left", 2, None), ("upper right", 2, None)] + [
            ("lower right", cols, (right, bottom))
            for cols in (2, 3, 1) for bottom in (0.12, 0.10, 0.15, 0.18)
            for right in (1.0, 0.90)] + options
    for loc, cols, anchor in options:
        kw = dict(profile["source"].LEG_PACK, fontsize=FS, loc=loc, ncol=cols,
                  handlelength=LEG_HANDLE_PT / FS, handletextpad=LEG_HANDLE_PAD,
                  fancybox=False, borderaxespad=0)
        if prefix:
            kw.update(title=prefix, title_fontsize=FS)
        if anchor:
            kw.update(bbox_to_anchor=anchor, bbox_transform=ax.transAxes)
        legend = ax.legend(**kw)
        style.frame_legend_design(legend)
        fig.canvas.draw()
        renderer = fig.canvas.get_renderer()
        box = legend.get_window_extent(renderer).frozen()
        if not contained(ax.get_window_extent(renderer), box) or clearance([box]) * 72 < GAP_PT:
            legend.remove()
            continue
        placed = place_peaks(fig, ax, profile, clearance, [box])
        if placed is None:
            legend.remove()
            continue
        return legend, placed[0], placed[1], clearance
    raise RuntimeError(f"No clear legend and maximum-label layout for {profile['group']}")


# ── drawing ──────────────────────────────────────────────────────────────────
def draw_curves(ax, profile):
    """The host curves (and bands).  Returns the ink list for clearance checks."""
    drawn = []
    for curve in profile["curves"]:
        xs, ys = zip(*curve["points"])
        if curve["band"]:
            lo, hi = curve["band"]
            ax.fill_between(xs, lo, hi, color=curve["color"], alpha=BAND_ALPHA, linewidth=0, zorder=1)
            for fraction in np.linspace(0, 1, 5):
                drawn.append((xs, np.asarray(lo) * (1 - fraction) + np.asarray(hi) * fraction, 0))
        ax.plot(xs, ys, color=curve["color"], linewidth=style.D_DATA_LW,
                marker=curve["marker"], markersize=style.D_MARKER_SIZE,
                markerfacecolor=curve["color"] if curve["filled"] else "white",
                markeredgecolor=curve["color"], markeredgewidth=style.D_MARKER_EDGE_LW,
                label=curve["label"], zorder=5)
        drawn.append((xs, ys, style.D_DATA_LW / 2))
        drawn.extend(([x], [y], (style.D_MARKER_SIZE + style.D_MARKER_EDGE_LW) / 2)
                     for x, y in curve["points"])
    return drawn


def style_axes(fig, ax, profile):
    """Ticks (no "0" labels: one corner zero is drawn instead), titles, frame,
    then the measured margins."""
    ax.xaxis.set_major_locator(FixedLocator(profile["xticks"]))
    ax.yaxis.set_major_locator(FixedLocator(profile["yticks"]))
    for axis in (ax.xaxis, ax.yaxis):
        axis.set_major_formatter(FuncFormatter(lambda v, _: "" if v == 0 else f"{v:g}"))
    ax.minorticks_off()
    ax.set_xlabel(profile["xlabel"], fontsize=FS, color=style.INK, labelpad=style.D_LABEL_PAD)
    ax.set_ylabel(Y_TITLE, fontsize=FS, color=style.INK, labelpad=style.D_LABEL_PAD)
    style.frame_axes_design(ax)
    # Measured bottom; the one-line y title is centred on the canvas. [C58]
    style.fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    style.center_title_on_canvas(fig, ax, "y")
    style.fit_left_margin(fig, ax, pad_in=PAD_IN)
    style.fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    style.center_title_on_canvas(fig, ax, "y")
    profile["source"].place_corner_zero(fig, ax)


def place_with_headroom(fig, ax, profile, drawn, legend=None):
    """Raise only the upper y limit, in HEADROOM steps, until a legend and
    maximum-label layout clears.  The first step is the figure's own limit."""
    y0, y1 = profile["ylim"]
    for grow in HEADROOM:
        ax.set_ylim(y0, y1 * grow)
        try:
            return place_legend_and_peaks(fig, ax, profile, drawn, legend)
        except RuntimeError as exc:
            print(f"  y limit {y1 * grow:g}: {exc}")
    raise RuntimeError(f"{profile['group']}: no layout up to "
                       f"{HEADROOM[-1]:g} x the y limit")


def draw_table(fig, ax, profile, table_w, top):
    """The device table.  If the x title shares width with the table, the
    table's rows stay above the title's top. [C60]
    """
    fig.canvas.draw()
    renderer = fig.canvas.get_renderer()
    xtitle = ax.xaxis.label.get_window_extent(renderer)
    W_px, H_px = fig.bbox.width, fig.bbox.height
    left_guess = spt.RIGHT - table_w / style.FIG_W_DESIGN
    floor = (xtitle.y1 / H_px + 0.02) if xtitle.x1 / W_px > left_guess else 0.0
    table_x0, texts, _ = spt.draw(fig, profile["table"], FS, style.INK, top, floor)
    spt.check(fig, texts)
    return table_x0, texts


def check_layout(fig, ax, legend, chosen, clearance, texts, table_x0, height_in):
    """Nothing of the host plot may reach the table; no text may collide.
    Returns the measured label-to-curve gap in points."""
    fig.canvas.draw()
    renderer = fig.canvas.get_renderer()
    for title in (ax.xaxis.label, ax.yaxis.label):
        tb = title.get_window_extent(renderer)
        if any(tb.overlaps(t.get_window_extent(renderer)) for t in texts):
            raise RuntimeError(f"Axis title {title.get_text()!r} overlaps the table")
    ticks = [t.get_window_extent(renderer) for t in ax.get_xticklabels() if t.get_text()]
    # A strip key spans the canvas above box and table; it is not host ink. [C68]
    inset = [legend.get_window_extent(renderer)] if legend.isaxes else []
    host_ink = [ax.get_window_extent(renderer), *inset,
                *ticks, *[c["box"] for c in chosen.values()]]
    if max(b.x1 for b in host_ink) / fig.bbox.width >= table_x0:
        raise RuntimeError("The host plot's ink reaches the table")
    if any(a.overlaps(b) for a, b in zip(ticks, ticks[1:])):
        raise RuntimeError("Thread tick labels overlap")
    if any(ax.xaxis.label.get_window_extent(renderer).overlaps(b) for b in ticks):
        raise RuntimeError("X title overlaps its ticks")
    # Candidate boxes contain text only; annotation extents also include
    # leaders, which intentionally end at the corresponding maximum point.
    gap = clearance([*inset, *[c["box"] for c in chosen.values()]]) * 72
    assert gap >= GAP_PT
    assert not ax.patches
    assert ax.get_position().x1 < table_x0
    assert tuple(fig.get_size_inches()) == (style.FIG_W_DESIGN, height_in)
    overflow = style.ink_overflow(fig)
    if overflow:
        raise RuntimeError(f"Ink overflow: {overflow}")
    return gap


def draw(key, profile, out_stem=None):
    """Render one path's figure and return its report dict."""
    style.apply_design_rc()
    height_in = profile.get("height_in", style.FIG_H_PAIR)
    strip_ncol = profile.get("strip_ncol")
    if strip_ncol:
        # The canvas grows by the strip; the box keeps its height (§5c). [C68]
        rows = -(-len(profile["curves"]) // strip_ncol)
        height_in, _, top = style.strip_canvas(rows, height_in)
    else:
        top = 1 - TOP_IN / height_in
    fig, ax = plt.subplots(figsize=(style.FIG_W_DESIGN, height_in))
    bottom = BOTTOM_IN / height_in
    # The table is exactly as wide as its cells; the host box takes the rest. [C57]
    table_w = spt.measure(fig, profile["table"], FS)
    host_right = spt.RIGHT - (table_w + spt.GAP_IN) / style.FIG_W_DESIGN
    fig.subplots_adjust(left=LEFT, right=host_right, top=top, bottom=bottom)
    ax.set_xlim(*profile["xlim"])
    ax.set_ylim(*profile["ylim"])

    drawn = draw_curves(ax, profile)
    style_axes(fig, ax, profile)
    print(profile["group"], flush=True)
    strip = None
    if strip_ncol:
        handles, _ = ax.get_legend_handles_labels()
        # borderaxespad 0: the strip hangs from the top pad itself; the family
        # inset of 0.55 em would drop it 0.2 in onto the box (measured). [C68]
        strip = style.legend_strip(fig, handles, strip_ncol, handle_pt=LEG_HANDLE_PT,
                                   borderaxespad=0)
    legend, annotations, chosen, clearance = place_with_headroom(fig, ax, profile, drawn, strip)
    ylim_used = ax.get_ylim()
    table_x0, texts = draw_table(fig, ax, profile, table_w, top)
    gap = check_layout(fig, ax, legend, chosen, clearance, texts, table_x0, height_in)

    # The published name; @out_stem is for layout trials only. [C61]
    stem = Path(out_stem) if out_stem else HERE / profile["group"] / "saturation" / profile["stem"]
    for suffix in (".pdf", ".png"):
        fig.savefig(stem.with_suffix(suffix), dpi=300 if suffix == ".png" else None)
        print(f"  wrote {stem.with_suffix(suffix)}", flush=True)
    rows = [dict(condition=cond, op=label, cells={spt.HEADER: cells[0]},
                 payload_bytes=63 if label in ("WOWrInv", "WrInv") else 64)
            for cond, group in profile["table"]["groups"] for label, cells in group]
    report = dict(path=key, sources=profile["sources"], rows=rows,
                  table_width_in=table_w, canvas_height_in=height_in, host_box_right=host_right,
                  table_left=table_x0, units="useful GB/s",
                  y_limit_own=list(profile["ylim"]), y_limit_used=list(ylim_used),
                  maxima=[dict(series=c["label"], threads=max(c["points"], key=lambda p: p[1])[0],
                               gb_s=max(p[1] for p in c["points"]), labelled=c.get("peak", True))
                          for c in profile["curves"]],
                  text_size_pt=FS, text_to_curve_gap_pt=gap,
                  legend="strip" if strip_ncol else "inset",
                  original_stem=profile["stem"])
    plt.close(fig)
    return report


def write_report(reports):
    report_path = HERE / "saturation_table_report.json"
    existing = json.loads(report_path.read_text()) if report_path.exists() else {}
    existing.update({r["path"]: r for r in reports})
    report_path.write_text(json.dumps(existing, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--path", choices=("1", "2", "3", "4"), nargs="+",
                        default=["3"])
    args = parser.parse_args()
    all_profiles = profiles()
    write_report([draw(key, all_profiles[key]) for key in args.path])


if __name__ == "__main__":
    main()
