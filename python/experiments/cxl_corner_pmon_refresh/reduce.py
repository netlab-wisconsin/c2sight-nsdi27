"""windows.csv -> summary.csv + evidence.csv, per ds section 5.3 and section 7.

THE RULES THIS FILE EXISTS TO ENFORCE, all from
doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md section 5.3:

  * the WORK-IDLE difference stays SIGNED.  No per-sample max(W-I, 0), no
    dropping negative pairs, no picking the quiet reps.  The old reader
    (cacheline_latency's pmon_phase) clamps at 0, which is exactly why a
    "there is no extra memory read" claim could never be made from it.
  * the two IDLE arms are averaged as RATES, so unequal arm lengths do not
    bias the background.
  * the BLOCK is the independent unit.  Five blocks use four degrees of
    freedom; pooling the 30 pairs of a block would shrink the interval about
    fivefold and claim a precision the construction does not have, because
    every pair inside a block shares one state construction.
  * an UNAVAILABLE counter is not a zero.  A (box, event) whose window was
    not clean -- no fd, a failed read, or enabled != running -- is dropped
    with a status, never counted as 0.
  * the verdict is one of four pre-registered words, and BOUNDED is written
    "no extra read detected, 95% upper bound X/op" -- never "0".

stdlib only.
"""
import argparse
import csv
import json
import math
import pathlib
import sys
from collections import defaultdict

EPSILON_DEFAULT = 0.10
BLOCKS_EXT = 10

# Two-sided 95% t critical values, df 1..30; 1.96 above.  Same table as
# src/experiments/cxl_corner_pmon_refresh/ccr_stat.c, deliberately.
T95 = [0.0,
       12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
       2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101, 2.093, 2.086,
       2.080, 2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042]


def t95(df):
    if df < 1:
        return 0.0
    return T95[df] if df <= 30 else 1.96


SUMMARY_HEADER = ("schema_version,cell_id,corner,construction_id,pool_id,metric,socket,box,"
                  "segment,unit,n_blocks,n_pairs,n_completed,work_per_op,idle_per_op,"
                  "net_mean,ci95_lo,ci95_hi,epsilon,status,gate_flags,quotable,raw_source")
EVIDENCE_HEADER = ("schema_version,cell_id,corner,claim_id,observation,interpretation,"
                   "remaining_uncertainty,firmness,requires_peichen,source_rows")


def _i(v, default=0):
    try:
        return int(v)
    except (TypeError, ValueError):
        return default


def _f(v, default=0.0):
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def load_windows(path):
    """Group the long-form rows into (key -> block -> pair -> {arm: row})."""
    groups = defaultdict(lambda: defaultdict(lambda: defaultdict(dict)))
    meta = {}
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            key = (r["cell_id"], r["pass_id"], r["socket"], r["pmu"], r["box"],
                   r["event"], r["segment"])
            groups[key][_i(r["block"])][_i(r["pair_id"])][r["arm"]] = r
            meta.setdefault(r["cell_id"], {})["pool_id"] = r["pool_id"]
            meta.setdefault(r["cell_id"], {})["construction_id"] = r["construction_id"]
            meta[r["cell_id"]]["schema_version"] = _i(r["schema_version"], 1)
    return groups, meta


def pair_net(pair):
    """SIGNED net for one idle_before/work/idle_after triple.

    Returns (net, n_completed, ok, matched).  `ok` is false when any of the
    three arms was unavailable -- the pair is then dropped WITH A STATUS, and
    never counted as a zero.
    """
    w = pair.get("work")
    a = pair.get("idle_before")
    b = pair.get("idle_after")
    if not w or not a or not b:
        return 0.0, 0, False, False
    for arm in (w, a, b):
        if _i(arm.get("available"), 0) != 1:
            return 0.0, 0, False, False
        if arm.get("raw_count", "") == "":
            return 0.0, 0, False, False

    w_ns, a_ns, b_ns = _f(w["window_ns"]), _f(a["window_ns"]), _f(b["window_ns"])
    if w_ns <= 0:
        return 0.0, 0, False, False

    rates, n = 0.0, 0
    if a_ns > 0:
        rates += _f(a["raw_count"]) / a_ns
        n += 1
    if b_ns > 0:
        rates += _f(b["raw_count"]) / b_ns
        n += 1
    idle_rate = rates / n if n else 0.0

    net = _f(w["raw_count"]) - idle_rate * w_ns
    ncomp = _i(w["n_completed"])
    matched = (abs(a_ns - w_ns) / w_ns <= 0.05) and (abs(b_ns - w_ns) / w_ns <= 0.05)
    return net, ncomp, True, matched


