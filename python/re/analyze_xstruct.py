#!/usr/bin/env python3
"""Analyzer for `bin/re_addr_map_probe --mode xstruct` — do the SF/ED and the
LLC/TD share capacity in one (CHA, set)?

Design spec:  doc/specs/2026-08-23-ed-td-floating-ways-ds.zh.md
Owner of results: doc/opened_issues/sf_ed_td_shared_structure.md

The probe installs `m` LLC-resident victims in one (CHA, set), then hands `n`
congruent lines to helper cores to hold private-E (ED occupancy), then times a
single read of one victim. This reads `csv/xstruct.csv` and answers three
questions:

  matrix     The mean victim drop rate per (m, n), i.e. the figure, as text.
  fit        The two capacities (W_ED, W_LLC) that best explain the WHOLE
             matrix under the migration model: the ED holds min(n, W_ED)
             entries, everything above that migrates into this LLC set
             (measured 2026-08-23, doc/opened_issues/sf_evict_destination/),
             and victims die only when m + migrants exceeds W_LLC.
  verdict    W_dir = W_ED + W_LLC is how many tags provably coexist in one
             set. `[Y19]`'s floating-ways model predicts FEWER than the sum of
             the two measured capacities; a hard partition predicts exactly
             the sum. The discriminating region is n <= W_ED, where no
             migration exists and a shared pool is the ONLY way a victim can
             die.

`--selftest` runs the pure functions against synthetic cells and needs no run
directory, no root and no hardware.
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from re_common import read_csv  # noqa: E402

# The nominal per-set geometry this die is expected to have, used ONLY to
# label the verdict -- never to fit. LLC: 61440K / 15 ways / 64 B / 32 slices
# = 2048 sets (lscpu). ED: the 2026-08-21 way ramp and the 2026-08-23
# evict-dest cliff.
W_ED_NOMINAL = 25
W_LLC_NOMINAL = 15


# ------------------------------------------------------------- the model ---

def model_drop(m: int, n: int, w_ed: int, w_llc: int) -> float:
    """Predicted victim drop rate (%) under the migration model.

    Pure counting, no policy: the first w_ed pressure lines fit in the ED and
    are invisible to the LLC set; each one beyond that back-invalidates an
    older ED entry, which migrates into THIS LLC set. The set then holds
    m + migrants lines in w_llc ways, and the excess is evicted oldest-first,
    which is the victims. Nothing here lets ED pressure touch a victim while
    n <= w_ed -- that is exactly the H-P prediction the experiment tests.
    """
    if m < 1:
        return 0.0
    migrants = max(0, n - w_ed)
    dead = min(m, max(0, m + migrants - w_llc))
    return 100.0 * dead / m


def fit_capacities(cells: list[dict], w_ed_range=range(18, 33),
                   w_llc_range=range(8, 22)) -> dict:
    """Grid-search (W_ED, W_LLC) against every (m, n) cell of one row.

    Returns the best pair, its RMS error in percentage points, and the runner
    up -- a fit whose runner-up is nearly as good has not pinned anything, and
    the caller must say so rather than quoting the winner.
    """
    scored = []
    for we in w_ed_range:
        for wl in w_llc_range:
            se = 0.0
            for c in cells:
                d = model_drop(int(c["m"]), int(c["n"]), we, wl) - float(c["drop"])
                se += d * d
            scored.append((se / max(1, len(cells))) ** 0.5, )
            scored[-1] = ((se / max(1, len(cells))) ** 0.5, we, wl)
    scored.sort()
    best = scored[0]
    nxt = scored[1] if len(scored) > 1 else best
    return {"w_ed": best[1], "w_llc": best[2], "rms_pct": best[0],
            "w_dir": best[1] + best[2],
            "runner_up": {"w_ed": nxt[1], "w_llc": nxt[2], "rms_pct": nxt[0]},
            "cells": len(cells)}


def crossing(ladder: list[tuple[int, float]], level: float = 50.0) -> float | None:
    """First upward crossing of @level, linearly interpolated.

    Mirrors src/re/am_xstruct.c am_xs_cross() -- including that "never
    crossed" is None and not 0, because a flat row IS the hard-partition
    signature.
    """
    if not ladder:
        return None
    lad = sorted(ladder)
    if lad[0][1] >= level:
        return float(lad[0][0])
    for i in range(1, len(lad)):
        if lad[i][1] < level:
            continue
        dy = lad[i][1] - lad[i - 1][1]
        dx = float(lad[i][0] - lad[i - 1][0])
        if dy <= 0 or dx <= 0:
            return float(lad[i][0])
        return lad[i - 1][0] + dx * (level - lad[i - 1][1]) / dy
    return None


def max_drop_below(cells: list[dict], n_max: int) -> tuple[float, int, int]:
    """The worst drop anywhere in the region where NO migration can exist.

    This single number is the experiment's verdict: under any shared-pool
    model with m = W_LLC the victims must already be dying here.
    Returns (drop_pct, m, n) of the worst cell.
    """
    reg = [c for c in cells if int(c["n"]) <= n_max]
    if not reg:
        return (0.0, 0, 0)
    w = max(reg, key=lambda c: float(c["drop"]))
    return (float(w["drop"]), int(w["m"]), int(w["n"]))


# -------------------------------------------------------------- loading ----

def load_cells(run: Path) -> list[dict]:
    """Per (fill, pressure, m, n) mean drop rate over the run's targets."""
    rows = read_csv(run / "csv" / "xstruct.csv")
    acc: dict[tuple, list[float]] = {}
    for r in rows:
        key = (r["fill"], r["pressure"], int(r["m"]), int(r["n"]))
        acc.setdefault(key, []).append(float(r["dram_pct"]))
    out = []
    for (fill, press, m, n), v in sorted(acc.items()):
        out.append({"fill": fill, "pressure": press, "m": m, "n": n,
                    "drop": sum(v) / len(v), "targets": len(v),
                    "worst": max(v)})
    return out


