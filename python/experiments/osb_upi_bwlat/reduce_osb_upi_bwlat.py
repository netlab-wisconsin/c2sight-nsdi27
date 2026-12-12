#!/usr/bin/env python3
"""Reduce one osb_upi_bwlat run to paired rows and a verdict.

Design spec: doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md.
Results doc:  doc/closed_issues/osb_upi_bwlat/README.md.

WHAT THIS FILE DECIDES, and why the decision is here rather than in the C:

  THE VERDICT IS A CONJUNCTION OF THREE FACTS, not a slope.

      p_osb falls            the opportunistic broadcast backed off
      AND p_snoop stays ~1   the snoop was DELAYED, not cancelled -- the same
                             transaction, differently scheduled
      AND exposed_gdir rises  the extra time lands on the GDir arm and NOT on
                             the matched HitMe arm

  UPI pressure queues the snoop request and the data response under EVERY
  hypothesis, so a bare latency slope is evidence for nothing. Only the
  difference-in-differences against the HitMe control separates "the directory
  became visible" from "the link got slower".

  A ROW THAT FAILS A REQUIRED GATE IS KEPT AND NOT FITTED. The gate mask
  carries '1' pass, '0' required-and-failed, '-' not required, so a reducer can
  tell a failure from a gate that never applied without re-deriving the table.

  A PAIR NEEDS BOTH ARMS. exposed_gdir_ns is a difference; against a missing
  arm it is not a small number, it is no number.

  AND SINCE 2026-08-29, THE THIRD CLAUSE IS NOT SUFFICIENT ON ITS OWN.
  The pressure is now a PEER-MEMORY COLD READ (ds section 3.2), which loads
  the TARGET socket's memory controller by construction -- and for `rev` that
  target is S1, whose DRAM holds the probe's directory. The HitMe arm never
  reads the directory, so a busy S1 iMC makes the GDir arm pay and the HitMe
  arm not: exposed_gdir_ns rises with no OSB involved at all, and the
  difference-in-differences cannot tell that apart from backoff.

  p_osb IS THE ONLY DISCRIMINATOR -- pure iMC queueing does not move an OSB
  counter. So verdict() requires p_osb to fall BEFORE it will say "backoff",
  and reports the exposed_gdir-up / p_osb-flat shape as QUEUEING (H5'), never
  as backoff. Do not weaken that: it is the whole reason the `rev` arm is
  interpretable at all.
"""

import argparse
import csv
import json
import math
import os
import statistics
import sys

# v2 = the peer-memory cold-read campaign. v1 was the retired clean-E
# forward. THEY MAY NOT BE MERGED, and the version check below is the only
# thing standing between the two: several v2 columns keep a v1-shaped name
# while reading the OTHER SOCKET'S counter (v1's `fwd_txl_all_data_s` was S1's
# Tx; v2's `fwd_data_txl_all_data_s` is S0's), so a mechanical rename of a v1
# file would parse cleanly and point the wrong way.
SCHEMA = 2
NCOL = 62

GATE_NAMES = ["topo", "gdir", "hitme", "snoop", "osb_isolation", "press_memory",
              "press_dir", "upi_box", "rate_match", "data", "freq", "pass_match"]

# The returned-data Tx column of each direction -- the x axis. `fwd` reads S0
# memory, so its 64 B responses leave S0; `rev` reads S1. Naming them once
# here keeps the reducer from spelling the mapping twice.
X_COL = {"fwd": "fwd_data_txl_all_data_s", "rev": "rev_data_txl_all_data_s"}

KEY = ("rep", "pass", "pressure_dir", "rate_level")


class ReduceError(Exception):
    pass


def _f(row, name):
    """A float, or None for an EMPTY field.

    EMPTY IS NOT ZERO. The writer leaves a field empty when the pass did not
    carry that counter; reading it as 0.0 would put "not measured" and "measured
    quiet" into the same fit.
    """
    v = row.get(name, "")
    if v is None or v == "":
        return None
    return float(v)


def load(run_dir):
    path = os.path.join(run_dir, "result.csv")
    with open(path, newline="") as fh:
        header = fh.readline().rstrip("\n")
        ncol = header.count(",") + 1
        if ncol != NCOL:
            raise ReduceError(
                f"{path}: {ncol} columns, this reducer knows schema "
                f"{SCHEMA} with {NCOL}. Refusing to guess a column mapping. "
                f"A 61-column file is the RETIRED clean-E campaign (v1); its "
                f"rows are a different traffic class and must not be merged, "
                f"paired or plotted with these.")
        fh.seek(0)
        rows = list(csv.DictReader(fh))
    if not rows:
        raise ReduceError(f"{path}: no rows")
    for r in rows:
        sv = int(r["schema_version"])
        if sv != SCHEMA:
            raise ReduceError(
                f"{path}: schema_version {sv}, expected {SCHEMA}. v1 is the "
                f"retired clean-E pressure class; it is not convertible, "
                f"because v2's data columns read the OTHER socket.")
    return rows


