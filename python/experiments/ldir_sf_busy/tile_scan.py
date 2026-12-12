#!/usr/bin/env python3
"""
tile_scan -- read T_probe out of a v2.4 block-P1 run, and judge gates G-T/G-AB.

Design doc (the methodology authority):
  doc/specs/2026-08-26-ldir-sf-busy-egress-ds.zh.md   -- §4.1 (P1), §5 (G-T, G-AB)
Results owner:
  doc/opened_issues/ldir_sf_busy/README.md, section "v2.4 egress"

THE PROBLEM IT SOLVES.  Nothing published maps a CORE to a mesh tile.  P1
measures one instead: at rung 0 on the `diff` relation the only requesters on
the home socket are the probe (one read per p50) and the eleven holder threads
(an RFO stream, each carrying about a eleventh of it).  So the tile whose AD
egress inserts per second land on the PROBE's request rate, and not on the
holders', is the probe's tile.

WHAT IT IS NOT.  This is an inference and the gate only makes it UNIQUE, never
correct (ds §10 item 1).  Two things can break it and both are reported rather
than hidden:
  - a CMS reading is the TILE's, not the request's: every message that tile
    injects is counted, so a tile that also hosts a busy CHA reads high for a
    reason that has nothing to do with its core (ds §10 item 3);
  - if pass 21 could not see the agent the core injects on, its vertical count
    is missing.  Pass 37 is the check, and G-AB is reported beside G-T.

USAGE
  python3 python/experiments/ldir_sf_busy/tile_scan.py <P1 run or campaign dir>

INPUT   <dir>/raw/pmon_passes.csv  (passes 20, 21, 35, 37) and <dir>/result.csv
        A campaign directory is walked for runs that hold both.
OUTPUT  stdout only.  It writes nothing: which tile to pass as CHAX= is a
        judgement, and a file would make it look decided.
"""
import csv
import os
import sys
from collections import defaultdict

# The holder pool of sfb_intraC (HI_ROWS in home_interf_probe.c).  Their tiles
# are NOT candidates -- they carry the RFO stream, which is the loud half of
# what P1 is separating.  The probe is cpu 36; the hammer is 60 and port 0's
# BSTAT poller is 61, both of which also inject and are named so a reader can
# see them in the ranking rather than mistake one for the probe.
SFB_INTRAC_HOLDERS = "32-35,53-59"
SFB_INTRAC_PROBE = 36
G_T_TOL = 0.15        # ds §5, gate G-T: the candidate band, +/- 15 %
G_T_RUNNER_UP = 0.50  # ... and the second candidate must be under half


def runs_under(path):
    """Every directory under @path holding both files P1 needs."""
    out = []
    def ok(d):
        return (os.path.isfile(os.path.join(d, "raw", "pmon_passes.csv"))
                and os.path.isfile(os.path.join(d, "result.csv")))
    if ok(path):
        return [path]
    for root, dirs, _ in os.walk(path):
        for d in dirs:
            p = os.path.join(root, d)
            if ok(p):
                out.append(p)
    return sorted(out)


def probe_rate_hz(run):
    """The probe's request rate at rung 0, from its own p50.

    ONE READ PER p50 is exact for this probe: it is a pointer chase, so its
    next request cannot be issued until the current one lands.  That is what
    makes 1/p50 a request RATE and not an estimate of one.
    """
    best = None
    with open(os.path.join(run, "result.csv")) as f:
        for r in csv.DictReader(f):
            if r.get("cha_rel") != "diff":
                continue
            try:
                tgt = float(r.get("press_target_gib_s") or 0.0)
                p50 = float(r.get("co_p50_ns") or 0.0)
            except ValueError:
                continue
            if tgt != 0.0 or p50 <= 0.0:
                continue
            best = p50 if best is None else min(best, p50)
    return (1e9 / best, best) if best else (None, None)


