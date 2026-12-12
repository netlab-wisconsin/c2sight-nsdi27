"""Offline checks on a generated matrix.csv, and the figure's join key.

Design spec: doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md

WHY THIS DOES NOT RE-IMPLEMENT THE MATRIX. The matrix is generated in C
(src/experiments/hdm_host_bias_breakdown_refresh/hhb_plan.c) and pinned by
tests/unit/hhb_plan_test.c. A Python twin of the same 49 rows would be a second
definition that can drift; what the plan's Task 1 actually asks for is the
OFFLINE CHECK -- that the emitted matrix covers the nine figure bars, that it
does not duplicate a cell, and that a pointer cannot be promoted across a
different home, bias, opcode, construction or timing scope. So this module
reads what the probe wrote and judges it.

stdlib only.
"""
import csv
import pathlib

# The figure's own list (doc/writing/plots/_archive/breakdown/hdm_host_bias/
# source_selection.py PLOTTED). The promotion join is bar -> case, never date.
PLOTTED = [
    ("I RdC", "HDM.S0_I.CXL_R-nc"),
    ("LS E RdC", "HDM.S1_E.CXL_R-nc"),
    ("LS M RdC", "HDM.S1_M.CXL_R-nc"),
    ("RS E RdC", "HDM.S0_E.CXL_R-nc"),
    ("RS M RdC", "HDM.S0_M.CXL_R-nc"),
    ("RS S Rd", "HDM.S0_S.CXL_R-shared"),
    ("RS M Rd", "HDM.S0_M.CXL_R-shared"),
    ("RS M NCP", "HDM.S0_M.CXL_W-nc_push"),
    ("RS M NC W", "HDM.S0_M.CXL_W-nc"),
]

# ds section 7: a pointer may be promoted only when EVERY one of these agrees.
JOIN_KEY = ("case", "home", "bias", "op", "hint", "write_mode", "rsf_history")


def read_matrix(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def check_matrix(rows):
    """Return the list of problems; empty means the matrix may be measured."""
    bad = []
    seen = set()
    for r in rows:
        if r["cell_id"] in seen:
            bad.append(f"duplicate cell_id {r['cell_id']}")
        seen.add(r["cell_id"])
        if r["bias"] != "host":
            bad.append(f"{r['cell_id']}: bias {r['bias']} -- this experiment is "
                       "Host Bias only")
    demand = [r for r in rows if r["role"] == "demand"]
    if len(demand) != 28:
        bad.append(f"{len(demand)} demand cells, want 28")
    for bar, case in PLOTTED:
        hit = [r for r in demand if r["case"] == case and r["plotted"] == "1"]
        if len(hit) != 1:
            bad.append(f"figure bar {bar} ({case}) has {len(hit)} cells")
        elif hit[0]["write_mode"] != "plain":
            bad.append(f"figure bar {bar} is not measured plain")
    plotted = [r for r in rows if r["plotted"] == "1"]
    if len(plotted) != len(PLOTTED):
        bad.append(f"{len(plotted)} plotted cells, want {len(PLOTTED)}")
    if not any(r["role"] == "host_dram_positive" for r in rows):
        bad.append("no host-DRAM positive control: an OSB/IPQ/RRQ zero on HDM "
                   "cannot be interpreted without one")
    for r in rows:
        if r["role"] == "host_dram_positive" and r["home"] == "HDM":
            bad.append(f"{r['cell_id']}: a host-DRAM control homed on HDM")
    return bad


def can_promote(old, new):
    """May `new` replace `old` as the current pointer for a figure metric?

    Date is a TIE-BREAK among compatible candidates, never a reason on its own
    (ds section 7). Anything that changes what was measured -- home, bias,
    opcode, hint, construction history or timing scope -- makes the two rows
    different measurements, not two versions of one.
    """
    for k in JOIN_KEY:
        if old.get(k) != new.get(k):
            return False, f"{k} differs: {old.get(k)!r} vs {new.get(k)!r}"
    if old.get("latency_scope") and new.get("latency_scope") and \
            old["latency_scope"] != new["latency_scope"]:
        return False, "latency_scope differs"
    if str(new.get("quotable", "0")) != "1":
        return False, "the candidate did not pass its own gates"
    return True, "same case, home, bias, opcode, construction and scope"


def main(argv=None):
    import argparse
    import json
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--matrix", required=True, help="a run's matrix.csv")
    a = ap.parse_args(argv)
    rows = read_matrix(pathlib.Path(a.matrix))
    bad = check_matrix(rows)
    print(json.dumps({"rows": len(rows), "problems": bad}, indent=1))
    return 1 if bad else 0


if __name__ == "__main__":
    raise SystemExit(main())
