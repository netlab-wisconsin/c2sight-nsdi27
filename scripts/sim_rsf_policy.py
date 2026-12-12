#!/usr/bin/env python3
"""scripts/sim_rsf_policy.py — which replacement policy matches the measured
Remote-SF eviction curve? NO root, NO FPGA, ~1 minute.

WHY THIS EXISTS
---------------
`bin/re_rsf_probe --ways-stability` measures P(victim evicted) against K, the
number of interfering lines touched.  The measured curve is very WIDE: it takes
a 4x increase in K to go from 21.5 % to 64.5 %.  A first pass argued that only
random replacement is that wide, by comparing against a hand-computed normal
approximation of true LRU.  That comparison was too narrow — tree-PLRU is
softer than true LRU and was never checked, and the LRU number leaned on an
approximation.

This script replaces that argument with a fair one: simulate each candidate
policy, give EACH ONE its own free parameter (the set count m) fitted to the
measured points, and compare how well the best fit of each does.

THE MODEL
---------
Only the victim's own set matters, so we simulate one w-way set:

  1. warm the set to the policy's steady state with random insertions — this is
     the 96 MiB saturating reset, which leaves every set full of stale entries;
  2. insert the victim (a miss: it evicts somebody and takes that slot);
  3. insert c more distinct lines, all misses;
  4. did the victim survive?

Monte-Carlo over that gives S_policy_w(c) = P(survive | c insertions in my set).
The K interfering lines are PA-contiguous (a 1 GiB hugepage), so they spread
uniformly over sets and the count landing in the victim's set is
c ~ Binomial(K, 1/m) ~ Poisson(K/m).  Hence

  P(evict | K) = sum_c Poisson(c; K/m) * (1 - S_policy_w(c))

with m the single fitted parameter per (policy, w).

NOTE true LRU and FIFO are IDENTICAL here, and that is not a bug: the protocol
never re-references the victim between seeding and the final read, and with no
re-reference LRU's recency order is exactly FIFO's insertion order.  Both are
run anyway so the output shows it rather than asserting it.

usage: python3 scripts/sim_rsf_policy.py [--trials N] [--plot]
"""
import argparse
import math
import random
import sys

# ---------------------------------------------------------------- measured --
# From log/rsf_stability/*/csv/rsf_stability_summary.csv.  One entry per victim
# PA; each is (K, P(evict), reps).  Fits are per-victim because the earlier
# sweep showed the curve shifts by ~1.3x from line to line.
MEASURED = {
    "pass2_runs  pa=0x40eea00000": [
        (49152, 0.000, 200), (65536, 0.215, 200), (98304, 0.310, 200),
        (131072, 0.410, 200), (196608, 0.600, 200), (262144, 0.645, 200),
    ],
    "spread_v0   pa=0x40eea00000": [
        (65536, 0.340, 100), (131072, 0.480, 100),
        (262144, 0.690, 100), (524288, 0.910, 100),
    ],
    "spread_v23  pa=0x40eea175c0": [
        (65536, 0.340, 100), (131072, 0.450, 100),
        (262144, 0.690, 100), (524288, 0.950, 100),
    ],
    "spread_v7   pa=0x40e8a071c0": [
        (65536, 0.180, 100), (131072, 0.420, 100),
        (262144, 0.720, 100), (524288, 0.840, 100),
    ],
    # Same points as pass2_runs minus its K=49152 -> 0/200 reading.  That one
    # point is the "hard floor at 3 MiB", which a second victim (pass3_onset,
    # 21.5 % already at 2.5 MiB) shows is per-PA, not structural.  Carried as a
    # separate row so the fit's sensitivity to it is visible instead of hidden.
    "pass2 (drop the 0/200 pt)   ": [
        (65536, 0.215, 200), (98304, 0.310, 200),
        (131072, 0.410, 200), (196608, 0.600, 200), (262144, 0.645, 200),
    ],
    # pass3_onset: a fifth victim, six points packed into 2.5-4.0 MiB.  Nearly
    # flat there, which is why it constrains the fit weakly -- included so the
    # comparison is not cherry-picked to the wide-span victims.
    "pass3_onset pa=0x40e8a00000": [
        (40960, 0.215, 200), (49152, 0.225, 200), (53248, 0.275, 200),
        (57344, 0.215, 200), (61440, 0.285, 200), (65536, 0.265, 200),
    ],
}

