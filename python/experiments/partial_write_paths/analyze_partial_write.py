#!/usr/bin/env python3
"""Campaign-level analysis of the partial-write remeasurement.

Methodology: doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md §5, §7.
Execution sheet: doc/specs/2026-09-11-partial-write-remeasure-plan.zh.md §5.

    python3 analyze_partial_write.py --campaign log/partial_write_paths/<stamp>_remeasure

Reads ONLY the phase attempts run_index.json selects (the newest COMPLETE one
per phase) -- never "the latest directory" by mtime. Writes analysis/:

  latency_summary.csv        7 topologies x 2 hints x 4 masks x plain/fenced:
                             p50/p95/p99 as median[min,max] over valid reps
  bw_summary.csv             every bandwidth group of bw/holder/hb_stream/confirm
  ladder_summary.csv         offered -> achieved per rung, with its unpaced anchor
  saturation_status.csv      ds §5's verdict per (profile, hint, mask), 2 ports
  timer_calibration.csv      trace AW->B against the actor's per-op task cycles
  saturation_table_rows.csv  THE five tables' data delivery (plan §5): one row
                             per figure/condition/hint/mask with its source
  confirm_request.json       paced points whose median beat unpaced by > 5 %
  report.md                  gates, counts, the ds §6 expectations, NA/failures

Nothing here re-derives a measurement. Every number is a median over the
valid reps the reducer already gated; a group with fewer than three valid reps
is carried as `incomplete` and prints as `--` in a table, never as a number.
"""
import argparse
import csv
import json
import statistics
import sys
from collections import defaultdict
from datetime import datetime, timezone
from pathlib import Path

try:
    from . import plan as P
    from . import reduce_partial_write as R
except ImportError:
    import plan as P
    import reduce_partial_write as R

REPO = Path(__file__).resolve().parents[3]
PHASE_ORDER = (("smoke", "pilot", "timer") + P.FORMAL_PHASES
               + ("ladder_low", "confirm", "pmon"))
# The PMON counters the report tabulates, per replayed write (ds §5 matched
# replay, WORK - IDLE, both sockets).
PMON_KEYS = ("imc_cas_rd", "imc_cas_wr", "snoops_sent_all", "dir_lookup_snp",
             "dir_lookup_nosnp", "hitme_hit", "hitme_miss", "osb_bcst",
             "req_wr_local", "req_wr_remote", "m2m_rd", "m2m_wr")
CONFIRM_RATIO = 1.05          # ds §5: paced beats unpaced by > 5 %
PLATEAU_RATIO = 1.05          # ds §5: more offered load adds <= 5 %
STALL_EVIDENCE = 0.05         # AW stall fraction that counts as backpressure
GEN_CAP_MOPS = 400.0          # one request per 400 MHz cycle per port
GEN_NEAR = 0.95
LABEL = {"nc": "NC", "nc_push": "NCP"}
FIGURE_OF = {"p1": "1", "p2": "2", "p3": "3", "p4": "4",
             "hb_hdm_m": "hb", "hb_hdm_i": "hb", "hb_dram_m": "hb"}
CONDITION = {"p1": "P1", "p2": "P2", "p3": "P3", "p4": "P4",
             "hb_hdm_m": "HDM M", "hb_hdm_i": "HDM I", "hb_dram_m": "DRAM M"}


def fval(x):
    return R.fval(x)


def read_csv(path):
    with open(path) as f:
        return list(csv.DictReader(f))


def write_csv(path, rows, fields=None):
    # The UNION of the rows' keys, in first-seen order: a column that only
    # some rows carry (ladder_max_* exists only where a ladder ran) must not
    # vanish because the first row lacks it.
    if not fields:
        fields = []
        for r in rows:
            fields.extend(k for k in r if k not in fields)
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields or ["empty"])
        w.writeheader()
        w.writerows(rows)


def selected_attempts(index):
    out = {}
    for phase in PHASE_ORDER:
        done = [a for a in index["phases"].get(phase, [])
                if a.get("status") == "complete"]
        if done:
            out[phase] = done[-1]
    return out


def med(vals):
    vals = [v for v in vals if v is not None]
    return (statistics.median(vals), min(vals), max(vals)) if vals else (None,) * 3


def group_rows(rows, key):
    g = defaultdict(list)
    for r in rows:
        g[tuple(r[k] for k in key)].append(r)
    return g