def rows_of(cells: list[dict]) -> dict:
    """Split by (fill, pressure) -- one experimental row each."""
    out: dict[tuple, list[dict]] = {}
    for c in cells:
        out.setdefault((c["fill"], c["pressure"]), []).append(c)
    return out


# --------------------------------------------------------------- report ----

def report(run: Path) -> str:
    cells = load_cells(run)
    if not cells:
        return f"{run}: no csv/xstruct.csv cells\n"
    txt = [f"== {run} =="]
    for (fill, press), rc in sorted(rows_of(cells).items()):
        ms = sorted({c["m"] for c in rc})
        ns = sorted({c["n"] for c in rc})
        ntg = max(c["targets"] for c in rc)
        txt.append(f"\n-- fill={fill} pressure={press}  ({ntg} targets) --")
        txt.append("  m\\n |" + "".join(f"{n:6d}" for n in ns))
        for m in ms:
            lad = {c["n"]: c["drop"] for c in rc if c["m"] == m}
            txt.append(f"  {m:<4d}|" + "".join(f"{lad.get(n, 0.0):6.1f}" for n in ns))
        if press != "sf":
            txt.append("  (TD pressure: the ED migration model does not "
                       "describe this row, so no (W_ED, W_LLC) fit is quoted)")
            for m in ms:
                lad = sorted((c["n"], c["drop"]) for c in rc if c["m"] == m)
                txt.append(f"  m={m:<3d} drop at n=3/6/12/24: " + " ".join(
                    f"{dict(lad).get(n, float('nan')):.1f}%" for n in (3, 6, 12, 24)))
            continue
        fit = fit_capacities(rc)
        wd, wm, wn = max_drop_below(rc, fit["w_ed"])
        txt.append(f"  fit: W_ED={fit['w_ed']} W_LLC={fit['w_llc']} "
                   f"-> W_dir={fit['w_dir']} tags coexisting per set "
                   f"(rms {fit['rms_pct']:.2f} pp over {fit['cells']} cells; "
                   f"runner-up {fit['runner_up']['w_ed']}/"
                   f"{fit['runner_up']['w_llc']} at {fit['runner_up']['rms_pct']:.2f} pp)")
        txt.append(f"  worst drop anywhere at n <= W_ED (no migration possible): "
                   f"{wd:.2f}% at m={wm} n={wn}")
        for m in ms:
            lad = sorted((c["n"], c["drop"]) for c in rc if c["m"] == m)
            x = crossing(lad)
            txt.append(f"  m={m:<3d} N*(50%) = "
                       + ("never" if x is None else f"{x:.2f}"))
        nominal = W_ED_NOMINAL + W_LLC_NOMINAL
        if press == "sf":
            txt.append(f"  verdict: W_dir {fit['w_dir']} vs {nominal} = "
                       f"W_ED {W_ED_NOMINAL} + W_LLC {W_LLC_NOMINAL} nominal "
                       f"-> floating ways F = {nominal - fit['w_dir']}")
    return "\n".join(txt) + "\n"


