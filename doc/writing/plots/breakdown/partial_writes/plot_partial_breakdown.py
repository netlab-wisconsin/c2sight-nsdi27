#!/usr/bin/env python3
"""The new 63 B hypotheses, kept together in their own measurement frame.

Both preview cuts show signed residuals: the HB NCP candidate is incomplete.
Unlike the legacy schematic panels, lengths on this panel are true ns.
"""
import ast
import json
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.patches import Patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]))
from paperstyle import (FIG_W_DESIGN, FS_D_ANNOT, FS_D_INPLOT, FS_D_TICK,
                        INK, LEGEND_KW_TIGHT, RESIDUAL, apply_design_rc,
                        fit_left_margin, frame_axes_design, frame_legend_design,
                        ink_overflow)


def palette():
    # Reuse the family colors without importing either stateful renderer.
    nodes = {}
    for rel in ("path13/plot_path1_breakdown.py", "path24/plot_gdir_lat_breakdown.py"):
        tree = ast.parse((HERE.parent / rel).read_text())
        node = next(n.value for n in tree.body if isinstance(n, ast.Assign)
                    and any(isinstance(t, ast.Name) and t.id == "BUCKET" for t in n.targets))
        nodes.update({ast.literal_eval(k): v for k, v in zip(node.keys, node.values)})
    mapping = {
        "hmc_rd": ("Miss", "hmc_rd"), "hmc_miss": ("Miss", "hmc_rd"),
        "dmc_lkup": ("Miss", "hmc_rd"), "dmc_miss": ("Miss", "hmc_rd"),
        "link": ("CXL", "link"), "upi": ("UPI", "upi"), "tor": ("TOR", "tor"),
        "snp": ("Snp", "snp"), "gdir": ("MemRd", "gdir"), "hdm_rd": ("MemRd", "gdir"),
        "mem_wr": ("MemWr", "mem_wr"), "hdm_wr": ("MemWr", "mem_wr"),
        "gdir_upd": ("MemWr", "mem_wr"), "comp": ("Routing", "comp"),
        "push": ("DevOp", "push"), "extcmp": ("DevOp", "extcmp"),
        "mc_path": ("DevOp", "push"),
    }
    return {key: (name, ast.literal_eval(nodes[canonical].elts[1]),
                  ast.literal_eval(nodes[canonical].elts[2]))
            for key, (name, canonical) in mapping.items()}


