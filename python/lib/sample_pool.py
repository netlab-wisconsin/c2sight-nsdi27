"""sample_pool.py — pool several sparse-histogram records into one distribution.

WHY THIS IS NOT IN run_samples.py.  That module reads ONE record and answers
questions about it: `Hist.percentile`, `Hist.cdf`, `Hist.mean`.  This one
answers a question no single record can: a plotted point is the cell's
behaviour over its 3 repetitions, so its I-bar has to come from the 3 reps'
samples TOGETHER, not from three separate p25s averaged afterwards.  Merging
matters because two records of the same cell need not share a quantum: each
one picks its own `min` and doubles its own `unit` until the span fits
PLAT_SAMPLES_MAX_BINS, so their bin keys are not comparable and only the
reconstructed VALUES are.

WHAT POOLING COSTS.  Each record's bin is collapsed to its LOWER EDGE, which
is exactly what Hist.percentile already does, so a pooled percentile is no
coarser than a per-record one -- to within `unit`, and `unit` is 1 (that is,
exact) for every latency distribution this repo has produced so far.

WHAT POOLING IS NOT FOR.  Do not pool across cells, rungs or passes.  Those
are different experiments and their mixture has no meaning; the label fields
exist so a caller can group correctly before calling in here.

RANK RULE.  Nearest-rank, floor(q*(n-1)+0.5), 0-based -- plat_stats.c's own
rule, the same one run_samples.Hist.percentile uses.  A p50 computed here on a
single record is therefore bit-comparable with the p50 the run printed, which
is what makes an extraction checkable instead of merely plausible.
"""

SCALE_F64 = 1e6                     # plat_samples.c's fixed-point scale


def label_fields(label):
    """The `k=v k=v ...` a probe passed to plat_samples_label(), as a dict.

    Values stay strings: `rate=30.0` and `rate=30` are the same rung but not
    the same string, so the caller converts with the type it actually needs.
    A bare token with no `=` is ignored rather than guessed at.
    """
    out = {}
    for tok in label.split():
        if "=" in tok:
            k, _, v = tok.partition("=")
            out[k] = v
    return out


def pool(hists):
    """(counts, n) for the records in @hists, counts = {value: count} ascending.

    Values are in each record's ORIGINAL domain -- ps for device_bw_lat_probe,
    TSC ticks for home_interf_probe -- and the caller converts to ns after
    taking its percentiles, never before: converting a bin edge and then
    interpolating would move the quantile by more than the quantum does.
    """
    counts, n = {}, 0
    for h in hists:
        scale = SCALE_F64 if h.type == "f64s6" else 1.0
        for key, cnt in h.bins:
            v = (h.min + key * h.unit) / scale
            counts[v] = counts.get(v, 0) + cnt
            n += cnt
    return counts, n


def percentile(counts, n, q):
    """Nearest-rank percentile over a pooled {value: count} map."""
    if n <= 0:
        return float("nan")
    want = int(q * (n - 1) + 0.5)
    seen = 0
    for v in sorted(counts):
        seen += counts[v]
        if seen > want:
            return v
    return max(counts)


def percentiles(hists, qs):
    """Convenience: pool @hists once, return one value per q in @qs.

    Returns (values, n) so the caller can record how many samples the point
    actually stands on -- a rung whose n collapsed is a rung whose I-bar
    should not be trusted, and nothing else in the CSV would show it.
    """
    counts, n = pool(hists)
    return [percentile(counts, n, q) for q in qs], n
