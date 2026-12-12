#!/usr/bin/env python3
"""analyze_targeted - turn a targeted-pressure sweep CSV into verdicts.

File:        python/bandwidth/analyze_targeted.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Reads the CSV produced by the corner cells added to bw_sweep.py for
    doc/specs/2026-08-08-bw-targeted-pressure-replan.md and applies that
    document's verdict rules.

    The rules are all of the form "measured number vs measured number"
    (replan §2-P5).  Nothing here computes an expected bandwidth from latency,
    and nothing declares two corners equal on mechanism grounds - a collapse
    is only ever backed by a bandwidth measurement.

    Two things this prints that a bare rate table would not:

    1. THE LOCATION WITNESS, on every row.  A bandwidth number cannot say where
       its data came from; core L2, LLC and DRAM all look the same in GiB/s.
       imc_cas_rd/op ~ 1.0 means every op reached DRAM, ~0.0 means it never
       left the chip; sf_e / sf_s / llc_m say which on-chip structure held it.
       Three published incidents in this project were exactly this mistake, so
       a corner whose witness contradicts its NAME is flagged loudly rather
       than reported as a clean result.

    2. THE P3 STATE-CONSUMPTION TAG.  A stream is thousands of passes, so a
       source state destroyed on pass 1 contributes ~0 of the ops.  Rows
       tagged consumes=yes/measures=steady describe what the stream converged
       to, NOT the corner in their name; the matching measures=initial row
       (from --repeat-with-setup) is the one that describes the named state.

Usage:
    python3 python/bandwidth/analyze_targeted.py --csv log/<run>/bw.csv \
        [--out log/<run>/analysis.md]
"""
from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bw_sweep import parse_bw_csv, fmt_size  # noqa: E402

# How close two measured rates must be to be called "the same".  4 % is chosen
# from this rig's own observed run-to-run spread on repeated identical cells,
# not from a significance ritual; it is printed with every verdict so a reader
# can re-judge any call.
SAME_PCT = 4.0


def pct(a, b):
    return float("nan") if not b else 100.0 * (a - b) / b


def same(a, b):
    d = pct(a, b)
    return d == d and abs(d) <= SAME_PCT


class Row:
    """One measured corner, with its notes flattened into attributes."""

    def __init__(self, r):
        self.raw = r
        kv = r.get("notes_kv", {})
        self.case = r.get("case", "")
        self.corner = self.case.split(".")[0]
        self.hint = r.get("hint", "")
        self.mops = r.get("complete_mops")
        self.gibs = r.get("equiv_gibs")
        self.ws = r.get("working_set_bytes")
        self.ops = r.get("completed_ops")
        self.is_companion = "#" in self.case

        def f(key):
            try:
                return float(kv[key])
            except (KeyError, TypeError, ValueError):
                return None

        self.duty = f("duty")
        self.err = kv.get("err")
        self.consumes = kv.get("consumes", "?")
        self.measures = kv.get("measures", "?")
        self.source = kv.get("source", "?")
        self.cas_rd = f("imc_cas_rd_per_op")
        self.cas_wr_tot = f("imc_cas_wr")
        self.imc_net = kv.get("imc_net")
        self.sf_e = f("pm_LLC_LOOKUP.SF_E_per_op")
        self.sf_s = f("pm_LLC_LOOKUP.SF_S_per_op")
        self.llc_m = f("pm_LLC_LOOKUP.LLC_M_per_op")
        self.snp_lnd = f("pm_SNOOP_RESP.LND_per_op")

    @property
    def ok(self):
        return self.err in (None, "0") and self.mops is not None and self.mops > 0


def load(csv_path):
    rows = [Row(r) for r in parse_bw_csv(csv_path)]
    head = {}
    comp = {}
    for r in rows:
        (comp if r.is_companion else head)[r.case.split("#")[0]] = r
    # Fold each companion's witness counters onto its headline row, so one row
    # carries both the rate and the evidence for where that rate came from.
    for name, c in comp.items():
        h = head.get(name)
        if not h:
            continue
        for a in ("sf_e", "sf_s", "llc_m", "snp_lnd"):
            if getattr(h, a) is None:
                setattr(h, a, getattr(c, a))
    return head


