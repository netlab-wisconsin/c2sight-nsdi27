#!/usr/bin/env python3
"""
egress_read -- the v2.4 block-P and block-D readings, per tile and per rung.

Design doc (the methodology authority):
  doc/specs/2026-08-26-ldir-sf-busy-egress-ds.zh.md  -- §4 (the matrix), §6 (the
  hypotheses P-H1..P-H3 and D-H1..D-H3 this prints the inputs for)
Results owner:
  doc/opened_issues/ldir_sf_busy/README.md, section "v2.4 egress"

WHAT IT PRINTS, per run:
  1. the probe's own cost -- median co_p50 per rung, and Delta against rung 0;
  2. for the tiles that matter (T_probe, CHA X, CHA Y, and --tile), the CMS
     egress readings: how long a message waits in the egress queue
     (occupancy / inserts), what fraction of cycles the queue was FULL, and
     what fraction it was STARVED (a message ready to inject and every slot on
     the ring taken);
  3. block D's CHA-internal passes: the RRQ TOR residency the wait lives in,
     whether home snooped, what came back, whether it read the iMC, and which
     pipeline wrote the directory.

TWO THINGS IT DOES NOT DO.
  - It never says which hypothesis won.  A CMS reading is the TILE's, not the
    request's (ds §10 item 3): T_probe carries one core so the approximation
    holds there, and it does NOT hold on CHA X, whose egress mixes the storm's
    messages with the probe's.  The verdict is a person's.
  - It converts cycles to a fraction using the PINNED uncore ratio (2.3 GHz,
    --pin-uncore 1, recorded as uncore_pinned in the manifest).  If a run's
    manifest does not say the uncore was pinned, the fractions are refused
    rather than printed against a floating clock.

USAGE
  python3 python/experiments/ldir_sf_busy/egress_read.py <run or campaign dir>
                                                         [--tile N]...
"""
import argparse
import csv
import json
import os
import sys
from collections import defaultdict

# The pinned uncore/mesh ratio (home_interf_probe.c --pin-uncore: 0x17).
UNCORE_HZ = 2.3e9

