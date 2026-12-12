#!/usr/bin/env python3
"""Freeze the E6 WRITE series for the Path 2 / Path 4 saturation figure.

Figure work order 2026-09-02 F4 item 4.  Host source: the wr_saturation
campaign (`log/wr_saturation/v1_20260902`).  Device source: the existing
device_bw_ceiling run, which already measured the device's DRAM write
ceilings and is deliberately NOT re-run (work order E6: "P2/P4 device --
already there, do not re-run").

  data/host_saturation_wr.csv  host cores writing DRAM, near and far, two
                               kernels: `nt` (full-line non-temporal store,
                               one memory operation per line) and `rfo`
                               (ordinary store: RFO fetch + write-back).
  data/device_ceiling_wr.csv   the device's own write ceilings, READ FROM THE
                               RUN (rev 2, 2026-09-02; they were transcribed
                               from the results doc until then).

DEVICE WRITE CEILINGS, THE RULE (rev 2, decision 4 of the device_write_opcodes
plan).  One row per (home, opcode): the UNPACED rung's median over the three
reps, two ports -- the same rule for all three opcodes, so the three rules on
one figure are comparable by construction.  The transcription this replaced
quoted the far ItoMWr from the 796 rung (595.0 Mops/s) and the unpaced rung is
587.9, so that one rule drops ~0.5 GB/s.  The third opcode, `owned` =
RdOwnNoData, is new on the figure (D8c): it is the allocating write, and the
run already measured it.

UNITS.  GB/s of bytes STORED.  The `rfo` rows move about three times their
stored bytes across the bus -- the two CAS columns are in the CSV so the
caption can say so.
"""
import csv, datetime, hashlib, json, os, statistics, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
SUM = os.path.join(REPO, "log", "wr_saturation", "v1_20260902",
                   "analysis", "summary.csv")
DATA = os.path.join(HERE, "data")
GIB = 1.073741824

# The read figure's arm vocabulary (data/host_saturation.csv).
# The arm token MUST match data/host_saturation.csv's, or the plot script's
# HOST_ORDER silently drops the write curve: it is "inter-socket" there, not
# "cross-socket".
ARM = {"IntraC": ("intra-socket", "LS core -> LS DRAM", "s1", "dram_s1"),
       "InterC": ("inter-socket", "LS core -> RS DRAM", "s1", "dram_s0")}

# THE DEVICE WRITE CEILINGS, read from log/device_bw_ceiling/20260901_2147.
# Not transcribed since rev 2 (2026-09-02): a hand-copied number cannot be
# re-derived when the rule changes, and the rule DID change (see the module
# docstring).  The run is not re-measured either -- work order E6 keeps the
# device DRAM write ceilings where they are.
CEIL_RUN = os.path.join(REPO, "log", "device_bw_ceiling", "20260901_2147")
CEIL_CSV = os.path.join(CEIL_RUN, "result.csv")
HOME = {"s1dram": "LS DRAM", "s0dram": "RS DRAM"}
# op -> (hint word, legend label, the witness column that names its limiter).
# The push's witness is link_util_RX, not tx: rx is the direction that
# saturates (0.99 near), tx reads 0.52 on the same cell and would make the
# note and the number disagree.
OPS = [("wr_push",  "nc_push", "nc_push (ItoMWr)",     "link_util_rx"),
       ("wr_nc",    "nc",      "nc (WOWrInvF)",        "bstat_p1_aw_stall_frac"),
       ("wr_owned", "owned",   "owned (RdOwnNoData)",  "bstat_p1_aw_stall_frac")]
NOTE = {
    ("s1dram", "wr_push"):  "the link is the limiter (link_util_rx 0.99)",
    ("s1dram", "wr_nc"):    "caps at ONE port's rate; the cap is inside the "
                            "device IP",
    ("s1dram", "wr_owned"): "the DCOH's install-and-replace clamp: link rx "
                            "0.51, the generator refused ~0.80 of its own "
                            "write beats",
    ("s0dram", "wr_push"):  "the only op that cares which socket the memory "
                            "is on: 730 -> 588 Mops/s, -19 %",
    ("s0dram", "wr_nc"):    "within 1 % of the near home",
    ("s0dram", "wr_owned"): "within 1 % of the near home -- the clamp is in "
                            "the DCOH, not on the path",
}


