# `wr_saturation` — the WRITE bandwidth ladders for all four paths

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

There is no `src/experiments/wr_saturation/`: this experiment adds **no C
code**. It is a campaign over `bin/bw_run`, and its whole content is the cell
matrix, the placement discipline and the gates, which live in the runner and
the ds.

## What question does this answer

Both saturation figures have read series only. This adds the write dimension:

1. How fast can host cores **write DRAM** — near (`IntraC`, P2) and far
   (`InterC`, P4) — with a full-line NT store (one memory operation per line)
   and with an ordinary store (RFO fetch + write-back, two)?
2. How fast can host cores **write lines held M in sixteen other cores**
   (P1 near, P3 far)? The read twin of that ladder already exists
   (`python/experiments/path1_bw_lat/run_path1_c2c.py`), and this uses the
   same holder placement so the two differ only in direction.
3. How fast can the **CXL device** write those same core-M lines, with
   `ItoMWr` (`--hint nc_push`) and `WOWrInvF` (`--hint nc`)?

The device's write ceiling against plain DRAM (P2/P4) is deliberately **not**
re-measured: it is already in
`../../../doc/opened_issues/device_bw_ceiling/README.md`.

## How to run it

```bash
python3 python/experiments/wr_saturation/run_wr_saturation.py --dry-run

# The dangerous batch FIRST -- the device writing another core's M line has
# never been driven in the bandwidth family.  Read its raw logs and the BMC
# SEL tail the runner prints before going on.
sudo python3 python/experiments/wr_saturation/run_wr_saturation.py \
    --batches smoke --reps 1 --out log/wr_saturation/smoke_<stamp>

sudo python3 python/experiments/wr_saturation/run_wr_saturation.py \
    --out log/wr_saturation/<stamp>
python3 python/experiments/wr_saturation/reduce_wr_saturation.py \
    --run log/wr_saturation/<stamp>
```

**rev 2 (ds §10) -- the `owned` write, `RdOwnNoData`.** Its own three batches,
so nothing from rev 1 is re-run. It is the only device write that leaves the
line in the DCOH, so `bin/bw_run` must carry the post-run host-cache flush
(Task B1); the runner greps the binary for `host_flush_post` and refuses to
launch otherwise.

```bash
strings bin/bw_run | grep -q host_flush_post && echo flush-ok    # must print

sudo python3 python/experiments/wr_saturation/run_wr_saturation.py \
    --batches smoke_owned --reps 1 \
    --out log/wr_saturation/smoke_owned_<stamp>
# then: sudo ipmitool sel list | tail -3   (no new entry)
#       grep -o 'host_flush_post=[a-z]*' .../smoke_owned/p1/bw.csv   -> ok

sudo python3 python/experiments/wr_saturation/run_wr_saturation.py \
    --batches dev_owned,dev_owned_shard --reps 3 \
    --out log/wr_saturation/v2_owned_<stamp>
python3 python/experiments/wr_saturation/reduce_wr_saturation.py \
    --run log/wr_saturation/v2_owned_<stamp>
```

The runner owns the prefetcher bracket (global MSR `0x1a4`, restored to the
**as-found** value), the shared-rig wait, and the BMC SEL before/after
snapshot; `bw_run` owns the cell.

## Known blind spots

1. **`--core-set xsnp` / `remote` read ~0 on every write cell, by
   construction.** They are `MEM_LOAD_*_RETIRED` events — *load* retirements —
   and a store does not retire as a load. Measured 2026-09-02: 13.1 M write
   ops produced 3378 `XSNP_FWD`. The evidence that the write really landed on
   another core's line is therefore `imc_cas_rd/op ≈ 0` (the RFO was not
   served by memory) plus `src_placed_frac = 1.0`, not the core-set.
2. **`host_dirty_shard` places only `window/128Ki` lines per L2 set span,
   whatever `k` is** (`bw_host.c BW_L2_SET_SPAN`). A 16 MiB window under
   `shard` places 2 MiB and CLFLUSHes the rest, so the cell would be 7/8 DRAM.
   The shard arm is fixed at a 2 MiB window for that reason, which also makes
   its pass ~8x shorter than the split arm's — read `duty` beside its rate.
3. **`equiv_gibs` on a `--dir wr` cell counts bytes STORED.** An ordinary
   (RFO) store moves about twice that across the bus. The y axis is
   "stored GB/s", not "bus GB/s".
4. **The iMC witness is socket-wide** and includes ambient traffic, and on the
   core-M rows it is bracketed per pass (`imc_bracket=per_pass`) so the
   holder-rebuild half is excluded — that is the point, but it means the
   witness describes the timed pass only.
5. **`--rate-mops` is an upper bound, not a delivered rate.** Every device row
   must be read as achieved-vs-cap; a rung whose achieved rate sits far below
   its cap is the finding, not an error.
6. **An `owned` cell's `cas_wr/op` counts the DCOH's REPLACEMENT write-back,
   not the write itself** (ds §10). The window (16 MiB split, 2 MiB shard) is
   far larger than the DCOH host cache (256 KiB), so every install evicts an
   earlier Modified line. The data this cell wrote stays in the DCOH and
   reaches memory only on a flush or on the host's next access, which this
   cell cannot see.
6. `bstat_ok=0` on the device core-M cells: the per-port `ar_stall`/`aw_stall`
   batch statistics did not come back under `--repeat-with-setup`, so the
   device rows here have **no stall witness**. The device DRAM ceilings in
   `device_bw_ceiling` do have one.
