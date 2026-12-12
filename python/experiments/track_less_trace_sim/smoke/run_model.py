#!/usr/bin/env python3
"""run_model.py -- the model half of tl_smoke.

Design: doc/specs/2026-09-08-tl-smoke-ds.zh.md sections 3.2, 4.1, 5.1, 6.1, 7.2.

Runs `bin/tl_sim` once per block-A device cell (12 of them), reads each run's
long-form result.csv, and writes `fingerprint_model.csv` (schema 1): one row
per (cell, site, socket, metric, class), value = count / issued accesses, or a
mean in ns.

Nothing here fits anything.  The profile, the flow table and tl_sim are read
exactly as they are on disk (ds section 8: "do not change tl_sim, the flow table
or the profile").  The v1_dcoh profile already carries sf_sets=2048 sf_ways=24,
so the anchor test's enlargement is a no-op here and no kv override is written.

Two checks run alongside, and both are gates, not decoration:
  G3  the run produced 64 transactions of the cell's opcode and nothing else,
      and issued == completed == 64;
  G4  gates.json carries no `false`, and clean_evict = dirty_evict =
      back_invalidation = 0.
Plus the ds section 6.1 pre-registered model fingerprint: if the flow table
moved after the ds was written, the table and the run disagree and that is
reported, never silently accepted.

    python3 run_model.py --out-dir log/track_less_trace_sim/smoke_<stamp>/model \
                         -o fingerprint_model.csv

stdlib only.
"""
import argparse
import csv
import json
import os
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[3]
sys.path.insert(0, str(HERE))
import cells as C  # noqa: E402

SCHEMA = 1
PROFILE = "src/experiments/track_less_trace_sim/profiles/v1_dcoh"
CACHE_BYTES = 1 << 20          # same device cache as tests/calibration/tl_anchor_test
RATE = 1000000                 # ds D5: 1 Maccess/s, low enough that nothing queues
WINDOW = "issue_drain"
FIELDS = ["cell_id", "corner", "flow", "site", "socket", "metric", "class",
          "value", "issued", "window", "source_run"]

OPCODE_OF_FLOW = {
    "rdcurr": "RdCurr", "rdshared": "RdShared", "rdown": "RdOwn",
    "rdownnodata": "RdOwnNoData", "wowrinvf": "WOWrInvF", "itomwr": "ItoMWr",
}

# ds section 6.1 (flow table rev 2, 2026-09-08), copied in verbatim.  Per
# operation, from the flow table.  Rev 2 = the three tl_smoke changes: every
# near request forks an OSB snoop (IPQ@other 1), rdownnodata_near reads neither
# the directory nor memory, and a far E/M fill writes the directory (dirU 1 and
# one `metadata`-cause imc_write -- the imcW column counts it).
# Columns: PRQ@LS RRQ@RS IPQ@other dir_lookup dir_update imc_read imc_write
#          sf_lookup sf_insert llc_lookup rsf_lookup
DS_6_1 = {
    #                  PRQ RRQ IPQ dirL dirU imcR imcW sfL sfI llcL rsfL
    "rdcurr_near":      (1,  0,  1,  1,   0,   1,   0,  1,  0,  1,   0),
    "rdshared_near":    (1,  0,  1,  1,   0,   1,   0,  1,  1,  1,   0),
    "rdown_near":       (1,  0,  1,  1,   0,   1,   0,  1,  1,  1,   0),
    "rdownnodata_near": (1,  0,  1,  0,   0,   0,   0,  1,  1,  1,   0),
    "wowrinvf_near":    (1,  0,  1,  0,   1,   0,   1,  1,  0,  1,   0),
    "itomwr_near":      (1,  0,  1,  0,   0,   0,   0,  1,  0,  1,   0),
    "rdcurr_far":       (1,  1,  0,  1,   0,   1,   0,  1,  0,  2,   1),
    "rdshared_far":     (1,  1,  0,  1,   0,   1,   0,  1,  1,  2,   1),
    "rdown_far":        (1,  1,  0,  1,   1,   1,   1,  1,  1,  2,   1),
    "rdownnodata_far":  (1,  1,  0,  1,   1,   1,   1,  1,  1,  2,   1),
    "wowrinvf_far":     (1,  1,  0,  0,   1,   0,   1,  1,  0,  1,   0),
    "itomwr_far":       (1,  1,  0,  1,   0,   1,   0,  1,  0,  1,   0),
}
DS_6_1_KEYS = ["PRQ@LS", "RRQ@RS", "IPQ@other", "dir_lookup", "dir_update", "imc_read",
               "imc_write", "sf_lookup", "sf_insert", "llc_lookup", "rsf_lookup"]


