#!/usr/bin/env python3
"""
check_sfb -- read an ldir_sf_busy run directory (schema 4 or 5; 6, 7 and 8
append columns and are read the same way) and say, per
gate, how many cells failed it, plus the two tables the smoke is read from: the
per-rung probe latency, and the per-rung CHA-X counter picture.

Design doc (the methodology authority):
  doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md
    §5.3  the gates
    §7    schema 4 (v1, 97 columns) and schema 5 (v2, 103) -- both are read
          here, and the only difference this tool sees is that the axis column
          `press_owner` became `victim_owner` and six columns were appended
    §4.3 step 3  what the queue smoke must show before a campaign is spent
    §6    H1-H10, the shapes written down before the run

WHY SEPARATE FROM --strict.  --strict makes the probe exit non-zero when any
gate fired, which the campaign script branches on, but it says "0x8400" and
nothing else.  To act on a failure an operator needs WHICH gate, on WHICH
cells, and by how much.

THE TWO THINGS THIS TOOL WILL NOT DO.

1. It does not decide H1-H10.  Those are read off the FIGURE, against
   shapes the design doc wrote down in advance, and a script that printed
   "H2: PASS" would be deciding a scientific question with a threshold
   nobody agreed to.  What it does print is the material: the per-rung
   delta_p50 and the reject/insert ratios, side by side, so the reading is
   quick and the judgement stays human.
2. It does not divide a pass-2/3/4 counter by a pass-1 count from a
   DIFFERENT (rep, rung, cha_rel).  The probe already publishes each row's
   ratios using its own triple's pass-1 denominator, and leaves them EMPTY
   when pass 1 did not run.  Re-deriving them here from whatever pass-1 row
   happened to be nearby would silently mix trials -- exactly what the
   interleaved cell order exists to prevent.

Usage:
  python3 check_sfb.py <run-dir> [<run-dir> ...]

Exit code: 0 if every gate passed in every directory, 1 otherwise.  TWO
EXCEPTIONS, and both are the ds's (§5.3 G2, amended 2026-08-23; §5.3 G15, v2):
a holder-late gate voids its own cell -- extract_sfb.py already drops it -- and
counts against a run-level RATE cap instead of failing the run on the first
occurrence.
"""

import csv
import json
import os
import sys

