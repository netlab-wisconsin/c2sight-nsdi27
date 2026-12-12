"""Adapt the audited lo63 candidates to the existing path/HB renderers.

analyze.py owns the observations, baseline budgets and cross-corner checks.
Explicit revision records carry later event-chain hypotheses for both cuts.
In particular, lo8 PRQ is not a lo63 TOR measurement.
"""
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE_RUN = "partial_write_paths/20260911_013521_remeasure (lo63, plain, task_cycles)"


def path1_ncp_revision():
    """Event reconstruction, with an independent lo63 PRQ observation."""
    row = json.loads((HERE / "data/path1_ncp_revision.json").read_text())
    assert sum(ns for _, ns in row["steps"]) == row["model_ns"]
    assert row["measured_ns"] - row["model_ns"] == row["residual_ns"]
    return row


def candidates():
    rows = json.loads((HERE / "data/bars.json").read_text())
    for row in rows:
        assert row["mask"] == "lo63" and row["write_bytes"] == 63
        assert sum(s["ns"] for s in row["steps"]) == row["model_ns"]
        assert row["measured_ns"] - row["model_ns"] == row["residual_ns"]
    return rows


def path2_ncp_revision():
    """Current paper/research hypothesis: add 32/22/32/30 after CXL45/TOR22."""
    row = json.loads((HERE / "data/path2_ncp_revision.json").read_text())
    assert sum(ns for _, ns in row["steps"]) == row["model_ns"]
    assert row["model_ns"] - row["baseline_model_ns"] == row["added_ns"]
    assert row["measured_ns"] - row["model_ns"] == row["residual_ns"]
    assert row["baseline_residual_ns"] - row["added_ns"] == row["residual_ns"]
    return row


def add_path_bars(bars, paths, style, *, regime_dict):
    """Place partial writes immediately below their full-line counterparts."""
    added = {}
    for row in candidates():
        if row["label"] not in {f"P{p}" for p in paths}:
            continue
        path = int(row["label"][1:])
        name = "InterD" if path in (1, 2) else "InterC/D"
        opcode = "WOWrInv" if row["op"] == "NC" else "WrInv"
        full_opcode = "WOWrInvF" if row["op"] == "NC" else "ItoMWr"
        steps = [(s["bucket"], s["ns"]) for s in row["steps"]]
        assert steps[:2] == [("hmc_rd", 120), ("hmc_miss", 80)]
        dropped = 200 if style == "paper" else 0
        steps = ([] if dropped else [("hmc_miss", 200)]) + steps[2:]
        model, measured = row["model_ns"] - dropped, row["measured_ns"] - dropped
        def value(v):
            return {"GDir": v} if regime_dict else v
        bar = dict(name=name, kind="W", opcode=opcode, bar=f"{name} {opcode}",
                   path=path, corner=f"{row['topology']}.{row['hint']}.lo63",
                   frame="device clock (lo63 task_cycles)", segs=steps,
                   model=model, meas=value(measured), resid=value(model-measured),
                   meas_full=value(row["measured_ns"]), dropped_ns=dropped,
                   strips=False, home_lkup=False, no_model=False, presplit=True,
                   partial_write=True, status=row["status"], source_run=SOURCE_RUN,
                   source_record=row)
        bar["par"] = ([] if regime_dict else
                      [("uncore" if i == 0 else "rdir", ns)
                       for i, ns in enumerate(ns for k, ns in steps if k == "tor")])
        if path == 1 and opcode == "WrInv":
            revision = path1_ncp_revision()
            revision_steps = [tuple(s) for s in revision["steps"]]
            assert revision_steps[0] == ("hmc_miss", 200)
            bar.update(segs=revision_steps[1:] if dropped else revision_steps,
                       model=revision["model_ns"] - dropped,
                       meas=value(revision["measured_ns"] - dropped),
                       meas_full=value(revision["measured_ns"]),
                       resid=value(-revision["residual_ns"]),
                       event_reconstruction=True, par=[],
                       tor_prq_ns=revision["prq_mean_ns"],
                       status=revision["kind"], source_record=revision,
                       tor_label=f" [{revision['prq_mean_ns']:.0f}†]")
        if path == 2 and opcode == "WrInv":
            revision = path2_ncp_revision()
            revision_steps = [tuple(s) for s in revision["steps"]]
            full_steps = [("hmc_miss", 200)] + steps if dropped else steps
            assert full_steps[:3] == [("hmc_miss", 200), ("link", 45), ("tor", 22)]
            assert revision_steps == full_steps[:3] + [
                ("upi", 32), ("tor", 22), ("upi", 32), ("comp", 30)
            ] + full_steps[3:]
            assert model + dropped == revision["baseline_model_ns"]
            assert measured + dropped == revision["measured_ns"]
            bar.update(segs=revision_steps[1:] if dropped else revision_steps,
                       model=revision["model_ns"] - dropped,
                       resid=value(-revision["residual_ns"]),
                       chain_revision=True, status=revision["kind"],
                       source_record=revision,
                       par=[] if regime_dict else [("uncore", 22), ("rdir", 22)])
        added[path, full_opcode] = bar
    out = []
    for bar in bars:
        out.append(bar)
        partial = added.pop((bar["path"], bar["opcode"]), None)
        if partial is not None:
            out.append(partial)
    assert not added, f"partial writes have no full-line neighbour: {added.keys()}"
    return out


def candidate_gap(ax, bar, y, left, delta, height, fontsize, color):
    """Mark an unresolved positive remainder without adding a timed stage."""
    if not bar.get("partial_write") or delta <= 25:
        return left
    ax.barh(y, delta, left=left, height=height, color=color,
            edgecolor="white", linewidth=1.2, zorder=3)
    ax.text(left + delta/2, y, "?", ha="center", va="center_baseline",
            color="white", fontsize=fontsize, zorder=4)
    return left + delta


def hb_bars():
    rows = []
    for row in candidates():
        if not row["label"].startswith("HB "):
            continue
        holder = "I" if row["label"] == "HB I" else "RS_M"
        opcode = "WOWrInv" if row["op"] == "NC" else "WrInv"
        steps = [dict(s, seq=i+1) for i, s in enumerate(row["steps"])]
        rows.append(dict(case=f"{row['topology']}.{row['hint']}.lo63",
                         label=f"{holder.replace('_', ' ')} {opcode}",
                         holder=holder, hint=row["hint"], op="W", display_op=opcode,
                         steps=steps, strips=[], model_ns=row["model_ns"],
                         known_ns=row["model_ns"], measured_ns=row["measured_ns"],
                         residual_ns=row["residual_ns"],
                         model_expression=" + ".join(str(s["ns"]) for s in steps),
                         partial_write=True, status=row["status"], source_run=SOURCE_RUN,
                         source_record=row, unexplained_label="?"))
    return rows
