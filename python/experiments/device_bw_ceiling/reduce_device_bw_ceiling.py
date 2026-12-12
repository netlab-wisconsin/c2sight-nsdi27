#!/usr/bin/env python3
"""Reduce a `device_bw_ceiling` run to the ceiling table and the two verdicts.

Design spec:   doc/specs/2026-09-01-device-bw-ceiling-ds.zh.md (the authority)
Results owner: doc/opened_issues/device_bw_ceiling/README.md

WHAT A CEILING IS HERE (ds §2). Walk the ladder upward. The ceiling is the
achieved rate at the first rung the path could not serve -- `achieved/rung <
0.95` -- confirmed by the NEXT rung up moving the achieved rate by less than
3 %. Two rungs, not one: a single rung falling short of its cap can be a
pacer artifact, while a rung that falls short AND is not beaten by a larger
offered load is a plateau.

    kind=ceiling  the knee was observed. The number is the ceiling.
    kind=bound    every paced rung was served, so the path never saturated
                  inside the ladder. The number is a LOWER BOUND, and saying
                  otherwise would turn "we ran out of offered load" into a
                  property of the device.

WHAT THE TWO WITNESSES SAY AT THAT POINT.

    stall_frac ~ 0     the GENERATOR ran out of issue slots. The ceiling is
                       ours, not the path's, and a faster generator moves it.
    stall_frac > 0.05  something downstream refused. The ceiling is the path's.

    link_util >= 0.93  the CXL link is full. No faster generator helps, because
                       the flits have nowhere to go.
    link_util <= 0.85  the link has room. Whatever caps the row sits above it.
    in between         undecidable from this instrument, and the report says so
                       rather than rounding toward the convenient answer.

THE MIXED ROW NEEDS ITS OWN DISCRIMINATOR. `mix_nc` runs port 1 reading and
port 0 writing, and the batch retires only when BOTH engines finish their half
of the task, so a port that finishes early idles. Its FIRE count is unchanged
and its STALL count stays 0, but its rate over BAT_CYCLES falls -- which looks
exactly like interference. So a mixed port's shortfall against solo is only
called interference when its stall fraction is up too.

MEDIAN, NOT MEAN, across repetitions. The campaign runs 3 reps precisely so a
single perturbed cell cannot move a ceiling, and a mean lets it.
"""

import argparse
import csv
import json
import os
import statistics
import sys

CAP_FRAC = 0.95        # achieved/rung below this = the pacer outran the path
FLAT_FRAC = 0.03       # and the next rung moves it by less than this = plateau
STALL_FLOOR = 0.05     # above this, the stall is downstream backpressure
UTIL_FULL = 0.93       # link_util at or above this = the link is the co-limit
UTIL_ROOM = 0.85       # at or below this = the link has room to spare

NUMERIC = ("rung_mops", "rep", "loops", "hw_s", "wall_s", "achieved_mops",
           "gbps", "ach_over_cap", "p1_mops", "p0_mops", "link_util_tx",
           "link_util_rx", "flits_per_op_tx", "flits_per_op_rx",
           "bstat_p1_ar_stall_frac", "bstat_p1_aw_stall_frac",
           "bstat_p0_ar_stall_frac", "bstat_p0_aw_stall_frac",
           "txc_valid", "txc_nohdr", "rxc_valid", "rxc_nohdr",
           "completed_ops", "cm_clockticks", "perf_wall_s")


# ------------------------------------------------------------------ #
# pure                                                                #
# ------------------------------------------------------------------ #

def load(path):
    rows = []
    with open(path) as f:
        for r in csv.DictReader(f):
            for k in NUMERIC:
                if k in r:
                    try:
                        r[k] = float(r[k]) if r[k] != "" else 0.0
                    except ValueError:
                        r[k] = 0.0
            rows.append(r)
    return rows


def med(vals):
    vals = [v for v in vals if v is not None]
    return statistics.median(vals) if vals else 0.0


def rung_table(rows):
    """{rung -> the median of every PASSING repetition at that rung}.

    A gated cell is dropped, not averaged in: a row that failed G_CLK has flit
    columns of zero and would drag a link_util toward 0 with no other sign.
    G_CAP is the one exception -- it fires exactly on the rungs above the knee,
    which are the rungs the ceiling is read from.
    """
    out = {}
    for r in rows:
        gates = [g for g in r["gate"].split("+") if g and g != "G_CAP"]
        if gates:
            continue
        out.setdefault(r["rung_mops"], []).append(r)
    return {k: v for k, v in sorted(out.items(), key=lambda kv: (kv[0] == 0,
                                                                kv[0]))}


