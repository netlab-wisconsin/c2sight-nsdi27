#!/usr/bin/env python3
"""
summarize_tracked -- read the five arms of a device_tracked_driver campaign
and print, per arm, the three witnesses of ds 2026-08-25-device-tracked-driver
§3.4 with the verdict of §5.3.

Design doc (the methodology authority): doc/specs/2026-08-25-device-tracked-driver-ds.zh.md
  §3.4  what a poke is and what the three counters say about it
  §5.3  gates G19 / G20 / G21 and the four verdicts, with their thresholds
  §6    the expected shapes E1-E6 this table is read against

Usage:
  python3 summarize_tracked.py <campaign-dir>            # every */sfb_intraC__alloc_dev_victim
  python3 summarize_tracked.py <arm-dir> [<arm-dir> ...] # explicit arms

Inputs per arm: manifest.json (arena_port, arena_mode, poke_us, argv),
result.csv (schema 7), raw/cell.*.log (the `poke:` and `co_run:` lines).
Output: a table on stdout and <campaign-dir>/summary_tracked.csv.

WHAT THIS TOOL WILL NOT DO: decide E1-E7.  It prints the material and the
mechanical verdict; the reading against the expected shapes is written by a
person into the results index.
"""
import csv
import glob
import json
import os
import re
import sys

AMBIENT_SF_EVICT = 15.6      # ds §5.3: the P = 22 ambient measured 2026-08-25
CELL = "sfb_intraC__alloc_dev_victim"
# mixture_pressure (ds 2026-08-26) runs the SAME arms on the `pinfit` twin, so
# the cell directory is no longer one fixed name.  The glob keeps CELL as the
# default -- every device_tracked_driver campaign still reads unchanged -- and
# finds the twin's directory when that is what the arm holds.
CELL_GLOB = "sfb_*__alloc_dev_*"


def cell_dir(arm_dir):
    """The probe's output directory inside an arm directory, or the arm itself."""
    if os.path.isdir(os.path.join(arm_dir, CELL)):
        return os.path.join(arm_dir, CELL)
    hits = sorted(d for d in glob.glob(os.path.join(arm_dir, CELL_GLOB))
                  if os.path.exists(os.path.join(d, "result.csv")))
    return hits[0] if hits else arm_dir

_POKE_RE = re.compile(r"poke: n=(\d+) over ([\d.]+) s = ([\d.]+)/s .*-> (G19 ok|G19 FAIL|off)")
_CNT_RE = re.compile(r"co_run: device port \d .*cnt_ok=(\d)")
# G22's line, which carries the BUSY-time device rate (home_interf_probe.c).
# G20 below divides by a device rate, and the `dev_ops_per_s` COLUMN is ops
# over the WALL window -- which on a `serialize` leg includes however long the
# engine sat idle after finishing its finite TIMES.  Measured 2026-08-26 on
# mixture_20260826_0342: the column reads 2.47 Mop/s on cells whose busy-time
# rate is 6.6 Mop/s, so G20's 5 Mop/s floor failed three arms whose device was
# running at more than the floor the whole time it was running.
_G22_RE = re.compile(r"G22 \(residency\): device ([\d.]+) Mop/s busy = ")


def parse_poke_line(text):
    """(n, elapsed_s, rate_per_s, g19_ok) from a cell log's `poke:` line; None if off/absent."""
    m = _POKE_RE.search(text)
    if not m or m.group(4) == "off":
        return None
    return int(m.group(1)), float(m.group(2)), float(m.group(3)), m.group(4) == "G19 ok"


def parse_cnt_ok(text):
    m = _CNT_RE.search(text)
    return int(m.group(1)) if m else None


def parse_busy_ops(text):
    """Port 0's ops per second over the time it was ISSUING, or None."""
    m = _G22_RE.search(text)
    return float(m.group(1)) * 1e6 if m else None


def verdict(poke, snpinv, prq, prq0, sfe, sfe0):
    """ds §5.3, verbatim."""
    if poke <= 0:
        return "no-poke"
    tracked = snpinv >= 0.5 * poke
    refetch = (prq - prq0) >= 0.5 * poke
    in_sf = sfe >= 100.0 * max(sfe0, AMBIENT_SF_EVICT)
    if tracked and refetch and in_sf:
        return "TRACKED_SF"
    if tracked and refetch:
        return "TRACKED_NOT_SF"
    if not tracked and not refetch:
        return "UNTRACKED_STALE"
    return "INCONCLUSIVE"


def gates(poke_rate_ok, dev_ops, cnt_ok, snpinv0, prq0):
    """G19 pokes delivered; G20 the arena ran (>= 5 Mop/s AND the walker walked
    the family on that port); G21 rung-0 negative control.

    @dev_ops must be the BUSY-time rate where the cell logged one -- see
    _G22_RE.  Passing the wall-window column here fails a device that was
    running at full speed and simply finished early."""
    return {
        "G19": bool(poke_rate_ok),
        "G20": (dev_ops is not None and dev_ops >= 5e6) and cnt_ok == 1,
        "G21": (snpinv0 == 0) and (prq0 is not None and prq0 < 1e3),
    }


def _f(v):
    try:
        return float(v) if v not in (None, "") else None
    except ValueError:
        return None


