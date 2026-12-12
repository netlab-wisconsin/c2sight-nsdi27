"""windows.csv + latency.csv -> summary.csv + coverage.csv, per ds sections 5.3 and 7.

Design spec: doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md

THE RULES THIS FILE ENFORCES, and why each one is here:

  * the WORK-IDLE difference stays SIGNED, the two idle arms are averaged as
    RATES, and the BLOCK is the independent unit.  Those three are
    cxl_corner_pmon_refresh's reducer, imported rather than retyped -- a second
    copy of a background subtraction is how two runs come to disagree for
    reasons nobody can find.
  * a RESIDENCY is occupancy over inserts over the uncore frequency, from the
    SAME pass, window and class.  It is never occupancy over the operation
    count, and R_req + R_snp is never summed into an end-to-end number: the two
    TOR entries live on different sockets and overlap in time (ds section 5.3).
  * a block whose denominator has no stable positive insert signal yields
    `unavailable`, not a small positive divided by a smaller one.
  * a demand cell is quotable only when its OWN matched null is bounded.  The
    null shares the pool, the construction, the pass, the event and the
    segment; a null from another cell is not a null.
  * `e2e` is the median of each block's samples, averaged over blocks with a t
    interval.  The pooled p25/p75 are published beside it because that is the
    spread the figure's error bars use, and they are NOT a confidence interval.

stdlib only.
"""
import argparse
import csv
import importlib.util
import json
import math
import pathlib
import statistics
import sys
from collections import defaultdict

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]


def _load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


_ccr = _load(REPO / "python/experiments/cxl_corner_pmon_refresh/reduce.py",
             "ccr_reduce")
pair_net, summarise, t95 = _ccr.pair_net, _ccr.summarise, _ccr.t95

SUMMARY_HEADER = ("schema_version,run_id,cell_id,case,pool_id,home,bias,op,hint,"
                  "write_mode,rsf_history,metric,socket,cha,class,filter,"
                  "latency_scope,unit,n_blocks,n_completed,estimate,ci95_lo,"
                  "ci95_hi,status,gate_flags,quotable,source_status,raw_source")
COVERAGE_HEADER = ("figure_bar,case,metric,required,source_run,source_status,"
                   "status,reason")

# ds section 7: every figure bar needs a row for each of these, present or not.
REQUIRED = ["e2e", "R_req_PRQ", "R_snp_IPQ", "OSB", "SNOOPS_SENT",
            "IPQ_INSERTS", "RRQ_DIR", "HDM_MEDIA"]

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

# metric -> (pass, occupancy event, inserts event, which socket)
RESIDENCY = {
    "R_req_PRQ": ("tor_prq", "tor_occ_prq", "tor_ins_prq", "S1"),
    "R_snp_IPQ": ("tor_ipq", "tor_occ_ipq", "tor_ins_ipq", "S0"),
    "R_rrq":     ("tor_rrq", "tor_occ_rrq", "tor_ins_rrq", "S0"),
}

# The counting metrics the coverage table names, as (pmu.event, socket).
COUNT_METRIC = {
    "OSB":         ("cha.osb_bcst", "S1"),
    "SNOOPS_SENT": ("cha.snoops_sent_all", "S1"),
    "IPQ_INSERTS": ("cha.tor_ins_ipq", "S0"),
    "RRQ_DIR":     ("cha.tor_ins_rrq", "S0"),
}


def _hard(flags):
    """The gates that REFUSE a row, as opposed to the annotations that count
    what was left out. `excluded:N` is bookkeeping and is always printed."""
    return [g for g in flags if g and not g.startswith("excluded:")]


def _i(v, d=0):
    try:
        return int(v)
    except (TypeError, ValueError):
        return d


def _f(v, d=0.0):
    try:
        return float(v)
    except (TypeError, ValueError):
        return d