def ceiling_of(rows):
    """The ceiling (or bound) for one (row, op) group. Pure.

    Returns a dict, or None when nothing usable survived the gates.
    """
    table = rung_table(rows)
    if not table:
        return None
    rungs = list(table.keys())                 # paced ascending, then unpaced
    ach = {r: med([c["achieved_mops"] for c in table[r]]) for r in rungs}

    kind, knee = "bound", None
    paced = [r for r in rungs if r > 0]
    for i, r in enumerate(paced):
        if ach[r] >= CAP_FRAC * r:
            continue
        # It fell short of its cap. Confirm with the next offered load up --
        # the unpaced rung counts as "the next one up" when it is the last.
        nxt = paced[i + 1] if i + 1 < len(paced) else (0 if 0 in rungs else None)
        if nxt is None:
            continue
        base = max(ach[r], 1e-9)
        if abs(ach[nxt] - ach[r]) / base < FLAT_FRAC:
            kind, knee = "ceiling", r
            break

    # A ladder can saturate without any rung falling short of its cap: the
    # pacer's top rung is 796 Mops/s and the interface ceiling is also ~796, so
    # every rung is served right up to the end. Removing the cap entirely and
    # NOT going faster is the same evidence a knee would have been -- the
    # ladder simply ran out of range before the path did.
    #
    # That is a third verdict, not a fourth: `bound_flat` still means "no knee
    # was pinned to a rung", so it must not be read as `ceiling`. It only says
    # the plateau is real rather than an artifact of the ladder's top.
    if kind == "bound" and 0 in rungs and paced:
        top = max(paced)
        if ach[top] > 0 and abs(ach[0] - ach[top]) / ach[top] < FLAT_FRAC:
            kind = "bound_flat"

    # EVERY WITNESS COMES FROM THE UNPACED CELL, and the headline rate with
    # them. Two measured reasons, both of which would otherwise be read as
    # properties of the path:
    #
    #   `stall_frac` is DILUTED BY THE PACER. A paced engine does not offer on
    #   every cycle, so `valid` shrinks and the stalled fraction of it with it.
    #   Measured, s1dram wr_nc: rung 400 reaches 398.6 Mops/s at aw_stall
    #   0.334, unpaced reaches the same 396-399 at 0.466-0.495. Same rate, same
    #   path, different witness -- only the unpaced number is the path's.
    #
    #   `flits_per_op` FALLS AS THE RATE RISES, because the flit packer has
    #   more to coalesce. Measured, rd_nc: 2.08 flits/op at 100 Mops/s down to
    #   1.15 at 796, and rd_nc_1p tracks it to within 0.6 % at every matched
    #   rate -- so it is a function of the achieved rate and NOT of the port
    #   count. `link_util` inherits that dependence.
    #
    # The unpaced cell is the one condition where the generator offers freely,
    # which makes it the only cell whose witnesses describe the path rather
    # than the pacer. `mops_best` keeps the ladder's maximum beside it; the two
    # agree to under 1 % on every row measured so far.
    best_rung = max(rungs, key=lambda r: ach[r])
    at = 0 if 0 in rungs else best_rung
    cells = table[at]

    def m(k):
        return med([c[k] for c in cells])

    # The stall that matters is the one on the channel this op actually used.
    p1_stall = max(m("bstat_p1_ar_stall_frac"), m("bstat_p1_aw_stall_frac"))
    p0_stall = max(m("bstat_p0_ar_stall_frac"), m("bstat_p0_aw_stall_frac"))

    return {
        "kind": kind,
        "knee_rung": knee,
        "at_rung": at,
        "n_cells": len(cells),
        "mops": ach[at],
        "mops_best": ach[best_rung],
        "best_rung": best_rung,
        "gbps": m("gbps"),
        "p1_mops": m("p1_mops"),
        "p0_mops": m("p0_mops"),
        "p1_stall": p1_stall,
        "p0_stall": p0_stall,
        "link_util_tx": m("link_util_tx"),
        "link_util_rx": m("link_util_rx"),
        "flits_per_op_tx": m("flits_per_op_tx"),
        "flits_per_op_rx": m("flits_per_op_rx"),
        "nohdr_frac_tx": (m("txc_nohdr") / m("txc_valid")
                          if m("txc_valid") else 0.0),
        "nohdr_frac_rx": (m("rxc_nohdr") / m("rxc_valid")
                          if m("rxc_valid") else 0.0),
        "ladder": [(r, ach[r]) for r in rungs],
    }