# gate_flags bit -> (name, meaning).  Mirrors hi_plan.h's bits plus hi_sfb.h's.
# A bit added there and not here prints as "bit 0x...." rather than vanishing.
GATES = [
    (0x000008, "FEW_SAMPLES",     "samples < --min-samples, or the buffer filled"),
    (0x000040, "NO_RECOVERY",     "recovery p50 left the band around solo"),
    (0x000100, "PARK_TIMEOUT",    "a pool did not park; its counters are suspect"),
    (0x000200, "G1 NO_FORWARD",   "fwd/hop below 0.80: the probe was not reading another core's L2"),
    (0x000400, "G2 HOLDER_LATE",  "the probe entered a ring block the holders had not swept"),
    (0x000800, "G3 PAIR_RATE",    "pressure OVER 1.05 x target -- the pacer, not a ceiling"),
    (0x001000, "PAIR_TORN",       "a pair consumer read a buffer being written"),
    (0x020000, "G7 PURITY",       "a list's sampled purity fell below 0.99"),
    (0x040000, "G11 MAP",         "the address map was not usable"),
    (0x080000, "G8 DIFF",         "a `diff` control moved CHA X, or its pressure missed CHA Y -- if CHA X moved, suspect ANOTHER TENANT on the box before the mechanism (see hi_sfb.h)"),
    # G14 (ds §5.3, v2) REUSES G9's bit: both say "the pressure did not do
    # what its name says", and which half fired is read off the line -- on an
    # `alloc.dev(*)` line it is G14 (PRQ insert per device op outside its
    # window, or SF_EVICTION per op below 0.5), everywhere else it is G9.  A
    # cell that trips G14 also has `press_release` written as `victim?`, which
    # is the one place the two are distinguishable in the CSV.
    (0x100000, "G9/G14 PRESS_SELF", "the pressure did not do what its name says "
                                    "(on an alloc.dev line this is G14: the device"
                                    " victim did not witness itself)"),
    (0x200000, "G10 CONC",        "CHA X's insert rate is not pool + baseline: the pressure did not concentrate"),
    (0x400000, "G12 WALK",        "a device walker shadow comparison failed"),
    (0x800000, "G13 SAMPLES",     "the sample sink was not armed, or it dropped records"),
    # G15 (ds §5.3, v2) is G2's rule applied to the SECOND holder pool, the one
    # that writes the `fwd.dev` arena ahead of the device's port-0 cursor.  Same
    # criterion (`press_holder_late_blocks == 0`), same response: void the cell,
    # be fatal on the rate -- see CELL_VOID below.
    (0x1000000, "G15 PRESS_HOLDER", "the device entered an arena block the pressure "
                                    "holder had not written to M yet"),
    # G-M1 and G-M2 (mixture-line ds §5.2) share one bit: both say the cell's
    # x coordinate, or its mixture, is not the one the ladder asked for, so
    # the additive prediction would be evaluated in the wrong place.  Which
    # half fired is in the cell log's `G-M1/G-M2:` line, and the two achieved
    # rates are in the CSV (press_bytes_per_s_host / _dev).
    (0x10000000, "G-M1/G-M2 MIX_RATE", "a mixture half missed its commanded rate, "
                                       "or the two did not come out in the "
                                       "commanded proportion (one generator "
                                       "throttling the other)"),
    # G-R3 (mixture-resident ds §5.2).  The resident line has no commanded
    # device rate to miss, so the only rate that must hold still is the host
    # pool's -- and it must hold across the ARMS, because every reading here
    # is one arm minus another at the same rung.
    (0x20000000, "G-R3 MIX_HOST", "the host pool delivered a different rate on "
                                  "this arm than on the same rung's host_only "
                                  "arm, so the two sit at different x and "
                                  "their difference is not a mechanism"),
]
# G-R1 / G-R2 (mixture-resident ds §5.2) reuse G22's RESIDENT bit: all three
# say "the device's own t_op is not what this arm's construction requires".
# Which one fired is in the cell log's `G-R1:` / `G-R2:` / `G22` line.
# ds §5.3 G3: UNDER-delivery is a ladder endpoint (the generator hit a physical
# ceiling and the x axis is the ACHIEVED rate), not a failure.  It is the one
# bit --strict itself forgives (HI_SFB_GATE_FORGIVEN in hi_sfb.h), and this tool
# forgives the same one.  Keep the two in step, and keep the list at one: a gate
# that fires without stopping anything is a gate nobody reads.
FORGIVEN = 0x000002       # HI_GATE_SATURATED

# ds §5.3 G2, amended 2026-08-23 (HI_SFB_GATE_CELL_VOID in hi_sfb.h).  G2's
# criterion is unchanged -- `holder_late_blocks == 0`, and a cell that trips it
# is dropped by extract_sfb.py's GATE_REFUSE and named in provenance.json.
# What changed is the RESPONSE: the bit is tested at ~43000 ring-block
# boundaries per cell, so it VOIDS ITS OWN CELL and is fatal only by RATE.
# Measured on this box: healthy 0-2.3e-5 of boundaries, starved 9.6e-1 -- four
# and a half orders apart, and the starved population also shows in G1
# (fwd/hop 0.94 against 1.008).  Keep this number in step with the probe's.
CELL_VOID   = 0x000400    # HI_GATE_HOLDER_LATE          (G2)
# ds §5.3 G15 (v2): the `fwd.dev` pressure holder, judged block by block against
# the device's port-0 cursor.  Same rule, same reason, so the same response --
# HI_SFB_GATE_CELL_VOID in hi_sfb.h holds both bits.
CELL_VOID_PRESS_HOLDER = 0x1000000   # HI_SFB_GATE_PRESS_HOLDER  (G15)
VOID_BY_RATE = CELL_VOID | CELL_VOID_PRESS_HOLDER
G2_MAX_FRAC = 0.05

PURITY_MIN = 0.99

# See the canary block in check_one().  The clean floor is 0.0019-0.0029,
# measured across BOTH generators and three runs; contaminated runs read 0.08
# (mild) to 18.2 (gross).  0.05 sits ~17x above the floor.
TENANT_REJ_MAX = 0.05


def fnum(s, default=float("nan")):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default