def stat_block(rs, metric, prefix=None):
    good = [r for r in rs if r["valid"] == "1"]
    m, lo, hi = med([fval(r.get(metric)) for r in good])
    p = prefix or metric
    return {p + "_median": m, p + "_min": lo, p + "_max": hi}


def sources(rs, root_rel):
    good = [r for r in rs if r["valid"] == "1"]
    return (";".join(sorted({r["source_run"] for r in good})),
            ";".join(root_rel + "/" + r["source_raw"] for r in good),
            ";".join(r["case_id"] for r in good))


# ------------------------------------------------------------- latency
def latency_summary(rows, root_rel):
    key = ("topology_id", "hint", "mask_id", "timing_mode")
    out = []
    for k, rs in sorted(group_rows(rows, key).items()):
        good = [r for r in rs if r["valid"] == "1"]
        d = dict(zip(key, k), op_expected=rs[0]["op_expected"],
                 write_bytes=rs[0]["write_bytes"],
                 target_kind=rs[0]["target_kind"],
                 timer_frame=rs[0]["timer_frame"],
                 legacy_lat_path=rs[0]["legacy_lat_path"],
                 reps=len(rs), valid_reps=len(good),
                 status="complete" if len(good) >= 3 else "incomplete",
                 samples_per_rep=";".join(r["actual_samples"] for r in good))
        for q in ("lat_p50_ns", "lat_p95_ns", "lat_p99_ns"):
            d.update(stat_block(rs, q))
        d["source_run"], d["source_raw"], d["case_ids"] = sources(rs, root_rel)
        out.append(d)
    # the same-image full64 control beside every partial row
    ctl = {(d["topology_id"], d["hint"], d["timing_mode"]): d
           for d in out if d["mask_id"] == "full64"}
    for d in out:
        c = ctl.get((d["topology_id"], d["hint"], d["timing_mode"]))
        d["full64_p50_median"] = c["lat_p50_ns_median"] if c else None
        d["delta_p50_vs_full64_ns"] = (
            d["lat_p50_ns_median"] - c["lat_p50_ns_median"]
            if c and d["lat_p50_ns_median"] is not None
            and c["lat_p50_ns_median"] is not None else None)
    return out


# ------------------------------------------------------------- bandwidth
BW_KEY = ("phase", "profile_id", "hint", "mask_id", "ports", "placement",
          "window_bytes", "rung_mops")
BW_METRICS = ("achieved_mops", "useful_GBps", "line_equiv_GBps",
              "wall_useful_GBps", "duty", "p1_stall", "p0_stall",
              "imc_rd_per_op", "imc_wr_per_op", "link_util_tx",
              "link_util_rx", "rx_flits_per_op", "tx_flits_per_op")


def _f_link():
    # The one copy of the link's flit rate: device_bw_ceiling owns it, and
    # the reducer's link_util already divides by it.
    sys.path.insert(0, str(REPO / "python/experiments/device_bw_ceiling"))
    import run_device_bw_ceiling as D
    return D.F_LINK


def flits_per_op(r, util_key):
    """CXL CM valid flits per completed write. link_util = flits / FPGA active
    s / F_link and achieved_mops = writes / FPGA active s / 1e6, so the active
    frame cancels. RxC = D2H (requests + write data), TxC = H2D. None where
    the row has no link counter (every non-stream row)."""
    u, m = fval(r.get(util_key)), fval(r.get("achieved_mops"))
    if u is None or not m:
        return None
    return u * _f_link() / (m * 1e6)


def bw_groups(rows, root_rel):
    out = []
    for k, rs in sorted(group_rows(rows, BW_KEY).items()):
        good = [r for r in rs if r["valid"] == "1"]
        d = dict(zip(BW_KEY, k), topology_id=rs[0]["topology_id"],
                 target_kind=rs[0]["target_kind"],
                 op_expected=rs[0]["op_expected"],
                 write_bytes=rs[0]["write_bytes"], reps=len(rs),
                 valid_reps=len(good),
                 status="complete" if len(good) >= 3 else "incomplete")
        for r in rs:
            r["rx_flits_per_op"] = flits_per_op(r, "link_util_rx")
            r["tx_flits_per_op"] = flits_per_op(r, "link_util_tx")
        for m in BW_METRICS:
            d.update(stat_block(rs, m))
        d["source_run"], d["source_raw"], d["case_ids"] = sources(rs, root_rel)
        out.append(d)
    return out