def admitted(row):
    """1 iff every REQUIRED gate passed. '-' means the gate did not apply."""
    mask = row.get("gate_bits", "")
    return "0" not in mask


def failed_gates(row):
    mask = row.get("gate_bits", "")
    return [GATE_NAMES[i] for i, c in enumerate(mask)
            if i < len(GATE_NAMES) and c == "0"]


def pair_rows(rows):
    """Pair gdir with hitme on (rep, pass, dir, rate).

    A duplicate key is a HARD FAIL: two rows claiming the same cell means the
    campaign was resumed without discarding a partial cell, and silently
    keeping one of them would pick an arm at random.
    """
    by = {}
    for r in rows:
        k = tuple(r[c] for c in KEY) + (r["probe_regime"],)
        if k in by:
            raise ReduceError(f"duplicate cell {k}: a resumed campaign must "
                              f"discard the interrupted cell, not append to it")
        by[k] = r

    out = []
    seen = set()
    for r in rows:
        k = tuple(r[c] for c in KEY)
        if k in seen:
            continue
        seen.add(k)
        g = by.get(k + ("gdir",))
        h = by.get(k + ("hitme",))
        out.append((k, g, h))
    return out


def reduce_run(rows):
    paired = []
    for k, g, h in pair_rows(rows):
        rep, pss, direction, rate = k
        row = {
            "rep": int(rep), "pass": pss,
            "pressure_dir": direction, "rate_level": rate,
            "fwd_data_txl_all_data_s": None, "rev_data_txl_all_data_s": None,
            "p_osb_gdir": None, "p_osb_hitme": None,
            "p_snoop_gdir": None, "p_snoop_hitme": None,
            "p_dir_gdir": None, "p_hitme_hitme": None,
            "delta_gdir_ns": None, "delta_hitme_ns": None,
            "exposed_gdir_ns": None,
            "gdir_admitted": 0, "hitme_admitted": 0,
            "gate_bits": "", "note": "",
        }
        if g is not None:
            row["fwd_data_txl_all_data_s"] = _f(g, "fwd_data_txl_all_data_s")
            row["rev_data_txl_all_data_s"] = _f(g, "rev_data_txl_all_data_s")
            row["p_osb_gdir"] = _f(g, "osb_local_read_per_op")
            row["p_snoop_gdir"] = _f(g, "snoops_local_per_op")
            row["p_dir_gdir"] = _f(g, "dir_lookup_snp_per_op")
            row["delta_gdir_ns"] = _f(g, "delta_latency_ns")
            row["gdir_admitted"] = int(admitted(g))
            row["gate_bits"] = g.get("gate_bits", "")
        if h is not None:
            row["p_osb_hitme"] = _f(h, "osb_local_read_per_op")
            row["p_snoop_hitme"] = _f(h, "snoops_local_per_op")
            row["p_hitme_hitme"] = _f(h, "hitme_hit_per_op")
            row["delta_hitme_ns"] = _f(h, "delta_latency_ns")
            row["hitme_admitted"] = int(admitted(h))
            if row["fwd_data_txl_all_data_s"] is None:
                row["fwd_data_txl_all_data_s"] = _f(h, "fwd_data_txl_all_data_s")
                row["rev_data_txl_all_data_s"] = _f(h, "rev_data_txl_all_data_s")

        notes = []
        if g is None:
            notes.append("missing gdir arm")
        if h is None:
            notes.append("missing hitme arm")
        if g is not None and not row["gdir_admitted"]:
            notes.append("gdir gates: " + ",".join(failed_gates(g)))
        if h is not None and not row["hitme_admitted"]:
            notes.append("hitme gates: " + ",".join(failed_gates(h)))

        # exposed_gdir_ns needs BOTH arms and both admitted. A difference
        # against a rejected arm carries that arm's defect, not a measurement.
        if (row["delta_gdir_ns"] is not None and
                row["delta_hitme_ns"] is not None and
                row["gdir_admitted"] and row["hitme_admitted"]):
            row["exposed_gdir_ns"] = row["delta_gdir_ns"] - row["delta_hitme_ns"]
        else:
            notes.append("exposed_gdir_ns not computed")
        row["note"] = "; ".join(notes)
        paired.append(row)
    return paired


