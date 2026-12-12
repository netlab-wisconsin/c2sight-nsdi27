"""run_samples.py — read the two sample artifacts an `exp_*` run now leaves.

Until 2026-08-20 a probe here reduced thousands of per-sample latencies to four
or five numbers and free()d the array, so any percentile nobody thought to
compute at run time could only be recovered by RE-RUNNING THE HARDWARE.  The
census is `doc/opened_issues/sample_data_discarded.md`; the fix is
`src/platform/plat_samples.c`, and this module is its reader.

TWO ARTIFACTS, TWO DIFFERENT QUESTIONS.

  raw_data/         a sparse histogram (samples.txt) of EVERY distribution the run
                    summarised.  It is captured inside plat_dist_u64/_q_u64/
                    _dbl, so it covers all 29 call sites in the repo whether
                    or not the probe knows about it, and it costs ~0.5 MB per
                    run.  Any percentile and the whole CDF come back, to
                    within the record's `unit`.  ORDER does not.

  raw_datadir/      the sample vector itself, IN MEASUREMENT ORDER, as a bare
                    little-endian array per pass plus a head-able index.txt.
                    Only a probe that still holds the original array can write
                    it, so it exists only where someone decided a campaign was
                    worth ~3 MB.  It is the only thing that answers a DRIFT
                    question: did the victim get slower across the window, are
                    the slow samples bunched into the interferer's bursts, is
                    the tail one burst or a steady drip.

UNITS ARE NOT NS.  Both artifacts hold whatever the probe handed the
summariser.  For host_bw_lat_probe that is TSC TICKS FOR A WHOLE SAMPLE, so
ns-per-hop needs the manifest:

    r = Run("log/path1_bw_lat/levels_xcore_.../intraC_LLC_ring_wr")
    ns = r.ns_per_hop(r.vector("c1.t.rep1.co_run"))

A record whose `type` is f64s6 is already a float scaled by 1e6 (ns or GiB/s,
depending on the caller) and needs no manifest at all -- `values()` undoes the
scale for you.

Nothing here needs numpy; `vector()` returns a numpy array when numpy is
importable and an `array.array` otherwise, and both index and slice the same.
"""
import array
import json
import os
import re

try:
    import numpy as _np
except ImportError:                                   # numpy is optional here
    _np = None

_R = re.compile(r"^R seq=(\d+) n=(\d+) unit=(\d+) min=(\d+) max=(\d+) "
                r"type=(\S+) src=(\S+) label=(.*)$")
_V = re.compile(r"^V seq=(\d+) name=(\S+) n=(\d+) width=(\d+) "
                r"min=(\d+) max=(\d+) label=(.*)$")
SCALE_F64 = 1e6                                       # plat_samples.c's scale


class Hist:
    """One sparse histogram record: `bins` is [(key, count), ...] ascending."""

    def __init__(self, seq, n, unit, lo, hi, typ, src, label, bins):
        self.seq, self.n, self.unit = seq, n, unit
        self.min, self.max, self.type, self.src = lo, hi, typ, src
        self.label, self.bins = label, bins

    def _raw(self, key):
        return self.min + key * self.unit

    def _undo(self, v):
        return v / SCALE_F64 if self.type == "f64s6" else float(v)

    def percentile(self, q):
        """Nearest-rank percentile, in the ORIGINAL value domain.

        The rank rule is plat_stats.c's -- floor(q*(n-1)+0.5), 0-based -- so a
        percentile this returns is bit-comparable with one the run printed,
        which is what makes the artifact checkable rather than merely
        plausible.
        """
        want = int(q * (self.n - 1) + 0.5)
        seen = 0
        for key, cnt in self.bins:
            seen += cnt
            if seen > want:
                return self._undo(self._raw(key))
        return self._undo(self.max)

    def cdf(self):
        """[(value, cumulative_fraction), ...] over the non-empty bins."""
        out, seen = [], 0
        for key, cnt in self.bins:
            seen += cnt
            out.append((self._undo(self._raw(key)), seen / self.n))
        return out

    def mean(self):
        """Bin-centre mean.  Exact when unit == 1, which is the usual case."""
        half = (self.unit - 1) / 2.0
        s = sum((self._raw(k) + half) * c for k, c in self.bins)
        return self._undo(s / self.n)

    def __repr__(self):
        return ("<Hist seq=%d n=%d unit=%d type=%s src=%s label=%r>"
                % (self.seq, self.n, self.unit, self.type, self.src,
                   self.label))


