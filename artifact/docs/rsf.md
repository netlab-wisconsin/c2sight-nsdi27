# Figure 11 · RSF working sets and offered load

Run from the repository root with Python 3.12. The first command needs only the standard library and prints a JSON summary. The second exercises failure cases with pytest.

```sh
python3 artifact/rsf.py
python3 -m pytest -q artifact/test_rsf.py
```

This replay uses 1,060 primary cells. It checks all 189 rows against five reference CSVs under `doc/writing/plots/mod_rsf/ws_bwlat/data` before replacing the matching renderer inputs in a temporary checkout. Job `rsf` uses `ws_fixed_r128.csv` (52 points). Job `tail` uses `relative_load.csv` (62 points), `relative_load_16mb_mean.csv` (9 points), `relative_load_ceilings.csv` (6 ceilings) and `ceiling_cells.csv` (60 observations). All data fields are regenerated. The fixed run's provenance JSON stays frozen. The standalone command compares results in memory and leaves the checkout unchanged.

## Reading the numbers

The experiment reducer in `python/experiments/rsf_ws_bwlat/reduce.py` checks gate masks against probe admission flags. The projected cells retain recorded per-cell percentiles and rates. This replay cannot check individual accesses, hardware state, counter passes or causality.

* **11a** uses the 128 Mops/s fixed run and same-run balanced cells. The reducer admits clean fixed cells and applies its saturation exception for a rate-only failure, requiring at least 90% of a stable ceiling and rate CV at most 0.10. Plot each group with at least three admitted repetitions. Compare median latency and uniform bandwidth at six significant digits. Three repetitions use min and max for the bars, larger groups use inclusive quartiles.
* **11b** keeps admitted primary relative cells, including split and saturated cells. For each path and working set, divide each rung's median cell p50 and p95 by their respective medians at the lowest admitted paced rung. Quartiles use the inclusive method and stay empty for singletons. Comparison uses exact CSV fields as emitted by the original extractors. A rung with no admitted repetitions remains absent.

| s0_hdm working set | p50 base (ns) | p95 base (ns) | Unpaced p50 ratio | Unpaced p95 ratio |
| --- | ---: | ---: | ---: | ---: |
| 12 MiB | 24 | 29 | 1.0000 | 0.9655 |
| 20 MiB | 27 | 627 | 1.0000 | 1.2584 |
| 28 MiB | 585 | 764 | 0.9983 | 1.3259 |

**16 MiB requires separate interpretation.** Both calibration attempts fail the 5% IQR/median gate (11.60% and 74.28%). The second attempt spans 456.337–2766.87 Mops/s. Its 20 observations average 1023.3906 Mops/s. The separate load run supplied 1023.39 Mops/s externally. Treat this as a pacing parameter. Across 40 admitted cells, 31 have p95 below 100 ns and 9 have p95 at least 100 ns. Following `extract_16mb_mean.py`, only the low mode contributes to p95 and all admitted cells contribute to p50. The respective baselines are 29 and 27 ns. The low-mode p95 ratio of 0.9655 at the unpaced endpoint omits high-mode latency from the baseline and cannot establish stability.

## Capture provenance

`artifact/raw/rsf_source.json` records each directory, capture revision, original manifest and result SHA-256, schema and selected row count. The fixed capture uses schema 6. The four BR captures and their manifests use schema 4, despite the older `provenance_relative_load.json` listing 5. The projection selects only read primary passes, excluding host identifiers and counter-only passes. The pilot includes a 20 MiB control. Only the subsequent 20-cell calibration supplies the external mean.

Maintainers with the original read-only log tree can regenerate the projection into a new directory and compare it with the distributed inputs.

```sh
out=$(mktemp -d)
python3 artifact/project_rsf.py log/rsf_ws_bwlat "$out"
for file in "$out"/rsf_*; do cmp "$file" "artifact/raw/$(basename "$file")" || exit 1; done
```