def run_one(cell, out_dir, binary, profile, dry=False):
    cmd = [binary, "--profile", profile, "--trace-synth", cell["trace"],
           "--policy", cell["policy"], "--home", cell["home"],
           "--cache-bytes", str(CACHE_BYTES), "--rate", str(RATE),
           "--run-id", f"{cell['id']}_{cell['flow']}",
           "--workload-id", cell["flow"], "--roi-id", cell["corner"],
           "--out-dir", out_dir]
    if cell["nc_push"]:
        cmd.append("--nc-push")
    if dry:
        print("  " + " ".join(cmd))
        return None
    os.makedirs(out_dir, exist_ok=True)
    r = subprocess.run(cmd, cwd=REPO, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"tl_sim failed for {cell['id']}:\n{r.stdout}\n{r.stderr}")
    return r.stdout


def read_run(out_dir):
    """-> (agg, issued) where agg[(socket, class, metric)] = float|None.

    Only the socket-aggregate rows are read (instance == ""): the machine pins
    to ONE CHA and the model spreads over 32, so a per-CHA model row has no
    counterpart.  ds section 2: model per-op = count / issued accesses.
    """
    agg, issued = {}, None
    cause = {}          # (socket, class, metric) -> summed over instances: a cause row is per instance only
    for r in csv.DictReader(open(os.path.join(out_dir, "result.csv"), newline="")):
        if r["window"] != WINDOW:
            continue
        if r["unit"] not in ("count", "ns", "entries"):
            continue
        if r["instance"] != "":
            # tl_stats emits a CAUSE split (txn_class = shared / data ...) only
            # per iMC instance and only for counts; the socket aggregate carries
            # the total with an empty class.  Sum the cause across instances so
            # `imc_write@metadata` exists at the socket (ds D8 rev, mapping M10).
            if r["txn_class"] and r["unit"] == "count" and r["value"] != "":
                k = (r["socket"], r["txn_class"], r["metric"])
                cause[k] = cause.get(k, 0.0) + float(r["value"])
            continue
        key = (r["socket"], r["txn_class"], r["metric"])
        agg[key] = None if r["value"] == "" else float(r["value"])
        if r["metric"] == "issued_accesses.count" and r["unit"] == "count":
            issued = int(float(r["value"]))
    for k, v in cause.items():
        agg.setdefault(k, v)
    return agg, issued


def check_gates(cell, out_dir, agg, issued):
    """G3 + G4.  Returns a list of flag strings; empty means clean."""
    flags = []
    opc = OPCODE_OF_FLOW[cell["flow"].rsplit("_", 1)[0]]
    n_txn = agg.get(("na", "", f"txn_{opc}.count"))
    if n_txn != 64:
        flags.append(f"G3_txn_{opc}={n_txn}")
    for k, v in agg.items():
        if k[2].startswith("txn_") and k[2] != f"txn_{opc}.count" and v:
            flags.append(f"G3_stray_{k[2]}={v:g}")
    completed = agg.get(("na", "", "completed_accesses.count"))
    if issued != 64 or completed != 64:
        flags.append(f"G3_issued={issued}_completed={completed}")
    for m in ("clean_evict.count", "dirty_evict.count", "back_invalidation.count"):
        v = agg.get(("na", "", m))
        if v:
            flags.append(f"G4_{m}={v:g}")
    gates = json.load(open(os.path.join(out_dir, "raw/gates.json")))
    for g in gates:
        if g["pass"] is False:
            flags.append(f"G4_gate{g['gate']}_{g['name']}=false")
    # gates 1/8/9/11 are `null` by construction on a synthetic trace: 1 is the
    # trace loader's, 8 the dry run's, 9 this smoke's own twin, 11 the
    # manifest's.  A null is recorded, not counted as a failure.
    nulls = sorted(g["gate"] for g in gates if g["pass"] is None)
    return flags, nulls


SOCK_LESS = ("na", "all")


def resolve(agg, socket, cls, metric):
    """The model value for `metric` AT `socket`.

    tl_stats emits three shapes and they mean different things (tl_stats.c
    emit_engine / emit_host_counts):
      per-socket rows exist  -> the socket's own row; a socket with no row
                                never touched the metric, so it is 0;
      only `all`             -> the quantity is host-global (`dir_update`: the
                                in-memory directory is not per CHA in v1);
      only `na`              -> the metric was never incremented with a socket,
                                and the row carries the total (usually 0).
    Returning the global value at every site is the honest reading of the last
    two: the model does not resolve them per socket, and inventing a split here
    would be a fit.
    """
    if (socket, cls, metric) in agg:
        return agg[(socket, cls, metric)]
    if any(k[0] in ("LS", "RS") and k[1] == cls and k[2] == metric for k in agg):
        return 0.0                      # per-socket metric, this socket had none
    for s in SOCK_LESS:
        if (s, cls, metric) in agg:
            return agg[(s, cls, metric)]
    return None


