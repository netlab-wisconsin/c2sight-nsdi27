# Offline evaluation checklist

[Manual](../../README.md) · [Figure index](figures.md) · [Hardware prerequisites](../hardware/README.md)

Use the setup in the manual. T01–T14 refer to Figures 1–14. Run `python artifact/run.py figure N --output output/fN` and `python artifact/run.py verify --expect N --output output/fN`, replacing N with the unpadded number. T01–T03 only record external references. For the complete checklist use the manual's full evaluation once. Inspect the files below under `output/full/` unless otherwise specified. Most checks take seconds within the full run. No separate data downloads are required.

| Check | Evidence | Pass condition or interpretation |
|---|---|---|
| E01 Integrity | `python artifact/run.py inputs` | 92 renderer hashes, 30 [numeric anchors](../claims.csv) and archive checksums pass. |
| E02 Matrix | `query.json` and [alternate query](query.md) | Changing the read hint selects D020/D026 instead of D019/D025. |
| E03 State | `python artifact/query.py --check-c` after the optional build | Both preparation sequences agree with the C planner. |
| E04 Counter admission | `query.json` | Default M/E comparison is rejected. The 3 and 5 unmatched triples prevent an inference. |
| E05 Coverage limits | [Uncaptured and invalid pairs](query.md) | Missing data for uncaptured cells. Two-field change exits 2. |
| E06 Working set | `ws.json` | 48 host points. Check the separate frozen [device provenance](analysis.md). |
| E07 Read hints | `device.json` | [P1 and P3 shard and split medians](device.md) agree with the recorded table. |
| E08 Local SF capacity | `sf.json` | 13 points, 120 to 225.99 ns. |
| E09 Local SF pressure | `sf.json` | 64 points. Examine [same and different CHA](sf.md) separately. |
| E10 TOR | `tor.json` | [Requester residence](tor.md) across four paths and two opcodes. |
| E11 Host throughput | `tor.json` | At 31 workers compare local 134.2989 with remote 96.0059 GB/s. |
| E12 iMC gates | `differential.json` | 26 rejected cells. Four groups have fewer than two survivors. |
| E13 iMC contrast | `differential.json` | [Matched read pressure](analysis.md) gives 214.1568 ns. |
| E14 RSF | `rsf.json` | Check [p95 ratios](rsf.md) and report the 16 MiB high and low modes separately. |
| E15 Model comparison | `replacement.json` | [Compare model scores](analysis.md) for fill and conflict tests. |
| E16 Host software | `make -j4 artifact-check` | Optional compiler checks pass, including mock failures and replay negative tests. |
| E17 Report | `REPORT.md`, `coverage.json` and strict verification | 8 analyses, 20 derived tables, 29 PDFs, 9 references, no failed checks. |

## Separate hardware scope

H01 covers calibration and placement, H02 covers FPGA integration and CLST, and H03 covers live state, work and idle counter collection. These require an independently prepared testbed and operator approval. None is attempted by the offline workflows. See the [host checklist](../hardware/host.md), [FPGA checklist](../hardware/fpga.md) and [instrument index](experiments/instrumentation.md). Do not infer a hardware pass from an offline result.

[H04](../hardware/review.md) covers the fixed 24-cell device read comparison. Local planning, operator rehearsal and reviewer access are separate checks. Record each outcome.