def saturation(bw, ladder, confirm):
    """ds §5, per (profile, hint, mask) at two ports.

      generator_limited  unpaced >= 95 % of the generator's 800 Mops/s and no
                         AW backpressure -- a LOWER bound on the path
      saturated          the top rung adds <= 5 % over unpaced, the top two
                         rungs agree to 5 %, and there is resource evidence
                         (AW stall >= 5 %, or the 796 rung achieved < 90 % of
                         what it offered)
      needs_confirm      a paced rung's median beat unpaced by > 5 %
      best_stable        the confirm phase reproduced that: the table carries
                         the paced operating point, never the lower unpaced
      unresolved         none of the above
    Full64 has no ladder by design (ds §4): generator_limited or unpaced_only.
    """
    anchors = {(d["profile_id"], d["hint"], d["mask_id"]): d for d in bw
               if d["phase"] == "bw" and d["ports"] == "2"
               and d["rung_mops"] == "0"}
    one_port = {(d["profile_id"], d["hint"], d["mask_id"]): d for d in bw
                if d["phase"] == "bw" and d["ports"] == "1"
                and d["rung_mops"] == "0"}
    lad = defaultdict(dict)
    for d in ladder:
        lad[(d["profile_id"], d["hint"], d["mask_id"])][int(d["rung_mops"])] = d
    conf = defaultdict(dict)
    for d in confirm:
        conf[(d["profile_id"], d["hint"], d["mask_id"])][int(d["rung_mops"])] = d
    out, requests = [], []
    for k, a in sorted(anchors.items()):
        u = a["achieved_mops_median"]
        stall = max(x for x in (a["p1_stall_median"], a["p0_stall_median"], 0)
                    if x is not None)
        u1 = one_port.get(k, {}).get("achieved_mops_median")
        s = dict(profile_id=k[0], hint=k[1], mask_id=k[2],
                 unpaced_mops=u, unpaced_useful_GBps=a["useful_GBps_median"],
                 unpaced_stall=stall, valid_reps=a["valid_reps"],
                 one_port_mops=u1, ladder_max_mops=None, ladder_max_rung=None,
                 operating_point="2p unpaced", table_useful_GBps=a[
                     "useful_GBps_median"], table_source="bw")
        rungs = lad.get(k, {})
        if a["status"] != "complete" or u is None:
            s["saturation_status"] = "incomplete"
        elif not rungs:
            # full64 has no ladder by design (ds §4). The ports axis is its
            # "more offered load": two ports offer twice what one can.
            if u >= GEN_NEAR * 2 * GEN_CAP_MOPS and stall < STALL_EVIDENCE:
                s["saturation_status"] = "generator_limited"
            elif u1 and u <= PLATEAU_RATIO * u1 and stall >= STALL_EVIDENCE:
                s["saturation_status"] = "saturated_ports"
            else:
                s["saturation_status"] = "unresolved"
        else:
            med_r = {r: d["achieved_mops_median"] for r, d in rungs.items()
                     if d["achieved_mops_median"] is not None}
            best_r = max(med_r, key=med_r.get) if med_r else None
            s["ladder_max_mops"] = med_r.get(best_r)
            s["ladder_max_rung"] = best_r
            top = med_r.get(max(P.RUNGS))
            nxt = med_r.get(sorted(P.RUNGS)[-2])
            if best_r is not None and med_r[best_r] > CONFIRM_RATIO * u:
                s["saturation_status"] = "needs_confirm"
                requests.append(dict(profile_id=k[0], hint=k[1], mask_id=k[2],
                                     ports=2, rung_mops=best_r))
                c = conf.get(k, {})
                cu, cr = c.get(0), c.get(best_r)
                if (cu and cr and cu["status"] == cr["status"] == "complete"
                        and cr["achieved_mops_median"]
                        > CONFIRM_RATIO * cu["achieved_mops_median"]):
                    s.update(saturation_status="best_stable",
                             operating_point="2p paced %d Mops/s" % best_r,
                             table_useful_GBps=cr["useful_GBps_median"],
                             table_source="confirm")
                elif cu and cr:
                    s["saturation_status"] = "confirm_not_reproduced"
            elif u >= GEN_NEAR * 2 * GEN_CAP_MOPS and stall < STALL_EVIDENCE:
                s["saturation_status"] = "generator_limited"
            elif (top is not None and nxt is not None
                  and top <= PLATEAU_RATIO * nxt and u <= PLATEAU_RATIO * top
                  and (stall >= STALL_EVIDENCE or top < 0.9 * max(P.RUNGS))):
                s["saturation_status"] = "saturated"
            else:
                s["saturation_status"] = "unresolved"
        out.append(s)
    return out, requests