def limiter_of(c, is_write):
    """Which layer holds this ceiling down, in one word. Pure.

    The stall fraction is read FIRST because it is inside the device and
    unambiguous; link_util only refines a downstream verdict. An op whose
    generator is idle-free and whose link is full is capped by BOTH, and the
    word for that is `interface+link` -- not a choice between them.
    """
    stall = max(c["p1_stall"], c["p0_stall"])
    util = c["link_util_rx"] if is_write else c["link_util_tx"]
    if stall < 0.01:
        return "interface+link" if util >= UTIL_FULL else "interface"
    if util >= UTIL_FULL:
        return "link"
    return "downstream"


def q1_verdict(c):
    """Question 1 (ds §6 P1): is the read ceiling the link's too? Pure."""
    if c is None:
        return "UNKNOWN — no usable rd_nc cell"
    u = c["link_util_tx"]
    if u >= UTIL_FULL:
        return (f"LINK IS CO-LIMITING (link_util_tx = {u:.3f} >= {UTIL_FULL}). "
                f"The H2D direction is essentially full at the read ceiling, so "
                f"a faster PLD clock buys at most {100 * (1 - u):.0f} % before "
                f"the link stops it. Phase 2 is NOT worth doing.")
    if u <= UTIL_ROOM:
        return (f"INTERFACE IS THE ONLY LIMIT (link_util_tx = {u:.3f} <= "
                f"{UTIL_ROOM}). The link has >= {100 * (1 - u):.0f} % headroom "
                f"the generator cannot reach. Phase 2 (450/475 MHz PLD) is "
                f"worth doing.")
    return (f"UNDECIDABLE (link_util_tx = {u:.3f}, between {UTIL_ROOM} and "
            f"{UTIL_FULL}). Neither reading is supported; Phase 2 is the only "
            f"way to separate them.")


def mix_verdict(mix, solo_rd_1p, solo_wr_1p):
    """Do the two directions cost each other anything? Pure.

    THE RULER IS THE SINGLE-PORT ROW, and it has to be. `mix_nc` runs one
    reading port and one writing port, so what each of them should be compared
    against is that direction alone on ONE port. The two-port row's per-port
    rate is a different thing: in `wr_nc` the two ports SHARE a write path that
    caps near 398 Mops/s and each gets ~199, while in `mix_nc` the single
    writing port has that path to itself. Measured against ~199 the mixed
    writer looks 1.34x FASTER than "solo" -- the wrong ruler turns a 33 % loss
    into a 34 % gain and reports "unaffected".

    THE OTHER RULE, and it is the batch barrier: a mixed port that fell behind
    WITHOUT its stall fraction rising did not lose to the other direction, it
    lost to WAITING for it. The batch retires only when both engines finish
    their half of the task.
    """
    if not mix or not solo_rd_1p or not solo_wr_1p:
        return ("UNKNOWN — mix_nc needs the SINGLE-PORT rulers rd_nc_1p and "
                "wr_nc_1p from the same row")
    rd_solo = max(solo_rd_1p["p1_mops"], solo_rd_1p["p0_mops"])
    wr_solo = max(solo_wr_1p["p1_mops"], solo_wr_1p["p0_mops"])
    rd_keep = mix["p1_mops"] / rd_solo if rd_solo else 0.0
    wr_keep = mix["p0_mops"] / wr_solo if wr_solo else 0.0
    parts = [f"read port keeps {rd_keep:.2f} of solo "
             f"({mix['p1_mops']:.0f} vs {rd_solo:.0f} Mops/s, "
             f"stall {mix['p1_stall']:.3f})",
             f"write port keeps {wr_keep:.2f} of solo "
             f"({mix['p0_mops']:.0f} vs {wr_solo:.0f} Mops/s, "
             f"stall {mix['p0_stall']:.3f})"]
    verdict = []
    for name, keep, stall in (("read", rd_keep, mix["p1_stall"]),
                              ("write", wr_keep, mix["p0_stall"])):
        if keep >= 0.95:
            verdict.append(f"{name}: unaffected")
        elif stall > STALL_FLOOR:
            verdict.append(f"{name}: LOSES to the other direction "
                           f"(shortfall with stall {stall:.3f} = real "
                           f"backpressure)")
        else:
            verdict.append(f"{name}: shortfall is the BATCH BARRIER, not "
                           f"interference (stall {stall:.3f} ~ 0 means the "
                           f"engine was idle waiting for the other half)")
    return "; ".join(verdict) + ".  [" + "; ".join(parts) + "]"