def load(run_dir):
    csv_path = os.path.join(run_dir, "result.csv")
    if not os.path.exists(csv_path):
        raise SystemExit(f"{run_dir}: no result.csv")
    with open(csv_path, newline="") as f:
        rows = list(csv.DictReader(f))
    man = {}
    mpath = os.path.join(run_dir, "manifest.json")
    if os.path.exists(mpath):
        with open(mpath) as f:
            man = json.load(f)
    return rows, man


def check_one(run_dir):
    rows, man = load(run_dir)
    if not rows:
        print(f"{run_dir}: result.csv has no rows")
        return 1
    schema = rows[0].get("schema_version")
    if schema not in ("4", "5", "6", "7", "8", "9"):
        print(f"{run_dir}: schema_version {schema}, none of 4/5/6/7/8/9 -- this is "
              f"not an ldir_sf_busy run (use check_ldir.py for schema 3)")
        return 1

    # The axis column is `press_owner` on schema 4 and `victim_owner` on schema
    # 5 (ds §7).  Read whichever is there rather than mapping v1's three values
    # onto v2's pair: this tool prints the line's name, it does not join runs,
    # and extract_sfb.py is where the 4 -> 5 mapping belongs.
    r0 = rows[0]
    owner = r0.get("victim_owner") or r0.get("press_owner") or "?"
    site = r0.get("press_site") or ""
    rel = r0.get("press_release") or ""
    hint = r0.get("press_hint") or ""
    # v2.1's pin construction (ds §14): P is what separates the victim line
    # from its pinfit twin, so it belongs in the line's printed name -- two
    # runs that differ only in P are two different cells, not one repeated.
    pinw = r0.get("pin_ways") or ""
    ping = r0.get("pin_gib_s") or ""
    line = (f'{r0["row"]}  {r0["press_sf"]}.{owner}'
            + (f':{rel}' if rel else "")
            + (f'  site={site}' if site else "")
            + (f'  hint={hint}' if hint else "")
            + (f'  pin={pinw}ways@{ping}GiB/s' if pinw else "")
            + f'  CHA X={r0["cha_x"]} Y={r0["cha_y"]}  (schema {schema})')
    print(f"\n=== {run_dir} ===")
    print(f"    {line}   ({len(rows)} cells)")

    # --- the run-level facts the artifact must be able to prove ------------
    bad = 0
    if man:
        # `sample_capture` is a STRING written by exp_init: "on", or
        # "off:disk-low" / "off:arm-failed" / ... naming the reason.  An older
        # run may carry an int under the colliding `samples` key, which
        # run_samples.py reports as "unknown:key-collision" -- anything but
        # "on" means the sample-level quantiles are not there.
        armed = man.get("sample_capture")
        dropped = man.get("samples_dropped", 0)
        if armed != "on" or dropped:
            # G13: the figure's p25/p75 are SAMPLE-level quantiles and have no
            # substitute -- extract_sfb.py refuses such a run outright.
            print(f"    G13: sample_capture={armed} samples_dropped={dropped}"
                  f"  -- extract_sfb.py will REFUSE this run")
            bad += 1
        if man.get("uncore_pinned") is not True:
            # TOR occupancy is counted in uncore cycles; an unpinned uncore
            # floats 0.8-2.3 GHz and moves the `same` minus `diff` difference
            # that is one of the two primary signals.
            print("    uncore_pinned=false -- the TOR-occupancy columns are "
                  "not comparable between cells, let alone between runs")
            bad += 1
        pur = man.get("list_purity_min")
        if pur is not None and pur < PURITY_MIN:
            print(f"    G7: the worst list's purity was {pur:.4f} (< {PURITY_MIN}) "
                  f"-- the enumeration and the machine disagree")
            bad += 1
        print(f"    map={man.get('walk_map')}  hammer_cpu={man.get('hammer_cpu')}"
              f"  ring={man.get('ring_lines')}x{man.get('ring_block')}"
              f"  purity={pur}  calib={man.get('list_calib_s')}s")

    # --- per-gate cell counts ---------------------------------------------
    print("    gate                     cells")
    any_gate = 0
    for bit, name, why in GATES:
        n = sum(1 for r in rows if int(r["gate_flags"] or 0) & bit)
        if n:
            print(f"    {name:<24} {n:5d}   {why}")
            any_gate += n
            # G2 and G15 void their own cell; only the RATE is fatal (see
            # CELL_VOID / VOID_BY_RATE).
            if bit & VOID_BY_RATE:
                cap = int(G2_MAX_FRAC * len(rows))
                over = n > cap
                print(f"    {'':<24} {'':>5}   -> {n} cell{'s' if n != 1 else ''} DROPPED "
                      f"({100.0 * n / len(rows):.2f} % of the run, cap "
                      f"{100 * G2_MAX_FRAC:.0f} % = {cap} cells)"
                      f"{'  ** OVER THE CAP: holder starvation **' if over else ''}")
                if over:
                    bad += 1
            else:
                bad += 1
    nsat = sum(1 for r in rows if int(r["gate_flags"] or 0) & FORGIVEN)
    if nsat:
        print(f"    {'SATURATED (forgiven)':<24} {nsat:5d}   the generator hit a "
              f"ceiling; the x axis is the achieved rate")
    unknown = 0
    known = FORGIVEN | sum(b for b, _, _ in GATES)
    for r in rows:
        rest = int(r["gate_flags"] or 0) & ~known
        if rest:
            unknown |= rest
    if unknown:
        print(f"    UNKNOWN BITS 0x{unknown:x} -- a gate was added to the probe "
              f"and not to this table")
        bad += 1
    if not any_gate and not unknown:
        print("    (every gate passed)")

    # --- the contamination canary -----------------------------------------
    # On a `diff` cell the pressure is at CHA Y, so CHA X carries the probe and
    # its holder and NOTHING ELSE.  Its reject ratio must be flat and tiny at
    # every rung.  Measured clean floor: 0.0019-0.0020, unchanged from rung 0
    # to the top of the alloc ladder.  The contaminated run of 2026-08-23 read
    # 0.114 AT RUNG 0 -- with the pressure parked, before the experiment did
    # anything -- and 18.2 at the top.  Nothing else in that run looked wrong:
    # same p50 to 2 %, same achieved bandwidth, purity 1.0000, CHA Y tracking
    # the pool 1:1.  So this is worth its own line even when every gate passed.
    #
    # The threshold sits ~17x above the measured floor and ~50x below the worst
    # clean `same` cell, so it cannot fire on the pressure doing its job.
    #
    # It works on stored runs too, which is how the 2026-08-22 23:25 smoke was
    # found to be mildly contaminated (0.081) four minutes before a campaign
    # that was clean (0.0021) on the SAME row and generator.
    diff_rej = [(fnum(r["press_target_gib_s"]), fnum(r["chaX_rej_per_ins"]))
                for r in rows
                if r["cha_rel"] == "diff" and r["pmon_pass"] == "1"]
    diff_rej = [(u, v) for u, v in diff_rej if v == v]        # drop NaN
    hot = [(u, v) for u, v in diff_rej if v > TENANT_REJ_MAX]
    if hot:
        worst = max(hot, key=lambda t: t[1])
        print(f"    ANOTHER TENANT? chaX_rej_per_ins on a `diff` cell is "
              f"{worst[1]:.3f} at rung {worst[0]:g} ({len(hot)} of "
              f"{len(diff_rej)} cells over {TENANT_REJ_MAX}).")
        print(f"      CHA X should carry only the probe and its holder there; "
              f"the measured clean value is ~0.002 at EVERY rung.")
        print(f"      Check rung 0 first -- if it is high with the pressure "
              f"parked, the run was not alone on the box and its counters are "
              f"not yours.  RUNBOOK.md section 9.")
        bad += 1
    elif diff_rej:
        print(f"    tenant canary ok: chaX_rej_per_ins on `diff` peaks at "
              f"{max(v for _, v in diff_rej):.4f} (clean is ~0.002)")

    # --- the smoke's two tables -------------------------------------------
    rels = sorted({r["cha_rel"] for r in rows})
    # `unpaced` is target = -1 and it is the HIGHEST rung, not the lowest:
    # ordering it numerically would put the ladder's top at the top of the
    # table.  extract_sfb.py ranks it the same way.
    rungs = sorted({fnum(r["press_target_gib_s"]) for r in rows},
                   key=lambda u: (u < 0, u))

    print("\n    probe latency (median co_p50 over reps; delta = co - solo)")
    print("    rung        " + "".join(f"{('p50 ' + e):>14}" for e in rels)
          + "".join(f"{('delta ' + e):>14}" for e in rels))
    for u in rungs:
        cells = [r for r in rows if fnum(r["press_target_gib_s"]) == u]
        line = f"    {u:>8.2f}    "
        for e in rels:
            vals = sorted(fnum(r["co_p50_ns"]) for r in cells if r["cha_rel"] == e)
            line += f"{(vals[len(vals)//2] if vals else float('nan')):>14.1f}"
        for e in rels:
            vals = sorted(fnum(r["delta_p50_ns"]) for r in cells if r["cha_rel"] == e)
            line += f"{(vals[len(vals)//2] if vals else float('nan')):>14.1f}"
        print(line)

    print("\n    CHA X, pass by pass (median over reps; ins/s from the witness "
          "pass where there is one; blank = that pass did "
          "not run at this rung)")
    print(f"    {'rung':>8} {'rel':>8} {'bw GiB/s':>10} {'ins/s':>12} "
          f"{'rej/ins':>10} {'occ/ins':>9} {'SF rej':>10} {'way rej':>10} "
          f"{'credit':>10} {'sf_evict/s':>12} {'sf_hit/ins':>10}")
    for u in rungs:
        for e in rels:
            cells = [r for r in rows
                     if fnum(r["press_target_gib_s"]) == u and r["cha_rel"] == e]
            if not cells:
                continue

            # chaX_ins_per_s / chaY_ins_per_s are filled by pass 1 AND, on a
            # line whose pressure arrives on the other ingress queue, by pass
            # 5 -- and the two count different traffic (pass 1 the probe and
            # its holder, pass 5 the pressure).  Where pass 5 exists it is the
            # WITNESS, so take those two columns from it alone; everything
            # else keeps the plain median (pass 5 leaves the other columns
            # empty by construction).  gate_witness_queue.md §8.
            witness = [r for r in cells if r.get("pmon_pass") == "5"]
            # ON A MIXTURE LINE PASS 5 IS NOT THE WITNESS, IT IS THE BLIND
            # SPOT (mixture-line ds §10 item 5).  It counts PRQ, and port 0
            # under TGEN_MODE_PRESSURE puts no insert there, so taking these
            # two columns from it would print a flat 0 for a CHA that is doing
            # 55 M inserts/s of the host half's traffic.  Pass 1 -- the
            # cold-read pool's own IRQ -- is the half that G10 judges here, so
            # it is the half this table shows.
            if any(r.get("victim_owner") == "mix" for r in cells):
                witness = []

            def med(col):
                src = (witness if witness and col in ("chaX_ins_per_s",
                                                      "chaY_ins_per_s")
                       else cells)
                vals = sorted(fnum(r[col]) for r in src
                              if r.get(col) not in (None, ""))
                return vals[len(vals) // 2] if vals else float("nan")

            def fmt(x, w, p):
                return " " * (w - 1) + "-" if x != x else f"{x:>{w}.{p}f}"

            print(f"    {u:>8.2f} {e:>8} "
                  f"{fmt(med('press_achieved_gib_s'), 10, 2)} "
                  f"{fmt(med('chaX_ins_per_s'), 12, 0)} "
                  f"{fmt(med('chaX_rej_per_ins'), 10, 5)} "
                  f"{fmt(med('chaX_occ_per_ins'), 9, 1)} "
                  f"{fmt(med('rej_sf_victim_per_ins'), 10, 5)} "
                  f"{fmt(med('rej_way_per_ins'), 10, 5)} "
                  f"{fmt(med('rd_no_credit_per_ins'), 10, 5)} "
                  f"{fmt(med('sf_evict_per_s'), 12, 0)} "
                  f"{fmt(med('sf_hit_per_ins'), 10, 3)}")

    # --- THE MIXTURE LINE'S DELIVERY, per rung (mixture-line ds §5.2) -----
    # The premise the whole additive comparison rests on: each half ran at the
    # rate it was told to, and the two came out in the proportion r.  It is a
    # gate in the probe, but a gate the operator has to be able to SEE -- a
    # line where the device half quietly saturates while the host pool takes
    # up the slack lands on the right total x with the wrong mixture, and
    # nothing else in this report would say so.
    # --- THE RESIDENT LINE'S ARMS, per rung (mixture-resident ds §5.3) ----
    # The whole reading of this line, in one table: what the bystander paid on
    # each arm, whether the device was where its arm says it should be, and
    # how large its share of the victims got.  The `resident` and `nonres`
    # columns are the two RELEASES -- back-invalidation and CleanEvict -- at
    # the same host load, which is the comparison the line exists for.
    armed = [r for r in rows if r.get("mix_arm")]
    if armed:
        print("\n  mixture-resident arms (ds §5.3): bystander p50 and the "
              "device's own state, arm by arm")
        print(f"    {'rung':>6} {'rel':>6} {'arm':>10} {'co_p50':>9} "
              f"{'d_p50':>8} {'t_op':>8} {'miss':>7} {'f_dev_lb':>9} "
              f"{'sf_evict/s':>12} {'host GB/s':>10}")
        for u in rungs:
            for e in rels:
                base = None
                for a in ("host_only", "resident", "nonres"):
                    cells = [r for r in armed
                             if fnum(r["press_target_gib_s"]) == u
                             and r["cha_rel"] == e and r.get("mix_arm") == a]
                    if not cells:
                        continue
                    # co_p50 is a per-cell reading and every pass measures it,
                    # so the arm's value is the MEDIAN over its cells -- one
                    # pass's cell is one trial, not the answer.
                    p50s = sorted(x for x in (fnum(c.get("co_p50_ns"))
                                              for c in cells) if x == x)
                    p50 = p50s[len(p50s) // 2] if p50s else float("nan")
                    if a == "host_only":
                        base = p50
                    d = (p50 - base) if (base == base and p50 == p50) else float("nan")
                    # MEDIAN OVER THE ARM'S CELLS, not the first one: with 3
                    # reps x 3 passes an arm has up to 9 cells at a rung, and
                    # one of them is a trial, not the answer.  Empty cells are
                    # dropped rather than counted as 0 -- a pass that did not
                    # measure a quantity has no vote on it.
                    def med(key):
                        vs = sorted(x for x in (fnum(c.get(key)) for c in cells)
                                    if x == x)
                        return vs[len(vs) // 2] if vs else float("nan")
                    top, mf = med("dev_t_op_ns"), med("dev_miss_frac")
                    flb, sfe = med("f_dev_lb"), med("sf_evict_per_s")
                    bh = med("press_bytes_per_s_host")
                    def f(v, fmt):
                        return "-" if v != v else format(v, fmt)
                    print(f"    {u:>6.2f} {e:>6} {a:>10} {f(p50,'.1f'):>9} "
                          f"{f(d,'+.1f'):>8} {f(top,'.0f'):>8} "
                          f"{f(mf,'.3f'):>7} {f(flb,'.4f'):>9} "
                          f"{f(sfe,'.3e'):>12} "
                          f"{f(bh/1e9 if bh == bh else bh,'.2f'):>10}")
        print("    (d_p50 = this arm minus host_only at the SAME rung -- the "
              "line's reading.  t_op is the device's closed-loop ns/op: "
              "resident must be ~t_hit at rung 0 (G-R1) and nonres must be "
              "in the thrash region everywhere (G-R2).)")

    mixed = [r for r in rows if r.get("victim_owner") == "mix"
             and not r.get("mix_arm")]
    if mixed:
        print("\n  mixture delivery (ds §5.2 G-M1/G-M2): each half against "
              "its command, and the achieved r")
        print(f"    {'rung':>8} {'rel':>8} {'host GiB/s':>18} "
              f"{'dev Mop/s':>18} {'r_achieved':>11}")
        for u in rungs:
            for e in rels:
                cells = [r for r in mixed
                         if fnum(r["press_target_gib_s"]) == u
                         and r["cha_rel"] == e]
                if not cells:
                    continue
                c = cells[0]
                bh = fnum(c.get("press_bytes_per_s_host"))
                bd = fnum(c.get("press_bytes_per_s_dev"))
                got_h = bh / (1024.0 ** 3) if bh == bh else float("nan")
                got_d = bd / 64.0 / 1e6 if bd == bd else float("nan")
                want_h = fnum(c.get("mix_host_gib_s"))
                want_d = fnum(c.get("mix_dev_mops"))
                tot = (bh if bh == bh else 0.0) + (bd if bd == bd else 0.0)
                r_ach = (bd / tot) if (bd == bd and tot > 0) else float("nan")
                def pair(got, want):
                    g = "-" if got != got else f"{got:.3f}"
                    w = "-" if want != want else f"{want:.3f}"
                    return f"{g} / {w}"
                print(f"    {u:>8.2f} {e:>8} {pair(got_h, want_h):>18} "
                      f"{pair(got_d, want_d):>18} "
                      f"{'-' if r_ach != r_ach else f'{r_ach:.4f}':>11}")
        print("    (achieved / commanded.  ds §5.2 wants each within +-5 % and "
              "r within +-0.05; the parked rung is not judged)")

    # --- the one reading that IS mechanical -------------------------------
    # ds §6's H2/H8 hinge on whether the SF-attributed reject ratio is zero or
    # not.  That is a fact about the CSV, not a judgement, so it is stated --
    # and it is stated as a MEASUREMENT with its own number, never as
    # "H2 holds".
    sf_rej = [fnum(r["rej_sf_victim_per_ins"]) for r in rows
              if r.get("rej_sf_victim_per_ins")]
    way_rej = [fnum(r["rej_way_per_ins"]) for r in rows
               if r.get("rej_way_per_ins")]
    if sf_rej or way_rej:
        print(f"\n    SF-attributed rejects, worst cell: SF_VICTIM "
              f"{max(sf_rej or [0]):.6f}/insert, LLC_OR_SF_WAY "
              f"{max(way_rej or [0]):.6f}/insert")
        print("    (ds §6: H2/H8 are read off the FIGURE against these; this "
              "line is the material, not the verdict)")
    else:
        print("\n    no pass-2 rows in this directory: the SF attribution "
              "column is empty and no conclusion about the snoop filter can "
              "be drawn from it")

    # G16' (ring-shrink ds §4): only fires on a device row that recorded a
    # ring size, so every host row and every pre-v2.7 run prints nothing.
    bad |= check_ring(run_dir, man, rows)

    return 1 if bad else 0


# ---- G16', the ring-shrink ds's self-witness (v2.7 §4) ---------------------
#
# The device rows move from a 2^13 probe ring to 2^10 so the ring FITS inside
# the DCOH: at 2^13 every RdShared pays a serial CleanEvict first and the
# line's base carries an extra link round trip.  Three readings say it worked,
# and they fail in different ways, which is why there are three:
#
#   -a  PRQ inserts per device op fall from ~2 to ~1.  The DIRECT witness --
#       one D2H request per op instead of a request plus an eviction.
#   -b  the `c` row's rung-0 base falls to the single-op sweep value.  The
#       CONSEQUENCE, and the reason the geometry was changed at all.
#   -c  the walker family projected onto the DCOH's bucket bits has at most W
#       lines per bucket.  ARITHMETIC, and a necessary condition for -a: a
#       family that cannot fit will keep evicting however small the ring is.
#
# -c needs no run at all, which is the point -- it is checkable before rig time
# is spent, and on the 2026-08-26 basis it gives max 16 per bucket at 2^13
# (over by 4x, the defect), 4 at 2^11 (exactly W, which the ds refuses) and
# 2 at 2^10.

DCOH_GEOMETRY = "log/dcoh_geometry/geom_20260825_161026/geometry.json"


def ring_bucket_hist(walk_file, k, geometry=DCOH_GEOMETRY, hint="shared"):
    """G16'-c: how many ring lines land in the fullest DCOH bucket.

    The ring is not enumerated anywhere -- `walk_ring_p1.txt` records the
    walker FAMILY as a base plus pivot vectors, and the 2^k ring is
    base XOR (any subset of the first k vectors).  So this expands the family
    exactly rather than sampling it.

    Returns (max_per_bucket, n_buckets, W) or None when either input is
    missing.
    """
    try:
        lines = open(walk_file).read().splitlines()
        geo = json.load(open(geometry))[hint]
    except (OSError, KeyError, ValueError):
        return None
    if not lines or not lines[0].startswith("base "):
        return None
    head = lines[0].split()
    base = int(head[1], 16)
    kv = [int(l.split()[1], 16) for l in lines[1:] if l.startswith("K")]
    if k > len(kv):
        return None
    bits, W = geo["bucket_bits"], geo["W"]
    hist = {}
    for mask in range(1 << k):
        pa = base
        for i in range(k):
            if mask >> i & 1:
                pa ^= kv[i]
        b = 0
        for i, bit in enumerate(bits):
            if pa >> bit & 1:
                b |= 1 << i
        hist[b] = hist.get(b, 0) + 1
    return max(hist.values()), len(hist), W


def check_ring(run_dir, man, rows=None):
    """G16'-a and -c for one run.  Returns 0 when both pass or neither
    applies; prints what it read either way."""
    ring = man.get("ring_lines")
    if not ring:
        return 0                        # not a device row, or a pre-v2.7 run
    k = int(ring).bit_length() - 1
    bad = 0
    # G16'-a: PRQ inserts per device op.  ~2 means every RdShared still pays a
    # CleanEvict first (the r13 fingerprint); ~1 means the ring now fits.
    # RECORDED, not judged, unless the ring is small enough that it should
    # have fitted -- at 2^13 a 2 is the expected reading, not a failure.
    row_name = str(man.get("row") or "")
    if rows and row_name.startswith("sfb_interCD") \
            and not any(r.get("chaXreq_ins_per_s") for r in rows):
        # On interCD the device enters socket 1's CHA X' on the PRQ and reaches
        # home over UPI on the RRQ, so CHA X's own ingress count is the RRQ's.
        # Dividing THAT by the op rate gives ~1 at any ring size -- a number in
        # the right shape, off the wrong counter, and indistinguishable from a
        # pass.  The ds (§4 G16'-a) says this row needs a cell run with
        # `--ingress-side req`; without one the gate does not apply.
        print("  G16'-a: NOT CHECKED on an interCD row without a "
              "requester-side cell (--ingress-side req) -- CHA X counts the "
              "RRQ here, not the device's PRQ")
        rows = None
    if rows:
        # WHICH CHA COUNTS THE DEVICE'S REQUESTS DEPENDS ON THE ROW.  On
        # `interD_*` home and the device share a socket and the requests
        # arrive at CHA X on the PRQ; on `interCD_*` they enter socket 1's
        # CHA X' and reach home over UPI on the RRQ, so X sees ~20 PRQ
        # inserts a second and the count that matters is X's requester-side
        # twin (ring-shrink ds §4 G16'-a).
        per = []
        for r in rows:
            if (r.get("press_target_gib_s") or "") not in ("0", "0.000", "0.0"):
                continue
            # THE DENOMINATOR IS THE PROBE'S OP RATE, not `dev_ops_per_s`:
            # that column is the port-0 PRESSURE's rate and is EMPTY at rung 0,
            # which is the only rung this gate reads.  The probe's rate is
            # 1 / co_p50, the ops whose PRQ inserts are being counted.
            try:
                p50 = float(r.get("co_p50_ns") or 0.0)
                xreq = float(r.get("chaXreq_ins_per_s") or 0.0)
                x = float(r.get("chaX_ins_per_s") or 0.0)
            except ValueError:
                continue
            ops = 1e9 / p50 if p50 > 0.0 else 0.0
            ins = xreq if xreq > x else x
            if ops > 0.0 and ins > 0.0:
                per.append(ins / ops)
        if per:
            med = sorted(per)[len(per) // 2]
            want = "1" if int(ring) <= 2048 else "2"
            ok = (0.85 <= med <= 1.15) if int(ring) <= 2048 else True
            print(f"  G16'-a PRQ inserts per device op at rung 0: {med:.3f} "
                  f"(expect ~{want} at ring 2^{k}) -> {'ok' if ok else 'FAIL'}")
            if not ok:
                bad = 1
    hist = ring_bucket_hist(
        os.path.join(run_dir, "raw", "walk_ring_p1.txt"), k)
    if hist is None:
        print("  G16'-c: no walker basis or geometry -- NOT CHECKED")
    else:
        mx, nb, W = hist
        ok = mx <= W
        verdict = "ok" if ok else "OVER by %.1fx" % (mx / W)
        print(f"  G16'-c ring 2^{k} family: {nb} DCOH buckets, max {mx} lines "
              f"per bucket against W={W} -> {verdict}")
        if not ok and int(ring) <= 2048:
            # Over-subscribed at a ring the ds expects to fit: that is the
            # family's uniformity, not the ring's size, and shrinking further
            # is the ds's answer (§10 item 1) rather than a re-run.
            print("           the family is NOT uniform at this size -- "
                  "ring-shrink ds §10 item 1: try the next power of two down")
            bad = 1
    return bad


def main(argv):
    if len(argv) < 2:
        raise SystemExit(__doc__)
    rc = 0
    for d in argv[1:]:
        rc |= check_one(d)
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