def _med(vals):
    vals = [v for v in vals if v is not None]
    return statistics.median(vals) if vals else None


def summarise(paired):
    """Per (dir, rate): the median over reps and passes, and the x it sits at.

    THE MEDIAN, NOT THE MEAN. The ambient traffic on the measured CHA is
    bursty -- an external process touching a line homed there adds a whole
    transaction to the window -- so a single rep can be far off while the bulk
    is tight.
    """
    groups = {}
    for r in paired:
        if not (r["gdir_admitted"] and r["hitme_admitted"]):
            continue
        groups.setdefault((r["pressure_dir"], r["rate_level"]), []).append(r)

    out = []
    for (d, rate), rs in sorted(groups.items()):
        x_fwd = _med([r["fwd_data_txl_all_data_s"] for r in rs])
        x_rev = _med([r["rev_data_txl_all_data_s"] for r in rs])
        out.append({
            "pressure_dir": d, "rate_level": rate, "n": len(rs),
            "fwd_data_txl_all_data_s": x_fwd, "rev_data_txl_all_data_s": x_rev,
            # x is the RETURNED-DATA rate of the direction this cell drives
            # (X_COL): fwd -> S0's Tx, rev -> S1's Tx.
            "x_driven": x_rev if d == "rev" else x_fwd,
            "p_osb_gdir": _med([r["p_osb_gdir"] for r in rs]),
            "p_osb_hitme": _med([r["p_osb_hitme"] for r in rs]),
            "p_snoop_gdir": _med([r["p_snoop_gdir"] for r in rs]),
            "p_snoop_hitme": _med([r["p_snoop_hitme"] for r in rs]),
            "p_dir_gdir": _med([r["p_dir_gdir"] for r in rs]),
            "p_hitme_hitme": _med([r["p_hitme_hitme"] for r in rs]),
            "delta_gdir_ns": _med([r["delta_gdir_ns"] for r in rs]),
            "delta_hitme_ns": _med([r["delta_hitme_ns"] for r in rs]),
            "exposed_gdir_ns": _med([r["exposed_gdir_ns"] for r in rs]),
        })
    return out


def verdict(summary, osb_drop=0.20, snoop_lo=0.70, snoop_hi=1.40,
            exposed_min=3.0):
    """Judge H0 / H2+H3 / H5 per direction. Returns {dir: (label, why)}.

    THE THREE-PART RULE, and each clause is load-bearing:
      * p_osb must FALL relative to that direction's own parked baseline. The
        HitMe arm's baseline is about 2 per op (its construction adds an
        S1-local request of its own), so the comparison is always WITHIN a
        regime and never between them.
      * p_snoop must stay near 1: if the snoop went away, this is not the same
        transaction and "backoff" is the wrong word.
      * exposed_gdir_ns must rise: without it, a latency slope is link
        queueing, which is H5 and is expected under every hypothesis.

    AND THE ORDER OF THE CLAUSES MATTERS SINCE THE TRAFFIC CLASS CHANGED.
    p_osb is checked FIRST and is necessary. A peer-memory cold read loads the
    target socket's iMC, and for `rev` that is the socket holding the
    directory -- so exposed_gdir_ns can rise purely because the GDir arm's
    directory read queued behind the pressure while the HitMe arm, which never
    reads the directory, paid nothing. That shape is H5', memory-controller
    queueing, and it is reported as queueing. Only a p_osb that actually fell
    licenses the word "backoff", because nothing about iMC occupancy moves an
    OSB counter.
    """
    out = {}
    for d in sorted({s["pressure_dir"] for s in summary}):
        rows = [s for s in summary if s["pressure_dir"] == d]
        base = next((s for s in rows if s["rate_level"] == "parked"), None)
        loaded = [s for s in rows if s["rate_level"] != "parked"]
        if not loaded:
            out[d] = ("NO DATA", "no loaded rung was admitted")
            continue
        top = max(loaded, key=lambda s: (s["x_driven"] or 0.0))

        if base is None or base["p_osb_gdir"] is None or top["p_osb_gdir"] is None:
            out[d] = ("NO DATA", "no parked baseline to compare against")
            continue

        b, t = base["p_osb_gdir"], top["p_osb_gdir"]
        drop = (b - t) / b if b else 0.0
        snoop_ok = (top["p_snoop_gdir"] is not None and
                    snoop_lo <= top["p_snoop_gdir"] <= snoop_hi)
        exp = top["exposed_gdir_ns"]
        exp_ok = exp is not None and exp >= exposed_min

        why = (f"p_osb {b:.3f} -> {t:.3f} ({drop*100:+.1f} %), "
               f"p_snoop {top['p_snoop_gdir']}, "
               f"exposed_gdir {exp}, at x = {top['x_driven']:.3g} "
               f"ALL_DATA events/s")

        # The target socket whose iMC this direction loads, for the H5'
        # message: fwd reads node-0 memory (S0), rev reads node-1 (S1).
        tgt = "S1" if d == "rev" else "S0"
        gdir_confound = (" -- and `rev` loads the S1 iMC, which is where the "
                         "directory lives, so this is the confound H5' names"
                         if d in ("rev", "bidir") else "")

        if drop >= osb_drop and snoop_ok and exp_ok:
            out[d] = ("H2+H3: OSB backoff COVARIES with GDir exposure "
                      f"(peer-memory pressure also loads the {tgt} iMC, so "
                      "this is covariation, not an isolated UPI cause)", why)
        elif drop >= osb_drop and not snoop_ok:
            out[d] = ("AMBIGUOUS: p_osb fell but the snoop did not survive "
                      "-- this is not the same transaction", why)
        elif drop < osb_drop and exp_ok:
            # THE SHAPE THE NEW TRAFFIC CLASS MAKES POSSIBLE, and the one an
            # unwary reader would call backoff: the GDir arm slowed relative
            # to HitMe, but the OSB counter never moved. The HitMe control
            # does NOT subtract this, because the HitMe arm does not read the
            # directory at all.
            out[d] = ("H5': exposed_gdir rose with p_osb FLAT -- "
                      f"iMC/link QUEUEING at {tgt}, NOT OSB backoff" +
                      gdir_confound, why)
        elif drop < osb_drop and (top["delta_gdir_ns"] or 0.0) > 0.0:
            out[d] = ("H5: pure UPI queueing, no OSB backoff", why)
        else:
            out[d] = ("H0: no backoff in the reachable range", why)
    return out