def plot(run: Path, out: Path | None = None) -> Path | None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return None
    cells = load_cells(run)
    rc = rows_of(cells)
    if not rc:
        return None
    fig, axes = plt.subplots(1, len(rc), figsize=(6.2 * len(rc), 4.2),
                             squeeze=False)
    # Okabe-Ito, CVD-safe, one colour per m.
    palette = ["#0072B2", "#009E73", "#E69F00", "#D55E00", "#CC79A7", "#56B4E9"]
    for ax, ((fill, press), cs) in zip(axes[0], sorted(rc.items())):
        # The migration model describes ED pressure only. Under `--pressure
        # llc` the pressure lines go straight into the LLC set, so fitting
        # (W_ED, W_LLC) to that row would put a confident pair of numbers on a
        # curve the model does not describe -- draw the data alone instead.
        ed = press == "sf"
        fit = fit_capacities(cs) if ed else {"w_ed": W_ED_NOMINAL,
                                             "w_llc": W_LLC_NOMINAL}
        ns_all = sorted({c["n"] for c in cs})
        # The migration region, shaded: past W_ED every extra pressure line
        # back-invalidates an older ED entry, and that entry migrates INTO
        # this LLC set. Deaths here are explained without any shared capacity,
        # so only the unshaded half of the plot carries the verdict.
        if ed:
            ax.axvspan(fit["w_ed"] + 0.5, max(ns_all) + 1, color="0.88", zorder=0)
            ax.text(fit["w_ed"] + 1.2, 97, "ED overflow -> ED->TD migration\n"
                    "fills this LLC set", fontsize=7.5, color="0.35", va="top")
        for i, m in enumerate(sorted({c["m"] for c in cs})):
            lad = sorted((c["n"], c["drop"]) for c in cs if c["m"] == m)
            # Model first, as a fat pale halo: where it is invisible the
            # measurement is sitting exactly on top of it.
            if ed:
                ax.plot([n for n, _ in lad],
                        [model_drop(m, n, fit["w_ed"], fit["w_llc"])
                         for n, _ in lad],
                        "-", lw=4.5, color=palette[i % len(palette)], alpha=0.28,
                        zorder=1, solid_capstyle="round")
            ax.plot([n for n, _ in lad], [d for _, d in lad], "-o", ms=3.5,
                    lw=1.3, color=palette[i % len(palette)], label=f"m={m}",
                    zorder=2)
        if ed:
            ax.axvline(fit["w_ed"] + 0.5, color="0.3", lw=1.0, ls=":", zorder=1)
        ax.set_xlim(-1.5, max(ns_all) + 1)
        ax.set_xlabel("n — ED eviction-set size (congruent lines held private-E)")
        ax.set_ylabel("victim drop rate (% of the m LLC lines)")
        ax.set_title(f"fill={fill}  pressure={press}\n"
                     + (f"fit W_ED={fit['w_ed']} W_LLC={fit['w_llc']} "
                        f"(pale band = model)" if ed else
                        "TD pressure -- the ED migration model does not apply"),
                     fontsize=9)
        ax.set_ylim(-3, 103)
        ax.grid(alpha=0.25, lw=0.6)
        ax.legend(fontsize=8, loc="upper left")
    fig.tight_layout()
    figdir = out or (run / "fig")
    figdir.mkdir(exist_ok=True, parents=True)
    p = figdir / "xstruct_drop_vs_n.png"
    fig.savefig(p, dpi=160)
    plt.close(fig)
    return p


# ------------------------------------------------------------- selftest ----

def _selftest() -> int:
    # The model, by hand.
    assert model_drop(16, 0, 25, 15) == 100.0 * 1 / 16
    assert model_drop(15, 24, 25, 15) == 0.0
    assert model_drop(15, 26, 25, 15) == 100.0 * 1 / 15
    assert model_drop(15, 43, 25, 15) == 100.0
    assert model_drop(1, 39, 25, 15) == 0.0
    assert model_drop(1, 43, 25, 15) == 100.0
    assert model_drop(0, 43, 25, 15) == 0.0
    # A synthetic matrix generated BY the model must be recovered by the fit.
    cells = [{"m": m, "n": n, "drop": model_drop(m, n, 25, 15)}
             for m in (1, 5, 10, 15, 16)
             for n in (0, 12, 24, 25, 26, 28, 31, 35, 39, 43)]
    fit = fit_capacities(cells)
    assert (fit["w_ed"], fit["w_llc"]) == (25, 15), fit
    assert fit["rms_pct"] < 1e-9
    assert fit["w_dir"] == 40
    # A shared 37-way pool would show up as a smaller W_dir.
    shared = [{"m": m, "n": n, "drop": model_drop(m, n, 22, 15)}
              for m in (1, 5, 10, 15)
              for n in (0, 12, 20, 21, 22, 23, 24, 26, 31)]
    assert fit_capacities(shared)["w_dir"] == 37
    # Crossings.
    assert crossing([(0, 0.0), (24, 0.0), (25, 100.0)]) == 24.5
    assert crossing([(0, 0.0), (24, 1.0)]) is None
    assert crossing([]) is None
    assert crossing([(4, 80.0), (8, 90.0)]) == 4.0
    # The no-migration region readout.
    assert max_drop_below(cells, 25)[0] == 100.0 * 1 / 16   # the m=16 baseline
    print("analyze_xstruct selftest: OK")
    return 0


def main(argv: list[str]) -> int:
    args = [a for a in argv[1:] if not a.startswith("--")]
    if "--selftest" in argv:
        return _selftest()
    if not args:
        print(__doc__)
        return 2
    for a in args:
        run = Path(a)
        sys.stdout.write(report(run))
        if "--no-plot" not in argv:
            p = plot(run)
            if p:
                print(f"  figure: {p}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