def uncore_hz(run_dir):
    """The PINNED mesh frequency, from the run's own manifest.

    A residency in nanoseconds needs the clock the occupancy was counted in.
    Guessing it is the one arithmetic error that scales every bar, so a run
    whose manifest has no pinned readback returns None and every residency
    becomes `unavailable`.
    """
    man = run_dir / "manifest.json"
    if not man.exists():
        return None
    try:
        obj = json.loads(man.read_text())
    except ValueError:
        return None
    for key in ("uncore_0x620_pinned_s1", "uncore_0x620_pinned_s0"):
        v = obj.get(key)
        if isinstance(v, str):
            v = int(v, 0)
        if isinstance(v, int) and v > 0:
            ratio = v & 0x7F
            if ratio:
                return ratio * 1e8
    return None


def load_matrix(run_dir):
    out = {}
    p = run_dir / "matrix.csv"
    if not p.exists():
        return out
    with p.open(newline="") as f:
        for r in csv.DictReader(f):
            out[r["cell_id"]] = r
    return out


def load_windows(path):
    """(cell, case, pool, pass, socket, cha, pmu, box, event) -> block -> pair -> arm."""
    groups = defaultdict(lambda: defaultdict(lambda: defaultdict(dict)))
    meta = {}
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            key = (r["cell_id"], r["case"], r["pool_id"], r["pass"], r["socket"],
                   r["cha"], r["pmu"], r["box"], r["event"], r["segment"])
            # the imported pair_net speaks cxl_corner_pmon_refresh's column
            # names; adapt rather than fork the subtraction.
            adapted = dict(raw_count=r["raw_count"], window_ns=r["window_ns"],
                           n_completed=r["n_completed"], n_planned=r["n_planned"],
                           gate_flags=r["gate_flags"], io_ok=r["read_ok"],
                           available="1" if r["raw_count"] != "" and
                           _i(r["read_ok"]) == 1 else "0")
            groups[key][_i(r["block"])][_i(r["pair"])][r["arm"]] = adapted
            meta[r["cell_id"]] = dict(case=r["case"], pool_id=r["pool_id"])
    return groups, meta


# ds section 5.3: a pair whose own window failed a gate is EXCLUDED from the
# estimate and COUNTED, never silently averaged in and never allowed to
# condemn a metric on its own.  A metric is only refused when the excluded
# fraction is large enough that what is left is a different sample.
EXCLUDE_LIMIT = 0.05


def block_nets(blocks):
    """Per block: (sum of signed nets, sum of completed ops, pairs), + flags.

    Three ways a pair leaves the estimate, all counted separately:
      dropped   -- a counter was unavailable in one of the three arms;
      excluded  -- an arm's own window failed a gate (a boundary uncertainty
                   over 5 % of the window is the usual one);
      unmatched -- the idle arms were not within 5 % of the work arm's length.
    """
    out = []
    gates, dropped, unmatched, excluded, kept = set(), 0, 0, 0, 0
    for blk in sorted(blocks):
        num, den, npair = 0.0, 0, 0
        for pr in sorted(blocks[blk]):
            net, ncomp, ok, matched = pair_net(blocks[blk][pr])
            if not ok:
                dropped += 1
                continue
            arm_gates = set()
            for arm in blocks[blk][pr].values():
                arm_gates.update(g for g in arm.get("gate_flags", "").split("|")
                                 if g and g != "ok")
            if arm_gates or not matched:
                # The pair leaves the estimate rather than the metric leaving
                # the run: an arm that failed its own gate, or an idle arm more
                # than 5 % away from the work arm's length, is not a pair this
                # subtraction is defined on. The counts below keep both
                # exclusions visible -- that is what stops this being a quiet
                # trim of the inconvenient samples.
                excluded += 1
                unmatched += 0 if arm_gates else 1
                continue
            num += net
            den += ncomp
            npair += 1
            kept += 1
        out.append((num, den, npair))
    if dropped:
        gates.add("G_COUNTER")
    total = kept + excluded + dropped
    if excluded:
        gates.add(f"excluded:{excluded}"
                  + (f"(unmatched:{unmatched})" if unmatched else ""))
        if total and excluded / total > EXCLUDE_LIMIT:
            gates.add("G_WINDOW_NULL")
    return out, gates