# (pass, slot) -> (label, event code, kind).  The event code is CHECKED against
# the CSV, not trusted: a pass list is an operator's argv and a group table can
# be edited, so a silent slot shift is exactly the failure this guards.
# kind: `occ` an occupancy (cycles x entries), `cnt` a count, `cyc` cycles.
SLOTS = {
    (17, 0): ("RxR_OCC.AD", 0xE0, "occ"),
    (17, 1): ("RxR_INS.AD", 0xE1, "cnt"),
    (17, 2): ("RxR_CRD_STARVED.AD", 0xE3, "cyc"),
    (17, 3): ("RxR_BUSY_STARVED.AD", 0xE5, "cyc"),
    # Pass 18: the DATA return (BL) at the mesh stop.  Slot 3 is an AD bypass
    # count, not a BL figure -- it is here because the group had a free slot.
    (18, 0): ("RxR_OCC.BL", 0xE0, "occ"),
    (18, 1): ("RxR_INS.BL", 0xE1, "cnt"),
    (18, 2): ("RxR_CRD_STARVED.BL", 0xE3, "cyc"),
    (18, 3): ("RxR_BYPASS.AD", 0xE2, "cnt"),
    # Pass 22: the BL egress.  Slot 0/1 are the horizontal pair (occupancy then
    # its CYCLES_FULL, NOT its inserts), 2/3 the vertical inserts and full.
    (22, 0): ("TxR_HORZ_OCC.BL", 0xA0, "occ"),
    (22, 1): ("TxR_HORZ_FULL.BL", 0xA2, "cyc"),
    (22, 2): ("TxR_VERT_INS.BL", 0x92, "cnt"),
    (22, 3): ("TxR_VERT_FULL.BL", 0x94, "cyc"),
    # Pass 19: the SNOOP leg (IV) and the RESPONSE leg (AK) at the mesh stop.
    (19, 0): ("RxR_OCC.IV", 0xE0, "occ"),
    (19, 1): ("RxR_INS.IV", 0xE1, "cnt"),
    (19, 2): ("RxR_INS.AK", 0xE1, "cnt"),
    (19, 3): ("RxR_CRD_STARVED.IV", 0xE3, "cyc"),
    # Pass 25: the two rings' UTILISATION.  All four are cycle counts, and they
    # include packets passing THROUGH the tile, so they are a load figure and
    # never a latency (ds §10 item 28).
    (25, 0): ("HORZ_RING_IV_IN_USE", 0xB9, "cyc"),
    (25, 1): ("VERT_RING_IV_IN_USE", 0xB3, "cyc"),
    (25, 2): ("HORZ_RING_AK_IN_USE", 0xB7, "cyc"),
    (25, 3): ("VERT_RING_AK_IN_USE", 0xB1, "cyc"),
    (20, 0): ("TxR_HORZ_OCC.AD", 0xA0, "occ"),
    (20, 1): ("TxR_HORZ_INS.AD", 0xA1, "cnt"),
    (20, 2): ("TxR_HORZ_FULL.AD", 0xA2, "cyc"),
    (20, 3): ("TxR_HORZ_STARVED.AD", 0xA5, "cyc"),
    (21, 0): ("TxR_VERT_OCC.AD", 0x90, "occ"),
    (21, 1): ("TxR_VERT_INS.AD", 0x92, "cnt"),
    (21, 2): ("TxR_VERT_FULL.AD", 0x94, "cyc"),
    (21, 3): ("TxR_VERT_STARVED.AD", 0x9A, "cyc"),
    # ---- block D: the CHA's own answer ---------------------------------
    (14, 0): ("TOR_OCC.RRQ", 0x36, "occ"),
    (14, 1): ("TOR_INS.RRQ", 0x35, "cnt"),
    (14, 2): ("TOR_INS.IPQ", 0x35, "cnt"),
    (14, 3): ("TOR_INS.WBQ", 0x35, "cnt"),
    (4, 0): ("SF_EVICTION", 0x3D, "cnt"),
    (4, 1): ("LLC_LOOKUP.SF_ANY", 0x34, "cnt"),
    (4, 2): ("DIR_LOOKUP.ANY", 0x53, "cnt"),
    (4, 3): ("DIR_UPDATE.ANY", 0x54, "cnt"),
    (15, 0): ("SNOOPS_SENT.LOCAL", 0x51, "cnt"),
    (15, 1): ("SNOOPS_SENT.DIRECT_LOCAL", 0x51, "cnt"),
    (15, 2): ("SNOOP_RESP.FWD", 0x5D, "cnt"),
    (15, 3): ("SNOOP_RESP.WB_CNFLCT", 0x5D, "cnt"),
    (36, 0): ("SNOOP_RESP.RSPI|RSPS", 0x5D, "cnt"),
    (36, 1): ("IMC_READS.NORMAL", 0x59, "cnt"),
    (36, 2): ("DIR_UPDATE.HA", 0x54, "cnt"),
    (36, 3): ("DIR_UPDATE.TOR", 0x54, "cnt"),
    (13, 0): ("TOR_OCC.EVICT", 0x36, "occ"),
    (13, 1): ("TOR_INS.EVICT", 0x35, "cnt"),
    (13, 2): ("SF_EVICTION.ANY", 0x3D, "cnt"),
    (13, 3): ("LLC_VICTIMS.ALL", 0x37, "cnt"),
    (16, 0): ("RMW_LATE_SF_INSERT", 0x6A, "cnt"),
    (16, 1): ("RMW_SF_LATE_CV", 0x6A, "cnt"),
    (16, 2): ("DIRECT_GO.HA_TOR_DEALLOC", 0x6E, "cnt"),
    # ---- v2.5 attribution: passes 33 and 39-42 (attribution ds §3.2) ----
    # Slot 0 of 39-42 is the SAME TOR_OCCUPANCY.RRQ, so each pass explains a
    # residency it measured itself.  Every count below is read PER RRQ INSERT
    # at rung 0 only -- at the top rung the pool's SF evictions swamp the
    # device's denominator (ds §10 item 2).
    (33, 0): ("TOR_OCC.RRQ", 0x36, "occ"),
    (33, 1): ("IMC_WRITES.FULL", 0x5B, "cnt"),
    (33, 2): ("WRITE_NO_CREDITS", 0x5A, "cnt"),
    (33, 3): ("SNOOPS_SENT.REMOTE", 0x51, "cnt"),
    (39, 0): ("TOR_OCC.RRQ", 0x36, "occ"),
    (39, 1): ("SNOOP_RESP.RSPFWD", 0x5D, "cnt"),
    (39, 2): ("SNOOP_RESP.RSPCNFLCT", 0x5D, "cnt"),
    (39, 3): ("SNOOP_RESP.RSPI", 0x5D, "cnt"),
    (40, 0): ("TOR_OCC.RRQ", 0x36, "occ"),
    (40, 1): ("SNOOP_RESP.RSPS", 0x5D, "cnt"),
    (40, 2): ("SNOOPS_SENT.BCST_LOCAL", 0x51, "cnt"),
    (40, 3): ("SNOOPS_SENT.DIRECT_REMOTE", 0x51, "cnt"),
    (41, 0): ("TOR_OCC.RRQ", 0x36, "occ"),
    (41, 1): ("OSB.LOCAL", 0x55, "cnt"),
    (41, 2): ("OSB.REMOTE", 0x55, "cnt"),
    (41, 3): ("OSB.RFO_HITS_SNP_BCAST", 0x55, "cnt"),
    (42, 0): ("TOR_OCC.RRQ", 0x36, "occ"),
    (42, 1): ("HITME_LOOKUP.ANY", 0x5E, "cnt"),
    (42, 2): ("HITME_HIT.ANY", 0x5F, "cnt"),
    (42, 3): ("DIR_LOOKUP.SNP", 0x53, "cnt"),
    # Pass 6: the probe's own TOR window (tid = probe core), and pass 38: its
    # own wait in the IRQ (tid = probe core, egress ds 13.2).  Slot 1 is each
    # pass's own denominator; 38.3 and 6.1 are the same counter in two
    # windows and must agree (gate U10').
    (6, 0):  ("TOR_OCC.IA_HIT_DRD(tid)",  0x36, "occ"),
    (6, 1):  ("TOR_INS.IA_HIT_DRD(tid)",  0x35, "cnt"),
    (6, 2):  ("TOR_INS.IA_MISS_DRD(tid)", 0x35, "cnt"),
    (6, 3):  ("RxC_INS.IRQ(tid)",         0x13, "cnt"),
    (38, 0): ("RxC_OCC.IRQ(tid)",         0x11, "occ"),
    (38, 1): ("RxC_INS.IRQ(tid)",         0x13, "cnt"),
    (38, 2): ("RxC_INS.IRQ_REJ(tid)",     0x13, "cnt"),
    (38, 3): ("TOR_INS.IA_HIT_DRD(tid)",  0x35, "cnt"),
}
CMS_PASSES = (17, 18, 19, 20, 21)
# Passes whose four slots are ALL cycle counts, so there is no occupancy/inserts
# pair to divide and the reading is a percentage of cycles per slot.
CYC_PASSES = (25,)
CHA_PASSES = (4, 13, 14, 15, 16, 33, 36, 39, 40, 41, 42)
# The two passes whose FILTER0 is the probe's own core, so their occ/ins is one
# request's wait rather than a class average (egress ds §13.1).
OWN_PASSES = (6, 38)