# ------------------------------------------------------------------ #
# report                                                              #
# ------------------------------------------------------------------ #

OP_IS_WRITE = {"rd_nc": False, "rd_shared": False, "rd_owned": False,
               "wr_nc": True, "wr_push": True, "wr_owned": True,
               "mix_nc": False, "rd_nc_1p": False, "wr_nc_1p": True}


def report(rows, manifest):
    out = []
    w = out.append
    w("# device_bw_ceiling — ceilings and limiters")
    w("")
    w(f"run           : {manifest.get('run_id', '?')}")
    w(f"git           : {manifest.get('git_sha', '?')[:12]}")
    w(f"bitstream     : {manifest.get('tgen_timestamp', '?')}")
    w(f"link          : {manifest.get('lnksta', '?')}")
    w(f"interface cap : {manifest.get('interface_gbps', 0):.1f} GB/s "
      f"({manifest.get('pld_clock_hz', 0) / 1e6:.0f} MHz PLD x 2 ports x 64 B)")
    w(f"F_link        : {manifest.get('f_link_flits_per_s', 0) / 1e6:.1f} "
      f"M flit/s per direction (68 B flit, 32 GT/s x16, 128b/130b)")
    base = manifest.get("cxlcm_idle_baseline_per_s", {})
    w(f"idle baseline : TxC {base.get('txc_valid', 0):.0f}/s  "
      f"RxC {base.get('rxc_valid', 0):.0f}/s")
    w("")

    gated = [r for r in rows if r["gate"] and r["gate"] != "G_CAP"]
    w(f"cells         : {len(rows)} total, {len(rows) - len(gated)} clean, "
      f"{len(gated)} gated")
    if gated:
        counts = {}
        for r in gated:
            for g in r["gate"].split("+"):
                if g and g != "G_CAP":
                    counts[g] = counts.get(g, 0) + 1
        w("gates fired   : " + ", ".join(f"{k}={v}" for k, v in
                                         sorted(counts.items())))
    w("")

    groups = {}
    for r in rows:
        groups.setdefault((r["row"], r["op"]), []).append(r)
    ceil = {k: ceiling_of(v) for k, v in groups.items()}

    rows_seen = [x for x in ("s1dram", "s0dram")
                 if any(k[0] == x for k in groups)]
    ops_seen = [o for o in ("rd_nc", "rd_nc_1p", "rd_shared", "rd_owned",
                            "wr_nc", "wr_nc_1p", "wr_push", "wr_owned",
                            "mix_nc")
                if any(k[1] == o for k in groups)]

    for rw in rows_seen:
        w(f"## {rw}")
        w("")
        w("| op | kind | ceiling Mops/s | GB/s | p1/p0 Mops/s | stall p1/p0 | "
          "link_util tx/rx | flits/op tx/rx | limiter |")
        w("|---|---|---:|---:|---|---|---|---|---|")
        for op in ops_seen:
            c = ceil.get((rw, op))
            if not c:
                w(f"| {op} | — | — | — | — | — | — | — | no usable cell |")
                continue
            w(f"| {op} | {c['kind']} | {c['mops']:.1f} | {c['gbps']:.2f} | "
              f"{c['p1_mops']:.0f}/{c['p0_mops']:.0f} | "
              f"{c['p1_stall']:.3f}/{c['p0_stall']:.3f} | "
              f"{c['link_util_tx']:.3f}/{c['link_util_rx']:.3f} | "
              f"{c['flits_per_op_tx']:.3f}/{c['flits_per_op_rx']:.3f} | "
              f"{limiter_of(c, OP_IS_WRITE[op])} |")
        w("")
        w("Ladders (rung -> achieved Mops/s, median of the passing reps):")
        w("")
        for op in ops_seen:
            c = ceil.get((rw, op))
            if not c:
                continue
            lad = "  ".join(f"{'unpaced' if r == 0 else int(r)}:{a:.0f}"
                            for r, a in c["ladder"])
            w(f"    {op:9s} {lad}")
        w("")

    w("## Verdicts")
    w("")
    head = rows_seen[0] if rows_seen else None
    if head:
        w(f"Q1 — is the read ceiling the LINK's ceiling too? ({head})")
        w(f"    {q1_verdict(ceil.get((head, 'rd_nc')))}")
        w("")
        cw = ceil.get((head, "wr_nc"))
        cr = ceil.get((head, "rd_nc"))
        if cw and cr:
            w("Q2 — what caps the two-port WRITE stream?")
            w(f"    {cw['mops']:.0f} Mops/s = {cw['gbps']:.1f} GB/s, "
              f"{cw['mops'] / cr['mops']:.2f} x the read ceiling, "
              f"stall p1/p0 {cw['p1_stall']:.3f}/{cw['p0_stall']:.3f}, "
              f"link_util_rx {cw['link_util_rx']:.3f}.")
            w(f"    limiter: {limiter_of(cw, True)}. "
              + ("Both ports stalling at an aggregate near ONE port's "
                 "interface rate is the IP write path, not the interface."
                 if cw["p0_stall"] > STALL_FLOOR else
                 "The generator, not the path."))
            w("")
        cp = ceil.get((head, "wr_push"))
        if cw and cp:
            d = abs(cp["mops"] - cw["mops"]) / max(cw["mops"], 1e-9)
            w("Q3 — do the allocating and push hints share the write cap?")
            w(f"    wr_push {cp['mops']:.0f} vs wr_nc {cw['mops']:.0f} Mops/s "
              f"({100 * d:.1f} % apart) — "
              + ("same cap." if d < 0.05 else
                 "NOT the same cap; the push path differs and that is a new "
                 "question."))
            w("")
        clamps = [(o, ceil.get((head, o))) for o in
                  ("rd_shared", "rd_owned", "wr_owned")]
        clamps = [(o, c) for o, c in clamps if c]
        if clamps:
            w("Q3b — the allocating hints' DCOH clamp:")
            for o, c in clamps:
                u = max(c["link_util_tx"], c["link_util_rx"])
                w(f"    {o:9s} {c['mops']:6.1f} Mops/s = {c['gbps']:5.2f} GB/s, "
                  f"stall {max(c['p1_stall'], c['p0_stall']):.3f}, "
                  f"link_util tx/rx {c['link_util_tx']:.3f}/"
                  f"{c['link_util_rx']:.3f}, flits/op tx/rx "
                  f"{c['flits_per_op_tx']:.2f}/{c['flits_per_op_rx']:.2f} — "
                  + (f"the generator is refused ({max(c['p1_stall'], c['p0_stall']):.2f}) "
                     f"while the link sits at {u:.2f}, well under {UTIL_FULL}: "
                     f"the cap is between the AXI port and the link, i.e. in "
                     f"the DCOH."
                     if u <= UTIL_ROOM
                     else f"the link is at {u:.2f}, close enough to full that "
                          f"it cannot be excluded; re-read before blaming the "
                          f"DCOH."))
            w("")
        r1 = ceil.get((head, "rd_nc_1p"))
        w1 = ceil.get((head, "wr_nc_1p"))
        w("Q4 — read and write at the same time (mix_nc), against the "
          "SINGLE-PORT rulers:")
        w(f"    {mix_verdict(ceil.get((head, 'mix_nc')), r1, w1)}")
        cm = ceil.get((head, "mix_nc"))
        if cm and r1 and w1:
            add = r1["mops"] + w1["mops"]
            w(f"    additive bound: rd_nc_1p {r1['mops']:.0f} + wr_nc_1p "
              f"{w1['mops']:.0f} = {add:.0f} Mops/s if the two paths were "
              f"independent; measured {cm['mops']:.0f} "
              f"({100 * cm['mops'] / add:.0f} %).")
        if r1 and cr:
            w(f"    second-port gain, read : {cr['mops'] / r1['mops']:.2f} x "
              f"({r1['mops']:.0f} -> {cr['mops']:.0f} Mops/s)")
        if w1 and cw:
            w(f"    second-port gain, write: {cw['mops'] / w1['mops']:.2f} x "
              f"({w1['mops']:.0f} -> {cw['mops']:.0f} Mops/s) — a gain near "
              f"1.00 means the SECOND PORT BUYS NOTHING and the cap is one "
              f"shared path, not the per-port interface.")
        w("")

    if len(rows_seen) > 1:
        w("Q5 — near vs far memory:")
        for op in ops_seen:
            a = ceil.get((rows_seen[0], op))
            b = ceil.get((rows_seen[1], op))
            if not a or not b or a["mops"] <= 0:
                continue
            d = (b["mops"] - a["mops"]) / a["mops"]
            w(f"    {op:9s} {rows_seen[1]} is {100 * d:+.1f} % of "
              f"{rows_seen[0]} ({b['mops']:.0f} vs {a['mops']:.0f} Mops/s)"
              + ("" if abs(d) < 0.05 else "   <-- over 5 %, look at it"))
        w("")

    w("## How to read this table")
    w("")
    w("kind=ceiling  a rung fell short of its cap and a larger offered load")
    w("              did not beat it. The number IS the ceiling.")
    w("kind=bound_flat  no rung fell short, but removing the cap did not go")
    w("              faster either -- the ladder ran out of range before the")
    w("              path did. The plateau is real; it is not pinned to a rung.")
    w("kind=bound    every paced rung was served and unpaced went faster: the")
    w("              number is a LOWER BOUND on the ceiling, not the ceiling.")
    w("Every witness in the table is read from the UNPACED cell. A paced")
    w("engine does not offer every cycle, which dilutes stall_frac; and")
    w("flits/op falls as the achieved rate rises, so it may only be compared")
    w("between ops at MATCHED rates, never at their respective ceilings.")
    w("stall ~ 0 at a ceiling = the generator ran out of issue slots, so the")
    w("ceiling is ours. stall > 0.05 = something downstream refused.")
    w(f"link_util >= {UTIL_FULL} = the link is full; <= {UTIL_ROOM} = it has")
    w("room; in between the instrument cannot say which.")
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run", nargs="+",
                    help="one or more log/device_bw_ceiling/<id> dirs. Several "
                         "are CONCATENATED, which is how an addendum campaign "
                         "(the single-port rulers, say) is read together with "
                         "the main one without either losing its manifest.")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()

    if a.selftest:
        return selftest()
    if not a.run:
        print("REFUSED: --run is required (or --selftest)", file=sys.stderr)
        return 1

    rows, manifest, merged = [], {}, []
    for d in a.run:
        csvp = os.path.join(d, "result.csv")
        if not os.path.isfile(csvp):
            print(f"REFUSED: no {csvp}", file=sys.stderr)
            return 1
        rows += load(csvp)
        merged.append(os.path.basename(os.path.normpath(d)))
        mp = os.path.join(d, "manifest.json")
        if os.path.isfile(mp) and not manifest:
            manifest = json.load(open(mp))
    if len(merged) > 1:
        manifest = dict(manifest, run_id=" + ".join(merged))

    text = report(rows, manifest)
    outp = os.path.join(a.run[0], "report.txt")
    with open(outp, "w") as f:
        f.write(text)
    print(text)
    print(f"[reduce] wrote {outp}")
    return 0