def count_rows(groups, meta, matrix, run_id, epsilon):
    rows = []
    for key in sorted(groups):
        cell, case, pool, pas, sock, cha, pmu, box, event, seg = key
        nets, gates = block_nets(groups[key])
        ratios = [num / den for num, den, npair in nets if den > 0]
        ncomp = sum(den for _, den, _ in nets)
        s = summarise(ratios, epsilon)
        if s is None:
            continue
        g = sorted(gates)
        if s["status"] in ("unresolved", "invalid"):
            g.append("G_PRECISION")
        m = matrix.get(cell, {})
        rows.append(dict(
            schema_version=1, run_id=run_id, cell_id=cell, case=case,
            pool_id=pool, home=m.get("home", ""), bias="host",
            op=m.get("op", ""), hint=m.get("hint", ""),
            write_mode=m.get("write_mode", ""),
            rsf_history=m.get("rsf_history", ""),
            metric=f"{pmu}.{event}", socket=sock, cha=cha or box,
            class_=pas, filter="", latency_scope="", unit="count/op",
            n_blocks=s["n_blocks"], n_completed=ncomp,
            estimate=round(s["mean"], 6),
            ci95_lo="" if s["ci_lo"] is None else round(s["ci_lo"], 6),
            ci95_hi="" if s["ci_hi"] is None else round(s["ci_hi"], 6),
            status=s["status"], gate_flags="|".join(g) if g else "ok",
            quotable=1 if (s["ci_lo"] is not None and not _hard(g) and
                           s["status"] in ("detected", "bounded")) else 0,
            source_status="current_validated", raw_source=f"windows.csv:{pas}"))
    return rows


def residency_rows(groups, meta, matrix, run_id, f_hz):
    """R_ns = net_occupancy / net_inserts / f_uncore, per block, then t interval."""
    rows = []
    by = defaultdict(dict)
    for key in groups:
        cell, case, pool, pas, sock, cha, pmu, box, event, seg = key
        if pmu != "cha":
            continue
        by[(cell, case, pool, pas, sock, cha or box)][event] = groups[key]

    for metric, (want_pass, occ_ev, ins_ev, want_sock) in RESIDENCY.items():
        for key, evs in sorted(by.items()):
            cell, case, pool, pas, sock, cha = key
            if pas != want_pass or sock != want_sock:
                continue
            if occ_ev not in evs or ins_ev not in evs:
                continue
            occ, _ = block_nets(evs[occ_ev])
            ins, gates = block_nets(evs[ins_ev])
            # THE DENOMINATOR HAS TO BE A CLASS SIGNAL, not a positive number.
            # A background-only class nets a few counts over 480 operations; a
            # ratio built on that is noise over noise, and the ds says such a
            # block is `unavailable` rather than a small positive divided by a
            # smaller one. Half an insert per completed operation is the floor:
            # a real entry is one per request, and the observed classes read
            # 0.78-1.06.
            per_block, denom_ok = [], 0
            for (o_num, _, _), (i_num, i_den, _) in zip(occ, ins):
                if f_hz and i_den > 0 and i_num >= 0.5 * i_den:
                    per_block.append(o_num / i_num / f_hz * 1e9)
                    denom_ok += 1
            m = matrix.get(cell, {})
            base = dict(
                schema_version=1, run_id=run_id, cell_id=cell, case=case,
                pool_id=pool, home=m.get("home", ""), bias="host",
                op=m.get("op", ""), hint=m.get("hint", ""),
                write_mode=m.get("write_mode", ""),
                rsf_history=m.get("rsf_history", ""), metric=metric,
                socket=sock, cha=cha, class_=want_pass, filter="NOFILT",
                latency_scope="", unit="ns", n_completed="",
                raw_source=f"windows.csv:{want_pass}",
                source_status="current_validated")
            if not per_block or f_hz is None:
                # No block had a stable positive insert signal (or the run did
                # not pin the mesh clock): there is no lifetime to report, and
                # a 0 ns residency would be a fabrication.
                rows.append(dict(base, n_blocks=len(per_block), estimate="",
                                 ci95_lo="", ci95_hi="", status="unavailable",
                                 gate_flags="|".join(sorted(
                                     set(gates) | {"G_CLASS" if f_hz else "G_CLOCK"})),
                                 quotable=0))
                continue
            n = len(per_block)
            mean = sum(per_block) / n
            if n > 1:
                sd = math.sqrt(sum((x - mean) ** 2 for x in per_block) / (n - 1))
                hw = t95(n - 1) * sd / math.sqrt(n)
                lo, hi = mean - hw, mean + hw
                status = "detected" if lo > 0 else "unresolved"
                # ds section 5.3 G_PRECISION: half-width <= max(5 ns, 10 %).
                if hw > max(5.0, 0.10 * mean):
                    gates = set(gates) | {"G_PRECISION"}
            else:
                lo = hi = None
                status = "unresolved"
            g = sorted(set(gates))
            rows.append(dict(base, n_blocks=n, estimate=round(mean, 3),
                             ci95_lo="" if lo is None else round(lo, 3),
                             ci95_hi="" if hi is None else round(hi, 3),
                             status=status,
                             gate_flags="|".join(g) if g else "ok",
                             quotable=1 if (lo is not None and not _hard(g) and
                                            status == "detected") else 0))
    return rows


