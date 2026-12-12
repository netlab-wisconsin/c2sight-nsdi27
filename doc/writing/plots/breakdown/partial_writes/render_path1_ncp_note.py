"""Render the event/evidence key beside the research sheet's NCP row."""
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]))
sys.path.insert(0, str(HERE.parent))
from paperstyle import FIG_W_DESIGN, FS_D_TICK, INK, ink_overflow
from partial_writes.integrate import path1_ncp_revision
from host_ntw.integrate import observations


def render():
    r = path1_ncp_revision()
    lines = [
        "Path1 WrInv: event-chain hypothesis",
        "Snp → route dirty data → old MemWr",
        "→ WritePull → prepare data → D2H data",
        "→ MemRd (RMW) → new MemWr → GO",
        "CXL 45s: request / pull / data / GO.",
        "DevOp 60 / 30: prepare / retire GO.",
        f"Model {r['model_ns']:g}; measured {r['measured_ns']:g}; residual +{r['residual_ns']:g} ns.",
        f"† PRQ: model {r['prq_model_ns']:g}; H63 mean {r['prq_mean_ns']:.0f} ns.",
        "H63: lo63, fenced; TOR anchor schematic.",
        "1 PRQ, 1 SF_E, 0 OSB, 2 HA writes/op.",
        "LLC write lookup 0; iMC ~1 Rd / 2 Wr.*",
        "Assumed: old-data work before pull;",
        "60 ns data preparation is serial.",
        "Budgets/order not separately measured.",
        "* iMC window medians; heavy tails.",
    ]
    ntw = observations()
    lines += [
        "",
        "Host NTW / NTWF: Sep 12 v4 samples",
        "NTW = low32 B; NTWF = full64 B.",
        "Corrected p50 → shown (minus 25 ns):",
    ]
    for path, arms in ntw["paths"].items():
        partial, full = arms["NTW"], arms["NTWF"]
        lines += [
            f"{path[:2]} NTW: {partial['measured_ns']:g} → {partial['display_ns']:g}; "
            f"NTWF: {full['measured_ns']:g} → {full['display_ns']:g} ns."
        ]
    lines += [
        "3 or 5 calls × 10,240 samples per arm.",
        "All 348,160 samples retained.",
        "5 latency groups remain unstable (>10%).",
        "Full64 P1/P2/P4: prior candidate chains;",
        "gray = unmodeled (all NTW, P3 NTWF).",
        "Stage budgets/order not measured.",
        "No matching NT TOR / MemRd counters.",
        "P3 N16 BW source gate unresolved;",
        "source replay is separate from latency.",
        "Source: path1234_host_ntw/",
        "20260912_full_partial_v4 (see host_ntw/).",
    ]
    height = .36 * len(lines) + .18
    with plt.rc_context({"font.family": ["Inter", "DejaVu Sans"],
                         "font.weight": "medium", "pdf.fonttype": 42}):
        fig = plt.figure(figsize=(FIG_W_DESIGN, height))
        for i, line in enumerate(lines):
            fig.text(.04, 1 - (.12 + i * .36) / height, line,
                     ha="left", va="top", fontsize=FS_D_TICK, color=INK)
        fig.canvas.draw()
        assert not ink_overflow(fig)
        path = HERE / "path1_ncp_note.pdf"
        fig.savefig(path)
        plt.close(fig)
    return path


if __name__ == "__main__":
    render()