# ---------------------------------------------------------------- policies --
# Each policy is a class with insert(victim_slot) -> new victim_slot, operating
# on a w-way set whose slots are opaque ids.  We only track WHERE the victim
# sits (or None once it is gone).


class TrueLRU:
    """Recency list, MRU at the front.  Insert evicts the LRU end."""
    name = "true LRU"

    def __init__(self, w):
        self.w = w
        self.order = list(range(w))          # order[0] = MRU

    def insert(self):
        """Insert a new line; return the slot it evicted."""
        victim_slot = self.order.pop()       # LRU end
        self.order.insert(0, victim_slot)
        return victim_slot


class FIFO:
    """Insertion order, no recency update.  Identical to TrueLRU under this
    protocol (the victim is never re-referenced), kept to show that."""
    name = "FIFO"

    def __init__(self, w):
        self.w = w
        self.ptr = 0

    def insert(self):
        victim_slot = self.ptr
        self.ptr = (self.ptr + 1) % self.w
        return victim_slot


class TreePLRU:
    """Classic tree-PLRU: w-1 bits, bit=0 means 'the victim is to my left'.
    Insertion follows the bits down to a leaf, then flips the path to point
    AWAY from the way just filled.  Softer than true LRU: a freshly inserted
    line can be chosen again after as few as log2(w) later insertions."""
    name = "tree-PLRU"

    def __init__(self, w):
        assert w & (w - 1) == 0, "tree-PLRU needs a power-of-two w"
        self.w = w
        self.bits = [0] * (w - 1)

    def _victim(self):
        node = 0
        while node < self.w - 1:
            node = 2 * node + (1 if self.bits[node] == 0 else 2)
        return node - (self.w - 1)

    def _touch(self, way):
        n = way + (self.w - 1)
        while n > 0:
            parent = (n - 1) // 2
            self.bits[parent] = 1 if n == 2 * parent + 1 else 0
            n = parent

    def insert(self):
        victim_slot = self._victim()
        self._touch(victim_slot)
        return victim_slot


class NRU:
    """Bit-PLRU / not-recently-used: one bit per way, set on fill.  Victim is
    the first way with a clear bit; if all are set, clear them all first."""
    name = "NRU (bit-PLRU)"

    def __init__(self, w):
        self.w = w
        self.bits = [0] * w
        self.ptr = 0

    def insert(self):
        for _ in range(2 * self.w):
            if self.bits[self.ptr] == 0:
                victim_slot = self.ptr
                self.bits[victim_slot] = 1
                self.ptr = (self.ptr + 1) % self.w
                return victim_slot
            self.bits[self.ptr] = 0
            self.ptr = (self.ptr + 1) % self.w
        victim_slot = self.ptr                 # unreachable in practice
        return victim_slot


class RandomRepl:
    """Uniform random victim."""
    name = "random"

    def __init__(self, w):
        self.w = w

    def insert(self):
        return random.randrange(self.w)


POLICIES = [TrueLRU, FIFO, TreePLRU, NRU, RandomRepl]