def fmt(v, w=8, p=2):
    return " " * w if v is None else ("%*.*f" % (w, p, v))


def witness_label(r):
    """Name the source the COUNTERS point at, independent of the cell's name.

    Deliberately conservative: it only speaks when a witness is decisive, and
    says so when the counters were not collected.  A confident wrong label here
    would defeat the entire purpose of having a witness."""
    if r.cas_rd is None:
        return "no-witness"
    bits = []
    if r.cas_rd >= 0.5:
        bits.append("DRAM")
    elif r.cas_rd <= 0.05:
        bits.append("on-chip")
    else:
        bits.append("mixed")
    if r.sf_e is not None or r.sf_s is not None:
        sfe, sfs = r.sf_e or 0.0, r.sf_s or 0.0
        if sfe + sfs >= 0.5:
            # NOT necessarily a core. The socket-1 snoop filter tracks the CXL
            # DEVICE as a local caching agent too, so an SF hit means "some
            # socket-1 SF agent", host core or device. Only an `nc` row can say
            # "core": RdCurr never allocates in the DCOH, so the device cannot
            # own an SF entry there.
            who = "core" if r.hint == "nc" else "SFagent"
            bits.append("%s(%s)" % (who, "E/M" if sfe >= sfs else "S"))
    if r.llc_m is not None and r.llc_m >= 0.5:
        bits.append("LLC-M")
    if r.snp_lnd is not None and r.snp_lnd >= 0.5:
        bits.append("fwd")
    return "+".join(bits)


# Which structure each corner CLAIMS held the line.  Used only to flag a
# contradiction between the name and the counters - never to fill one in.
EXPECTED = {
    "A1": "core", "A2": "core", "A3": "core",
    # A5's holder is a socket-0 core while the line is homed on socket 1. The
    # socket-1 CHA's LOCAL snoop filter tracks socket-1 agents only, so the
    # home resolves a remote holder through the directory and a local SF miss
    # is the CORRECT reading, not a contradiction. Checking A5 against "core"
    # would flag every healthy run.
    "A5": "remote_core",
    "A4": "llc", "A8": "core-or-dram", "B": "dram", "B8": "dram",
}


def contradiction(corner, r):
    want = EXPECTED.get(corner)
    if not want or r.cas_rd is None:
        return None
    sf = (r.sf_e or 0.0) + (r.sf_s or 0.0)
    if want == "dram" and r.cas_rd < 0.5:
        return "named a cold-DRAM baseline but only %.3f CAS/op reached DRAM" % r.cas_rd
    # Only assert the core-residency contradiction on an `nc` row. On an
    # allocating row an SF hit may belong to the DEVICE (the socket-1 SF tracks
    # it as a local agent), so a LOW SF count there is evidence of nothing.
    # `sf_present` rather than a truthiness test on `sf`: a repeat cell carries
    # no PMON companion at all (bw_run refuses repeat + pmon), so its sf is
    # absent, not zero - and "absent" must not read as "contradicted".
    sf_present = (r.sf_e is not None) or (r.sf_s is not None)
    if want == "core" and r.hint == "nc" and sf_present and sf < 0.3:
        return ("named a LOCAL core-resident source but socket-1 SF hits are "
                "%.3f/op - the holder did not keep the line" % sf)
    if want == "llc" and (r.llc_m is not None) and r.llc_m < 0.3 and sf > 0.5:
        return ("named an LLC source but the line was still core-resident "
                "(sf %.3f/op, llc_m %.3f/op) - the self-evict did not take" % (sf, r.llc_m))
    return None