def runs_under(path):
    def ok(d):
        return (os.path.isfile(os.path.join(d, "raw", "pmon_passes.csv"))
                and os.path.isfile(os.path.join(d, "result.csv")))
    if ok(path):
        return [path]
    out = []
    for root, dirs, _ in os.walk(path):
        for d in dirs:
            p = os.path.join(root, d)
            if ok(p):
                out.append(p)
    return sorted(out)


def med(v):
    v = sorted(v)
    return v[len(v) // 2] if v else float("nan")


def latency(run):
    """rung -> (median co_p50, median solo_p50, median achieved GiB/s), by rel."""
    out = defaultdict(lambda: defaultdict(list))
    for r in csv.DictReader(open(os.path.join(run, "result.csv"))):
        try:
            rung = float(r["press_target_gib_s"])
            p50 = float(r["co_p50_ns"])
        except (ValueError, KeyError):
            continue
        ach = float(r.get("press_achieved_gib_s") or 0.0)
        out[r["cha_rel"]][rung].append((p50, ach))
    return {rel: {k: (med([a for a, _ in v]), med([b for _, b in v]))
                  for k, v in d.items()} for rel, d in out.items()}


def vcore(run, window_s):
    """rel -> rung -> (offcore_ns, l1_ns, core_ghz, co_p50), median over reps;
    only rows the probe ran with vcore_set=offcore (egress ds 13.3).

    The four raw deltas are OFFCORE_REQUESTS_OUTSTANDING.DEMAND_DATA_RD,
    OFFCORE_REQUESTS.DEMAND_DATA_RD, CPU_CLK_UNHALTED.THREAD and
    L1D_PEND_MISS.PENDING, in that slot order (BW_VCORE_SET_OFFCORE).  The
    core clock comes from the run's OWN cycles rather than from cpufreq, so
    the probe core's real turbo bin is in the number (idle-core artifact).
    """
    acc = defaultdict(lambda: defaultdict(list))
    for r in csv.DictReader(open(os.path.join(run, "result.csv"))):
        if r.get("vcore_set") != "offcore":
            continue
        try:
            rung = float(r["press_target_gib_s"])
            e0, e1, e2, e3 = (float(r["vcore_e%d" % i]) for i in range(4))
            p50 = float(r["co_p50_ns"])
        except (ValueError, KeyError):
            continue
        if e1 <= 0 or e2 <= 0 or window_s <= 0:
            continue
        ghz = e2 / window_s / 1e9          # CPU_CLK_UNHALTED.THREAD over the window
        acc[r["cha_rel"]][rung].append(
            (e0 / e1 / ghz, e3 / e1 / ghz, ghz, p50))
    return {rel: {k: tuple(med([t[i] for t in v]) for i in range(4))
                  for k, v in d.items()} for rel, d in acc.items()}


def counters(run):
    """(rel, rung, pass, sock, cha, slot) -> rate per second, median over reps.

    Every value is divided by ITS OWN cell's window before the reps are
    combined: the windows are nominally equal but a cell that ran long would
    otherwise be weighted as if it had counted faster.
    """
    acc = defaultdict(list)
    codes = {}
    for r in csv.DictReader(open(os.path.join(run, "raw", "pmon_passes.csv"))):
        w = float(r["window_s"])
        if w <= 0:
            continue
        k = (r["cha_rel"], float(r["rung"]), int(r["pmon_pass"]),
             int(r["sock"]), int(r["cha"]), int(r["slot"]))
        acc[k].append(float(r["value"]) / w)
        codes[(int(r["pmon_pass"]), int(r["slot"]))] = int(r["event"], 16)
    return {k: med(v) for k, v in acc.items()}, codes


def check_codes(codes):
    """A slot table that has drifted from the group table is a silent mislabel."""
    bad = []
    for (p, s), code in sorted(codes.items()):
        want = SLOTS.get((p, s))
        if want and want[1] != code:
            bad.append("pass %d slot %d: csv says event 0x%02X, this script "
                       "labels it %s (0x%02X)" % (p, s, code, want[0], want[1]))
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--tile", type=int, action="append", default=[],
                    help="an extra CHA id to report (e.g. T_probe from tile_scan)")
    ap.add_argument("--rel", default=None, help="only this cha_rel")
    a = ap.parse_args()

    for run in runs_under(a.paths[0] if len(a.paths) == 1 else a.paths[0]):
        man = json.load(open(os.path.join(run, "manifest.json")))
        cha_x, cha_y = man.get("cha_x"), man.get("cha_y")
        home = man.get("cha_home_sock")
        req = man.get("cha_req_sock", home)
        pinned = bool(man.get("uncore_pinned"))
        lat = latency(run)
        # phase_window_s is the per-phase shutter the vce[] deltas bracket; a
        # rung-0 GHz that is off by a fixed factor means this is the wrong key.
        vc = vcore(run, float(man.get("phase_window_s") or 0.0))
        vals, codes = counters(run)
        passes = sorted({k[2] for k in vals})
        bad = check_codes(codes)

        print("=" * 78)
        print(run)
        print("  CHA X = %s (sock %s), CHA Y = %s, req sock %s;  passes %s"
              % (cha_x, home, cha_y, req,
                 ",".join(str(p) for p in passes)))
        if bad:
            print("  REFUSED: the slot labels do not match the counters that ran:")
            for b in bad:
                print("    " + b)
            continue
        if not pinned:
            print("  WARNING: uncore_pinned is false -- the cycle FRACTIONS below "
                  "are divided by a nominal 2.3 GHz the run did not hold.")

        for rel in sorted(lat):
            if a.rel and rel != a.rel:
                continue
            rungs = sorted(lat[rel])
            base = lat[rel][rungs[0]][0]
            print("  --- cha_rel = %s ---" % rel)
            print("    %-8s %10s %10s %10s" % ("rung", "p50 ns", "Δ vs 0", "GiB/s"))
            for r in rungs:
                p50, ach = lat[rel][r]
                print("    %-8.2f %10.1f %10.1f %10.2f"
                      % (r, p50, p50 - base, ach))

            tiles = []
            for c, why in [(cha_x, "X"), (cha_y, "Y")] + [(t, "T") for t in a.tile]:
                if c is not None and (c, why) not in tiles:
                    tiles.append((c, why))
            for cms in [p for p in CMS_PASSES if p in passes]:
                print("    pass %d, %s -- per tile, per rung" % (cms, {
                    17: "the mesh stop's INGRESS (into the CHA)",
                    18: "the DATA return (BL) at the mesh stop",
                    19: "the SNOOP leg in (IV) and the RESPONSE leg in (AK)",
                    20: "the HORIZONTAL egress (onto the ring)",
                    21: "the VERTICAL egress (onto the ring)"}[cms]))
                # EVERY SLOT IS PRINTED IN ITS OWN UNIT, from the SLOTS table.
                # The four slots do NOT mean the same thing in every CMS pass:
                # pass 19's slot 2 is a second INSERTS (AK) and pass 18's slot 3
                # is a BYPASS COUNT, so the fixed
                # "inserts / wait / full % / starved %" header this used to
                # print labelled two counts as cycle percentages.  A count
                # divided by 2.3e9 and shown as "%" reads as a small number
                # whatever it really is, which is the quiet kind of wrong.
                lab = [SLOTS.get((cms, sl)) for sl in range(4)]
                print("      %-4s %-5s %-7s %s"
                      % ("cha", "role", "rung",
                         "  ".join("%-24s" % (l[0] if l else "-") for l in lab)))
                for c, why in tiles:
                    for r in rungs:
                        cells = []
                        for sl in range(4):
                            v = vals.get((rel, r, cms, home, c, sl), 0.0)
                            k = lab[sl][2] if lab[sl] else "cnt"
                            if k == "occ":
                                # entry-cycles/s over inserts/s = cycles per
                                # message, which the pinned ratio turns into ns.
                                # It is THIS QUEUE'S wait, never the message's
                                # total time on the mesh.
                                ins = vals.get((rel, r, cms, home, c, 1), 0.0)
                                kind = lab[1][2] if lab[1] else None
                                if kind == "cnt" and ins > 0:
                                    cells.append("%10.1f ns/msg"
                                                 % ((v / ins) / UNCORE_HZ * 1e9))
                                else:
                                    # slot 1 is not this occupancy's inserts
                                    # twin (pass 22), so there is nothing to
                                    # divide by and the raw rate is all there is
                                    cells.append("%9.2f Mcyc/s" % (v / 1e6))
                            elif k == "cyc":
                                cells.append("%13.2f %%" % (100 * v / UNCORE_HZ))
                            else:
                                cells.append("%11.3f M/s" % (v / 1e6))
                        print("      %-4d %-5s %-7.2f %s"
                              % (c, why, r, "  ".join("%-24s" % x for x in cells)))

            # ---- pass 25: four cycle counts, no pair to divide ---------------
            for cyc in [p for p in CYC_PASSES if p in passes]:
                print("    pass %d, the IV and AK RINGS' utilisation -- per tile,"
                      " per rung (%% of cycles the ring was in use at this stop;"
                      " includes packets passing THROUGH)" % cyc)
                print("      %-4s %-5s %10s %10s %10s %10s"
                      % ("cha", "role", "IV horz", "IV vert", "AK horz", "AK vert"))
                for c, why in tiles:
                    for r in rungs:
                        v = [100 * vals.get((rel, r, cyc, home, c, s), 0.0) / UNCORE_HZ
                             for s in range(4)]
                        print("      %-4d %-5s %9.2f%% %9.2f%% %9.2f%% %9.2f%%"
                              "  @rung %.2f" % (c, why, v[0], v[1], v[2], v[3], r))

            # ---- block D: what the home CHA did with the read ---------------
            dpass = [p for p in CHA_PASSES if p in passes]
            if dpass:
                print("    CHA X internals (sock %d, cha %s) -- per rung, "
                      "per second and per RRQ insert" % (home, cha_x))
                for r in rungs:
                    denom = vals.get((rel, r, 14, home, cha_x, 1), 0.0)
                    print("      rung %.2f   TOR_INS.RRQ = %.4f M/s%s"
                          % (r, denom / 1e6,
                             "" if denom > 0 else "   (no pass 14: per-op "
                             "columns below are blank)"))
                    for p in dpass:
                        for s in range(4):
                            lab = SLOTS.get((p, s))
                            if not lab or (p, s) not in codes:
                                continue
                            v = vals.get((rel, r, p, home, cha_x, s), 0.0)
                            if lab[2] == "occ":
                                # SLOT 1 IS ONLY THE DENOMINATOR WHEN IT IS THIS
                                # OCCUPANCY'S OWN INSERTS TWIN.  The v2.5
                                # attribution passes all LEAD with
                                # TOR_OCCUPANCY.RRQ and then spend slots 1-3 on
                                # snoop / OSB / HitMe counts, so dividing by
                                # slot 1 there produced 201 us and 89 ms
                                # "residencies" -- a number in the right unit
                                # and three orders of magnitude wrong.  Those
                                # passes take the cell's RRQ insert rate, which
                                # is pass 14's slot 1, exactly as the per-op
                                # columns below do.
                                twin = SLOTS.get((p, 1))
                                own = (twin is not None and twin[2] == "cnt"
                                       and twin[0].startswith(lab[0].split(".")[0]
                                                              .replace("OCC", "INS")))
                                ins = (vals.get((rel, r, p, home, cha_x, 1), 0.0)
                                       if own else denom)
                                per = ((v / ins) / UNCORE_HZ * 1e9
                                       if ins > 0 else float("nan"))
                                print("        p%-2d %-26s %12.4f M/s   "
                                      "%8.1f ns/entry%s" % (p, lab[0], v / 1e6, per,
                                      "" if own else "   (/ pass 14 RRQ ins)"))
                            else:
                                per = v / denom if denom > 0 else float("nan")
                                print("        p%-2d %-26s %12.4f M/s   "
                                      "%8.3f /op" % (p, lab[0], v / 1e6, per))

            # ---- the probe's OWN entries (tid = probe core) -----------------
            # These two are the only passes whose reading belongs to ONE
            # request rather than to a class: pass 6 is its TOR window and
            # pass 38 is its wait in the IRQ BEFORE that window opens.
            own = [p for p in OWN_PASSES if p in passes]
            if own:
                print("    probe's OWN entries at CHA X (tid = probe core) -- "
                      "ns per insert, uncore %.1f GHz" % (UNCORE_HZ / 1e9))
                print("      %-8s %14s %14s %12s %12s %12s"
                      % ("rung", "TOR win ns", "IRQ wait ns", "IRQ rej/ins",
                         "ins/s p6", "ins/s p38"))
                for r in rungs:
                    def v(p, sl, _rel=rel, _r=r):
                        return vals.get((_rel, _r, p, home, cha_x, sl), 0.0)
                    tor = ((v(6, 0) / v(6, 1) / UNCORE_HZ * 1e9)
                           if v(6, 1) > 0 else float("nan"))
                    irq = ((v(38, 0) / v(38, 1) / UNCORE_HZ * 1e9)
                           if v(38, 1) > 0 else float("nan"))
                    rej = (v(38, 2) / v(38, 1)) if v(38, 1) > 0 else float("nan")
                    print("      %-8.2f %14.1f %14.1f %12.5f %12.3fM %12.3fM"
                          % (r, tor, irq, rej, v(6, 1) / 1e6, v(38, 3) / 1e6))
                print("      (U10': the last two columns are the same counter in "
                      "two windows and must agree to 5 %; both must be ~1/p50)")

        # ---- the core frame (--vcore-set offcore) ---------------------------
        for rel in sorted(vc):
            if a.rel and rel != a.rel:
                continue
            vr = sorted(vc[rel])
            b_off, b_l1 = vc[rel][vr[0]][0], vc[rel][vr[0]][1]
            print("  --- probe core PMU (vcore_set=offcore), cha_rel = %s ---" % rel)
            print("    %-8s %11s %8s %11s %8s %8s %9s"
                  % ("rung", "offcore ns", "d", "L1 ns", "d", "GHz", "p50 ns"))
            for r in vr:
                off, l1, ghz, p50 = vc[rel][r]
                print("    %-8.2f %11.1f %8.1f %11.1f %8.1f %8.2f %9.1f"
                      % (r, off, off - b_off, l1, l1 - b_l1, ghz, p50))
            print("    (rung 0 sanity, ds 13.5: L1 ns must be within 10 % of "
                  "p50; GHz must be a plausible pinned core clock.  G1 is NOT "
                  "judged in an offcore run -- quote the block's xsnp arm.)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