def read_arm(arm_dir):
    d = cell_dir(arm_dir)
    with open(os.path.join(d, "manifest.json")) as f:
        man = json.load(f)
    argv = " ".join(man.get("argv", []))
    rows = []
    with open(os.path.join(d, "result.csv")) as f:
        for r in csv.DictReader(f):
            if r.get("cha_rel") != "same":
                continue
            seq = int(r["cell_seq"])
            logs = glob.glob(os.path.join(d, "raw", "cell.%04d.*.log" % seq))
            text = open(logs[0]).read() if logs else ""
            rows.append({
                "rung0": _f(r.get("press_target_gib_s")) in (0.0, None),
                "pass": int(r["pmon_pass"]),
                "sfe": _f(r.get("sf_evict_per_s")),
                "prq": _f(r.get("chaX_ins_per_s")),
                "dev_ops": _f(r.get("dev_ops_per_s")),
                "dev_ops_busy": parse_busy_ops(text),
                "snpinv": _f(r.get("dev_snpinv_per_s")),
                "h2d": _f(r.get("clst_h2d_per_s")),
                "f_dev": _f(r.get("f_dev")),
                "gate_flags": r.get("gate_flags", ""),
                "poke": parse_poke_line(text),
                "cnt_ok": parse_cnt_ok(text),
            })
    return {
        "name": os.path.basename(os.path.normpath(arm_dir)),
        "port": man.get("arena_port"),
        "mode": man.get("arena_mode"),
        "nofilter": "--clst-nofilter" in argv,
        "poke_us": man.get("poke_us"),
        "rows": rows,
    }


def _pick(rows, rung0, pas):
    for r in rows:
        if r["rung0"] == rung0 and r["pass"] == pas:
            return r
    return None


def summarize_arm(arm):
    p4, p5 = _pick(arm["rows"], False, 4), _pick(arm["rows"], False, 5)
    b4, b5 = _pick(arm["rows"], True, 4), _pick(arm["rows"], True, 5)
    if not (p4 and p5 and b4 and b5):
        return {"arm": arm["name"], "verdict": "MISSING-CELLS"}
    poke = p5["poke"][2] if p5["poke"] else 0.0
    g = gates(poke_rate_ok=bool(p5["poke"] and p5["poke"][3]),
              dev_ops=(p5.get("dev_ops_busy") or p5["dev_ops"]),
              cnt_ok=p5["cnt_ok"],
              snpinv0=(b5["snpinv"] or 0.0), prq0=b5["prq"])
    # THE DEVICE-SIDE WITNESS HAS TO HAVE RUN.  An arm without --clst emits
    # schema 6, which has no dev_snpinv_per_s column at all -- and a MISSING
    # snpinv read as 0.0 would score `not tracked` and hand back
    # UNTRACKED_STALE from an instrument that was never armed.  That is the
    # exact mistake device_cached_not_tracked was opened on, so it is refused
    # here rather than gated: ds 5.3's four verdicts are only defined when the
    # CLST column exists.
    if p5["snpinv"] is None:
        v = "NO-CLST"
    else:
        v = verdict(poke=poke, snpinv=p5["snpinv"], prq=(p5["prq"] or 0.0),
                    prq0=(b5["prq"] or 0.0), sfe=(p4["sfe"] or 0.0), sfe0=(b4["sfe"] or 0.0))
    if not all(g.values()):
        v = "GATED(%s):%s" % (",".join(k for k, ok in g.items() if not ok), v)
    return {
        "arm": arm["name"], "port": arm["port"], "mode": arm["mode"],
        "nofilter": int(arm["nofilter"]),
        "sf_evict_per_s": p4["sfe"], "sf_evict_per_s_rung0": b4["sfe"],
        "prq_ins_per_s": p5["prq"], "prq_ins_per_s_rung0": b5["prq"],
        "dev_ops_per_s": p5["dev_ops"],
        "dev_ops_busy_per_s": p5.get("dev_ops_busy"),
        "snpinv_per_s": p5["snpinv"],
        "snpinv_per_s_rung0": b5["snpinv"], "h2d_per_s": p5["h2d"],
        "poke_per_s": poke, "h2d_per_poke": (p5["h2d"] / poke) if (p5["h2d"] and poke) else None,
        "f_dev": p5["f_dev"], "cnt_ok": p5["cnt_ok"],
        "G19": int(g["G19"]), "G20": int(g["G20"]), "G21": int(g["G21"]),
        "verdict": v,
    }


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    paths = argv[1:]
    if len(paths) == 1 and not os.path.isdir(os.path.join(paths[0], CELL)) \
            and not glob.glob(os.path.join(paths[0], CELL_GLOB)) \
            and not os.path.exists(os.path.join(paths[0], "result.csv")):
        campaign = paths[0]
        paths = sorted({os.path.dirname(p)
                        for p in glob.glob(os.path.join(campaign, "*", CELL_GLOB))})
    else:
        campaign = os.path.dirname(os.path.normpath(paths[0]))
    out = [summarize_arm(read_arm(p)) for p in paths]
    cols = ["arm", "port", "mode", "nofilter", "sf_evict_per_s", "sf_evict_per_s_rung0",
            "prq_ins_per_s", "prq_ins_per_s_rung0", "dev_ops_per_s",
            "dev_ops_busy_per_s", "snpinv_per_s",
            "snpinv_per_s_rung0", "h2d_per_s", "poke_per_s", "h2d_per_poke", "f_dev",
            "cnt_ok", "G19", "G20", "G21", "verdict"]
    for r in out:
        print(" | ".join("%s=%s" % (c, r.get(c)) for c in cols))
    dest = os.path.join(campaign, "summary_tracked.csv")
    with open(dest, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in out:
            w.writerow(r)
    print("wrote", dest)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