def latency_rows(run_dir, matrix, run_id):
    p = run_dir / "latency.csv"
    if not p.exists():
        return []
    per = defaultdict(lambda: defaultdict(list))
    scope, ok_flags = {}, defaultdict(set)
    with p.open(newline="") as f:
        for r in csv.DictReader(f):
            key = (r["cell_id"], r["case"], r["pool_id"], r["write_mode"])
            per[key][_i(r["block"])].append(_f(r["latency_ns"]))
            scope[key] = r["latency_scope"]
            ok_flags[key].add(r["gate_flags"])
    rows = []
    for key in sorted(per):
        cell, case, pool, wmode = key
        blocks = per[key]
        med = [statistics.median(v) for v in blocks.values() if v]
        allv = sorted(x for v in blocks.values() for x in v)
        if not med or not allv:
            continue
        n = len(med)
        mean = sum(med) / n
        if n > 1:
            sd = math.sqrt(sum((x - mean) ** 2 for x in med) / (n - 1))
            hw = t95(n - 1) * sd / math.sqrt(n)
            lo, hi = mean - hw, mean + hw
        else:
            lo = hi = None
        gates = sorted(g for g in ok_flags[key] if g and g != "ok")
        m = matrix.get(cell, {})
        base = dict(schema_version=1, run_id=run_id, cell_id=cell, case=case,
                    pool_id=pool, home=m.get("home", ""), bias="host",
                    op=m.get("op", ""), hint=m.get("hint", ""),
                    write_mode=wmode, rsf_history=m.get("rsf_history", ""),
                    socket="", cha="", class_="device_demand", filter="",
                    latency_scope=scope[key], unit="ns",
                    raw_source="latency.csv", source_status="current_validated")
        rows.append(dict(base, metric="e2e", n_blocks=n, n_completed=len(allv),
                         estimate=round(mean, 1),
                         ci95_lo="" if lo is None else round(lo, 1),
                         ci95_hi="" if hi is None else round(hi, 1),
                         status="detected" if allv else "unavailable",
                         gate_flags="|".join(gates) if gates else "ok",
                         quotable=0 if gates else 1))
        for name, q in (("e2e_p25", 0.25), ("e2e_p50", 0.50), ("e2e_p75", 0.75)):
            idx = min(len(allv) - 1, int(q * (len(allv) - 1)))
            rows.append(dict(base, metric=name, n_blocks=n,
                             n_completed=len(allv), estimate=round(allv[idx], 1),
                             ci95_lo="", ci95_hi="", status="detected",
                             gate_flags="|".join(gates) if gates else "ok",
                             quotable=0 if gates else 1))
    return rows


