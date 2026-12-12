#!/usr/bin/env python3
"""
qcensus_read -- one row per queue per point, out of a v2.5 queue-census campaign.

Execution sheet (the schema below is its section 8.3):
  doc/specs/2026-08-26-sfb-queue-census-plan.zh.md
Results owner:
  doc/opened_issues/ldir_sf_busy/README.md, section "v2.5 queue census"

WHAT IT DOES.  A campaign leaves one `raw/pmon_passes.csv` per line, in long
format: one row per (cell, CHA, slot).  Seventeen passes over two rungs is a
lot of rows and none of them is a queue -- a queue is four slots spread over
two or three passes.  This turns that into ONE ROW PER (line, point, CHA,
queue), with the ratios already formed, so a reader compares queues rather
than re-deriving them.

WHAT IT REFUSES TO DO.
  - It does not convert cycles to nanoseconds unless the clock self-check
    passed (G-Q2: pass 45's CLOCKTICKS over the window must be 2.30 GHz within
    1 %).  A residency in ns against a clock the run did not hold is a number
    that looks right and is not.
  - It leaves a column EMPTY when the queue has no such counter.  A 0 there
    would read as "measured, and it was zero".
  - It never translates a reject reason bit into a cause.  plat_msr.h records
    that the guide's wording for some set-1 bits may be negated; this prints
    WHICH BIT fired and the results section does the arguing.

THE PASS NUMBERS ARE THE PLAN'S PLUS THREE (43..87, 50 unused) -- see the
runner's header for why.

USAGE
  python3 python/experiments/ldir_sf_busy/qcensus_read.py <campaign dir>...
      [--out data/summary_sfb_queues.csv] [--md] [--tier2] [--selftest]
"""
import argparse
import csv
import os
import sys
from collections import defaultdict

UNCORE_HZ = 2.3e9
CLOCK_TOL = 0.01                      # G-Q2
# Below this insert rate a queue is at its ambient floor and the G-Q3 closure
# is not a test of anything -- 1e5/s is three orders under the driven queues on
# every line of the figure.
CLOSE_MIN_INS = 1e5

# queue -> (totals pass, TOR pass or None, occupancy slot, insert slot)
# The totals pass carries occ/ins/rej0/rej1; the TOR pass carries the TOR
# occupancy and its inserts.  RRQ's TOR twin is pass 14, which predates v2.5.
QUEUES = {
    "irq":  {"totals": 43, "tor": 44},
    "prq":  {"totals": 45, "tor": 46},
    "ipq":  {"totals": 47, "tor": 48},
    "rrq":  {"totals": 49, "tor": 14},
    "wbq":  {"totals": 51, "tor": 52},
    "ismq": {"totals": 9,  "tor": None},   # no insert or occupancy event exists
}
TOR_ALL_PASS = 53
SF_STATE_PASS = 54
EVICT_PASS = 13
RETRY_PASS = 10
CLOCK_PASS, CLOCK_SLOT = 48, 3        # pass 48 slot 3 is CLOCKTICKS (G-Q2)

SCHEMA = ("line,point,rung,cha_rel,cha_role,queue,"
          "ins_per_s,occ_per_ins_cyc,occ_ns,depth,"
          "rej0_per_ins,rej1_per_ins,ins_rej_per_ins,"
          "tor_ins_per_s,tor_occ_per_ins_cyc,tor_occ_ns,"
          "retry_reqq0_per_s,retry_reqq1_per_s,retry_other0_per_s,"
          "retry_other1_per_s,"
          "evict_sf_m_per_s,evict_sf_e_per_s,evict_sf_s_per_s,"
          "evict_llc_all_per_s,evict_tor_ins_per_s,evict_tor_occ_per_ins_cyc,"
          "tier2,rej1_bits,rej0_bits,"
          "n_reps,window_s,gates,run_id").split(",")