# ------------------------------------------------------------------ #
# selftest                                                            #
# ------------------------------------------------------------------ #

def _cell(**kw):
    r = {k: 0.0 for k in NUMERIC}
    r.update({"row": "s1dram", "op": "rd_nc", "gate": ""})
    r.update(kw)
    return r


def selftest():
    fails = 0

    def check(c, m):
        nonlocal fails
        if not c:
            fails += 1
            print(f"  FAIL {m}")

    # ---- a ladder that saturates: the knee is found --------------------
    g = [_cell(rung_mops=100, achieved_mops=99, rep=1),
         _cell(rung_mops=200, achieved_mops=199, rep=1),
         _cell(rung_mops=400, achieved_mops=398, rep=1),
         _cell(rung_mops=600, achieved_mops=400, rep=1, gate="G_CAP"),
         _cell(rung_mops=0, achieved_mops=401, rep=1)]
    c = ceiling_of(g)
    check(c["kind"] == "ceiling", f"a saturating ladder gives a ceiling: {c['kind']}")
    check(c["knee_rung"] == 600, f"the knee is the 600 rung, got {c['knee_rung']}")
    check(abs(c["mops"] - 401) < 1e-6,
          f"the ceiling is the plateau's best point, got {c['mops']}")

    # ---- a ladder that never saturates: a BOUND, never a ceiling --------
    g = [_cell(rung_mops=100, achieved_mops=100, rep=1),
         _cell(rung_mops=200, achieved_mops=200, rep=1),
         _cell(rung_mops=0, achieved_mops=796, rep=1)]
    c = ceiling_of(g)
    check(c["kind"] == "bound",
          f"every paced rung served and unpaced went faster => bound: "
          f"{c['kind']}")
    check(c["knee_rung"] is None, "a bound has no knee")

    # ---- served every rung, but unpaced went no faster: bound_flat ------
    g = [_cell(rung_mops=100, achieved_mops=100, rep=1),
         _cell(rung_mops=796, achieved_mops=794, rep=1),
         _cell(rung_mops=0, achieved_mops=789, rep=1)]
    c = ceiling_of(g)
    check(c["kind"] == "bound_flat",
          f"the ladder ran out of range before the path did: {c['kind']}")
    check(c["knee_rung"] is None,
          "bound_flat still pins no knee -- it must not be read as a ceiling")

    # ---- one short rung is NOT a knee unless the next one confirms it ---
    g = [_cell(rung_mops=100, achieved_mops=80, rep=1),   # short...
         _cell(rung_mops=200, achieved_mops=195, rep=1),  # ...but beaten
         _cell(rung_mops=0, achieved_mops=400, rep=1)]
    c = ceiling_of(g)
    check(c["kind"] == "bound",
          "a short rung the next offered load beats is a pacer artifact, "
          f"not a knee: {c['kind']}")

    # ---- gated cells are dropped, G_CAP is not --------------------------
    g = [_cell(rung_mops=100, achieved_mops=99, rep=1),
         _cell(rung_mops=200, achieved_mops=0, rep=1, gate="G_CLK"),
         _cell(rung_mops=0, achieved_mops=400, rep=1)]
    t = rung_table(g)
    check(200 not in t, "a G_CLK cell is dropped")
    check(0 in t and 100 in t, "the clean cells survive")
    t = rung_table([_cell(rung_mops=600, achieved_mops=400, gate="G_CAP")])
    check(600 in t,
          "G_CAP is NOT a drop: it fires exactly on the rungs above the knee, "
          "which are the rungs the ceiling is read from")

    # ---- the median, not the mean ---------------------------------------
    g = [_cell(rung_mops=0, achieved_mops=400, rep=1),
         _cell(rung_mops=0, achieved_mops=402, rep=2),
         _cell(rung_mops=0, achieved_mops=10, rep=3)]      # one bad rep
    c = ceiling_of(g)
    check(abs(c["mops"] - 400) < 1e-6,
          f"one perturbed rep must not move the ceiling, got {c['mops']}")

    # ---- the witnesses come from the UNPACED cell ----------------------
    # A paced engine does not offer every cycle, so its stall fraction is
    # diluted; only the unpaced cell's witness describes the path.
    g = [_cell(rung_mops=400, achieved_mops=399, rep=1,
               bstat_p1_aw_stall_frac=0.334, link_util_rx=0.843),
         _cell(rung_mops=796, achieved_mops=398, rep=1,
               bstat_p1_aw_stall_frac=0.495, link_util_rx=0.783),
         _cell(rung_mops=0, achieved_mops=396, rep=1,
               bstat_p1_aw_stall_frac=0.466, link_util_rx=0.779)]
    c = ceiling_of(g)
    check(c["at_rung"] == 0,
          f"the witness cell is the unpaced one, got rung {c['at_rung']}")
    check(abs(c["p1_stall"] - 0.466) < 1e-9,
          f"the stall witness is the unpaced cell's, got {c['p1_stall']}")
    check(abs(c["mops"] - 396) < 1e-9,
          f"and so is the headline rate, got {c['mops']}")
    check(abs(c["mops_best"] - 399) < 1e-9,
          f"the ladder maximum is kept beside it, got {c['mops_best']}")

    # With no unpaced rung the best paced one is the fallback.
    g = [_cell(rung_mops=100, achieved_mops=99, rep=1),
         _cell(rung_mops=400, achieved_mops=380, rep=1)]
    c = ceiling_of(g)
    check(c["at_rung"] == 400, f"fallback to the best paced rung, "
                               f"got {c['at_rung']}")

    # ---- an all-gated group is None, never 0 ----------------------------
    check(ceiling_of([_cell(rung_mops=0, gate="G_RC")]) is None,
          "a group with nothing clean returns None, not a zero ceiling")

    # ---- the limiter ----------------------------------------------------
    base = dict(p1_stall=0.0, p0_stall=0.0, link_util_tx=0.98,
                link_util_rx=0.30)
    check(limiter_of(base, False) == "interface+link",
          "idle generator + full link = both")
    check(limiter_of(dict(base, link_util_tx=0.40), False) == "interface",
          "idle generator + empty link = the interface")
    check(limiter_of(dict(base, p0_stall=0.49, link_util_tx=0.30), False)
          == "downstream", "stalling generator + empty link = downstream")
    check(limiter_of(dict(base, p0_stall=0.49), False) == "link",
          "stalling generator + full link = the link")
    check(limiter_of(dict(base, p0_stall=0.49, link_util_rx=0.98,
                          link_util_tx=0.30), True) == "link",
          "a WRITE row is judged on the RxC direction")

    # ---- Q1 ------------------------------------------------------------
    check("LINK IS CO-LIMITING" in q1_verdict(dict(link_util_tx=0.98)),
          "a full link says Phase 2 is not worth it")
    check("INTERFACE IS THE ONLY LIMIT" in q1_verdict(dict(link_util_tx=0.60)),
          "an empty link says Phase 2 is worth it")
    check("UNDECIDABLE" in q1_verdict(dict(link_util_tx=0.90)),
          "the middle band must refuse to decide, not round to the convenient "
          "answer")
    check("UNKNOWN" in q1_verdict(None), "no data is not a verdict")

    # ---- the mixed row's barrier discriminator --------------------------
    # The SINGLE-PORT rulers: each direction alone on one engine.
    rd = dict(p1_mops=398, p0_mops=0)
    wr = dict(p1_mops=398, p0_mops=0)
    # Both ports short, both stalling: real interference.
    v = mix_verdict(dict(p1_mops=264, p0_mops=264, p1_stall=0.22,
                         p0_stall=0.25), rd, wr)
    check("read: LOSES" in v, f"a stalling short port is interference: {v}")
    # Read port short with NO stall: the batch barrier, not the write stream.
    v = mix_verdict(dict(p1_mops=200, p0_mops=390, p1_stall=0.0,
                         p0_stall=0.0), rd, wr)
    check("BATCH BARRIER" in v,
          f"a short port with no stall is the barrier, not interference: {v}")
    check("write: unaffected" in v, f"the write port kept its solo rate: {v}")
    # The wrong-ruler trap, pinned: measured against a TWO-PORT row's per-port
    # rate (199) the mixed writer at 265 looks 1.33x "solo" and the verdict
    # flips from a 33 % loss to unaffected.
    v_wrong = mix_verdict(dict(p1_mops=265, p0_mops=265, p1_stall=0.3,
                               p0_stall=0.3), rd, dict(p1_mops=199, p0_mops=199))
    v_right = mix_verdict(dict(p1_mops=265, p0_mops=265, p1_stall=0.3,
                               p0_stall=0.3), rd, wr)
    check("write: unaffected" in v_wrong and "write: LOSES" in v_right,
          "the two-port per-port rate is the WRONG ruler and this is the "
          f"case that shows it: wrong={v_wrong[:40]} right={v_right[:40]}")
    check("UNKNOWN" in mix_verdict(None, rd, wr), "mix needs its own cell")
    check("UNKNOWN" in mix_verdict(dict(p1_mops=1, p0_mops=1, p1_stall=0,
                                        p0_stall=0), None, wr),
          "mix needs the two solo rulers")

    # ---- the report renders without a manifest --------------------------
    txt = report([_cell(rung_mops=0, achieved_mops=796, gbps=51.0,
                        link_util_tx=0.98, row="s1dram", op="rd_nc")], {})
    check("device_bw_ceiling" in txt and "rd_nc" in txt,
          "the report renders from a bare CSV")
    check("LINK IS CO-LIMITING" in txt, "and carries the Q1 verdict")

    print("selftest: ok" if not fails else f"selftest: {fails} FAILURE(S)")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