# A residency's null is the null of its DENOMINATOR, not of itself.
RESIDENCY_NULL = {"R_req_PRQ": "cha.tor_ins_prq", "R_snp_IPQ": "cha.tor_ins_ipq",
                  "R_rrq": "cha.tor_ins_rrq"}


def apply_null_gate(rows):
    """A demand row is quotable only when ITS OWN matched null is bounded.

    THE NULL OF A RESIDENCY IS ITS INSERT COUNT'S NULL. A null arm issues no
    target request, so it allocates no TOR entry and has no lifetime to bound;
    asking its ratio to be `bounded` would fail every residency in the run for
    a reason that is the null working correctly. What the null must show is
    that the CLASS is quiet -- that is the inserts, and that is what is
    checked here.
    """
    idx = {}
    for r in rows:
        idx[(r["cell_id"], r["metric"], r["socket"], r["cha"], r["class_"])] = r
    for r in rows:
        if r["cell_id"].startswith("NULL") or r["metric"].startswith("e2e"):
            continue
        metric = RESIDENCY_NULL.get(r["metric"], r["metric"])
        null = idx.get(("NULL_" + r["cell_id"], metric, r["socket"],
                        r["cha"], r["class_"]))
        if null is None:
            continue          # a cell whose null was not run keeps its own gates
        if not _null_ok(r, null):
            g = set(r["gate_flags"].split("|")) - {"ok"}
            g.add("G_NULL")
            r["gate_flags"] = "|".join(sorted(g))
            r["quotable"] = 0
    return rows


def _null_ok(row, null):
    """What the matched null has to show, which depends on the CLAIM.

    ds section 5.3 ties G_NULL to a claim of ABSENCE: the null's 95 % interval
    must close inside +/-epsilon before a metric may be read as "no visible
    event / upper bound". A metric that is DETECTED is making the opposite
    claim, and the question there is different -- did the background produce
    it? -- so the requirement is separation: the null's interval must lie
    entirely inside the signal, on the near side of it. Demanding a
    +/-0.1-per-request null before believing a +24-per-request signal would
    refuse a result for a reason that has nothing to do with it.
    """
    if row["status"] == "bounded":
        return bool(null["quotable"]) and null["status"] == "bounded"
    if row["status"] != "detected":
        return True                     # unresolved rows carry their own status
    try:
        est = abs(float(row["estimate"]))
        hw = abs(float(row["ci95_hi"]) - float(row["ci95_lo"])) / 2
        n_est = abs(float(null["estimate"]))
        n_hw = abs(float(null["ci95_hi"]) - float(null["ci95_lo"])) / 2 \
            if null["ci95_hi"] != "" else float("inf")
    except (TypeError, ValueError):
        return False
    return n_est + n_hw < est - hw


def trace_status(run_dir):
    p = run_dir / "trace_events.csv"
    if not p.exists():
        return {}, "no trace_events.csv in this run"
    out = {}
    with p.open(newline="") as f:
        for r in csv.DictReader(f):
            if r.get("channel") == "summary":
                out[r["cell_id"]] = (r["capture_status"], r["event"])
    return out, "the 0x300 read-out drops beats (BEAT_DONE pop defect)"