def _fmt(val, metric, issued):
    if val is None:
        return ""
    if metric.endswith(".count"):
        return f"{val / issued:.6g}"
    return f"{val:.6g}"


def fingerprint_rows(cell, agg, issued, out_dir):
    """The per-op / ns rows, one per (site, socket, metric, class)."""
    home, other = cell["home"], C.HOME_DISPLAY[cell["other_sock"]]
    site_sock = [("req_cha", "LS"), ("home_cha", home), ("other_cha", other), ("home_imc", home)]
    pairs = sorted({(cls, metric) for (_s, cls, metric) in agg})
    rows = []
    for site, sock in site_sock:
        for cls, metric in pairs:
            v = resolve(agg, sock, cls, metric)
            rows.append(dict(cell_id=cell["id"], corner=cell["key"], flow=cell["flow"],
                             site=site, socket=sock, metric=metric, **{"class": cls},
                             value=_fmt(v, metric, issued), issued=issued,
                             window=WINDOW, source_run=out_dir))
    for (s, cls, metric), val in sorted(agg.items()):
        if s != "na":
            continue
        rows.append(dict(cell_id=cell["id"], corner=cell["key"], flow=cell["flow"],
                         site="na", socket="na", metric=metric, **{"class": cls},
                         value=_fmt(val, metric, issued), issued=issued,
                         window=WINDOW, source_run=out_dir))
    return rows


def ds_6_1_observed(cell, agg, issued):
    home, other = cell["home"], C.HOME_DISPLAY[cell["other_sock"]]

    def cnt(sock, cls, metric):
        v = resolve(agg, sock, cls, metric)
        return None if v is None else v / issued
    return (cnt("LS", "PRQ", "tor_alloc.count"),
            cnt("RS", "RRQ", "tor_alloc.count"),
            cnt(other, "IPQ", "tor_alloc.count"),
            cnt(home, "", "dir_lookup.count"),
            cnt(home, "", "dir_update.count"),
            cnt(home, "", "imc_read.count"),
            cnt(home, "", "imc_write.count"),
            cnt("LS", "", "sf_lookup.count"),
            cnt("LS", "", "sf_insert.count"),
            cnt("all", "", "llc_lookup.count"),
            cnt(home, "", "rsf_lookup.count"))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", required=True, help="one tl_sim --out-dir per cell goes under here")
    ap.add_argument("-o", "--out", default="fingerprint_model.csv")
    ap.add_argument("--bin", default="bin/tl_sim")
    ap.add_argument("--profile", default=PROFILE)
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    binary = a.bin if os.path.isabs(a.bin) else str(REPO / a.bin)
    if not a.dry_run and not os.path.exists(binary):
        raise SystemExit(f"{binary} is not built (run `make tl_sim`)")

    rows, gate_report, ds_mismatch = [], {}, []
    for cell in C.model_cells():
        d = os.path.join(a.out_dir, f"{cell['id']}_{cell['flow']}")
        run_one(cell, d, binary, a.profile, dry=a.dry_run)
        if a.dry_run:
            continue
        agg, issued = read_run(d)
        flags, nulls = check_gates(cell, d, agg, issued)
        gate_report[cell["id"]] = {"flow": cell["flow"], "flags": flags,
                                   "gates_null": nulls, "out_dir": d}
        rows += fingerprint_rows(cell, agg, issued, d)
        obs, exp = ds_6_1_observed(cell, agg, issued), DS_6_1[cell["flow"]]
        for k, o, e in zip(DS_6_1_KEYS, obs, exp):
            if o is None or abs(o - e) > 1e-9:
                ds_mismatch.append((cell["flow"], k, e, o))

    if a.dry_run:
        return 0

    with open(a.out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS)
        w.writeheader()
        for r in rows:
            w.writerow(r)

    n_flag = sum(len(v["flags"]) for v in gate_report.values())
    print(f"run_model: {len(gate_report)} cells, {len(rows)} rows -> {a.out}")
    print(f"  G3/G4 flags: {n_flag}")
    for cid, v in gate_report.items():
        if v["flags"]:
            print(f"    {cid} {v['flow']}: {'; '.join(v['flags'])}")
    print(f"  ds 6.1 model fingerprint: {len(ds_mismatch)} disagreement(s)")
    for flow, k, e, o in ds_mismatch:
        print(f"    {flow:<18} {k:<12} ds={e}  run={o}")
    json.dump({"schema_version": SCHEMA, "profile": a.profile, "rate": RATE,
               "cache_bytes": CACHE_BYTES, "window": WINDOW, "gates": gate_report,
               "ds_6_1_mismatch": [{"flow": f, "key": k, "ds": e, "run": o}
                                   for f, k, e, o in ds_mismatch]},
              open(os.path.join(a.out_dir, "model_gates.json"), "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