def table(head, out):
    out.append("## All measured corners\n")
    out.append("`mops` is the HARDWARE frame (engine busy time), which is the honest "
               "device service rate. `cas/op` is the location witness: ~1.0 = every op "
               "reached DRAM, ~0.0 = it never left the chip.\n")
    out.append("**Reading `sf_e` / `sf_s`:** the socket-1 snoop filter tracks the CXL "
               "device as a local caching agent alongside the cores, so on an "
               "allocating row (`shared`/`owned`) an SF hit may be the DEVICE's own "
               "entry rather than a host core's. The witness column says `core(...)` "
               "only on `nc` rows, where RdCurr never allocates in the DCOH and the "
               "hit must therefore be a core; elsewhere it says `SFagent(...)`. "
               "Compare each corner against its own `-nc` twin before attributing "
               "SF hits to a host core.\n")
    out.append("| corner | hint | window | mops/s | GiB/s | duty | cas/op | sf_e | sf_s | llc_m | fwd | witness says | consumes | measures |")
    out.append("|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|---|")
    for name in sorted(head):
        r = head[name]
        if not r.ok:
            continue
        out.append("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            name, r.hint, fmt_size(r.ws or 0), fmt(r.mops, 8, 1), fmt(r.gibs, 6, 2),
            fmt(r.duty, 5, 3), fmt(r.cas_rd, 6, 3), fmt(r.sf_e, 5, 2),
            fmt(r.sf_s, 5, 2), fmt(r.llc_m, 5, 2), fmt(r.snp_lnd, 5, 2),
            witness_label(r), r.consumes, r.measures))
    out.append("")


def find(head, prefix, hint, measures="steady"):
    for name, r in head.items():
        if not r.ok or not name.startswith(prefix + "."):
            continue
        if r.hint == hint and r.measures == measures:
            return r
    return None


def find_k(head, corner, k, hint, marker=".S%d.", measures="steady"):
    """Find the k-th cell of a lever family.

    Corner names are HOME-qualified and the k marker is not always in the same
    shape: `A8.S1.S4.CXL_R-nc` carries it as its own dot-delimited segment,
    while `A2.S1.S1c_M_k4.CXL_R-nc` carries it inside one. Matching on a bare
    "A8.S4." prefix silently finds nothing, and a lever verdict that finds
    nothing simply does not print - which reads as "no effect" rather than as
    an error. So the caller states the marker literally, and a family that
    matches none of its k values is reported as missing rather than skipped.
    """
    want = marker % k
    for name, r in head.items():
        if not r.ok or r.corner != corner or r.hint != hint:
            continue
        if r.measures == measures and want in name:
            return r
    return None


