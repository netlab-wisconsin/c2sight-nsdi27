# `dram_bwlat` Python orchestration

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

| script | owns |
|---|---|
| `run_dram_bwlat.py` | the rig: the shared `flock`, the 60 s tenant-clear wait (`comm` is 15 bytes, so every name in its pattern is truncated), the MSR 0x1a4 before/after witness, the BAR enable, the run id, and the frozen construction flags. It does NOT own the matrix — the C probe runs Phase 1 and Phase 2 in one invocation because both need the same pools, the same pinned probe core and the same pressure pool. |
| `reduce_dram_bwlat.py` | the two gates a single cell cannot judge (`G_CHA_MATCH` joins the two arms' measured CHA vectors; `G_PASS_MATCH` joins a cell's counter passes), the per-panel median and IQR over repetitions, `analysis/{result.csv,gates.csv,summary.txt}` and the 2×2 figure. |
| `test_reduce_dram_bwlat.py` | the reducer end to end on a synthetic `result.csv`, with its header read out of `db_plan.h` so the two cannot drift. |

```bash
sudo python3 python/experiments/dram_bwlat/run_dram_bwlat.py --phase 0   # smoke
sudo python3 python/experiments/dram_bwlat/run_dram_bwlat.py --phase 2   # formal
python3 python/experiments/dram_bwlat/reduce_dram_bwlat.py --run log/dram_bwlat/<run_id>
```

Both scripts answer `--selftest` with no root and no hardware, and `make check`
runs both. `run_dram_bwlat.py --phase 2 --dry-run` prints the exact probe
command line without touching anything.

**`gates.csv` keeps every cell**, admitted or not, including the `warmup` and
`calib` phases. A discarded cell that leaves no trace is a silent sample
filter; only `analysis/result.csv` and the figure are filtered, and the summary
says how many cells each phase lost and to which gate.
