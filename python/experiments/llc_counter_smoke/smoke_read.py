#!/usr/bin/env python3
"""smoke_read -- llc_counter_smoke's reducer: smoke.csv -> verdict.csv,
cells.csv, report.md, repeat.json.

Design: doc/specs/2026-09-11-llc-counter-smoke-ds.zh.md -- s5.3 gates G1-G4,
s5.4 verdict rules, s6 expectations, s7 frozen verdict.csv schema.  The
machine-readable s6 and the pre-run amendments live in smoke_plan.py.
Results owner: doc/opened_issues/llc_counter_smoke/README.md.

WHAT IT REFUSES TO DO
  - Skip a slot it does not recognise.  A (group, slot) without an EXPECT
    entry, or a case whose group has no table, is an error.  The report says
    how many slots were judged, so "N judged" cannot hide a skip.
  - Write 0 for "not measured".  An empty verdict.csv cell means that slot
    has no such row (ds s7).
  - Relax a band or an expectation to fit a number.  A failed prediction is
    an `unexplained` verdict with the measured value beside it.

A CELL is one bw_run row.  It is usable only if it passes every cell gate:
rc/err clean, the PMON and iMC windows present and NET, hugetlb=1 (A7), not
all-zero (a frozen uncore, MSR 0x2ff0), and its row's G2 ops band.  A ROW is
void when its canary (G1) fails; nothing from a void row enters a verdict.

USAGE
  python3 smoke_read.py <BASE>                     # reduce
  python3 smoke_read.py --canary <BASE> --row W1   # exit 0 pass, 1 fail,
                                                   #      3 no criterion
  python3 smoke_read.py --selftest
"""
import argparse
import csv
import json
import pathlib
import statistics
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import smoke_plan as P  # noqa: E402

VERDICT_SCHEMA = ("event,umask,xtra,group,slot,positive_row,positive_per_op,"
                  "negative_row,negative_per_op,max_row,max_per_op,"
                  "idle_raw_max,gate_ops_ok,sum_rule,verdict,note").split(",")
CELLS_SCHEMA = ("case,row,group,rep,slot,per_op,net,idle,ops,cas_rd,cas_wr,"
                "hugetlb,gate_ops,gate_why").split(",")
BW_CSV_HEADER = ("case,topology,hint,state_setup,times,lines,"
                 "working_set_bytes,seconds,issued_ops,completed_ops,"
                 "issue_mops,complete_mops,equiv_gibs,p50_issue_complete_ns,"
                 "p95_issue_complete_ns,p99_issue_complete_ns,cha_tor_inserts,"
                 "cha_tor_occupancy,sf_lookup,dir_lookup,snoops_sent,"
                 "snoop_resp_lnd,upi_traffic,clst_h2d,hdm_ar,hdm_aw,"
                 "notes").split(",")