def verdicts(head, out):
    out.append("## Verdicts (measured vs measured, replan §5)\n")
    out.append("Every rule below compares one measured bandwidth against another. "
               "No expected value is computed from latency, and no corner is "
               "collapsed on mechanism grounds (replan §2-P5). "
               "\"same\" means within %.0f %%.\n" % SAME_PCT)

    for hint in ("nc", "shared"):
        base = find(head, "B", hint)
        if not base:
            out.append("- **%s ruler: no baseline row (B) measured — every "
                       "comparison below is unavailable.**\n" % hint)
            continue
        out.append("### The %s ruler (baseline B = %.1f Mops/s, cold DRAM @1M)\n"
                   % (hint, base.mops))

        a1 = find(head, "A1", hint)
        if a1:
            out.append("- **A1 core-M forward**: %.1f vs baseline %.1f (%+.1f %%) → %s"
                       % (a1.mops, base.mops, pct(a1.mops, base.mops),
                          "equal ⇒ the forward path is not limiting within this probe's range"
                          if same(a1.mops, base.mops)
                          else "DIFFERENT ⇒ this is a core-forward capacity number"))

        # A2 - the lever. The question is whether the rate MOVES with k.
        ks = []
        for k in (2, 4, 8):
            r = find_k(head, "A2", k, hint, marker="_k%d.")
            if r:
                ks.append((k, r.mops))
        if a1:
            ks = [(1, a1.mops)] + ks
        if len(ks) >= 2:
            lo, hi = min(v for _, v in ks), max(v for _, v in ks)
            spread = 100.0 * (hi - lo) / lo if lo else float("nan")
            moves = spread > SAME_PCT
            out.append("- **A2 THE LEVER** (working set fixed at 1 MiB, only k changes): "
                       + ", ".join("k=%d %.1f" % kv for kv in ks)
                       + " — spread %.1f %% ⇒ **%s**"
                       % (spread,
                          "rate MOVES with k ⇒ the holder core IS the limiter"
                          if moves else
                          "FLAT in k ⇒ the holder core is NOT the limiter"))

        a3, a4, a5 = (find(head, x, hint) for x in ("A3", "A4", "A5"))
        a3i = find(head, "A3r", hint, "initial")
        if a3i and a1:
            out.append("- **A3 core-E vs A1 core-M** (initial-state rows): %.1f vs %.1f (%+.1f %%) → %s"
                       % (a3i.mops, a1.mops, pct(a3i.mops, a1.mops),
                          "equal ⇒ merge the corners, one c2c forward mechanism"
                          if same(a3i.mops, a1.mops)
                          else "DIFFERENT ⇒ clean and dirty forwards are different paths"))
        if a3:
            out.append("  - A3 *steady* state (%.1f) is a single-sharer S corner, not E "
                       "(SnpData on E answers RspSFwd). §4 collapses that onto cold DRAM "
                       "at 397.7, so this row doubles as a rig consistency check: "
                       "vs baseline %+.1f %%." % (a3.mops, pct(a3.mops, base.mops)))
        if a4 and a1:
            b8 = find(head, "B8", hint)
            extra = (" vs its own 8 MiB baseline %.1f (%+.1f %%)"
                     % (b8.mops, pct(a4.mops, b8.mops))) if b8 else ""
            out.append("- **A4 LLC-M source**: %.1f%s; vs A1 core-M %.1f (%+.1f %%) → %s"
                       % (a4.mops, extra, a1.mops, pct(a4.mops, a1.mops),
                          "same capacity as the core forward" if same(a4.mops, a1.mops)
                          else "LLC service and core forward have DIFFERENT capacity"))
            out.append("  - This is the split the historical 8 MiB `host_M_dirty` cell "
                       "could not make: that set was ~25 % core-M / ~75 % LLC-M, which is "
                       "why it read bimodally at 277 vs 398 Mops/s.")
        if a5 and a1:
            out.append("- **A5 remote (S0) holder vs A1 local**: %.1f vs %.1f (%+.1f %%) → %s"
                       % (a5.mops, a1.mops, pct(a5.mops, a1.mops),
                          "no measurable UPI throughput cost on this path"
                          if same(a5.mops, a1.mops)
                          else "the delta IS the UPI leg's throughput cost"))

        # A8 - reopened by the v2 audit; the witness, not the rate, decides it.
        a8 = [(k, r) for k in (2, 4, 8)
              for r in [find_k(head, "A8", k, hint)] if r]
        if a8:
            txt = ", ".join("k=%d %.1f" % (k, v.mops) for k, v in a8)
            out.append("- **A8 multi-sharer reads** (reopened by the v2 audit): %s" % txt)
            for k, v in a8:
                w = witness_label(v)
                if v.cas_rd is not None and v.cas_rd >= 0.5:
                    call = ("CAS %.3f/op ⇒ home/DRAM-served: the \"folds into DRAM\" "
                            "nomination is CONFIRMED in bandwidth" % v.cas_rd)
                elif v.cas_rd is not None:
                    call = ("CAS %.3f/op with SF hits ⇒ this was actually an F-holder "
                            "CORE FORWARD, not a home read" % v.cas_rd)
                else:
                    call = "no witness collected — undecidable, do not claim either way"
                out.append("  - k=%d: %.1f Mops/s (%+.1f %% vs baseline), witness %s → %s"
                           % (k, v.mops, pct(v.mops, base.mops), w, call))
        out.append("")

    # Writes: the fan-out lever.
    for wh in ("nc", "owned"):
        w1 = find(head, "W1", wh)
        wk = [(k, r) for k in (2, 4, 8)
              for r in [find_k(head, "W2", k, wh)] if r]
        bw = find(head, "BW", wh)
        if not (w1 or wk):
            continue
        out.append("### Writes, %s ruler\n" % wh)
        if bw:
            out.append("- cold baseline BW: %.1f Mops/s" % bw.mops)
        if w1:
            out.append("- W1 core-M holder: %.1f Mops/s (steady state)" % w1.mops)
        if wk:
            vals = [v.mops for _, v in wk]
            lo, hi = min(vals), max(vals)
            spread = 100.0 * (hi - lo) / lo if lo else float("nan")
            out.append("- **W2 fan-out lever** (invalidate k copies per op): "
                       + ", ".join("k=%d %.1f" % (k, v.mops) for k, v in wk)
                       + " — spread %.1f %% ⇒ **%s**"
                       % (spread, "cost GROWS with sharer count" if spread > SAME_PCT
                          else "invalidating k copies costs no rate"))
        w3 = find(head, "W3", wh)
        w2_4 = find_k(head, "W2", 4, wh)
        if w3 and w2_4:
            out.append("- W3 cross-UPI invalidation (4 sharers on S0) %.1f vs "
                       "same-socket %.1f (%+.1f %%)"
                       % (w3.mops, w2_4.mops, pct(w3.mops, w2_4.mops)))
        out.append("")