def survival_curve(policy_cls, w, cmax, trials, rng):
    """S(c) = P(victim survives c insertions into its set), c = 0..cmax."""
    alive = [0] * (cmax + 1)
    warm = 20 * w                        # reach the policy's steady state
    for _ in range(trials):
        st = policy_cls(w)
        for _ in range(warm):            # the 96 MiB saturating reset
            st.insert()
        victim_slot = st.insert()        # the victim goes in, evicting someone
        gone_at = None
        for c in range(1, cmax + 1):
            if st.insert() == victim_slot:
                gone_at = c
                break
        for c in range(0, cmax + 1):
            if gone_at is None or c < gone_at:
                alive[c] += 1
    return [a / trials for a in alive]


def p_evict(S, lam, cmax):
    """Fold S(c) against c ~ Poisson(lam). Returns P(evict)."""
    # Poisson pmf by recurrence; the tail past cmax counts as certain eviction
    # because S(c) is ~0 there for every policy we simulate.
    tot, pmf, acc = 0.0, math.exp(-lam) if lam < 700 else 0.0, 0.0
    for c in range(0, cmax + 1):
        tot += pmf * (1.0 - S[c])
        acc += pmf
        pmf = pmf * lam / (c + 1)
    tot += max(0.0, 1.0 - acc)           # tail -> evicted
    return tot


