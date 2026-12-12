# python/experiments/device_bw_lat — analysis for the device bw-lat curves

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

`analyze.py` turns one or more `log/device_bw_lat/<run>/` directories into one
`summary_<row>.csv` per row, in the column shape the merged paper figure eats.

```bash
python3 python/experiments/device_bw_lat/analyze.py \
        log/device_bw_lat/s1dram_20260817_2330/ \
        --out log/device_bw_lat/s1dram_20260817_2330/analysis
```

It groups by the cell's **programmed rate**, not by a bandwidth bin: unlike the
host probes, this probe's x axis is already a controlled ladder, so there is
nothing to re-bin. It does **not** re-derive validity — the probe's `valid`
column is the authority, and re-judging here would let the figure and the run
disagree about which cells exist.

The zero-load anchor is the cell whose programmed rate is `off`
(`rate_mops_target = -1`); its p50 is repeated on every output line as
`solo_p50_ns_median` so a consumer can normalise without a second table.

The experiment, the instrument and the blind spots are documented in
[`src/experiments/device_bw_lat/README.md`](../../../src/experiments/device_bw_lat/README.md).
