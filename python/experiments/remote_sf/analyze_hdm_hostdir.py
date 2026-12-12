#!/usr/bin/env python3
"""analyze_hdm_hostdir — Probe A (host-side dir: fine vs coarse) + Probe C
(blind-snoop vs state-correlated) for device_hdm_directory.md.

Usage: cd python/experiments/latency_breakdown && python3 analyze_hdm_hostdir.py <run_base>
"""
import sys
# The shared plotting/trace helpers live in python/lib/ because more than one
# investigation imports them. Same reason src/platform/ exists on the C side.
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)),
                                  "..", "..", "lib"))

import hdm_pmon_lib as L

# Probe A thresholds: HitMe hit-rate and DIR_UPDATE/lookup ratio. Calibrated to the
# prior figures (DRAM ~41% hit / dir_update~lookup; HDM ~0.8% hit / dir_update tiny).
HITRATE_FINE = 15.0      # >= this % HitMe hit -> fine directory
DIRUPD_FINE = 0.25       # >= this dir_update/hitme_lookup ratio -> fine
SNOOP_FLOOR = 0.5        # < this per-op snoop count -> no coherence traffic (tune to
                         # the real magnitudes; guards probe_c against flat-near-zero)


def probe_a(run):
    out = {}
    for key, p in run.items():
        hr = L.hitrate(p)
        lk = p.get("hitme_lookup", 0.0)
        du = p.get("dir_update", 0.0)
        snp = p.get("snoops_sent_all", 0.0)
        dur = (du / lk) if lk else 0.0
        if lk < 1.0 and snp < 1.0:
            v = "no-host-involvement"
        elif hr >= HITRATE_FINE or dur >= DIRUPD_FINE:
            v = "fine-directory"
        else:
            v = "coarse/host-resolve"
        out[key] = dict(hitme_lookup=lk, hitme_hit=p.get("hitme_hit", 0.0),
                        hitrate=hr, dir_update=du, dirupd_ratio=dur,
                        osb_bcst=p.get("osb_bcst", 0.0), snoops=snp, verdict=v)
    return out


def print_probe_a(a):
    print("\n=== Probe A — host-side HDM directory: fine vs coarse ===")
    print(f"{'corner':16}{'lookup':>9}{'hit':>8}{'hit%':>7}{'dir_upd':>9}"
          f"{'du/lk':>7}{'osb':>8}{'snoops':>9}  verdict")
    for (home, node, state) in sorted(a):
        r = a[(home, node, state)]
        print(f"{home + '.' + node + '_' + state:16}{r['hitme_lookup']:>9.1f}{r['hitme_hit']:>8.1f}"
              f"{r['hitrate']:>6.1f}%{r['dir_update']:>9.1f}{r['dirupd_ratio']:>7.2f}"
              f"{r['osb_bcst']:>8.1f}{r['snoops']:>9.1f}  {r['verdict']}")
    # each HDM holder vs the SAME-socket, same-state host-DRAM control
    print("\n  HDM vs same-socket DRAM control (HitMe hit% / dir_update):")
    for (home, node, state) in sorted(a):
        if home != "HDM":
            continue
        h = a[(home, node, state)]
        d = next((a[k] for k in a if k[0] in ("S0", "S1") and k[1] == node and k[2] == state), None)
        if d:
            coarse = h['hitrate'] * 3 < d['hitrate'] and d['hitrate'] >= HITRATE_FINE
            print(f"    {node}_{state}: HDM {h['hitrate']:.1f}%/{h['dir_update']:.0f}"
                  f"  vs  DRAM {d['hitrate']:.1f}%/{d['dir_update']:.0f}"
                  f"  -> {'COARSE (host-resolve)' if coarse else 'comparable/other'}")


def probe_c(run):
    """state-correlation of snoops across HDM holders {I,S,M}, aggregating over holder
    sockets (max). Guards against flat-near-zero (below SNOOP_FLOOR) and a missing I."""
    hdm = [(node, state, run[(home, node, state)])
           for (home, node, state) in run if home == "HDM"]
    if not hdm:
        return None
    by_state = {}
    for node, state, p in hdm:
        by_state.setdefault(state, []).append(p.get("snoops_sent_all", 0.0))
    vals = {s: max(v) for s, v in by_state.items()}   # worst-case snoops per state
    lo, hi = min(vals.values()), max(vals.values())
    spread = (hi - lo) / hi if hi else 0.0
    i_present = "I" in vals
    sm = max(vals.get("S", 0.0), vals.get("M", 0.0))
    if hi < SNOOP_FLOOR:
        verdict = f"inconclusive (all snoops < {SNOOP_FLOOR}/op floor; no coherence traffic)"
    elif spread < 0.25:
        verdict = "blind-snoop / unconditional (holder-independent SNOOPS_SENT)"
    elif i_present and vals["I"] <= lo * 1.5 and sm >= hi * 0.8:
        verdict = "state-correlated host-resolve (I low, S/M high)"
    else:
        verdict = "mixed/inconclusive" + ("" if i_present else " (no I/no-holder corner)")
    return dict(vals=vals, spread=spread, i_present=i_present, verdict=verdict)


def print_probe_c(c):
    print("\n=== Probe C — blind-snoop vs state-correlated ===")
    if not c:
        print("  (no HDM corners)"); return
    print("  SNOOPS_SENT.ALL by state (max over holder sockets):",
          {k: round(v, 1) for k, v in c["vals"].items()})
    print(f"  spread={c['spread']:.2f} i_corner={'yes' if c['i_present'] else 'NO'}"
          f" -> {c['verdict']}")


def main(argv):
    if len(argv) != 2:
        print(__doc__); return 1
    run = L.load_run(argv[1])
    if not run:
        print("no PMON corners found", file=sys.stderr); return 1
    print_probe_a(probe_a(run))
    print_probe_c(probe_c(run))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