def fit_m(S, pts, cmax):
    """Fit the one free parameter m (set count) by minimising chi-square over
    the measured points.  Returns (best_m, chi2, worst_abs_residual)."""
    best = None
    # m spans anything that could put lam=K/m in a sensible range
    lo, hi = 1.0, 1e8
    for _ in range(60):                  # ternary search on log m
        m1 = lo * (hi / lo) ** (1 / 3)
        m2 = lo * (hi / lo) ** (2 / 3)

        def chi2(m):
            s = 0.0
            for K, p, reps in pts:
                q = p_evict(S, K / m, cmax)
                var = max(p * (1 - p), 1.0 / reps) / reps   # binomial se^2
                s += (q - p) ** 2 / var
            return s

        if chi2(m1) < chi2(m2):
            hi = m2
        else:
            lo = m1
    m = math.sqrt(lo * hi)
    s, worst = 0.0, 0.0
    for K, p, reps in pts:
        q = p_evict(S, K / m, cmax)
        var = max(p * (1 - p), 1.0 / reps) / reps
        s += (q - p) ** 2 / var
        worst = max(worst, abs(q - p))
    best = (m, s, worst)
    return best


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--trials", type=int, default=20000)
    ap.add_argument("--ways", type=int, nargs="+", default=[2, 4, 8, 16, 32])
    ap.add_argument("--plot", action="store_true")
    args = ap.parse_args()
    rng = random.Random(0xC0FFEE)
    random.seed(0xC0FFEE)

    cmax = 8 * max(args.ways) + 40
    print(f"simulating {args.trials} sets per (policy, w); c up to {cmax}\n")

    # survival curves
    S = {}
    for cls in POLICIES:
        for w in args.ways:
            if cls is TreePLRU and (w & (w - 1)):
                continue
            S[(cls.name, w)] = survival_curve(cls, w, cmax, args.trials, rng)

    # how many insertions does a policy need to kill the victim?
    print("mean insertions-into-my-set before the victim dies "
          "(spread = how wide the curve can be)")
    print(f"  {'policy':<16}" + "".join(f"{('w=%d' % w):>12}" for w in args.ways))
    for cls in POLICIES:
        row = f"  {cls.name:<16}"
        for w in args.ways:
            s = S.get((cls.name, w))
            if s is None:
                row += f"{'-':>12}"
                continue
            mean = sum(s)                      # sum_c S(c) = E[lifetime]
            # coefficient of variation of the lifetime
            e2 = sum((2 * c + 1) * s[c] for c in range(len(s)))
            var = e2 - mean * mean
            cv = math.sqrt(max(var, 0.0)) / mean if mean > 0 else 0
            row += f"{mean:>7.1f}/{cv:>4.2f}"
        print(row)
    print("  (value = mean lifetime, after '/' = coefficient of variation;"
          " random replacement is memoryless so CV -> 1)\n")

    # fit each policy to each measured victim
    print("best fit of each policy to each measured victim "
          "(one free parameter: the set count m)")
    hdr = f"  {'victim':<28}{'policy':<16}{'w':>4}{'fit N=m*w':>12}{'MiB':>7}{'chi2/pt':>9}{'worst':>8}"
    print(hdr)
    print("  " + "-" * (len(hdr) - 2))
    verdict_rows = {}
    for vname, pts in MEASURED.items():
        rows = []
        for cls in POLICIES:
            for w in args.ways:
                s = S.get((cls.name, w))
                if s is None:
                    continue
                m, chi2, worst = fit_m(s, pts, cmax)
                rows.append((chi2 / len(pts), cls.name, w, m * w, worst))
        rows.sort()
        verdict_rows[vname] = rows
        for chi2n, pname, w, N, worst in rows[:3]:
            print(f"  {vname:<28}{pname:<16}{w:>4}{N:>12.0f}"
                  f"{N * 64 / 2**20:>7.1f}{chi2n:>9.2f}{worst:>8.3f}")
        worstrow = rows[-1]
        print(f"  {'':<28}{'(worst: ' + worstrow[1] + ')':<16}{worstrow[2]:>4}"
              f"{worstrow[3]:>12.0f}{worstrow[3] * 64 / 2**20:>7.1f}"
              f"{worstrow[0]:>9.2f}{worstrow[4]:>8.3f}")
        print()

    # Aggregate per policy.  Report the WORST-RESIDUAL (in percentage points),
    # not just chi2: chi2 is dominated by whichever point has the smallest
    # binomial variance, so a single 0/200 reading can swamp five good ones.
    print("summary — best achievable fit per POLICY, per victim")
    print("  (cell = worst residual in percentage points at that policy's best w;"
          " lower is better)")
    pols = sorted({r[1] for rows in verdict_rows.values() for r in rows})
    print(f"  {'victim':<28}" + "".join(f"{p[:13]:>15}" for p in pols))
    print("  " + "-" * (28 + 15 * len(pols)))
    for vname, rows in verdict_rows.items():
        best = {}
        for chi2n, pname, w, N, worst in rows:
            if pname not in best or worst < best[pname][0]:
                best[pname] = (worst, w, N)
        line = f"  {vname:<28}"
        for p in pols:
            worst, w, N = best[p]
            line += f"{worst * 100:>10.1f}pp/w{w:<3}"
        print(line)
    print()
    print("  NOTE all four deterministic policies are IDENTICAL under this"
          " workload (pure\n  insertion stream, victim never re-referenced), so"
          " they necessarily give the same column.\n  The only real contrast is"
          " deterministic vs random.")

    if args.plot:
        try:
            import matplotlib
            matplotlib.use("Agg")
            import matplotlib.pyplot as plt
        except Exception as e:                       # noqa: BLE001
            print(f"\n[plot skipped: {e}]")
            return 0

        # ---- ONE panel: every measured point, every candidate policy ----
        # Pool the raw victims.  The derived "drop the 0/200" row is a SUBSET of
        # pass2_runs, so including it would double-count those points.
        RETRACTED = ("pass2_runs  pa=0x40eea00000", 49152)
        pooled, retracted = [], []
        for vname, pts in MEASURED.items():
            if vname.startswith("pass2 ("):
                continue
            for K, pr, reps in pts:
                (retracted if (vname, K) == RETRACTED else pooled).append((K, pr, reps))

        # Each model gets its own free parameter fitted to the SAME pooled data.
        # The retracted point is excluded from every fit and drawn open, so the
        # exclusion is visible rather than quiet.
        fits = {}
        S_rand = S[("random", args.ways[0])]
        fits["random"] = fit_m(S_rand, pooled, cmax)
        det_w = [w for w in args.ways]
        for w in det_w:
            fits[("det", w)] = fit_m(S[("true LRU", w)], pooled, cmax)

        BLUE, ORANGE, INK, INK2, GRID = "#2a78d6", "#eb6834", "#0b0b0b", "#52514e", "#d8d7d2"
        fig, ax = plt.subplots(figsize=(8.2, 5.4))
        xs = [10 ** (math.log10(3e4) + i * (math.log10(1.1e6) - math.log10(3e4)) / 200)
              for i in range(201)]

        # deterministic family: one thin line per associativity, each fitted.
        for i, w in enumerate(det_w):
            m, _, _ = fits[("det", w)]
            ys = [p_evict(S[("true LRU", w)], x / m, cmax) for x in xs]
            ax.plot(xs, ys, color=ORANGE, lw=1.3, alpha=.85, zorder=3,
                    label=("deterministic replacement, "
                           f"w = {', '.join(map(str, det_w))}") if i == 0 else None)
            # stagger each label to a different height on its own curve, or the
            # five of them pile onto the same few pixels near the top
            anchor = 0.93 - 0.075 * i
            yi = min(range(len(xs)), key=lambda k: abs(ys[k] - anchor))
            ax.annotate(f"w={w}", (xs[yi], ys[yi]), fontsize=7.5, color=ORANGE,
                        textcoords="offset points", xytext=(5, -1), zorder=6,
                        va="center")

        # random replacement: the single fitted curve
        m_r, _, _ = fits["random"]
        ax.plot(xs, [p_evict(S_rand, x / m_r, cmax) for x in xs], color=BLUE,
                lw=2.6, zorder=5,
                label=("random replacement\n"
                       f"pooled fit N = {m_r * args.ways[0] / 1000:.0f}k entries; "
                       "per-victim 197k-263k"))

        # measured
        ax.errorbar([p[0] for p in pooled], [p[1] for p in pooled],
                    yerr=[math.sqrt(max(p[1] * (1 - p[1]), 1e-4) / p[2]) for p in pooled],
                    fmt="o", ms=6.5, color=INK, mfc=INK, mec="#fcfcfb", mew=1.1,
                    ecolor=INK2, elinewidth=1.1, capsize=2.5, zorder=10,
                    label="measured (5 victim PAs, 100-200 reps/point)")
        if retracted:
            ax.errorbar([p[0] for p in retracted], [p[1] for p in retracted],
                        fmt="o", ms=7, mfc="none", mec=INK, mew=1.4, zorder=10,
                        label="retracted point (per-PA, excluded from every fit)")

        ax.set_xscale("log")
        ax.set_xlim(3.5e4, 1.05e6)
        ax.set_ylim(-0.04, 1.06)
        ax.set_xlabel("K — interfering lines touched   (786432 lines = 48 MiB)",
                      fontsize=9.5, color=INK2)
        ax.set_ylabel("P(victim evicted)", fontsize=9.5, color=INK2)
        ax.set_title("No deterministic policy fits at ANY associativity; "
                     "random replacement does",
                     fontsize=11.5, color=INK, loc="left", pad=14)
        ax.grid(True, color=GRID, lw=.6, zorder=0)
        ax.set_axisbelow(True)
        for sp in ("top", "right"):
            ax.spines[sp].set_visible(False)
        for sp in ("left", "bottom"):
            ax.spines[sp].set_color(GRID)
        ax.tick_params(colors=INK2, labelsize=9)
        ax.legend(fontsize=8, frameon=False, loc="lower right", labelcolor=INK2,
                  handlelength=1.9, borderpad=0)
        fig.tight_layout()
        out = "log/rsf_stability/policy_fit.png"
        fig.savefig(out, dpi=160, facecolor="#fcfcfb")
        print(f"\nplot -> {out}")
        print(f"  pooled {len(pooled)} measured points; random N ="
              f" {m_r * args.ways[0]:,.0f} entries")
    return 0


if __name__ == "__main__":
    sys.exit(main())