def parse_notes(s):
    out = {}
    for part in (s or "").split(";"):
        if "=" in part:
            k, v = part.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def _f(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return None


def _fmt(v, nd=4):
    return "" if v is None else ("%.*f" % (nd, v))


# ---- cells ---------------------------------------------------------------
def _cell_gate(c):
    n, why = c["notes"], []
    if not c["ops"]:
        why.append("ops=0")
    if n.get("err", "0") not in ("0", ""):
        why.append("err=" + n["err"])
    if n.get("pmon_err") == "1":
        why.append("pmon_err")
    if n.get("imc_err") == "1" or c["cas_rd"] is None or c["cas_wr"] is None:
        why.append("no_imc")
    elif n.get("imc_net") != "1":
        why.append("imc_not_net")
    if n.get("hugetlb") != "1":
        why.append("hugetlb=%s" % n.get("hugetlb"))
    sl = list(c["slots"].values())
    if any(v["per_op"] is None or v["idle"] is None or v["net"] is None
           for v in sl):
        why.append("slot_missing")
    elif all(v["net"] == 0 and v["idle"] == 0 for v in sl):
        why.append("pmon_all_zero(check MSR 0x2ff0)")
    row = P.ALL_ROWS.get(c["row"])
    for key, lo, hi in (row.band if row else ()):
        v = c.get(key)
        if v is None:
            continue                     # already counted as no_imc
        if (lo is not None and v < lo) or (hi is not None and v > hi):
            why.append("band:%s=%.3f" % (key, v))
    return (not why), ";".join(why)


def load_cells(base):
    """Every smoke cell of BASE/smoke.csv.  A later row of the same case wins
    (a cell re-run after a failure); the count of such rows is returned."""
    path = pathlib.Path(base) / "smoke.csv"
    if not path.exists():
        return [], 0
    cells, dup = {}, 0
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            pc = P.parse_case(r.get("case", ""))
            if not pc:
                raise SystemExit("smoke.csv row %r is not a smoke case"
                                 % r.get("case"))
            row, g, rep = pc
            if g not in P.GROUPS or row not in P.ALL_ROWS:
                raise SystemExit("case %s: no table entry for row %s / group "
                                 "%d" % (r["case"], row, g))
            notes = parse_notes(r.get("notes", ""))
            ops = _f(r.get("completed_ops")) or 0.0
            c = dict(case=r["case"], row=row, group=g, rep=rep, ops=ops,
                     notes=notes, slots={})
            for s in P.slots_of(g):
                c["slots"][s.name] = dict(
                    per_op=_f(notes.get("pm_%s_per_op" % s.name)),
                    net=_f(notes.get("pm_%s" % s.name)),
                    idle=_f(notes.get("pm_%s_idle" % s.name)))
            rd, wr = _f(notes.get("imc_cas_rd")), _f(notes.get("imc_cas_wr"))
            c["cas_rd"] = rd / ops if (rd is not None and ops) else None
            c["cas_wr"] = wr / ops if (wr is not None and ops) else None
            c["gate_ops"], c["gate_why"] = _cell_gate(c)
            key = (row, g, rep)
            dup += key in cells
            cells[key] = c
    return list(cells.values()), dup


def canary_gate(cells, row):
    """ds s5.3 G1 for one row: (True|False|None, detail).  None = the row has
    no canary criterion."""
    checks = P.CANARY_GATES.get(row)
    if not checks:
        return None, "no canary criterion"
    by = {(c["row"], c["group"]): c for c in cells if c["rep"] == 1}
    ok, det = True, []
    for ch in checks:
        c = by.get((row, ch.group))
        label = ("+".join(ch.slots) if ch.what == "slot" else ch.what)
        if c is None:
            ok = False
            det.append("%s: cell %s missing" % (label, P.case_name(row, ch.group)))
            continue
        if ch.what == "slot":
            vs = [c["slots"][s]["per_op"] for s in ch.slots]
            v = None if any(x is None for x in vs) else sum(vs)
        else:
            v = c.get(ch.what)
        if v is None:
            ok = False
            det.append("%s missing" % label)
            continue
        good = (ch.lo is None or v >= ch.lo) and (ch.hi is None or v <= ch.hi)
        ok = ok and good
        det.append("%s=%.3f %s [%s, %s]" % (label, v, "ok" if good else "FAIL",
                                             ch.lo, ch.hi))
    return ok, "; ".join(det)


# ---- the reduction ----------------------------------------------------------
def _values(cells, void):
    """(g, slot) -> {row: median per_op over usable reps}; idle max; the
    usable cells per (row, g)."""
    per, idle, reps = {}, {}, {}
    for c in cells:
        if not c["gate_ops"] or c["row"] in void:
            continue
        reps.setdefault((c["row"], c["group"]), []).append(c["rep"])
        for s in P.slots_of(c["group"]):
            v = c["slots"][s.name]
            per.setdefault((c["group"], s.name), {}).setdefault(
                c["row"], []).append(v["per_op"])
            idle[(c["group"], s.name)] = max(idle.get((c["group"], s.name),
                                                  0.0), v["idle"])
    med = {k: {r: statistics.median(v) for r, v in rv.items()}
           for k, rv in per.items()}
    return med, idle, reps


def _sum_rules(vals):
    """Per rule, per row: (ok, lhs, rhs) where every member has a value."""
    out = {}
    for rule in P.SUM_RULES:
        rows = set.intersection(*[set(vals.get(m, {})) for m in
                                  rule.lhs + rule.rhs])
        res = {}
        for r in sorted(rows):
            lhs = sum(vals[m][r] for m in rule.lhs)
            rhs = sum(vals[m][r] for m in rule.rhs)
            ok = (abs(lhs - rhs) <= rule.tol if rule.kind == "eq"
                  else lhs <= rhs + rule.tol)
            res[r] = (ok, lhs, rhs)
        out[rule.id] = res
    return out


def _slot_sum_status(rules_res):
    st = {}
    for rule in P.SUM_RULES:
        res = rules_res[rule.id]
        for m in rule.lhs + rule.rhs:
            if not res:
                continue
            cur = st.get(m, "pass")
            st[m] = "fail" if (cur == "fail" or
                               not all(ok for ok, _, _ in res.values())) else "pass"
    return st


def judge(key, vals, idle_max, sum_status, need_rows):
    """ds s5.4 for one (group, slot).  @need_rows: every row the run has a
    cell of this group for (gated and void ones included).  Returns a dict
    with the verdict.csv fields this function owns, the reasons, and the rows
    to repeat."""
    e = P.EXPECT[key]                    # KeyError = an unhandled slot: fail
    v = vals.get(key, {})
    why, rep_rows = [], set()
    out = dict(positive_row="", positive_per_op=None, negative_row="",
               negative_per_op=None, max_row="", max_per_op=None)
    if v:
        mr = max(v, key=lambda r: abs(v[r]))
        out["max_row"], out["max_per_op"] = mr, v[mr]
    pos = list(e.pos) + [r for r in e.pos_if_hit
                         if v.get(r) is not None and v[r] >= P.POS_LO]
    fam = P.FAMILIES.get(e.family) if e.family else None
    # the binding positive (weakest) and negative (strongest) rows
    if fam:
        sums = {}
        for r in fam.pos:
            ms = [vals.get(m, {}).get(r) for m in fam.members]
            sums[r] = None if any(x is None for x in ms) else sum(ms)
        have = {r: s for r, s in sums.items() if s is not None}
        if have:
            r = min(have, key=have.get)
            out["positive_row"], out["positive_per_op"] = r + "(sum)", have[r]
    elif pos:
        have = {r: v[r] for r in pos if r in v}
        if have:
            r = min(have, key=have.get)
            out["positive_row"], out["positive_per_op"] = r, have[r]
    if e.neg:
        have = {r: v[r] for r in e.neg if r in v}
        if have:
            r = max(have, key=lambda x: abs(have[x]))
            out["negative_row"], out["negative_per_op"] = r, have[r]

    sr = sum_status.get(key, "")
    # `dead` / `ambient_only` are claims about EVERY row (ds s5.4 "all rows").
    # A gated or void row is an unknown, and it may be exactly the row where
    # the event fires, so an incomplete slot can be neither (A8).
    order = list(P.ALL_ROWS)
    missing = sorted(set(need_rows) - set(v), key=order.index)
    complete = bool(v) and not missing
    quiet = bool(v) and all(abs(x) < P.DEAD_PER_OP for x in v.values())
    if complete and quiet and idle_max < P.DEAD_IDLE:
        verdict = "dead"
    elif complete and all(abs(x) < P.AMB_PER_OP for x in v.values()) \
            and idle_max > P.AMB_IDLE:
        verdict = "ambient_only"
    else:
        if missing and all(abs(x) < P.AMB_PER_OP for x in v.values()):
            why.append("quiet on the rows present, but %s missing, so not "
                       "dead/ambient_only" % ",".join(missing))
        alive = bool(v)
        if not v:
            why.append("no usable row")
        if fam:
            for r in fam.pos:
                s = sums.get(r)
                if s is None:
                    alive = False
                    why.append("family positive %s missing" % r)
                elif s < fam.lo:
                    alive = False
                    why.append("family %s sum %.3f < %.2f" % (r, s, fam.lo))
                    rep_rows.add(r)
        elif not pos:
            alive = False
            why.append("no positive row")
            if out["max_row"] and abs(out["max_per_op"]) >= P.DEAD_PER_OP:
                rep_rows.add(out["max_row"])
        for r in pos:
            if r not in v:
                alive = False
                why.append("positive %s missing" % r)
            elif v[r] < P.POS_LO:
                alive = False
                why.append("positive %s=%.3f < %.1f" % (r, v[r], P.POS_LO))
                rep_rows.add(r)
        for r in e.neg:
            if r not in v:
                alive = False
                why.append("negative %s missing" % r)
            elif abs(v[r]) > P.NEG_HI:
                alive = False
                why.append("negative %s=%.3f > %.1f" % (r, v[r], P.NEG_HI))
                rep_rows.add(r)
        if sr == "fail":
            alive = False
            why.append("sum rule failed")
        if alive and fam:
            why.append("alive as a family sum; own max %s" %
                       _fmt(out["max_per_op"], 3))
        verdict = "alive" if alive else "unexplained"
    out.update(verdict=verdict, sum_rule=sr, why=why, rep_rows=rep_rows)
    return out


def _gate_ok_for(key, cells, void):
    g = key[0]
    bad = [c for c in cells if c["group"] == g and (not c["gate_ops"]
                                                    or c["row"] in void)]
    return (0 if bad else 1), len(bad)


def reduce(base, write=True):
    base = pathlib.Path(base)
    cells, dup = load_cells(base)
    void = {}
    for r in P.ROWS:
        ok, det = canary_gate(cells, r)
        if ok is False and any(c["row"] == r for c in cells):
            void[r] = det
    vals, idle, reps = _values(cells, void)
    rules_res = _sum_rules(vals)
    sum_status = _slot_sum_status(rules_res)
    rows_run = sorted({c["row"] for c in cells if c["row"] in P.ROWS
                       and c["row"] not in void},
                      key=list(P.ROWS).index)
    rows_of = {}                 # group -> every row with a cell, gated or not
    for c in cells:
        rows_of.setdefault(c["group"], set()).add(c["row"])
    verdicts, repeat = [], {}
    for key in P.all_slots_keys():
        if not any(c["group"] == key[0] for c in cells):
            continue                       # group not run at all
        g, sname = key
        slot = [s for s in P.slots_of(g) if s.name == sname][0]
        j = judge(key, vals, idle.get(key, 0.0), sum_status,
                  rows_of.get(g, set()))
        gok, nbad = _gate_ok_for(key, cells, void)
        note = [P.EXPECT[key].note] if P.EXPECT[key].note else []
        note += j["why"]
        if nbad:
            note.append("%d cell(s) of group %d gated or void" % (nbad, g))
        verdicts.append(dict(
            event="0x%02x" % slot.event, umask="0x%02x" % slot.umask,
            xtra="0x%x" % slot.xtra, group=g, slot=sname,
            positive_row=j["positive_row"],
            positive_per_op=_fmt(j["positive_per_op"]),
            negative_row=j["negative_row"],
            negative_per_op=_fmt(j["negative_per_op"]),
            max_row=j["max_row"], max_per_op=_fmt(j["max_per_op"]),
            idle_raw_max="%.0f" % idle.get(key, 0.0) if key in idle else "",
            gate_ops_ok=gok, sum_rule=j["sum_rule"], verdict=j["verdict"],
            note="; ".join(note)))
        if j["verdict"] == "unexplained":
            for r in j["rep_rows"]:
                if r not in void and len(reps.get((r, g), [])) < 3:
                    repeat.setdefault((r, g), []).append(sname)
    # sum-rule failures repeat every group of the rule at the failing rows
    for rule in P.SUM_RULES:
        for r, (ok, _, _) in rules_res[rule.id].items():
            if ok:
                continue
            for g in sorted({m[0] for m in rule.lhs + rule.rhs}):
                if len(reps.get((r, g), [])) < 3:
                    repeat.setdefault((r, g), []).append("rule:" + rule.id)
    order = {rg: i for i, rg in enumerate(P.cells(1) + P.cells(2))}
    rep_list = [dict(row=r, group=g, why=sorted(set(w)))
                for (r, g), w in sorted(repeat.items(),
                                        key=lambda kv: order.get(kv[0], 1e9))]
    truncated = max(0, len(rep_list) - P.MAX_REPEAT_CELLS)
    rep_list = rep_list[:P.MAX_REPEAT_CELLS]
    summary = dict(cells=len(cells), duplicates=dup,
                   gated=sum(not c["gate_ops"] for c in cells),
                   void=void, rows_run=rows_run, judged=len(verdicts),
                   counts={k: sum(v["verdict"] == k for v in verdicts)
                           for k in ("alive", "dead", "ambient_only",
                                     "unexplained")},
                   repeat=rep_list, repeat_truncated=truncated)
    if write:
        _write(base, cells, verdicts, rules_res, summary)
    summary["verdicts"] = verdicts
    return summary


# ---- outputs -----------------------------------------------------------------
def _write(base, cells, verdicts, rules_res, summary):
    with open(base / "verdict.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=VERDICT_SCHEMA)
        w.writeheader()
        w.writerows(verdicts)
    with open(base / "cells.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(CELLS_SCHEMA)
        for c in cells:
            for s in P.slots_of(c["group"]):
                v = c["slots"][s.name]
                w.writerow([c["case"], c["row"], c["group"], c["rep"], s.name,
                            _fmt(v["per_op"]), _fmt(v["net"], 0),
                            _fmt(v["idle"], 0), "%.0f" % c["ops"],
                            _fmt(c["cas_rd"]), _fmt(c["cas_wr"]),
                            c["notes"].get("hugetlb", ""),
                            int(c["gate_ops"]), c["gate_why"]])
    (base / "repeat.json").write_text(json.dumps(
        dict(repeat=summary["repeat"], truncated=summary["repeat_truncated"]),
        indent=1) + "\n")
    (base / "report.md").write_text(_report(base, cells, verdicts, rules_res,
                                            summary))


def _v(verdicts, g, s):
    for v in verdicts:
        if v["group"] == g and v["slot"] == s:
            return v
    return None


def _report(base, cells, verdicts, rules_res, summary):
    vals, _, _ = _values(cells, summary["void"])
    L = ["# llc_counter_smoke -- report", "",
         "Run: `%s`.  Design: `doc/specs/2026-09-11-llc-counter-smoke-ds.zh.md`;"
         " amendments A1-A9: `doc/specs/2026-09-11-llc-counter-smoke-plan.zh.md`."
         % base, "",
         "Cells: %d (%d gated, %d re-run duplicates).  Rows run: %s.  "
         "Slots judged: %d." % (summary["cells"], summary["gated"],
                                summary["duplicates"],
                                " ".join(summary["rows_run"]) or "-",
                                summary["judged"]),
         "Verdicts: " + ", ".join("%s %d" % kv for kv in
                                  summary["counts"].items()) + ".", ""]
    L += ["## Canary (G1)", "", "| row | result | detail |", "|---|---|---|"]
    for r in P.CANARY_GATES:
        ok, det = canary_gate(cells, r)
        L.append("| %s | %s | %s |" % (r, {True: "pass", False: "**VOID**",
                                           None: "-"}[ok], det))
    L += ["", "## Ops witness (G2): median CAS per op of the row's usable "
          "cells", "", "| row | name | cas_rd | cas_wr | band | cells ok / "
          "run | gate reasons |", "|---|---|---|---|---|---|---|"]
    for r, row in P.ALL_ROWS.items():
        rc = [c for c in cells if c["row"] == r]
        if not rc:
            continue
        ok = [c for c in rc if c["gate_ops"]]
        md = lambda k: _fmt(statistics.median([c[k] for c in rc
                                               if c[k] is not None]), 3) \
            if any(c[k] is not None for c in rc) else ""
        reasons = sorted({c["gate_why"] for c in rc if c["gate_why"]})
        band = ", ".join("%s in [%s, %s]" % b for b in row.band) or "none"
        L.append("| %s | %s | %s | %s | %s | %d / %d | %s |" % (
            r, row.name, md("cas_rd"), md("cas_wr"), band, len(ok), len(rc),
            "; ".join(reasons)[:160]))
    L += ["", "## Verdicts", "",
          "| group | slot | verdict | positive | negative | max | idle raw "
          "max | sum rule | note |", "|---|---|---|---|---|---|---|---|---|"]
    for v in verdicts:
        L.append("| %s | `%s` | **%s** | %s %s | %s %s | %s %s | %s | %s | %s |"
                 % (v["group"], v["slot"], v["verdict"], v["positive_row"],
                    v["positive_per_op"], v["negative_row"],
                    v["negative_per_op"], v["max_row"], v["max_per_op"],
                    v["idle_raw_max"], v["sum_rule"], v["note"]))
    L += ["", "## Per-row values (median per op, usable cells only)", "",
          "| group | slot | " + " | ".join(P.ALL_ROWS) + " |",
          "|---|---|" + "---|" * len(P.ALL_ROWS)]
    for g, s in P.all_slots_keys():
        rv = vals.get((g, s))
        if rv is None:
            continue
        L.append("| %d | `%s` | " % (g, s) + " | ".join(
            _fmt(rv.get(r), 3) for r in P.ALL_ROWS) + " |")
    L += ["", "## Sum rules (G4)", "", "| rule | row | lhs | rhs | ok |",
          "|---|---|---|---|---|"]
    for rule in P.SUM_RULES:
        for r, (ok, lhs, rhs) in rules_res[rule.id].items():
            L.append("| %s | %s | %.3f | %.3f | %s |" % (
                rule.id, r, lhs, rhs, "pass" if ok else "**FAIL**"))
    L += ["", "## Discriminators (ds s6 'if reversed'; recorded, not judged)",
          ""]
    g = lambda gs, r: vals.get(gs, {}).get(r)
    disc = [
        ("`writes` semantics: llc_wr_any on W2 (WOWrInvF, no install)",
         g((117, "llc_wr_any"), "W2"),
         ">= 0.5 -> a request class; <= 0.1 -> install/modify"),
        ("device write source on W1: llc_wr_any / local / rnosnp / rsnp",
         " / ".join(_fmt(g((grp, s), "W1"), 3) for grp, s in (
             (117, "llc_wr_any"), (118, "llc_wr_local"),
             (118, "llc_wr_rnosnp"), (118, "llc_wr_rsnp"))),
         "the bit equal to llc_wr_any is the device's"),
        ("W1 write lookup state: miss / m / es",
         " / ".join(_fmt(g((117, s), "W1"), 3) for s in (
             "llc_wr_miss", "llc_wr_m", "llc_wr_es")),
         "miss ~0 with m ~1 -> the line was already M (s6)"),
        ("LLC_VICTIMS local on W4/W5, remote on W13/W14",
         " / ".join(_fmt(g(k, r), 3) for k, r in (
             ((122, "llc_vic_local"), "W4"), ((122, "llc_vic_local"), "W5"),
             ((122, "llc_vic_remote"), "W13"),
             ((122, "llc_vic_remote"), "W14"))),
         "each ~ llc_vic_all of its row"),
        ("LLC_VICTIMS ia / io on W1b",
         " / ".join(_fmt(g((122, s), "W1b"), 3) for s in ("llc_vic_ia",
                                                          "llc_vic_io")),
         "both ~0 with all ~1 -> the device is in neither source bit"),
        ("W11: misc_rspi_fse / cas_rd (A4)",
         "%s / %s" % (_fmt(g((124, "misc_rspi_fse"), "W11"), 3),
                      _fmt(_row_cas(cells, "W11", "cas_rd"), 3)),
         "~1/~1 silent drop + DRAM read; ~0/~0 forward"),
        ("G6 EVICT A/B on W4, W5: nf / x0",
         " ; ".join("%s %s / %s" % (r, _fmt(g((126, "tor_ins_evict_nf"), r), 3),
                                    _fmt(g((126, "tor_ins_evict_x0"), r), 3))
                    for r in ("W4", "W5")),
         "the nonzero one is the right encoding; both 0 -> dead"),
        ("TOR EVICT occupancy / insert (cycles per insert) on W4, W5",
         " ; ".join("%s %s" % (r, _ratio(g((126, "tor_occ_evict"), r),
                                         g((126, "tor_ins_evict_nf"), r)))
                    for r in ("W4", "W5")),
         "recorded, not judged (uncore clock not pinned by bw_run)"),
        ("WB_PUSH llc / mem on W1, W1b",
         " ; ".join("%s %s / %s" % (r, _fmt(g((123, "wbpush_llc"), r), 3),
                                    _fmt(g((123, "wbpush_mem"), r), 3))
                    for r in ("W1", "W1b")),
         "all zero -> needs an in-window CLDEMOTE load (s10.7)"),
    ]
    for label, value, reading in disc:
        L.append("- %s: **%s** (%s)" % (label, value, reading))
    fam = [s for s in ("tor_ins_llcvictim", "tor_ins_victim",
                       "tor_ins_evict_llcv", "tor_ins_llcvictim2")
           if (_v(verdicts, 126, s) or _v(verdicts, 127, s) or {}).get(
               "verdict") == "alive"]
    L.append("- LLCVictim / Victim family alive members: %s" %
             (", ".join(fam) or "none"))
    L += ["", "## Void rows", ""]
    L += ["- %s: %s" % kv for kv in summary["void"].items()] or ["- none"]
    L += ["", "## Repeats requested", ""]
    L += ["- %s group %d: %s" % (d["row"], d["group"], ", ".join(d["why"]))
          for d in summary["repeat"]] or ["- none"]
    if summary["repeat_truncated"]:
        L.append("- (%d more not listed: MAX_REPEAT_CELLS)" %
                 summary["repeat_truncated"])
    L += ["", "## Amendments in force", ""] + ["- " + a for a in P.AMENDMENTS]
    return "\n".join(L) + "\n"


def _row_cas(cells, row, key):
    vs = [c[key] for c in cells if c["row"] == row and c[key] is not None]
    return statistics.median(vs) if vs else None


def _ratio(a, b):
    return "" if (a is None or not b) else "%.1f" % (a / b)


# ---- fixture + selftest ------------------------------------------------------
_BAND_CAS = {"W2": (0.0, 1.0), "W4": (1.0, 0.0), "W5": (1.0, 1.0),
             "W7": (0.0, 1.0), "W8": (1.5, 0.0), "W12": (0.0, 1.0),
             "W13": (1.0, 1.0), "W14": (1.0, 0.0), "W1b": (0.1, 0.6),
             "W11": (1.0, 0.0)}


def fixture(base, over=None, cas=None, idle_default=10.0, ops=1e6,
            groups=None):
    """Write a synthetic BASE/smoke.csv in bw_run's format: every tier-1 row x
    every tier-1 group, all slots 0 per op (idle @idle_default) except
    @over[(row, group, slot)] = per_op or (per_op, idle).  The canaries pass
    unless overridden.  @cas[row] = (cas_rd, cas_wr) per op."""
    over = dict(over or {})
    base = pathlib.Path(base)
    base.mkdir(parents=True, exist_ok=True)
    over.setdefault(("W1", 3, "LLC_LOOKUP.LLC_M"), 1.0)
    over.setdefault(("W10", 4, "LLC_LOOKUP.LLC_S"), 0.5)
    over.setdefault(("W10", 4, "LLC_LOOKUP.LLC_E"), 0.5)
    cas = dict(_BAND_CAS, **(cas or {}))
    with open(base / "smoke.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=BW_CSV_HEADER)
        w.writeheader()
        for row, g in P.cells(1, groups=groups):
            rd, wr = cas.get(row, (0.0, 0.0))
            notes = ["duty=1.0", "err=0", "hp=2M", "hugetlb=1",
                     "pmon_group=%s" % P.group_name(g)]
            for s in P.slots_of(g):
                x = over.get((row, g, s.name), 0.0)
                v, i = (x if isinstance(x, tuple) else (x, idle_default))
                notes += ["pm_%s=%.0f" % (s.name, v * ops),
                          "pm_%s_per_op=%.4f" % (s.name, v),
                          "pm_%s_idle=%.0f" % (s.name, i)]
            notes += ["imc_cas_rd=%.0f" % (rd * ops),
                      "imc_cas_wr=%.0f" % (wr * ops), "imc_ch=8",
                      "imc_net=1"]
            d = {k: "" for k in BW_CSV_HEADER}
            d.update(case=P.case_name(row, g), completed_ops="%.0f" % ops,
                     notes=";".join(notes))
            w.writerow(d)
    return base


def _check(cond, msg, fails):
    if not cond:
        fails.append(msg)


def selftest():
    fails = []
    probs = P.validate()
    _check(not probs, "tables: %s" % probs, fails)
    with tempfile.TemporaryDirectory() as td:
        over = {("W4", 119, "llc_drd_any"): 1.0,               # alive
                ("W3", 119, "llc_rfo_any"): 1.0,               # unexplained:
                ("W5", 119, "llc_rfo_any"): 0.3,               # W5 < 0.5
                ("W3", 117, "llc_wr_any"): 1.0,                # sum rule fail
                ("W3", 117, "llc_wr_miss"): 0.5}
        for r in P.ROWS:
            over[(r, 125, "misc2_gt1_akc")] = (0.005, 50000.0)  # ambient
        s = reduce(fixture(pathlib.Path(td) / "a", over=over), write=True)
        v = {(d["group"], d["slot"]): d for d in s["verdicts"]}
        _check(v[(119, "llc_drd_any")]["verdict"] == "alive", "alive", fails)
        _check(v[(119, "llc_crd_any")]["verdict"] == "dead", "dead", fails)
        _check(v[(125, "misc2_gt1_akc")]["verdict"] == "ambient_only",
               "ambient_only", fails)
        _check(v[(119, "llc_rfo_any")]["verdict"] == "unexplained",
               "unexplained", fails)
        _check(v[(117, "llc_wr_any")]["sum_rule"] == "fail", "sum fail", fails)
        rp = {(d["row"], d["group"]) for d in s["repeat"]}
        _check(("W5", 119) in rp and ("W3", 117) in rp, "repeat list", fails)
        _check(s["judged"] == len(P.all_slots_keys()), "judged count", fails)
        hdr = open(pathlib.Path(td) / "a" / "verdict.csv").readline().strip()
        _check(hdr == ",".join(VERDICT_SCHEMA), "frozen schema", fails)
        # a failed canary voids its row
        s = reduce(fixture(pathlib.Path(td) / "b", over={
            ("W1", 3, "LLC_LOOKUP.LLC_M"): 0.2}), write=False)
        _check("W1" in s["void"], "canary void", fails)
    print("smoke_read selftest: %s (%d failures)%s" % (
        "FAIL" if fails else "PASS", len(fails),
        "".join("\n  " + f for f in fails)))
    return 1 if fails else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("base", nargs="?")
    ap.add_argument("--canary", metavar="BASE")
    ap.add_argument("--row")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest()
    if a.canary:
        cells, _ = load_cells(a.canary)
        ok, det = canary_gate(cells, a.row)
        print("canary %s: %s -- %s" % (a.row, ok, det))
        return {True: 0, False: 1, None: 3}[ok]
    if not a.base:
        ap.error("BASE is required")
    s = reduce(a.base)
    print(json.dumps({k: s[k] for k in ("cells", "gated", "void", "judged",
                                        "counts", "repeat_truncated")},
                     indent=1))
    print("repeat cells: %d" % len(s["repeat"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