class VecInfo:
    """One index.txt line: what raw_datadir holds under this name."""

    def __init__(self, seq, name, n, width, lo, hi, label):
        self.seq, self.name, self.n, self.width = seq, name, n, width
        self.min, self.max, self.label = lo, hi, label

    def __repr__(self):
        return ("<VecInfo %s n=%d width=%d label=%r>"
                % (self.name, self.n, self.width, self.label))


class Run:
    """One `--out-dir` run directory."""

    def __init__(self, path):
        self.path = path
        self._manifest = None

    # ---- manifest --------------------------------------------------------
    @property
    def manifest(self):
        if self._manifest is None:
            with open(os.path.join(self.path, "manifest.json")) as f:
                self._manifest = json.load(f)
        return self._manifest

    def kept_samples(self):
        """(histograms_on, raw_vectors_on, dropped) straight from the manifest.

        Worth checking before trusting either artifact: both sinks REFUSE to
        arm when the filesystem is nearly full, and say so here rather than
        writing a short file that reads as complete.
        """
        m = self.manifest
        # `sample_capture` since 2026-08-20. The sink's first hours wrote
        # `samples`, which COLLIDES with host_bw_lat_probe's --samples option:
        # dump_opts runs later and overwrote the status with the option's
        # integer. An int here therefore means "an early run, status
        # unrecoverable", and it must not be reported as "off" either.
        cap = m.get("sample_capture", m.get("samples"))
        if isinstance(cap, int):
            cap = "unknown:key-collision"
        raw = m.get("sample_capture_raw", m.get("samples_raw"))
        return (cap, raw,
                (m.get("samples_dropped", 0), m.get("samples_raw_dropped", 0)))

    # ---- raw_data/samples.txt --------------------------------------------
    def hist_path(self):
        """Where this run put samples.txt, or None.

        `raw_data/` is the home (plat_report_raw_data); runs from the sink's
        first hours landed in `raw/`. Both are tried, because silently
        returning [] for the older ones is the same "the data looks absent but
        is not" failure this whole module exists to end.
        """
        for sub in ("raw_data", "raw"):
            q = os.path.join(self.path, sub, "samples.txt")
            if os.path.exists(q):
                return q
        return None

    def hists(self, label=None, src=None):
        """Every histogram record, optionally filtered by substring."""
        p = self.hist_path()
        out, pend = [], None
        if p is None:
            return out
        with open(p) as f:
            for line in f:
                if line[0] == "R":
                    m = _R.match(line.rstrip("\n"))
                    pend = m.groups() if m else None
                elif line[0] == "H" and pend:
                    bins = [(int(a), int(b)) for a, b in
                            (t.split(":") for t in line[1:].split())]
                    h = Hist(int(pend[0]), int(pend[1]), int(pend[2]),
                             int(pend[3]), int(pend[4]), pend[5], pend[6],
                             pend[7], bins)
                    pend = None
                    if label and label not in h.label:
                        continue
                    if src and src != h.src:
                        continue
                    out.append(h)
        return out

    # ---- raw_datadir/ ----------------------------------------------------
    def index(self):
        """name -> VecInfo for every stored vector."""
        p = os.path.join(self.path, "raw_datadir", "index.txt")
        out = {}
        if not os.path.exists(p):
            return out
        with open(p) as f:
            for line in f:
                m = _V.match(line.rstrip("\n"))
                if m:
                    g = m.groups()
                    out[g[1]] = VecInfo(int(g[0]), g[1], int(g[2]), int(g[3]),
                                        int(g[4]), int(g[5]), g[6])
        return out

    def vector(self, name):
        """The samples under @name, in measurement order.

        Raises KeyError if the run does not carry it -- which is the honest
        answer for every run taken before 2026-08-20, and for any run whose
        manifest says `samples_raw` was refused.
        """
        info = self.index()[name]
        p = os.path.join(self.path, "raw_datadir",
                         "%s.u%d" % (name, info.width * 8))
        if _np is not None:
            return _np.fromfile(p, dtype="<u4" if info.width == 4 else "<u8")
        a = array.array("I" if info.width == 4 else "Q")
        with open(p, "rb") as f:
            a.frombytes(f.read())
        return a

    # ---- joining a vector back to a result.csv row -----------------------
    def hbl_cells(self):
        """(rep, target) -> cell tag, for a host_bw_lat_probe run.

        WHY THIS IS NOT A LOOKUP.  A vector is named by the sweep's
        `order_index`, which result.csv does NOT carry a column for -- its
        rows have `rep` and `target_bw_gib_s` and nothing that names the cell.
        So the join has to be reconstructed from the sweep order, and that
        order is deliberately SERPENTINE: odd repetitions walk the target list
        upward and even ones walk it back down, so that any drift over the
        run shows up as disagreement BETWEEN repetitions instead of as a
        slope along x (host_bw_lat_probe.c, the `ascending` flag).  Reading
        the tags as rep-major-ascending would silently mis-pair every even
        repetition -- pairing its 0 rung with the unpaced one.

        Keys are (rep:int, target:str) with target exactly as result.csv
        spells it: "0.000", "150.000", or "-1.000" for the unpaced rung.
        Verified against log/path1_bw_lat/levels_xcore_20260820_1719.
        """
        m = self.manifest
        raw = [t.strip() for t in str(m["targets"]).split(",") if t.strip()]
        reps = int(m["reps"])
        out, idx = {}, 0
        for rep in range(1, reps + 1):
            order = raw if rep % 2 == 1 else list(reversed(raw))
            for t in order:
                idx += 1
                unpaced = t.lower() == "unpaced"
                tag = "c%d.%s.rep%d" % (idx, "unpaced" if unpaced else "t", rep)
                key = "-1.000" if unpaced else "%.3f" % float(t)
                out[(rep, key)] = tag
        return out

    def hbl_pass(self, rep, target, pass_name="co_run", pre_throttle=False):
        """The samples for one result.csv row's pass, in measurement order.

        `target` may be the CSV string or a number; the unpaced rung is -1.

        pre_throttle=True returns only the samples taken BEFORE the victim
        starts throttling, and for any distribution question that is the set
        you want. host_bw_lat_probe samples back to back until it reaches
        --samples, then sleeps HBL_VICTIM_THROTTLE_S (20 ms) between bursts of
        64 so its injection rate stays a few percent of the window. Those are
        two different duty cycles, and the second one is measurably colder: a
        20 ms idle costs an L2-resident victim its ring. Measured 2026-08-20
        on levels_xcore_20260820_1719, means before vs after the threshold --

            interC_L2_none    4.70 -> 16.97 ns   (3.61x)
            interC_L1_none    1.53 ->  1.94      (1.27x)
            interC_LLC_none  22.85 -> 26.82      (1.18x)
            intraC_L2_none    5.11 ->  5.35      (1.05x)

        -- reproducible to two decimals across all three repetitions. Pooling
        the two into one "latency distribution" makes the p75 partly a measure
        of the probe's own sleep: interC_L2_none's sample p25-p75 is 6.19 ns
        pooled and 0.04 ns pre-throttle. The p50 is unaffected either way,
        because 72% of the samples are pre-throttle.
        """
        if not isinstance(target, str):
            target = "%.3f" % float(target)
        v = self.vector("%s.%s"
                        % (self.hbl_cells()[(int(rep), target)], pass_name))
        if pre_throttle:
            n = int(self.manifest["victim_min_samples"])
            v = v[:n]
        return v

    def hbl_p50_as_printed(self, ticks):
        """host_bw_lat_probe's OWN p50 arithmetic, reproduced exactly.

        Not the same as ns_per_hop(median(ticks)), and the difference matters
        when checking a join. The probe does:

            qt   = plat_dist_q_u64(...)          # a double holding an integer
            p50  = host_tsc_to_ns(qt) / hops     # uint64 return: TRUNCATED

        so the tick median is truncated to whole NANOSECONDS before the
        division by hops. On a 512-hop sample that is up to 1/512 = 0.00195 ns
        of quantisation, which is small -- and large enough to push a correct
        join past a tolerance derived only from the CSV's print width. A check
        that then loosens its bound to fit is a check that would also accept a
        real off-by-one-rung join.
        """
        m = self.manifest
        sv = sorted(int(t) for t in ticks)
        # plat_stats.c's nearest rank, 0-based.
        tick_p50 = sv[int(0.50 * (len(sv) - 1) + 0.5)]
        ns = int(tick_p50 / m["tsc_per_ns"])      # host_tsc_to_ns: truncates
        return ns / m["victim_hops"]

    # ---- the one conversion every host_bw_lat caller needs ---------------
    def ns_per_hop(self, ticks):
        """TSC ticks for a whole sample -> ns per chase hop.

        Both constants come from the manifest, so this cannot drift from the
        run that produced the data.
        """
        m = self.manifest
        per_ns = m["tsc_per_ns"]
        hops = m["victim_hops"]
        if _np is not None and isinstance(ticks, _np.ndarray):
            return ticks.astype("float64") / per_ns / hops
        return [t / per_ns / hops for t in ticks]