def cpulist(s):
    out = []
    for part in s.split(","):
        if "-" in part:
            a, b = part.split("-")
            out.extend(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


def slot_rate(rows, pas, slot):
    """inserts/s per (sock, cha) for one pass and slot, averaged over cells."""
    acc = defaultdict(list)
    for r in rows:
        if int(r["pmon_pass"]) != pas or int(r["slot"]) != slot:
            continue
        w = float(r["window_s"])
        if w <= 0:
            continue
        acc[(int(r["sock"]), int(r["cha"]))].append(float(r["value"]) / w)
    return {k: sum(v) / len(v) for k, v in acc.items() if v}


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    rc = 0
    for run in runs_under(sys.argv[1]):
        with open(os.path.join(run, "raw", "pmon_passes.csv")) as f:
            rows = list(csv.DictReader(f))
        passes = sorted({int(r["pmon_pass"]) for r in rows})
        if 20 not in passes or 21 not in passes:
            continue

        rate, p50 = probe_rate_hz(run)
        print("=" * 74)
        print(run)
        print("  passes present : %s" % ",".join(str(p) for p in passes))
        if rate is None:
            print("  REFUSED: no rung-0 `diff` cell in result.csv -- P1 is that "
                  "cell, so there is nothing to identify a tile against.")
            rc = 1
            continue
        print("  probe          : cpu %d, p50 %.1f ns -> %.2f M requests/s"
              % (SFB_INTRAC_PROBE, p50, rate / 1e6))

        # cha_x / cha_y so the two slices that are busy FOR A KNOWN REASON can
        # be labelled instead of ranked as candidates.
        cha_x = cha_y = home = None
        with open(os.path.join(run, "result.csv")) as f:
            for r in csv.DictReader(f):
                cha_x, cha_y = int(r["cha_x"]), int(r["cha_y"])
                break
        man = os.path.join(run, "manifest.json")
        if os.path.isfile(man):
            import json
            with open(man) as f:
                m = json.load(f)
            for k in ("home_sock", "home_socket"):
                if k in m:
                    home = int(m[k])
        if home is None:
            home = 1   # sfb_intraC: probe, holders, pressure and home are all S1

        horz = slot_rate(rows, 20, 1)     # TxR_HORZ_INSERTS.AD_ALL
        vert = slot_rate(rows, 21, 1)     # TxR_VERT_INSERTS0.AD_ALL (both agents)
        chas = sorted({c for (s, c) in horz if s == home}
                      | {c for (s, c) in vert if s == home})
        tot = {c: horz.get((home, c), 0.0) + vert.get((home, c), 0.0)
               for c in chas}

        lo, hi = rate * (1 - G_T_TOL), rate * (1 + G_T_TOL)
        cand = sorted((c for c in chas if lo <= tot[c] <= hi),
                      key=lambda c: abs(tot[c] - rate))
        print("  band           : %.2f .. %.2f M/s  (probe rate +/- %d %%)"
              % (lo / 1e6, hi / 1e6, int(G_T_TOL * 100)))
        print("  socket %d, AD egress inserts per second, per tile:" % home)
        print("    %-5s %10s %10s %10s   %s"
              % ("cha", "horz M/s", "vert M/s", "sum M/s", "note"))
        for c in sorted(chas, key=lambda c: -tot[c]):
            note = []
            if c == cha_x:
                note.append("CHA X (the slice under test)")
            if c == cha_y:
                note.append("CHA Y (the control slice)")
            if c in cand:
                note.append("*** CANDIDATE ***")
            print("    %-5d %10.3f %10.3f %10.3f   %s"
                  % (c, horz.get((home, c), 0.0) / 1e6,
                     vert.get((home, c), 0.0) / 1e6, tot[c] / 1e6,
                     "; ".join(note)))

        # ---- gate G-T -------------------------------------------------------
        # UNIQUE, not correct.  A second tile inside the band means the reading
        # cannot say which one is the probe's, and ds §5 says re-scan from
        # another idle core rather than pick the closer number.
        print("  G-T            : %d tile(s) in the band" % len(cand))
        if len(cand) == 1:
            t = cand[0]
            # THE RUNNER-UP EXCLUDES X AND Y ON PURPOSE.  G-T asks whether the
            # identification is UNIQUE among tiles that have no other reason to
            # be busy.  CHA X services the probe's own read and the holders'
            # RFOs, and CHA Y is the slice the storm is aimed at -- both are
            # loud by construction and neither is a candidate for "the tile
            # that injects at the probe's rate because the probe sits on it".
            # Leaving them in the pool would fail the gate on every run.
            others = [c for c in chas if c != t and c != cha_x and c != cha_y]
            runner = max((tot[c] for c in others), default=0.0)
            ok = runner < rate * G_T_RUNNER_UP
            loud = sorted(((tot[c], c) for c in chas
                           if c != t and c in (cha_x, cha_y)), reverse=True)
            print("      T_probe = %d  (%.3f M/s vs the probe's %.3f M/s, "
                  "%.1f %% off)"
                  % (t, tot[t] / 1e6, rate / 1e6,
                     100 * abs(tot[t] - rate) / rate))
            print("      runner-up (X and Y excluded) %.3f M/s = %.0f %% of the "
                  "probe rate -- %s"
                  % (runner / 1e6, 100 * runner / rate,
                     "PASS" if ok else "FAIL (must be under 50 %)"))
            for v, c in loud:
                print("      note: CHA %d reads %.3f M/s and is excluded -- it "
                      "is %s" % (c, v / 1e6,
                                 "CHA X, which services the probe's own read"
                                 if c == cha_x else
                                 "CHA Y, the slice the storm is aimed at"))
            if ok:
                print("      -> CHAX=%d  (and pick CHAY= a slice that is neither "
                      "%d nor a holder tile)" % (t, t))
            else:
                rc = 1
        else:
            print("      FAIL: G-T needs exactly one.  ds §5: check pass 37's "
                  "agent split first, then re-scan from another idle core "
                  "(VCPU=60 / 62 / 63) and record every answer.")
            rc = 1
        print("      holders sit on some of these tiles (cpus %s) and are NOT "
              "candidates; the map from cpu to tile is what this scan does not "
              "have." % SFB_INTRAC_HOLDERS)

        # ---- gate G-AB ------------------------------------------------------
        if 37 in passes:
            ag0 = slot_rate(rows, 37, 0)
            ag1 = slot_rate(rows, 37, 1)
            s0 = sum(v for (s, _), v in ag0.items() if s == home)
            s1 = sum(v for (s, _), v in ag1.items() if s == home)
            hz = sum(v for (s, _), v in horz.items() if s == home)
            print("  G-AB           : socket %d vertical AD inserts, AG0 %.3f M/s"
                  " / AG1 %.3f M/s  (horizontal %.3f M/s)"
                  % (home, s0 / 1e6, s1 / 1e6, hz / 1e6))
            if s0 <= 0 and s1 <= 0:
                print("      FAIL: both agents read zero -- the vertical umask is "
                      "wrong and pass 21 sees nothing.  STOP (ds §5).")
                rc = 1
            else:
                who = "agent 0" if s0 >= s1 else "agent 1"
                print("      PASS: the vertical egress is visible, %s carries "
                      "most of it." % who)
                if cand:
                    t = cand[0]
                    print("      on T_probe = %d: AG0 %.3f M/s, AG1 %.3f M/s"
                          % (t, ag0.get((home, t), 0.0) / 1e6,
                             ag1.get((home, t), 0.0) / 1e6))
        else:
            print("  G-AB           : pass 37 not in this run -- the vertical "
                  "reading is un-checked.")

        # ---- the CMS slot A/B (pass 35) -------------------------------------
        # Whether a CMS occupancy counts outside counter 0.  Every census group
        # spends a slot on the assumption that it does not; if slots 1 and 3
        # here agree with passes 17 and 20, the assumption is unnecessary.
        if 35 in passes and 20 in passes:
            ab_occ = slot_rate(rows, 35, 3)     # TxR_HORZ_OCCUPANCY @ slot 3
            p20_occ = slot_rate(rows, 20, 0)    # ... the same event at slot 0
            keys = [k for k in p20_occ if k[0] == home and p20_occ[k] > 0]
            if keys:
                ratios = [ab_occ.get(k, 0.0) / p20_occ[k] for k in keys]
                med = sorted(ratios)[len(ratios) // 2]
                print("  slot A/B (35)  : TxR_HORZ_OCCUPANCY at slot 3 vs slot 0, "
                      "median ratio %.3f over %d tiles" % (med, len(keys)))
                print("      %s" % ("a CMS occupancy DOES count outside counter 0"
                                    if 0.8 <= med <= 1.25 else
                                    "slot 0 only -- the census's policy stands"))
    return rc


if __name__ == "__main__":
    sys.exit(main())