def med(v):
    v = sorted(v)
    return v[len(v) // 2] if v else None


def runs_under(paths):
    """Every directory under @paths holding raw/pmon_passes.csv."""
    out = []
    for path in paths:
        if os.path.isfile(os.path.join(path, "raw", "pmon_passes.csv")):
            out.append(path)
            continue
        for root, dirs, _ in os.walk(path):
            for dname in dirs:
                p = os.path.join(root, dname)
                if os.path.isfile(os.path.join(p, "raw", "pmon_passes.csv")):
                    out.append(p)
    return sorted(set(out))


def read_run(run):
    """(rel, rung, pass, role, slot) -> per-second rate, median over reps.

    Every value is divided by ITS OWN cell's window before the reps are
    combined: a cell that ran long would otherwise be weighted as if it had
    counted faster.  `role` is X / Y / Xreq / other, as the probe wrote it.
    """
    acc, wins, roles = defaultdict(list), defaultdict(list), set()
    sum32 = defaultdict(list)
    with open(os.path.join(run, "raw", "pmon_passes.csv")) as fh:
        for r in csv.DictReader(fh):
            w = float(r["window_s"])
            if w <= 0:
                continue
            rate = float(r["value"]) / w
            key = (r["cha_rel"], r["rung"], int(r["pmon_pass"]),
                   r["cha_role"], int(r["slot"]))
            acc[key].append(rate)
            wins[(r["cha_rel"], r["rung"])].append(w)
            roles.add(r["cha_role"])
            # sum32: every CHA on the HOME socket, for the insert-class slots.
            sk = (r["cha_rel"], r["rung"], int(r["pmon_pass"]),
                  int(r["sock"]), int(r["slot"]))
            sum32[sk].append(rate)
    return acc, wins, roles, sum32


def rungs_of(acc):
    return sorted({k[1] for k in acc}, key=lambda s: (s == "unpaced", _f(s)))


def _f(s):
    try:
        return float(s)
    except ValueError:
        return float("inf")


def point_of(rung):
    return "0" if _f(rung) == 0.0 else "top"


class Reader:
    """One campaign line, reduced.  Split out so the selftest can drive it."""

    def __init__(self, acc, wins, run_id="", line=""):
        self.acc, self.wins, self.run_id, self.line = acc, wins, run_id, line

    def v(self, rel, rung, p, role, slot):
        return med(self.acc.get((rel, rung, p, role, slot), []))

    def clock_ok(self, rel, rung, role):
        """G-Q2: pass 48 slot 3 over the window must be 2.30 GHz within 1 %."""
        hz = self.v(rel, rung, CLOCK_PASS, role, CLOCK_SLOT)
        if hz is None:
            return None                      # not measured in this run
        return abs(hz - UNCORE_HZ) / UNCORE_HZ <= CLOCK_TOL

    def queue_row(self, rel, rung, role, q):
        spec = QUEUES[q]
        tp, torp = spec["totals"], spec["tor"]
        row = {c: "" for c in SCHEMA}
        row.update(line=self.line, point=point_of(rung), rung=rung,
                   cha_rel=rel, cha_role=role, queue=q, run_id=self.run_id)
        gates = []
        ck = self.clock_ok(rel, rung, role)
        if ck is False:
            gates.append("CLOCK")

        if q == "ismq":
            # The ISMQ has no insert or occupancy event on this part (Table
            # 2-110 has no ISMQ bit), so only the four bounce counts exist.
            for slot, col in ((0, "rej0_per_ins"), (1, "rej1_per_ins")):
                x = self.v(rel, rung, tp, role, slot)
                if x is not None:
                    row[col] = "%.6g" % x        # PER SECOND: there is no
            row["gates"] = ";".join(gates + ["ISMQ_RATE_NOT_PER_INS"])
            for slot, col in ((2, "retry_other0_per_s"), (3, "retry_other1_per_s")):
                x = self.v(rel, rung, tp, role, slot)
                if x is not None:
                    row[col] = "%.6g" % x
            return row

        occ = self.v(rel, rung, tp, role, 0)
        ins = self.v(rel, rung, tp, role, 1)
        r0 = self.v(rel, rung, tp, role, 2)
        r1 = self.v(rel, rung, tp, role, 3)
        if ins is not None:
            row["ins_per_s"] = "%.6g" % ins
        if occ is not None and ins:
            cyc = occ / ins
            row["occ_per_ins_cyc"] = "%.6g" % cyc
            if ck:
                row["occ_ns"] = "%.4g" % (cyc / UNCORE_HZ * 1e9)
            hz = self.v(rel, rung, CLOCK_PASS, role, CLOCK_SLOT)
            if hz:
                row["depth"] = "%.6g" % (occ / hz)
        if r0 is not None and ins:
            row["rej0_per_ins"] = "%.6g" % (r0 / ins)
        if r1 is not None and ins:
            row["rej1_per_ins"] = "%.6g" % (r1 / ins)

        # The rejected INSERT attempts, where the queue has such a counter.
        if q in ("irq", "prq") and torp:
            rej = self.v(rel, rung, torp, role, 3)
            if rej is not None and ins:
                row["ins_rej_per_ins"] = "%.6g" % (rej / ins)

        if torp:
            tocc = self.v(rel, rung, torp, role, 0)
            tins = self.v(rel, rung, torp, role, 1)
            if tins is not None:
                row["tor_ins_per_s"] = "%.6g" % tins
            if tocc is not None and tins:
                cyc = tocc / tins
                row["tor_occ_per_ins_cyc"] = "%.6g" % cyc
                if ck:
                    row["tor_occ_ns"] = "%.4g" % (cyc / UNCORE_HZ * 1e9)
            # G-Q3: the ingress inserts must close against the TOR inserts.
            #
            # ONLY WHERE THERE IS TRAFFIC.  A queue no line drives sits at its
            # ambient floor -- a few thousand inserts a second against tens of
            # millions on the queue that IS driven -- and a 5 % rule on ambient
            # noise fails every time and says nothing.  So the closure is
            # checked above CLOSE_MIN_INS and recorded as not-applicable below
            # it, which is the honest reading: the queue was idle.
            if ins and tins and q in ("irq", "rrq", "wbq"):
                extra = self.v(rel, rung, torp, role, 2) or 0.0
                tot = tins + (extra if q == "irq" else 0.0)
                if ins < CLOSE_MIN_INS:
                    gates.append("QCLOSE_%s_NA" % q.upper())
                elif tot and abs(tot - ins) / ins > 0.05:
                    gates.append("QCLOSE_%s_FAIL" % q.upper())

        row["gates"] = ";".join(gates)
        return row

    def evict_row(self, rel, rung, role):
        row = {c: "" for c in SCHEMA}
        row.update(line=self.line, point=point_of(rung), rung=rung,
                   cha_rel=rel, cha_role=role, queue="evict", run_id=self.run_id)
        for slot, col in ((0, "evict_sf_m_per_s"), (1, "evict_sf_e_per_s"),
                          (2, "evict_sf_s_per_s")):
            x = self.v(rel, rung, SF_STATE_PASS, role, slot)
            if x is not None:
                row[col] = "%.6g" % x
        x = self.v(rel, rung, EVICT_PASS, role, 3)
        if x is not None:
            row["evict_llc_all_per_s"] = "%.6g" % x
        ti = self.v(rel, rung, EVICT_PASS, role, 1)
        to = self.v(rel, rung, EVICT_PASS, role, 0)
        if ti is not None:
            row["evict_tor_ins_per_s"] = "%.6g" % ti
        if to is not None and ti:
            row["evict_tor_occ_per_ins_cyc"] = "%.6g" % (to / ti)
        return row

    def torall_row(self, rel, rung, role):
        row = {c: "" for c in SCHEMA}
        row.update(line=self.line, point=point_of(rung), rung=rung,
                   cha_rel=rel, cha_role=role, queue="tor_all",
                   run_id=self.run_id)
        occ = self.v(rel, rung, TOR_ALL_PASS, role, 0)
        ins = self.v(rel, rung, TOR_ALL_PASS, role, 1)
        if ins is not None:
            row["tor_ins_per_s"] = "%.6g" % ins
        if occ is not None and ins:
            cyc = occ / ins
            row["tor_occ_per_ins_cyc"] = "%.6g" % cyc
            if self.clock_ok(rel, rung, role):
                row["tor_occ_ns"] = "%.4g" % (cyc / UNCORE_HZ * 1e9)
        return row

    def retry_row(self, rel, rung, role):
        row = {c: "" for c in SCHEMA}
        row.update(line=self.line, point=point_of(rung), rung=rung,
                   cha_rel=rel, cha_role=role, queue="retryq",
                   run_id=self.run_id)
        for slot, col in ((0, "retry_other0_per_s"), (1, "retry_other1_per_s"),
                          (2, "retry_reqq0_per_s"), (3, "retry_reqq1_per_s")):
            x = self.v(rel, rung, RETRY_PASS, role, slot)
            if x is not None:
                row[col] = "%.6g" % x
        return row

    def rows(self, roles=("X", "Y", "Xreq")):
        out = []
        for rel in sorted({k[0] for k in self.acc}):
            for rung in rungs_of(self.acc):
                for role in roles:
                    if not any(k[0] == rel and k[1] == rung and k[3] == role
                               for k in self.acc):
                        continue
                    for q in QUEUES:
                        out.append(self.queue_row(rel, rung, role, q))
                    out.append(self.torall_row(rel, rung, role))
                    out.append(self.evict_row(rel, rung, role))
                    out.append(self.retry_row(rel, rung, role))
        return out


# The tier-2 pass lists, by queue: the totals pass, then its four reason-bit
# groups.  Only emitted for a queue whose tier-1 ANY came back non-zero.
TIER2_PASSES = {
    "irq":  "43,55,56,57,58",
    "prq":  "45,59,60,61,62",
    "ipq":  "47,63,64,65,66",
    "rrq":  "49,67,68,69,70",
    "wbq":  "51,71,72,73,74",
    "ismq": "9,75,76,77,78,79",
}


def tier2_for(rows):
    """G-Q5: a queue goes to tier 2 iff its TOP `same` ANY reading is > 0.

    Keyed on `run_id`, which is the campaign SUB-DIRECTORY -- Q1, Q2, ... --
    because that is the ID run_sfb_qcensus.sh's TIER2= looks up in its table.
    Keying on the leaf run directory would print a string the runner refuses.
    """
    want = defaultdict(set)
    for r in rows:
        if r["point"] != "top" or r["cha_rel"] != "same" or r["cha_role"] != "X":
            continue
        q = r["queue"]
        if q not in TIER2_PASSES:
            continue
        for col in ("rej0_per_ins", "rej1_per_ins"):
            try:
                if float(r[col]) > 0.0:
                    want[r["run_id"] or r["line"]].add(q)
            except (TypeError, ValueError):
                pass
    return want


def selftest():
    fails = 0
    acc = {}

    def put(p, s, val, rel="same", rung="2.5", role="X"):
        acc[(rel, rung, p, role, s)] = [val]

    # A clean IRQ: 100 M inserts/s, 1000 M entry-cycles/s -> 10 cycles each.
    put(43, 0, 1000e6); put(43, 1, 100e6); put(43, 2, 5e6); put(43, 3, 0.0)
    put(44, 0, 400e6); put(44, 1, 90e6); put(44, 2, 10e6); put(44, 3, 3e6)
    put(48, CLOCK_SLOT, UNCORE_HZ)          # the clock self-check passes
    rd = Reader(acc, {}, run_id="t", line="L")
    row = rd.queue_row("same", "2.5", "X", "irq")

    def chk(cond, msg):
        nonlocal fails
        if not cond:
            print("FAIL " + msg)
            fails += 1

    chk(row["occ_per_ins_cyc"] == "10", "occ/ins is %r, want 10" % row["occ_per_ins_cyc"])
    want_ns = 10 / UNCORE_HZ * 1e9
    # The column is printed to four significant figures, so compare at
    # that precision rather than at the double's.
    chk(abs(float(row["occ_ns"]) - want_ns) / want_ns < 1e-3,
        "occ_ns is %r, want ~%.4g" % (row["occ_ns"], want_ns))
    chk(row["rej0_per_ins"] == "0.05", "rej0/ins is %r" % row["rej0_per_ins"])
    chk(row["rej1_per_ins"] == "0", "rej1/ins is %r" % row["rej1_per_ins"])
    chk(row["ins_rej_per_ins"] == "0.03", "ins_rej/ins is %r" % row["ins_rej_per_ins"])
    chk(row["tor_ins_per_s"] == "9e+07", "tor ins is %r" % row["tor_ins_per_s"])
    # 90 + 10 = 100 M, so the IRQ ingress closes against its TOR (G-Q3).
    chk("QCLOSE" not in row["gates"], "G-Q3 should close: %r" % row["gates"])
    # A column this queue does not have must be EMPTY, never 0.
    chk(row["evict_sf_m_per_s"] == "", "an absent column must be empty")

    # Break the clock: occ_ns must vanish, the gate must say so, and the cycle
    # ratio must survive -- it does not depend on the clock.
    acc2 = dict(acc)
    acc2[("same", "2.5", CLOCK_PASS, "X", CLOCK_SLOT)] = [1.0e9]
    row2 = Reader(acc2, {}, line="L").queue_row("same", "2.5", "X", "irq")
    chk(row2["occ_ns"] == "", "occ_ns must be empty when G-Q2 fails")
    chk("CLOCK" in row2["gates"], "the CLOCK gate must be recorded")
    chk(row2["occ_per_ins_cyc"] == "10", "the cycle ratio does not need the clock")

    # G-Q3 must FAIL when the ingress and the TOR disagree by more than 5 %.
    acc3 = dict(acc)
    acc3[("same", "2.5", 44, "X", 1)] = [50e6]
    row3 = Reader(acc3, {}, line="L").queue_row("same", "2.5", "X", "irq")
    chk("QCLOSE_IRQ_FAIL" in row3["gates"], "G-Q3 must fail: %r" % row3["gates"])

    # tier2: only the queue whose ANY is non-zero is listed.
    rows = [dict(zip(SCHEMA, [""] * len(SCHEMA))) for _ in range(2)]
    rows[0].update(line="L", run_id="Q7", point="top", cha_rel="same",
                   cha_role="X", queue="irq", rej1_per_ins="3", rej0_per_ins="0")
    rows[1].update(line="L", run_id="Q7", point="top", cha_rel="same",
                   cha_role="X", queue="rrq", rej1_per_ins="0", rej0_per_ins="0")
    t2 = tier2_for(rows)
    # Keyed on run_id (the campaign sub-directory = the runner's table ID),
    # NOT on the leaf run directory: TIER2="L:..." is a string the runner
    # refuses, and that is exactly the bug this line pins.
    chk(t2 == {"Q7": {"irq"}}, "tier2 picked %r, want just Q7:irq" % dict(t2))

    print("qcensus_read selftest: %s (%d failures)"
          % ("FAIL" if fails else "PASS", fails))
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("paths", nargs="*")
    ap.add_argument("--out", default=None, help="write the schema-Q1 CSV here")
    ap.add_argument("--md", action="store_true", help="print a markdown table")
    ap.add_argument("--tier2", action="store_true",
                    help="print the TIER2= string for the follow-up run")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.paths:
        ap.error("give at least one campaign directory")

    rows = []
    for run in runs_under(a.paths):
        acc, wins, roles, _ = read_run(run)
        line = os.path.basename(run)
        rd = Reader(acc, wins, run_id=os.path.basename(os.path.dirname(run)),
                    line=line)
        rows.extend(rd.rows())

    if a.out:
        os.makedirs(os.path.dirname(a.out) or ".", exist_ok=True)
        with open(a.out, "w", newline="") as fh:
            w = csv.DictWriter(fh, fieldnames=SCHEMA)
            w.writeheader()
            for r in rows:
                w.writerow(r)
        print("wrote %s (%d rows)" % (a.out, len(rows)))

    if a.md:
        print("| line | point | role | queue | ins/s | occ/ins cyc | occ ns | "
              "rej0/ins | rej1/ins | TOR ns | gates |")
        print("|---|---|---|---|---|---|---|---|---|---|---|")
        for r in rows:
            if r["cha_rel"] != "same" or r["cha_role"] != "X":
                continue
            print("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |"
                  % (r["line"], r["point"], r["cha_role"], r["queue"],
                     r["ins_per_s"], r["occ_per_ins_cyc"], r["occ_ns"],
                     r["rej0_per_ins"], r["rej1_per_ins"], r["tor_occ_ns"],
                     r["gates"]))

    if a.tier2:
        want = tier2_for(rows)
        if not want:
            print("TIER2: nothing -- every queue's ANY read zero at the top "
                  "point, so every reason bit is zero (G-Q5).")
        else:
            parts = []
            for line in sorted(want):
                for q in sorted(want[line]):
                    parts.append("%s:1,%s" % (line, TIER2_PASSES[q]))
            print('TIER2="%s"' % " ".join(parts))
    return 0


if __name__ == "__main__":
    sys.exit(main())
