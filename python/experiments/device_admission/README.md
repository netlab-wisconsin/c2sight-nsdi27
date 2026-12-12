# python/experiments/device_admission

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

The campaign and its reduction for `experiment=window`. The four-section
experiment README is
[`src/experiments/device_admission/README.md`](../../../src/experiments/device_admission/README.md);
results live in
`doc/opened_issues/device_admission/README.md`.

| file | what it does |
|---|---|
| `run_window.py` | takes the rig, walks the matrix, writes `result.csv` + `manifest.json` + `raw/` |
| `reduce_window.py` | `result.csv` -> `summary/{summary.csv, qc.csv, provenance.json}` |

Both have a `--selftest` that needs no hardware and no root, and `run_window.py`
has a `--dry-run` that prints the whole matrix as `bw_run` command lines.

## The two axes

```bash
# what the 2026-08-22 bitstream can run
sudo python3 run_window.py --axis offered --rows s1dram,s0dram --ws main --reps 5

# the design spec's axis -- REFUSED until a limiter bitstream is loaded
sudo python3 run_window.py --axis window
```

`--axis window` programs `TGEN_WINDOW_CTRL`, a global cap on AXI requests
accepted and not yet completed. `--axis offered` programs `TGEN_RATE`, a cap on
requests presented per second, and the concurrency is then measured rather than
set. They are different measurements and the runner keeps them apart in three
places: `concurrency_axis` in the manifest and in every CSV row,
`max_outstanding` left empty on an offered row, and a hard refusal when
`--axis window` is asked for on an image whose `TGEN_WINDOW_CAP` reads 0.

## Reading the output

- `result.csv` — the ds §7 frozen schema, plus `concurrency_axis`, `rung_mops`
  and `serialize` appended after `raw_path` so the frozen prefix keeps its
  positions.
- an unmeasured field is **empty**, never `0`; `gate_flags` says why.
- `valid=0` rows stay in the file and are excluded by the reducer, which lists
  them in `qc.csv` with the gate that stopped them.
- `raw/<cell_id>.txt` holds the exact command line, the return code and the
  whole `bw_run` report for that cell.