def draw(rows, paper):
    colors = palette()
    apply_design_rc()
    # Twelve single-line rows plus a four-row legend; height follows row count.
    height = 1.9 + .56 * len(rows)
    fig, ax = plt.subplots(figsize=(FIG_W_DESIGN, height))
    fig.subplots_adjust(left=.20, right=.985, bottom=.10, top=.72)
    fig.text(.5, .984, "WOWrInv / WrInv · 63 B", ha="center", va="top", fontsize=FS_D_TICK)
    fig.text(.5, .947, "Candidate stages; red = measured − model", ha="center", va="top",
             fontsize=FS_D_ANNOT)
    fig.text(.5, .012, "200 ns head omitted; end labels include it." if paper
             else "Full task-cycle frame; no latency subtraction.",
             ha="center", va="bottom", fontsize=FS_D_ANNOT)
    ax.set_xlim(0, 2200)
    ax.set_xticks(range(0, 2001, 500))
    ax.set_ylim(len(rows)-.5, -.5)
    ax.set_yticks(range(len(rows)), [r["label"] + " " +
                 {"NC": "WOWrInv", "NCP": "WrInv"}[r["op"]] for r in rows])
    ax.set_xlabel("Latency (ns)")
    frame_axes_design(ax, grid_axis="x")  # categorical row rules add no information
    ax.tick_params(axis="y", length=0)
    fit_left_margin(fig, ax, pad_in=.025)

    used, audits, digits = {}, [], []
    for y, row in enumerate(rows):
        hidden = 200 if paper else 0
        raw_steps = row["steps"][2:] if paper else row["steps"]
        if paper:
            assert sum(s["ns"] for s in row["steps"][:2]) == hidden
        # Adjacent phases with the same displayed family are one colored block;
        # data/segments.csv retains every physical budget and its order.
        steps = []
        for step in raw_steps:
            name, color, hatch = colors[step["bucket"]]
            used[name] = (color, hatch)
            if steps and steps[-1][0] == name:
                steps[-1][1] += step["ns"]
            else:
                steps.append([name, step["ns"], color, hatch])
        left = 0
        for name, ns, color, hatch in steps:
            ax.barh(y, ns, left=left, height=.55, color=color, hatch=hatch,
                    edgecolor="white", linewidth=.8, zorder=3)
            label = ax.text(left+ns/2, y, f"{ns:g}", color="white", fontsize=FS_D_INPLOT,
                            ha="center", va="center", zorder=4)
            digits.append((label, left, left+ns))
            left += ns
        measured, model = row["measured_ns"]-hidden, row["model_ns"]-hidden
        residual = measured-model
        assert abs(left-model) < 1e-8
        if residual:
            ax.barh(y, abs(residual), left=min(model, measured), height=.55,
                    facecolor="white", edgecolor=RESIDUAL,
                    hatch="..." if residual > 0 else "///", linewidth=.8, zorder=5)
        ax.vlines(measured, y-.32, y+.32, color=INK, linewidth=1.2, zorder=6)
        # Min/max over the three replicate medians, not a confidence interval.
        ax.hlines(y-.34, row["min_ns"]-hidden, row["max_ns"]-hidden,
                  color=INK, linewidth=1.0, zorder=6)
        # Dashed proxy: this is the independently measured lo8 replay, never
        # a fabricated lo63 residency. Start placement is schematic only.
        start = 120+80+45+22/2-hidden
        ax.hlines(y-.41, start, start+row["prq_lo8_proxy_ns"],
                  color=INK, linewidth=.9, linestyle="--", zorder=6)
        control = row["full64_ns"]-hidden
        ax.plot(control, y+.36, marker="|", color="0.45", markersize=7, zorder=6)
        text = f'{row["measured_ns"]:g} ({residual:+g})'
        ax.text(max(measured, model)+18, y, text, fontsize=FS_D_ANNOT, va="center", color=INK)
        if y % 2 == 1 and y < len(rows)-1:
            ax.axhline(y+.5, color="0.75", lw=.5, zorder=0)
        audits.append(dict(topology=row["topology"], op=row["op"],
                           measured_ns=row["measured_ns"], model_ns=row["model_ns"],
                           residual_ns=residual, hidden_head_ns=hidden,
                           full64_control_ns=row["full64_ns"], tor_residency_ns=None,
                           prq_lo8_proxy_ns=row["prq_lo8_proxy_ns"]))

    handles = [Patch(facecolor=color, hatch=hatch, label=name)
               for name, (color, hatch) in used.items()]
    handles += [Patch(facecolor="white", edgecolor=RESIDUAL, hatch="...", label="Residual"),
                Line2D([], [], marker="|", color="0.45", linestyle="none", label="64 B"),
                Line2D([], [], color=INK, linestyle="--", label="PRQ 8B")]
    legend = fig.legend(handles=handles, loc="upper center", bbox_to_anchor=(.5, .918),
                        ncol=3, fontsize=FS_D_TICK, **LEGEND_KW_TIGHT)
    frame_legend_design(legend)
    fig.canvas.draw()
    renderer = fig.canvas.get_renderer()
    for label, start, end in digits:
        width = ax.transData.transform((end, 0))[0]-ax.transData.transform((start, 0))[0]
        if label.get_window_extent(renderer).width+3 > width:
            label.remove()  # true ns scale; never widen a segment to fit a digit
    fig.canvas.draw()
    assert legend.get_window_extent(renderer).y0 > ax.bbox.y1, ("legend covers rows", legend.get_window_extent(renderer).bounds, ax.bbox.bounds)
    over = ink_overflow(fig)
    assert not over, over
    suffix = "" if paper else "_research"
    stem = HERE / ("partial_write_breakdown" + suffix)
    fig.savefig(stem.with_suffix(".pdf"))
    fig.savefig(stem.with_suffix(".png"), dpi=240)
    plt.close(fig)
    return dict(style="paper" if paper else "research", width_in=FIG_W_DESIGN,
                height_in=height, font_size=FS_D_TICK, ink_overflow=over,
                scale="true ns; insufficient-width digits omitted", bars=audits,
                note="Paper hides the shared 200 ns miss head; end labels retain raw task_cycles.")


def main():
    rows = json.loads((HERE / "data/bars.json").read_text())
    result = [draw(rows, paper) for paper in (True, False)]
    (HERE / "render.json").write_text(json.dumps(result, indent=2)+"\n")
    print("wrote partial_write_breakdown{,_research}.{pdf,png}; geometry checks passed")


if __name__ == "__main__":
    main()