# ------------------------------------------------------------------ PMON
def pmon_summary(attempt):
    """The `pmon` phase's per-write counters (the runner writes pmon.csv with
    per-op columns: the WORK-IDLE window total over replay_samples)."""
    if not attempt:
        return []
    path = REPO / attempt["path"] / "pmon.csv"
    if not path.exists():
        return []
    out = []
    for r in read_csv(path):
        d = {k: r[k] for k in ("case_id", "topology_id", "hint", "mask_id",
                               "replay_samples", "pmon_reps", "valid")}
        for k in PMON_KEYS:
            d[k + "_per_op"] = fval(r.get(k + "_per_op"))
        out.append(d)
    return out


# ---------------------------------------------------------- timer frame
def timer_calibration(timer_rows, lat):
    plain = {(d["topology_id"], d["hint"], d["mask_id"]): d for d in lat
             if d["timing_mode"] == "plain"}
    out = []
    for r in timer_rows:
        k = (r["topology_id"], r["hint"], r["mask_id"])
        L = plain.get(k)
        t50 = fval(r["lat_p50_ns"])
        l50 = L["lat_p50_ns_median"] if L else None
        out.append(dict(topology_id=k[0], hint=k[1], mask_id=k[2],
                        valid=r["valid"], trace_pairs=r["actual_samples"],
                        trace_aw_to_b_p50_ns=t50,
                        trace_aw_to_b_p95_ns=fval(r["lat_p95_ns"]),
                        trace_aw_to_b_p99_ns=fval(r["lat_p99_ns"]),
                        serialized_mops=fval(r["achieved_mops"]),
                        lat_task_cycles_p50_ns=l50,
                        envelope_p50_ns=(l50 - t50 if l50 is not None
                                         and t50 is not None else None),
                        source_raw=r["source_raw"]))
    return out


# ------------------------------------------------------------ the tables
def table_rows(sat, bw, root_rel, loaded_tag):
    """One row per figure / condition / hint / mask (plan §5). The value is
    the 2-port unpaced median of three valid reps in useful GB/s, unless the
    confirm phase established a better stable paced point."""
    grp = {(d["profile_id"], d["hint"], d["mask_id"]): d for d in bw
           if d["phase"] == "bw" and d["ports"] == "2" and d["rung_mops"] == "0"}
    conf = {(d["profile_id"], d["hint"], d["mask_id"], d["rung_mops"]): d
            for d in bw if d["phase"] == "confirm"}
    out = []
    for s in sat:
        prof = s["profile_id"]
        if prof not in FIGURE_OF:
            continue                       # p3_lat_control has no table
        g = grp[(prof, s["hint"], s["mask_id"])]
        if s["table_source"] == "confirm":
            rung = s["operating_point"].split()[2]
            g = conf[(prof, s["hint"], s["mask_id"], rung)]
        v = s["table_useful_GBps"]
        status = s["saturation_status"]
        if g["status"] != "complete" or v is None:
            cell = "--"
        elif status == "generator_limited":
            cell = ">=%.1f" % v
        else:
            cell = "%.1f" % v
        out.append(dict(
            figure=FIGURE_OF[prof], profile_id=prof,
            condition=CONDITION[prof], label=LABEL[s["hint"]],
            hint=s["hint"], mask_id=s["mask_id"],
            write_bytes=P.write_bytes(s["mask_id"]),
            partial=int(s["mask_id"] != "full64"),
            op_expected=g["op_expected"], target_kind=g["target_kind"],
            useful_gbs_median=v, useful_gbs_min=g["useful_GBps_min"],
            useful_gbs_max=g["useful_GBps_max"],
            line_equiv_gbs_median=g["line_equiv_GBps_median"],
            mops_median=g["achieved_mops_median"],
            mops_min=g["achieved_mops_min"], mops_max=g["achieved_mops_max"],
            wall_useful_gbs_median=g["wall_useful_GBps_median"],
            duty_median=g["duty_median"],
            p1_stall_median=g["p1_stall_median"],
            p0_stall_median=g["p0_stall_median"],
            valid_reps=g["valid_reps"], reps=g["reps"],
            saturation_status=status, operating_point=s["operating_point"],
            table_cell=cell, placement=g["placement"],
            window_bytes=g["window_bytes"], ports=g["ports"],
            rtl_timestamp=loaded_tag, source_run=g["source_run"],
            source_raw=g["source_raw"], case_ids=g["case_ids"]))
    out.sort(key=lambda r: (r["figure"], r["condition"], r["hint"],
                            P.MAIN_MASKS.index(r["mask_id"])))
    return out


