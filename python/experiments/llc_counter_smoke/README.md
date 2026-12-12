# python/experiments/llc_counter_smoke

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

The runner, reducer and frozen tables of the LLC counter smoke. The experiment's
four-section README is
[`src/experiments/llc_counter_smoke/README.md`](../../../src/experiments/llc_counter_smoke/README.md).

| file | role |
|---|---|
| `smoke_plan.py` | the frozen tables: 15 load rows, 15 CHA groups with slot encodings, ds §6 as machine-readable expectations, gates G1/G2/G4, amendments A1–A9. Pure. |
| `run_smoke.py` | the runner: locks, 60 s clear window, MSR / hugepage / BAR bracket with as-found restore, `tgen_pw_probe` gate, canary-first order, resume, repeats. |
| `smoke_read.py` | the reducer: `verdict.csv` (frozen schema), `cells.csv`, `report.md`, `repeat.json`; `--canary`, `--selftest`. |

Tests: `tests/unit/test_llc_smoke_read.py` (`PYTHONPATH=python python3 -m pytest tests/unit -q`).
