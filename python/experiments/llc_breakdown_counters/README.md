# python/experiments/llc_breakdown_counters

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Runner, reducer and frozen tables of the LLC breakdown counters. The experiment's
four-section README is
[`src/experiments/llc_breakdown_counters/README.md`](../../../src/experiments/llc_breakdown_counters/README.md).

| file | role |
|---|---|
| `llc_passes.py` | the pass tables (H = `pmon_figs.c`, D = `ccr_pmon.c`), the canary constants, and `validate()` = gate G-L0 against the smoke's `verdict.csv`. Pure. |
| `run_llc.py` | thin wrapper: G-L0, then `breakdown_tor_residency/run_v1.py --pmon-idle matched` (H) and `hdm_host_bias_breakdown_refresh/run_refresh.py` with the LLC passes appended (D), then the reducer. |
| `reduce_llc.py` | `result_llc.csv` (frozen long schema, ds §8), `summary_llc.csv`, `report.txt`; gates G-L1…G-L5 as amended (DA1–DA5). Imports `reduce_v1.parse_rpt` and the HDM refresh reducer's tables rather than copying them. `gate_h(..., corners=)` lets H63 judge G-L2 on the canaries it ran. |
| `expect_llc.py` | ds §7, row by row (DA7): every pre-registered expectation judged `hold` / `outside` / `missing` on the `summary_llc.csv` medians; a missing pre-registered row fails the check; hypothesis rows counted apart. |
| `run_partial_llc.py` | **H63** (ds §12): the 63 B / 64 B device-write cells and host canaries of Path 1–4, `--stage pilot` (6 calls) or `full` (72). Reuses `run_v1`'s `CELLS`, `binary_cmd`, `rig_check`, `take_rig_lock` and pin/restore helpers, and `partial_write_paths`' byte check and `tgen_pw_probe` parser. Byte gate first; `tgen_pw_probe` around every call; stops on the first failed gate. `--stderr-sink null` sends the binary's stderr (the `tgen` `DEBUG()` lines) to `/dev/null`: through the pipe they were the device-row background (ds §12.5 I12). A full stage refuses a pilot run with a different sink. |
| `reduce_partial_llc.py` | **H63**: `cell_gates()` (the `G63_*` gates, also called live by the runner), signed per-pair estimates from `raw_pmon.csv`, `lo63 − full64` and Path 1 − Path 2 comparisons, `result_h63.csv` (ds §8 schema + the §12.4 columns), `summary_h63.csv`, `compare_h63.csv`, `check.json`, `report_h63.txt`. Conventions: ds §12.5. |

Tests: `tests/unit/test_reduce_llc.py`, `tests/unit/test_reduce_partial_llc.py`.