# ------------------------------------------------------------ the report
def fmt(x, nd=1):
    return "NA" if x is None else ("%.*f" % (nd, x))


def report(root_rel, att, rows_by_phase, lat, bw, sat, tables, timer, reqs):
    L = []
    L.append("# partial_write_paths remeasure — analysis report\n")
    L.append("Generated %s by `python/experiments/partial_write_paths/"
             "analyze_partial_write.py`.\n" % datetime.now(timezone.utc)
             .strftime("%Y-%m-%d %H:%M UTC"))
    L.append("Campaign `%s`. Spec `%s`. Only the attempts run_index.json "
             "selects are read.\n" % (root_rel, P.__doc__ and
                                      "doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md"))
    L.append("## Phase ledger\n")
    L.append("| phase | attempt | cells | valid | status |")
    L.append("|---|---|---:|---:|---|")
    for ph in PHASE_ORDER:
        a = att.get(ph)
        rs = rows_by_phase.get(ph, [])
        L.append("| %s | %s | %d | %d | %s |" % (
            ph, a["path"] if a else "not run", len(rs),
            sum(r["valid"] == "1" for r in rs), a["status"] if a else "--"))
    L.append("")
    fails = [r for ph in rows_by_phase for r in rows_by_phase[ph]
             if r["valid"] != "1"]
    L.append("## Failed or NA cells\n")
    L.append("%d invalid rows in the selected attempts (a stopped attempt is "
             "not selected; its raw stays where it stopped)." % len(fails))
    for r in fails[:40]:
        L.append("- `%s` gates `%s`" % (r["case_id"], r["gate_mask"]))
    L.append("")
    inc = [d for d in lat + bw if d["status"] != "complete"]
    L.append("Groups with fewer than three valid reps: %d.\n" % len(inc))
    L.append("## Saturation verdicts (2 ports)\n")
    L.append("| profile | hint | mask | unpaced Mops/s | unpaced useful GB/s | "
             "AW stall | ladder max (rung) | status | table |")
    L.append("|---|---|---|---:|---:|---:|---|---|---|")
    tab = {(t["profile_id"], t["hint"], t["mask_id"]): t for t in tables}
    for s in sat:
        t = tab.get((s["profile_id"], s["hint"], s["mask_id"]))
        L.append("| %s | %s | %s | %s | %s | %s | %s (%s) | %s | %s |" % (
            s["profile_id"], s["hint"], s["mask_id"], fmt(s["unpaced_mops"]),
            fmt(s["unpaced_useful_GBps"], 2), fmt(s["unpaced_stall"], 3),
            fmt(s.get("ladder_max_mops")), s.get("ladder_max_rung", "--"),
            s["saturation_status"], t["table_cell"] if t else "(no table)"))
    L.append("")
    if reqs:
        L.append("Confirm requests (ds §5, paced > 5 %% over unpaced): %d, "
                 "written to `analysis/confirm_request.json`.\n" % len(reqs))
    L.append("## Timer frame\n")
    L.append("| topology | hint | mask | trace AW->B p50 | task-cycles p50 | "
             "envelope |")
    L.append("|---|---|---|---:|---:|---:|")
    for t in timer:
        L.append("| %s | %s | %s | %s | %s | %s |" % (
            t["topology_id"], t["hint"], t["mask_id"],
            fmt(t["trace_aw_to_b_p50_ns"]), fmt(t["lat_task_cycles_p50_ns"]),
            fmt(t["envelope_p50_ns"])))
    L.append("")
    L.append("## Latency (p50 median over reps, ns)\n")
    L.append("| topology | hint | mode | lo8 | lo32 | lo63 | full64 |")
    L.append("|---|---|---|---:|---:|---:|---:|")
    latk = {(d["topology_id"], d["hint"], d["timing_mode"], d["mask_id"]): d
            for d in lat}
    for t in P.TOPOLOGIES:
        for h in P.HINTS:
            for mode in P.TIMING_MODES:
                cells = []
                for m in P.MAIN_MASKS:
                    d = latk.get((t, h, mode, m))
                    cells.append(fmt(d["lat_p50_ns_median"]) if d and
                                 d["status"] == "complete" else "--")
                L.append("| %s | %s | %s | %s |" % (t, h, mode,
                                                    " | ".join(cells)))
    L.append("")
    L.append("## ds §6 expectations, checked\n")
    L.append(expectations(lat, sat, tables))
    return "\n".join(L) + "\n"


