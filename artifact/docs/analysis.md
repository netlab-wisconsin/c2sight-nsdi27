# From a corner to a differential

[Manual](../../README.md) · [Figure guide](figures.md) · [Component map](../components.csv) · [Numeric checks](../claims.csv)

A corner describes the home, current holder, initial state, requester and operation. For example, `S1.S0_M.S1_R` describes a read from socket 1 of a socket-1 line held Modified on socket 0. The matrix driver instantiates configured combinations. The state constructor prepares lines and the instruments measure work and idle windows. Validating a state may need a probe that changes it. CLST transitions give indirect evidence of device state. They do not reveal every response on the wire.

The implementation of Algorithm 1 is distributed across drivers, admission rules, differential analyses and interpretation. Investigators choose what to vary, consider alternate explanations and decide which extra controls to run. There is no general-purpose automatic mechanism classifier.

## Worked comparison for Figures 8 and 14

Run `python3 artifact/run.py smoke` and inspect `output/differential.json`. The [projected input](../raw/imc_base.csv) has 672 base records from the eight read/write panels. Each panel has four lines, seven loads and three repetitions. The [source record](../raw/imc_source.json) identifies the campaign and SHA-256 digests of its original files. The run manifest reports capture commit `5060b468`. The projection omits host identifiers, raw time series and queue passes. [Projection code](../project_imc.py) documents the selection for maintainers with the original data.

1. Join each frozen row to three distinct logical cells. Check the probe, pressure, load, path and iMC arm.
2. Apply the recorded cell gates and the reducer's CHA-vector comparison. Cross-pass disagreement affects the interpretation of queue counters. It does not invalidate a self-contained base latency bracket. The 646 surviving base observations support 224 rows with admission recorded separately. A plotted point requires at least two admitted repetitions.
3. Take the median of the recorded loaded-minus-interpolated-solo deltas. Separately take the median achieved pressure bandwidth. Compare both to the panel table after the original four-decimal rounding. Using independently rounded loaded and solo values can change the last digit.
4. At the 0.95 read-pressure setting, Path 2 IntraC rises by 218.188 ns at 28.9922 GB/s on the same iMC and 4.0312 ns at 28.9397 GB/s on the other iMC. The contrast is 214.1568 ns. The arms share an offered load fraction. Their achieved rates differ slightly.

The comparison tests controller locality. Inferring a scheduling mechanism requires additional queue evidence. The package does not regenerate the full counter analysis or the original individual timing samples.

The runner writes eight CSVs under `derived/doc/writing/plots/mod_imc/`. It replaces the admitted count, admission bit, median bandwidth and median latency delta. Three groups have one survivor and one has none. Only 220 groups meet the two-repetition threshold. The renderer still uses frozen error bounds, quantiles, queue fields and metadata. The JSON lists rejection reasons by cell. A missing derived table fails the run.

## Figure 4 working set

Run `python artifact/ws.py` to reduce 144 saved host observations from two campaigns with the original [extractor](../../doc/writing/plots/overview/ws_hierarchy/extract_ws_hierarchy_data.py). The median, extrema and CAS estimates for 48 points must agree with the table. For example, the shared 4 KiB local case has a median of 4093.964 GB/s across 32 threads. This is cache bandwidth. Maintainers can recreate the projection with `python artifact/ws.py --project log/ws_hierarchy NEW_DIRECTORY` using the [campaign checksums](../../doc/writing/plots/overview/ws_hierarchy/data/provenance.json).

The device table matches the archived ladder checksum. Its provenance names F3_20260814_010708. The available F3_20260814_010638 run has different observations. Device points remain frozen. Do not substitute the latter run.

## Figure 12 replacement checks

Run `python artifact/run.py figure 12` and inspect `output/replacement.json`. The fill fit uses 23 observations after excluding one point from a single physical address. Mean weighted squared error (chi-square per point) is 1.5307 for random replacement versus at least 7.8725 across the five deterministic set sizes. The second panel tests 44 points at 11 conflict strengths. The one-line eviction fraction of 198/800 gives 4.0404 ways. At four ways the random score is 16.6031, compared with 38.4077 for the best deterministic step with free threshold and ceiling at allocation probability 1. These scores compare specific models. They cannot establish the implementation uniquely. The additional free-probability sensitivity check is in `logs/ways.log`.

## Reading the evidence

- [Claims](../claims.csv) lists selected numerical anchors for every experimental figure. Filters are joined by spaces with underscores standing for spaces in values. `constant` checks repeated segment totals, `decimal` converts GiB/s to GB/s and `rung6-0` subtracts the baseline. Checks use the decimal precision in the expected column. The Figure 12 anchors cover K = 0, 1, 4 and 12 for victim 0 in pass 1.
- Figure 5(b) and the abstract give 50.6 and 8.6 GB/s for RdCurr and RdShared. The supplied manuscript's discussion gives 49.9 and 8.2 GB/s. The checks follow the figure and its two-port shard data. Both versions are recorded here for review.
- Table 3 combines reported LLC geometry, documented protocol properties and measured mapping and eviction behavior. The older trace simulator has its own v1 calibration, including 20 ns ExtCmp and a 24-way SF. Its segment sources are frozen at revision `b5534180`. The paper model uses 30 ns and reports 25 SF ways. Do not use v1 to regenerate the paper's model.
- For Appendix A.6, the [HitMe traffic table](../../doc/writing/plots/mod_hitme/dram_read/data/dram_read_bars.csv) reports about 0.95 directory lookups per operation without an entry and 0.001 with one. Memory-read deltas near zero can be negative after subtraction. The table gives the measurement floor. It cannot independently establish every lifetime and latency claim.