def device_ceilings():
    """One row per (home, opcode): the UNPACED rung's median over the 3 reps,
    two ports.  Read from the run, never transcribed (rev 2, 2026-09-02); the
    results doc's far ItoMWr quotes the 796 rung and reads 1 % higher."""
    rows = list(csv.DictReader(open(CEIL_CSV, newline="")))
    out = []
    for home, path in HOME.items():
        for op, hint, label, wit in OPS:
            cells = [r for r in rows if r["row"] == home and r["op"] == op
                     and r["rung_mops"] == "0" and r["ports"] == "2"]
            assert len(cells) == 3, (home, op, len(cells))
            mops = statistics.median(float(r["achieved_mops"]) for r in cells)
            out.append(dict(path=path, hint=hint, hint_label=label, ports=2,
                            mops_median=round(mops, 1),
                            gbs_median=round(mops * 64.0 / 1e3, 2),
                            witness=wit,
                            witness_value=round(statistics.median(
                                float(r[wit]) for r in cells), 3),
                            note=NOTE[(home, op)]))
    return out


def main():
    rows = list(csv.DictReader(open(SUM, newline="")))
    os.makedirs(DATA, exist_ok=True)

    host = []
    for r in rows:
        if r["row"] != "host_dram":
            continue
        arm, detail, opsock, target = ARM[r["series"]]
        host.append(dict(arm=arm, detail=detail, op_socket=opsock, target=target,
                         dir="wr", kernel=r["variant"], threads=int(r["x"]),
                         reps=r["reps"],
                         mops_median=round(float(r["mops"]), 3),
                         gbs_stored_median=round(float(r["gibs"]) * GIB, 3),
                         cas_rd_per_op=r["cas_rd_op"],
                         cas_wr_per_op=r["cas_wr_op"],
                         skew_min=r["skew"], gate=r["gate"]))
    host.sort(key=lambda d: (d["arm"], d["kernel"], d["threads"]))
    with open(os.path.join(DATA, "host_saturation_wr.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, list(host[0])); w.writeheader(); w.writerows(host)

    dev = device_ceilings()
    with open(os.path.join(DATA, "device_ceiling_wr.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, list(dev[0]))
        w.writeheader(); w.writerows(dev)

    prov = {
        "generated_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "script": os.path.relpath(os.path.abspath(__file__), REPO),
        "host_source_run": "log/wr_saturation/v1_20260902",
        "host_source_file": os.path.relpath(SUM, REPO),
        "host_source_sha256": hashlib.sha256(open(SUM, "rb").read()).hexdigest(),
        "host_ds": "doc/specs/2026-09-02-wr-saturation-ds.zh.md",
        "host_results": "doc/opened_issues/wr_saturation/README.md",
        "device_ceiling_run": os.path.relpath(CEIL_RUN, REPO),
        "device_ceiling_file": os.path.relpath(CEIL_CSV, REPO),
        "device_ceiling_sha256":
            hashlib.sha256(open(CEIL_CSV, "rb").read()).hexdigest(),
        "device_ceiling_rule":
            "unpaced rung (rung_mops == 0), median of 3 reps, 2 ports -- the "
            "same rule for all three write opcodes.  Replaces the hand "
            "transcription from doc/opened_issues/device_bw_ceiling/README.md "
            "(rev 2, 2026-09-02): that quoted the far ItoMWr from the 796 "
            "rung, 595.0 Mops/s, against this rule's 587.9.  The run is NOT "
            "re-measured; work order E6 keeps the device DRAM write ceilings "
            "where they are.",
        "device_results": "doc/opened_issues/device_bw_ceiling/README.md",
        "units": "GB/s of bytes STORED. The `rfo` rows move ~3x that across "
                 "the bus (cas_rd/op ~2 plus cas_wr/op 1-2); the `nt` rows "
                 "move exactly 1x (cas_wr/op 1.00, cas_rd/op ~0.01).",
        "prefetch": "off for the whole host campaign; msr_1a4_before_run 0x20",
    }
    try:
        prov["git_sha"] = subprocess.run(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            capture_output=True, text=True).stdout.strip()
    except Exception:
        pass
    with open(os.path.join(DATA, "provenance_write.json"), "w") as fh:
        json.dump(prov, fh, indent=2)
    print("wrote data/host_saturation_wr.csv (%d rows), "
          "data/device_ceiling_wr.csv (%d rows), data/provenance_write.json"
          % (len(host), len(dev)))
    for d in dev:
        print("  %-8s %-8s %7.1f Mops/s  %6.2f GB/s   %s=%.3f"
              % (d["path"], d["hint"], d["mops_median"], d["gbs_median"],
                 d["witness"], d["witness_value"]))


if __name__ == "__main__":
    sys.exit(main())
