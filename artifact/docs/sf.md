# Local snoop filter in Figures 6 and 10

From the repository root, allow a few seconds for the saved-data analysis and tests. The replay uses the standard library. The tests require pytest.

```sh
python3 artifact/sf.py
python3 -m pytest -q artifact/test_sf.py
```

The JSON contains a paced sweep and eight pressure curves. The replay checks every recomputed field against the renderer tables with absolute tolerance 1e-12 for floating-point arithmetic. Pressure quantiles use the table's 0.01 ns precision and bandwidth rounds to the nearest byte/s. The renderer jobs `knee`, `sf1` and `sf3` receive updated copies of these tables.

## Figure 6a

[sf_knee.csv](../raw/sf_knee.csv) retains all 150 measurements from A2_paced_r192. The 20 solo measurements bracket the sweep. The median of ten solo latency measurements sets the denominator for latency ratios. At each of 13 working sets from 1 to 4 MiB/core, five latency and five bandwidth repetitions pass the recorded device, overlap (at least 99%) and rate checks for 192 GiB/s with prefetch off. The replay recomputes means, medians and sample standard deviations separately by mode. It averages host bandwidth across both modes and keeps snoop rates separate.

Mean probe latency rises from 120 ns to 225.99 ns. Mean device bandwidth changes from 23.5657 to 23.48576 GiB/s. All numeric summary fields in [the paced table](../../doc/writing/plots/mod_sf/knee/data/host_ws_knee_paced.csv) are checked. The working set is the grouping key. Figure 6b counters and annotations from the original provenance remain frozen.

## Figures 6c–d and 10a–b

[sf_pressure.csv](../raw/sf_pressure.csv) retains 720 cells from four normal r10 host-pressure runs with a 1024-line probe ring. Each includes a sparse co-run histogram of lower bin edges in picoseconds and their sample counts. The capture reports zero dropped histogram records. The rejection mask from the original extractor excludes 17 cells. Pool the remaining 40,158,486 samples separately by probe, operation, CHA relation and target. For quantile q use zero-based rank floor(q × (n − 1) + 0.5) in ascending order. Achieved pressure uses the median cell rate in GiB/s multiplied by 2³⁰. Target −1 means unpaced.

Subtract each curve's own zero-pressure p50. The table gives added latency at each curve's highest achieved bandwidth, which can differ across controls.

| Probe | Pressure | Same CHA (ns) | Different CHA (ns) |
| --- | --- | ---: | ---: |
| InterD | Lookup (fwd) | 4.13 | 0.11 |
| InterD | Alloc | 8.16 | −0.27 |
| InterC/D | Lookup (fwd) | 2.76 | 0.03 |
| InterC/D | Alloc | 8.84 | −0.05 |

The replay updates 64 rows in [summary_sfb.csv](../../doc/writing/plots/mod_sf/bwlat/data/summary_sfb.csv). It recomputes pressure bytes/s, p25/p50/p75, sample totals, retained gate flags and counts of repetitions, passes, kept cells and rejected cells. All other columns including G1 and TOR, and all other series including host probes, remain frozen. Recorded hardware gates and histogram calibration are inputs.

[Source hashes and revisions](../raw/sf_sources.json) identify the original logs. Maintainers with the full checkout and private campaigns can run `python3 artifact/project_sf.py NEW_DIRECTORY` to regenerate the projections. Replay needs no access to those logs.
