# python/experiments/hdm_host_bias_breakdown_refresh

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Driver, reducer and offline matrix checks for
`doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md`.

- `run_refresh.py` — one `bin/hdm_hb_refresh_probe` per phase (A instrument,
  B the four questions, C the full matrix and controls, D the same questions on
  an independently mapped pool), under the box-wide rig flock, with the
  governors and the uncore ratio recorded and restored. It refuses Device Bias,
  a busy box, a leaked `MSR 0x1a4 = 0x2f`, and a pass list without `tor_ipq`.
- `reduce.py` — `windows.csv` + `latency.csv` -> `summary.csv` + `coverage.csv`.
  It imports `cxl_corner_pmon_refresh/reduce.py` for the signed background
  subtraction and the block-level t interval instead of retyping them, and adds
  the two-sided residency, the latency reduction and the per-figure-bar
  coverage table.
- `matrix.py` — the offline checks on an emitted `matrix.csv` and the promotion
  join key. It does NOT re-implement the matrix; the generator is C and is
  pinned by `tests/unit/hhb_plan_test.c`.

Results: `doc/opened_issues/hdm_host_bias_breakdown_refresh/`.
