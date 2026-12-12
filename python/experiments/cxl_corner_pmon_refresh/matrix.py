"""The frozen matrices of doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md.

This is the PYTHON twin of src/experiments/cxl_corner_pmon_refresh/ccr_plan.c,
and it exists so the runner can enumerate, filter and resume without the FPGA
and so a test can compare BOTH generators against the frozen csv files in
doc/opened_issues/cxl_corner_pmon_refresh/.

The ds's named arithmetic trap: 84, not 96.  `2 home x (2 holder x 3 state +
1 state I) x 6 opcode`.  State I has NO HOLDER, so it contributes 6 rows per
home, not 12 -- it cannot be repeated once per flusher.

stdlib only.
"""
import csv
import pathlib

REPO = pathlib.Path(__file__).resolve().parents[3]
COVERAGE = REPO / "python/experiments/cxl_corner_pmon_refresh/coverage.csv"
FLUSH_COVERAGE = REPO / "python/experiments/cxl_corner_pmon_refresh/flush_coverage.csv"

SCHEMA_VERSION = 1

# (protocol opcode, corner suffix).  Column order is frozen.
OPCODES = [
    ("RdCurr",      "CXL_R-nc"),
    ("RdShared",    "CXL_R-shared"),
    ("RdOwn",       "CXL_R-owned"),
    ("RdOwnNoData", "CXL_W-owned"),
    ("WOWrInvF",    "CXL_W-nc"),
    ("ItoMWr",      "CXL_W-nc_push"),
]
WRITES = {"RdOwnNoData", "WOWrInvF", "ItoMWr"}

# The seven (holder, state) groups of one home, in coverage.csv order.
GROUPS = [("LS", "M"), ("LS", "E"), ("LS", "S"),
          ("RS", "M"), ("RS", "E"), ("RS", "S"),
          ("none", "I")]

HOME_NODE = {"LS": "S1", "RS": "S0"}
# For a held line the middle node of the corner string is the holder; for I it
# is the CONSTRUCTOR, which the frozen list fixes at S0 for both homes.
START_NODE = {"LS": "S1", "RS": "S0", "none": "S0"}


def path_of(home, holder):
    """The requester is always the device on LS, so the path follows the copy."""
    if holder == "LS":
        return 1
    if holder == "RS":
        return 3
    return 2 if home == "LS" else 4


def is_phase_b(home, holder, state, opcode):
    """Phase B = the ds's first question plus its same-pool controls."""
    if home != "LS" or opcode in WRITES:
        return False
    return holder == "none" if state == "I" else holder == "LS"


def demand_cells():
    """The 84 device-demand corners, in coverage.csv row order."""
    out = []
    for home in ("LS", "RS"):
        for holder, state in GROUPS:
            for opcode, suffix in OPCODES:
                idx = len(out)
                out.append({
                    "idx": idx,
                    "cell_id": f"D{idx + 1:03d}",
                    "corner": f"{HOME_NODE[home]}.{START_NODE[holder]}_{state}.{suffix}",
                    "path": path_of(home, holder),
                    "home": home,
                    "holder": holder,
                    "state": state,
                    "opcode": opcode,
                    "phase": "B" if is_phase_b(home, holder, state, opcode) else "C",
                })
    return out


def flush_cells():
    """The 26 phase-F rows, read from the frozen csv rather than regenerated.

    F025 and F026 are DELIBERATE asymmetries -- the seeded partition and the
    flushed one disagree, which IS the cross-partition control -- so a
    generator built from a product rule would silently "fix" them.
    """
    with open(FLUSH_COVERAGE, newline="") as f:
        rows = list(csv.DictReader(f))
    for i, r in enumerate(rows):
        r["idx"] = i
        r["d2h_bypass"] = int(r["d2h_bypass"])
        r["seed_target_hdm"] = int(r["seed_target_hdm"])
        r["flush_target_hdm"] = int(r["flush_target_hdm"])
        r["resident_lines"] = int(r["resident_lines"])
    return rows


def coverage_rows():
    with open(COVERAGE, newline="") as f:
        return list(csv.DictReader(f))


def select(cells, phase=None, cell_ids=None):
    """Which cells a phase runs.

    ds section 4: B is the first question plus its same-pool controls (12), C is
    "the OTHER 72" -- B's results are REUSED, never measured again, because two
    independent estimates of one cell in one summary invite someone to average
    them.  D and E revisit B's twelve with one variable moved.
    """
    if cell_ids:
        want = set(cell_ids)
        return [c for c in cells if c["cell_id"] in want]
    if phase in (None, ""):
        return list(cells)
    if phase == "C":
        return [c for c in cells if c["phase"] != "B"]
    if phase == "B":
        return [c for c in cells if c["phase"] == "B"]
    if phase in ("D", "E"):
        return [c for c in cells if c["phase"] == "B"]
    if phase in ("A", "F"):
        return []
    raise ValueError(f"unknown phase {phase!r}")


if __name__ == "__main__":
    d = demand_cells()
    print(f"{len(d)} demand cells, {sum(1 for c in d if c['phase'] == 'B')} in phase B")
    print(f"{len(flush_cells())} flush cells")