def summarise(block_ratios, epsilon):
    n = len(block_ratios)
    if n == 0:
        return None
    mean = sum(block_ratios) / n
    if n == 1:
        # One block is not a sample.  Refuse the interval rather than print a
        # zero-width one that reads like certainty.
        return dict(n_blocks=1, mean=mean, sd=0.0, ci_lo=None, ci_hi=None,
                    half_width=None, status="unresolved", needs_more=True)
    sd = math.sqrt(sum((x - mean) ** 2 for x in block_ratios) / (n - 1))
    hw = t95(n - 1) * sd / math.sqrt(n)
    lo, hi = mean - hw, mean + hw
    if hi < 0.0 and hi < -epsilon:
        status, more = "invalid", False
    elif lo > 0.0:
        status, more = "detected", False
    elif -epsilon <= lo and hi <= epsilon:
        status, more = "bounded", False
    else:
        status, more = "unresolved", n < BLOCKS_EXT
    return dict(n_blocks=n, mean=mean, sd=sd, ci_lo=lo, ci_hi=hi,
                half_width=hw, status=status, needs_more=more)


def reduce_run(run_dir, epsilon=EPSILON_DEFAULT):
    run_dir = pathlib.Path(run_dir)
    groups, meta = load_windows(run_dir / "windows.csv")

    corner = {}
    mpath = run_dir / "matrix.csv"
    if mpath.exists():
        with open(mpath, newline="") as f:
            for r in csv.DictReader(f):
                corner[r["cell_id"]] = r["corner"]

    rows = []
    for key in sorted(groups):
        cell, pas, sock, pmu, box, event, seg = key
        blocks = groups[key]
        ratios, npairs, ncomp_tot, dropped, unmatched = [], 0, 0, 0, 0
        input_gates = set()
        work_sum, idle_sum = 0.0, 0.0
        for blk in sorted(blocks):
            num, den = 0.0, 0
            for pr in sorted(blocks[blk]):
                net, ncomp, ok, matched = pair_net(blocks[blk][pr])
                if not ok:
                    dropped += 1
                    continue
                if not matched:
                    unmatched += 1
                num += net
                den += ncomp
                npairs += 1
                w = blocks[blk][pr]["work"]
                a = blocks[blk][pr]["idle_before"]
                for arm in blocks[blk][pr].values():
                    input_gates.update(g for g in arm.get("gate_flags", "").split("|")
                                       if g and g != "ok")
                    if _i(arm.get("io_ok"), 0) != 1:
                        input_gates.add("G_COUNTER")
                if ncomp <= 0 or ncomp != _i(w.get("n_planned")):
                    input_gates.add("G_N_CLASS")
                work_sum += _f(w["raw_count"])
                idle_sum += _f(a["raw_count"])
            if den > 0:
                ratios.append(num / den)
                ncomp_tot += den
        s = summarise(ratios, epsilon)
        if s is None:
            continue

        gates = sorted(input_gates)
        if dropped:
            gates.append("G_COUNTER")
        if unmatched:
            gates.append("G_WINDOW_NULL")
        if s["status"] in ("unresolved", "invalid"):
            gates.append("G_PRECISION")
        # Quotable = the interval exists and the counter was clean.  A cell can
        # be quotable for memory and not for TOR residency; the gates are
        # recorded separately so that split survives.
        quotable = 1 if (s["ci_lo"] is not None and not gates
                         and s["status"] in ("detected", "bounded")) else 0

        rows.append(dict(
            schema_version=meta.get(cell, {}).get("schema_version", 1),
            cell_id=cell, corner=corner.get(cell, ""),
            construction_id=meta.get(cell, {}).get("construction_id", ""),
            pool_id=meta.get(cell, {}).get("pool_id", ""),
            metric=f"{pmu}.{event}", socket=sock, box=box, segment=seg,
            unit="count/op", n_blocks=s["n_blocks"], n_pairs=npairs,
            n_completed=ncomp_tot,
            work_per_op=round(work_sum / ncomp_tot, 6) if ncomp_tot else "",
            idle_per_op=round(idle_sum / ncomp_tot, 6) if ncomp_tot else "",
            net_mean=round(s["mean"], 6),
            ci95_lo="" if s["ci_lo"] is None else round(s["ci_lo"], 6),
            ci95_hi="" if s["ci_hi"] is None else round(s["ci_hi"], 6),
            epsilon=epsilon, status=s["status"],
            gate_flags="|".join(gates) if gates else "ok",
            quotable=quotable, raw_source=f"windows.csv:{pas}"))

    # v2 demand rows require the SAME pool, construction, opcode, pass, event
    # and segment's null. A detected null is a failure, never corroboration.
    def null_key(r, cell):
        return (cell, r["pool_id"], r["construction_id"], r["metric"],
                r["socket"], r["box"], r["segment"], r["raw_source"])
    lookup = {null_key(r, r["cell_id"]): r for r in rows}
    for r in rows:
        if r["schema_version"] < 2 or not r["cell_id"].startswith("D"):
            continue
        null = lookup.get(null_key(r, "NULL_" + r["cell_id"]))
        if not null or not null["quotable"] or null["status"] != "bounded":
            flags = set(r["gate_flags"].split("|")) - {"ok"}
            flags.add("G_WINDOW_NULL")
            r["gate_flags"] = "|".join(sorted(flags))
            r["quotable"] = 0

    with open(run_dir / "summary.csv", "w", newline="") as f:
        f.write(SUMMARY_HEADER + "\n")
        wcsv = csv.DictWriter(f, fieldnames=SUMMARY_HEADER.split(","))
        for r in rows:
            wcsv.writerow(r)

    ev = evidence(rows, corner)
    with open(run_dir / "evidence.csv", "w", newline="") as f:
        f.write(EVIDENCE_HEADER + "\n")
        wcsv = csv.DictWriter(f, fieldnames=EVIDENCE_HEADER.split(","))
        for r in ev:
            wcsv.writerow(r)
    return rows, ev