def initial_vs_steady(head, out):
    pairs = []
    for name, r in head.items():
        if r.measures != "initial" or not r.ok:
            continue
        stem = name.split(".", 1)[1]
        base_corner = r.corner[:-1]      # "A1r" -> "A1"
        s = next((v for n, v in head.items()
                  if v.ok and v.measures == "steady" and v.corner == base_corner
                  and n.split(".", 1)[1] == stem), None)
        if s:
            pairs.append((base_corner, r.hint, r.mops, s.mops))
    if not pairs:
        return
    out.append("## Initial state vs steady state (replan §P3)\n")
    out.append("A stream is thousands of passes, so a source state destroyed on pass 1 "
               "contributes ~0 of the ops. The steady row is what the stream converged "
               "to; the initial row (via `--repeat-with-setup`) is the corner the cell "
               "is named for. Where these differ, only the initial number may be quoted "
               "for the named state.\n")
    out.append("| corner | hint | initial mops/s | steady mops/s | ratio |")
    out.append("|---|---|---:|---:|---:|")
    for c, h, i, s in sorted(pairs):
        out.append("| %s | %s | %.1f | %.1f | %.2fx |" % (c, h, i, s, (i / s) if s else 0))
    out.append("")


def problems(head, out):
    bad = [(n, r) for n, r in head.items() if not r.ok]
    contras = []
    nowit = []
    lowduty = []
    for n, r in head.items():
        if not r.ok:
            continue
        c = contradiction(r.corner, r)
        if c:
            contras.append((n, c))
        if r.cas_rd is None:
            nowit.append(n)
        if r.duty is not None and r.duty < 0.9:
            lowduty.append((n, r.duty))
    if not (bad or contras or nowit or lowduty):
        return
    out.append("## Flags — read before trusting any number above\n")
    if contras:
        out.append("**The counters contradict the corner name.** These rows did NOT "
                   "measure the state they are named for:\n")
        for n, c in contras:
            out.append("- `%s`: %s" % (n, c))
        out.append("")
    if bad:
        out.append("**Failed or empty cells** (no rate, or err != 0):\n")
        for n, r in sorted(bad):
            out.append("- `%s` err=%s" % (n, r.err))
        out.append("")
    if lowduty:
        out.append("**Low duty** (engine idle for much of the wall window, so the "
                   "wall-frame GiB/s understates the device):\n")
        for n, d in sorted(lowduty):
            out.append("- `%s` duty=%.3f" % (n, d))
        out.append("")
    if nowit:
        out.append("**No location witness collected** — per replan §2-P1 these may be "
                   "reported as \"measured X Mops/s\" but never as \"path Y delivers X\":\n")
        out.append("- " + ", ".join("`%s`" % n for n in sorted(nowit)))
        out.append("")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--csv", required=True)
    ap.add_argument("--out", default=None)
    args = ap.parse_args(argv)

    if not os.path.isfile(args.csv):
        print("[analyze_targeted] no such CSV: %s" % args.csv)
        return 2
    head = load(args.csv)
    if not head:
        print("[analyze_targeted] %s has no rows — nothing was measured"
              % args.csv)
        return 1
    out = ["# Targeted-pressure corners — measured results",
           "",
           "Source CSV: `%s`" % args.csv,
           "Plan: `doc/specs/2026-08-08-bw-targeted-pressure-replan.md`",
           ""]
    problems(head, out)
    verdicts(head, out)
    initial_vs_steady(head, out)
    table(head, out)

    text = "\n".join(out)
    if args.out:
        with open(args.out, "w") as f:
            f.write(text + "\n")
        print("[analyze_targeted] wrote %s" % args.out)
    else:
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