def expectations(lat, sat, tables):
    """The ds §6 shapes, stated against the numbers. A statement, never a
    filter: nothing is dropped for disagreeing with them."""
    out = []
    by = {(t["profile_id"], t["hint"], t["mask_id"]): t for t in tables}
    for prof in ("p1", "p2", "p3", "p4", "hb_hdm_m", "hb_hdm_i", "hb_dram_m"):
        for h in P.HINTS:
            r8, r64 = by.get((prof, h, "lo8")), by.get((prof, h, "full64"))
            if not (r8 and r64) or None in (r8["mops_median"],
                                            r64["mops_median"]):
                continue
            out.append("- %s %s: lo8 %s Mops/s vs full64 %s Mops/s "
                       "(ratio %.2f); useful %s vs %s GB/s." % (
                           prof, h, fmt(r8["mops_median"]),
                           fmt(r64["mops_median"]),
                           r8["mops_median"] / r64["mops_median"],
                           fmt(r8["useful_gbs_median"], 2),
                           fmt(r64["useful_gbs_median"], 2)))
    latk = {(d["topology_id"], d["hint"], d["timing_mode"], d["mask_id"]): d
            for d in lat}
    for t in P.TOPOLOGIES:
        for h in P.HINTS:
            a = latk.get((t, h, "plain", "lo63"))
            b = latk.get((t, h, "plain", "full64"))
            if a and b and a["lat_p50_ns_median"] and b["lat_p50_ns_median"]:
                out.append("- %s %s plain: lo63 -> full64 p50 %s -> %s ns "
                           "(opcode change, not one byte)." % (
                               t, h, fmt(a["lat_p50_ns_median"]),
                               fmt(b["lat_p50_ns_median"])))
    return "\n".join(out) if out else "(no complete groups yet)"


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--campaign", type=Path, required=True)
    a = ap.parse_args()
    root = a.campaign if a.campaign.is_absolute() else REPO / a.campaign
    root_rel = str(a.campaign)
    index = json.loads((root / "run_index.json").read_text())
    att = selected_attempts(index)
    rows = {ph: read_csv(REPO / at["path"] / "result.csv")
            for ph, at in att.items()
            if (REPO / at["path"] / "result.csv").exists()}
    loaded = next((r["rtl_timestamp"] for rs in rows.values() for r in rs
                   if r.get("rtl_timestamp")), "NA")
    out = root / "analysis"
    out.mkdir(exist_ok=True)

    lat = latency_summary(rows.get("lat", []), root_rel)
    bw = bw_groups(rows.get("bw", []) + rows.get("holder", [])
                   + rows.get("hb_stream", []) + rows.get("confirm", []),
                   root_rel)
    # The low rungs are the same ladder, extended below 50 where the knee sits
    # (ds §4); their groups carry their own phase name and rung.
    ladder = bw_groups(rows.get("ladder", []) + rows.get("ladder_low", []),
                       root_rel)
    pmon = pmon_summary(att.get("pmon"))
    if pmon:
        write_csv(out / "pmon_summary.csv", pmon)
    confirm = [d for d in bw if d["phase"] == "confirm"]
    sat, reqs = saturation(bw, ladder, confirm)
    tables = table_rows(sat, bw, root_rel, loaded)
    timer = timer_calibration(rows.get("timer", []), lat)

    write_csv(out / "latency_summary.csv", lat)
    write_csv(out / "bw_summary.csv", bw)
    write_csv(out / "ladder_summary.csv", ladder)
    write_csv(out / "saturation_status.csv", sat)
    write_csv(out / "timer_calibration.csv", timer)
    write_csv(out / "saturation_table_rows.csv", tables)
    (out / "confirm_request.json").write_text(json.dumps(reqs, indent=1) + "\n")
    (out / "report.md").write_text(report(root_rel, att, rows, lat, bw, sat,
                                          tables, timer, reqs))
    print("analysis -> %s: %d latency groups, %d bw groups, %d ladder groups, "
          "%d table rows, %d confirm requests"
          % (out, len(lat), len(bw), len(ladder), len(tables), len(reqs)))


if __name__ == "__main__":
    sys.exit(main())