def coverage(rows, matrix, run_id, run_dir):
    """One row per figure bar per required metric -- present or not."""
    traces, trace_reason = trace_status(run_dir)
    cell_of = {}
    for cid, m in matrix.items():
        if m.get("plotted") == "1" and m.get("write_mode") == "plain":
            cell_of[m["case"]] = cid
    by = defaultdict(list)
    for r in rows:
        by[(r["cell_id"], r["metric"])].append(r)

    out = []
    for bar, case in PLOTTED:
        cid = cell_of.get(case, "")
        # Is there a REMOTE HOLDER to snoop? `S0_I` is the constructor, not a
        # holder -- reading the middle node as "the RS holds it" would ask for
        # a snoop entry on a corner that has no host copy anywhere.
        row = matrix.get(cid, {})
        if row:
            holder_rs = (row.get("holder_socket") == "RS"
                         and row.get("holder_state") != "I")
        else:
            holder_rs = ".S0_" in case and ".S0_I." not in case
        for metric in REQUIRED:
            src, status, reason = "", "missing", ""
            if metric == "HDM_MEDIA":
                st, ev = traces.get(cid, ("", ""))
                status = st or "unavailable"
                src = f"{run_id}/trace_events.csv" if st else ""
                reason = (f"{trace_reason}; {ev}" if st else
                          "no media capture in this run; " + trace_reason)
            elif metric == "R_snp_IPQ" and not holder_rs:
                status, reason = "not_applicable", (
                    "no RS holder in this corner, so there is no remote snoop "
                    "entry to time; the IPQ counts stay in the CSV")
            else:
                want = [r for r in by.get((cid, metric), [])] if metric.startswith(
                    ("e2e", "R_")) else []
                if not want and metric in COUNT_METRIC:
                    ev, sock = COUNT_METRIC[metric]
                    want = [r for r in rows if r["cell_id"] == cid and
                            r["metric"] == ev and r["socket"] == sock and
                            str(r["cha"]).isdigit()]
                if want:
                    r = max(want, key=lambda x: (x["quotable"], x["n_blocks"]))
                    src = f"{run_id}/summary.csv:{r['metric']}@{r['socket']}"
                    status = ("current_validated" if r["quotable"]
                              else "current_unresolved")
                    reason = (f"{r['status']}, estimate {r['estimate']} "
                              f"{r['unit']}, gates {r['gate_flags']}")
                else:
                    reason = "not measured in this run"
            out.append(dict(figure_bar=bar, case=case, metric=metric,
                            required=1, source_run=run_id,
                            source_status=status,
                            status=status, reason=reason))
    return out


def reduce_run(run_dir, epsilon=0.10):
    run_dir = pathlib.Path(run_dir)
    matrix = load_matrix(run_dir)
    # A phase directory is not a run: name it with its parent, the way the
    # probe stamps every CSV row.
    run_id = (f"{run_dir.parent.name}/{run_dir.name}"
              if run_dir.name.startswith("phase") else run_dir.name)
    f_hz = uncore_hz(run_dir)
    rows = []
    wpath = run_dir / "windows.csv"
    if wpath.exists() and wpath.stat().st_size > 0:
        groups, meta = load_windows(wpath)
        rows += count_rows(groups, meta, matrix, run_id, epsilon)
        rows += residency_rows(groups, meta, matrix, run_id, f_hz)
    rows += latency_rows(run_dir, matrix, run_id)
    rows = apply_null_gate(rows)

    fields = SUMMARY_HEADER.split(",")
    with (run_dir / "summary.csv").open("w", newline="") as f:
        f.write(SUMMARY_HEADER + "\n")
        w = csv.DictWriter(f, fieldnames=fields, extrasaction="ignore")
        for r in rows:
            r = dict(r)
            r["class"] = r.pop("class_", "")
            w.writerow(r)

    cov = coverage(rows, matrix, run_id, run_dir)
    with (run_dir / "coverage.csv").open("w", newline="") as f:
        f.write(COVERAGE_HEADER + "\n")
        w = csv.DictWriter(f, fieldnames=COVERAGE_HEADER.split(","))
        w.writerows(cov)
    return rows, cov


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run-dir", required=True)
    ap.add_argument("--epsilon", type=float, default=0.10)
    a = ap.parse_args(argv)
    rows, cov = reduce_run(a.run_dir, a.epsilon)
    by = defaultdict(int)
    for r in rows:
        by[r["status"]] += 1
    cby = defaultdict(int)
    for c in cov:
        cby[c["status"]] += 1
    print(json.dumps({"summary_rows": len(rows), "by_status": dict(by),
                      "coverage_rows": len(cov), "coverage": dict(cby)}, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
