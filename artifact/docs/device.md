# Device reads in Figures 5 and 9

Run these commands from the repository root. The replay uses only Python's standard library. The tests also need pytest.

```sh
python3 artifact/device.py
python3 -m pytest -q artifact/test_device.py
```

The JSON report gives all three repetition rates in repetition order (GB/s), their median (GB/s), and the minimum, median and maximum operation rate (million operations/s). These are decimal units. The two renderer jobs are `saturation1` and `saturation3`.

| Measurement or reference | RdCurr (GB/s) | RdShared (GB/s) |
| --- | ---: | ---: |
| Figure 5, P1 InterD, shard | 50.6 | 8.6 |
| Section 4.2 prose, pending accepted manuscript check | 49.9 | 8.2 |
| Figure 9, P3 InterC/D, shard | 50.5 | 8.6 |
| P1 split control | 32.8 | 8.2 |
| P3 split control | 28.8 | 8.2 |

The replay verifies the figure values. The Section 4.2 discrepancy remains unresolved. Neither split control reproduces the prose pair. The controls also change the window size, so the differences cannot be attributed to placement alone.

## From measurement to table

The input [device_reads.csv](../raw/device_reads.csv) contains 24 of the 528 per-repetition records in the paths campaign. It retains both read hints at each path and placement, with two AXI ports and unpaced issue (`rung_mops=0`). The renderer maps `rd_nc` to RdC (RdCurr) and `rd_shared` to RdS (RdShared). Both use 64 bytes per completed operation. Shard uses a 2 MiB window and split uses 16 MiB.

1. Require distinct repetitions 1, 2 and 3 for each group, consistent case identifiers, successful return, empty gate and valid status. Check issued and completed operations against 50 single passes over the window. The replay trusts the recorded instrument gate outcomes. It cannot repeat the hardware checks.
2. Divide completed operations by FPGA active seconds and then by one million. Check each rate and its payload bandwidth against the recorded values. Compute the median of the three rates and multiply by 0.064 for GB/s. Host rebuild time is excluded. The measurements describe repeated single passes over reconstructed modified lines. They establish neither sustained workload throughput nor the path's own bandwidth ceiling.
3. Check all eight groups against the [frozen table](../../doc/writing/plots/path1/saturation/data/device_op_saturation.csv) using exact equality at the stored floating-point precision before display rounding to one decimal. When given a temporary renderer tree, `device.analyze(work)` updates only `mops_min`, `mops_max`, `mops_median` and `gbs_median` for these reads in an existing table copy. The plots use the shard `gbs_median` values. Duty, stall fractions, other operations, partial writes and host curves remain frozen.

## Maintainer provenance

[device_source.json](../raw/device_source.json) records the capture revision and SHA-256 digests of the source result and manifest. The projection omits host-specific paths and retains every repetition matching the configuration, including any that would fail validation. To reproduce the projection with the original logs available, use a new output directory.

```sh
out=$(mktemp -d)
python3 artifact/project_device.py log/device_op_saturation/20260909_2315_paths "$out"
cmp "$out/device_reads.csv" artifact/raw/device_reads.csv
cmp "$out/device_source.json" artifact/raw/device_source.json
```
