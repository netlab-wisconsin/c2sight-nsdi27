# cxl_corner_pmon_refresh — driver and reducer

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Design spec: `doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md`.
Results: `doc/opened_issues/cxl_corner_pmon_refresh/`.

| file | what it is |
|---|---|
| `matrix.py` | the 84-cell demand matrix and the 26-cell flush matrix, as pure Python. The twin of `src/experiments/cxl_corner_pmon_refresh/ccr_plan.c`; `tests/unit/test_ccr_matrix.py` compares BOTH against the frozen `coverage.csv` / `flush_coverage.csv`. |
| `run_refresh.py` | the phase driver: box-wide `flock`, probe-liveness refusal, MSR 0x1a4 check, BAR re-arm, governor + uncore pin and restore, one probe invocation per phase, manifest, then the reducer. |
| `reduce.py` | `windows.csv` → `summary.csv` + `evidence.csv`: signed background subtraction, block-level 95% t interval, the four pre-registered verdicts. |

```bash
sudo python3 python/experiments/cxl_corner_pmon_refresh/run_refresh.py --phases A,B
python3 python/experiments/cxl_corner_pmon_refresh/reduce.py --run log/cxl_corner_pmon_refresh/<run>/phaseB
```

`--phases Z` is **refused**. See the spec §4.2 and `CLAUDE.md`.