def evidence(rows, corner):
    """One claim per cell per memory metric, with the ds's wording rules.

    "there IS a raw memory read", "there IS extra traffic after background
    subtraction" and "DRAM was the data source" are three different
    conclusions (ds section 1).  This file only ever makes the second, and says
    so in `remaining_uncertainty`.
    """
    out = []
    want = {"imc.cas_rd", "imc.cas_wr", "m2m.m2m_rd", "m2m.m2m_wr"}
    for r in rows:
        if r["metric"] not in want or r["segment"] not in ("op", "total"):
            continue
        if r["box"] == "rest":
            continue
        st = r["status"]
        failed_gates = set(r["gate_flags"].split("|")) - {"ok", "G_PRECISION"}
        if _i(r["quotable"]) == 0 and failed_gates:
            obs = (f"non-quotable {r['metric']}: net {float(r['net_mean']):+.3f}/op; "
                   f"failed gates {r['gate_flags']}")
            interp = "window, counter, completion or matched-null validation failed"
            firm = "instrument_failure"
        elif st == "detected":
            obs = (f"net {r['net_mean']:+.3f}/op on {r['metric']} box {r['box']} "
                   f"socket {r['socket']} (95% CI {r['ci95_lo']}..{r['ci95_hi']})")
            interp = "extra memory-side traffic above the matched background"
            firm = "measured"
        elif st == "bounded":
            obs = (f"no extra {r['metric']} detected on box {r['box']} socket "
                   f"{r['socket']}; 95% upper bound {r['ci95_hi']}/op")
            interp = "consistent with no extra memory-side traffic at this resolution"
            firm = "bounded"
        elif st == "invalid":
            obs = (f"{r['metric']} interval lies wholly below -epsilon "
                   f"({r['ci95_lo']}..{r['ci95_hi']})")
            interp = "broken background model or a leaking window; NOT negative traffic"
            firm = "instrument_failure"
        else:
            obs = (f"{r['metric']} unresolved: net {r['net_mean']:+.3f}/op, "
                   f"CI {r['ci95_lo']}..{r['ci95_hi']}")
            interp = "not yet distinguishable; extend to 10 blocks per ds section 5.3"
            firm = "unresolved"
        # The iMC/M2M handles stay open across every CHA pass, so the same
        # memory metric is measured once per pass. Those repeats are
        # CROSS-CHECKS of the `mem` pass, not extra evidence, and the pass has
        # to be in the claim id or they read as independent confirmations.
        pas = r["raw_source"].split(":")[-1]
        out.append(dict(
            schema_version=r["schema_version"], cell_id=r["cell_id"], corner=r["corner"],
            claim_id=f"{r['cell_id']}.{r['metric']}.S{r['socket']}.box{r['box']}.{pas}",
            observation=obs, interpretation=interp,
            remaining_uncertainty=("a memory-side request count is not a wire-level "
                                   "source tag; a read may be data, directory metadata "
                                   "or speculative"
                                   + ("" if pas == "mem" else
                                      "; this row is the same metric read during the "
                                      f"'{pas}' CHA pass -- a cross-check of the mem "
                                      "pass, not a second observation")),
            firmness=firm,
            requires_peichen=0 if firm in ("measured", "bounded") else 1,
            source_rows=r["raw_source"]))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", required=True, help="a log/cxl_corner_pmon_refresh/<run_id> directory")
    ap.add_argument("--epsilon", type=float, default=EPSILON_DEFAULT)
    a = ap.parse_args(argv)
    rows, ev = reduce_run(a.run, a.epsilon)
    by = defaultdict(int)
    for r in rows:
        by[r["status"]] += 1
    print(json.dumps({"summary_rows": len(rows), "evidence_rows": len(ev),
                      "by_status": dict(by)}, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