def write_csv(path, rows, fields):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=fields, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", required=True, help="the run directory")
    ap.add_argument("--exposed-min", type=float, default=3.0,
                    help="ns of exposed_gdir needed to call H3")
    ap.add_argument("--osb-drop", type=float, default=0.20,
                    help="fractional fall in p_osb needed to call backoff")
    a = ap.parse_args(argv)

    rows = load(a.run)
    paired = reduce_run(rows)
    summary = summarise(paired)
    v = verdict(summary, osb_drop=a.osb_drop, exposed_min=a.exposed_min)

    ana = os.path.join(a.run, "analysis")
    write_csv(os.path.join(ana, "paired.csv"), paired, list(paired[0].keys()))
    if summary:
        write_csv(os.path.join(ana, "summary.csv"), summary,
                  list(summary[0].keys()))
    gates = [{"order_idx": r["order_idx"], "logical_cell_id": r["logical_cell_id"],
              "gate_bits": r["gate_bits"], "admitted": int(admitted(r)),
              "failed": ",".join(failed_gates(r))} for r in rows]
    write_csv(os.path.join(ana, "gates.csv"), gates, list(gates[0].keys()))

    n_ok = sum(1 for r in rows if admitted(r))
    print(f"rows {len(rows)}  admitted {n_ok}  pairs {len(paired)}  "
          f"complete pairs {sum(1 for p in paired if p['exposed_gdir_ns'] is not None)}")
    print()
    print(f"{'dir':<7}{'rate':<9}{'n':>3} {'x(ALL_DATA/s)':>14} "
          f"{'p_osb_g':>8}{'p_osb_h':>8}{'p_snp_g':>8}{'p_dir_g':>8}"
          f"{'d_gdir':>8}{'d_hitme':>8}{'exposed':>9}")
    for s in summary:
        def q(x, w=8, p=3):
            return f"{x:{w}.{p}f}" if x is not None else " " * (w - 1) + "-"
        print(f"{s['pressure_dir']:<7}{s['rate_level']:<9}{s['n']:>3} "
              f"{(s['x_driven'] or 0):>14.4g} "
              f"{q(s['p_osb_gdir'])}{q(s['p_osb_hitme'])}{q(s['p_snoop_gdir'])}"
              f"{q(s['p_dir_gdir'])}"
              f"{q(s['delta_gdir_ns'],8,1)}{q(s['delta_hitme_ns'],8,1)}"
              f"{q(s['exposed_gdir_ns'],9,2)}")
    print()
    for d, (label, why) in sorted(v.items()):
        print(f"  {d:<7} {label}")
        print(f"          {why}")

    with open(os.path.join(ana, "verdict.json"), "w") as fh:
        json.dump({"verdict": {k: {"label": a_, "why": b_}
                               for k, (a_, b_) in v.items()},
                   "summary": summary}, fh, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
