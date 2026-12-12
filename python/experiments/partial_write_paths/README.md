# `partial_write_paths` — the sweeper for partial NC / NCP writes

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Campaign of record: **`log/partial_write_paths/20260911_013521_remeasure/`**
indexed by its `run_index.json`. Methodology:
remeasure design spec;
execution sheet: remeasure plan.

## What question does this answer?

What do the two **partial** device write flows cost — unloaded latency and
maximum bandwidth — across the seven latency topologies and eight bandwidth
profiles the five saturation figures need (P1–P4 on host DRAM, and HDM Host
Bias with an M holder, with no holder, and its LS-DRAM twin)?

On host DRAM the byte strobe selects the opcode, not a payload size:

| hint | `full64` strobe | partial strobe (`lo8` / `lo32` / `lo63`) |
|---|---|---|
| `nc` | `WOWrInvF` | `WOWrInv` |
| `nc_push` | `ItoMWr` | `WrInv` |

so `mask_id` is part of a cell's identity and the `full64` rows are
**same-image controls** measured in the same campaign. On HDM a row is named by
the interface only (hint + target + mask): `op_expected=NA`,
`opcode_evidence=interface_only`.

There is no `src/experiments/partial_write_paths/`: the experiment adds an axis
to three programs that already exist — latency from
`bin/cacheline_state_latency --wstrb … --timing-mode … --dev-batch off`,
bandwidth from `bin/bw_run --wstrb …`, byte correctness from
`bin/pw_bytes_test` (`tests/smoke/`).

## How to run it

Every phase is one invocation into ONE campaign root; the root's
`run_index.json` records every attempt's path, hashes and status, and a phase
that already has a directory gets a new one (`<phase>_r2`, …).

```bash
python3 run_partial_write_paths.py --phase smoke --dry-run      # every argv, no hardware
C=log/partial_write_paths/<stamp>_remeasure
for ph in smoke pilot timer bw lat ladder holder hb_stream ladder_low; do
  sudo python3 python/experiments/partial_write_paths/run_partial_write_paths.py \
       --campaign $C --phase $ph || break
done
python3 python/experiments/partial_write_paths/analyze_partial_write.py --campaign $C
# only if the analysis asked for it (the 2026-09-11 campaign's list was empty):
#   sudo python3 .../run_partial_write_paths.py --campaign $C --phase confirm \
#        --confirm $C/analysis/confirm_request.json
sudo python3 python/experiments/partial_write_paths/run_partial_write_paths.py --campaign $C --phase pmon
python3 python/experiments/partial_write_paths/analyze_partial_write.py --campaign $C
python3 python/experiments/partial_write_paths/plot_partial_write_research.py --campaign $C
```

| phase | cells | what it is |
|---|---:|---|
| `smoke` | 266 | `pw_bytes_test`: 7 topologies × 2 hints × 6 masks × p1/p0/both, plus two ports with different masks. Byte check, per-port BSTAT/PBEATS/witness, sentinel lines, HDM PA proof |
| `pilot` | 55 | one cell per wall-time class + an unpaced rate per stream group; freezes stream `loops` (`rates.json`) and the wall estimate (`estimate.json`) |
| `timer` | 8 | 1-port serialized traced cold streams: the AW→B trace to compare with the latency actor's task envelope |
| `lat` | 336 | 7 topologies × 2 hints × 4 masks × plain/fenced × 3 reps, 10,240 single-op samples each |
| `bw` | 384 | 8 profiles × 2 hints × 4 masks × 1p/2p × 3 reps, unpaced; lo8/full64 pairs first |
| `ladder` | 864 | 8 profiles × 2 hints × 3 partial masks × 6 offered rates × 3 reps, 2 ports |
| `holder` | 18 | the three Path-M topologies on a 16 MiB split, lo8, 2 ports |
| `hb_stream` | 48 | HB HDM I on one 128 MiB continuous stream, all masks, 1p/2p |
| `ladder_low` | 72 | rungs 10 and 25 on `hb_hdm_m` / `hb_hdm_i`, partial masks, 2 ports, 3 reps (ds §11.6: the HDM plateau sits below the first rung of 50) |
| `confirm` | — | only if `analysis/confirm_request.json` is non-empty (`--confirm <that file>`) |
| `pmon` | 28 | the latency actor's matched CHA/iMC replay (WORK − IDLE), 7 topologies × 2 hints × `lo8`/`full64`, plain, 1 rep; mechanism evidence only, never a latency or a table cell |

Order is enforced: nothing runs before a complete `smoke`, and no formal phase
runs before a complete `pilot`. A failed cell stops its phase with its raw
output kept (`stopped_on_failure`); `touch <phase dir>/STOP` or `kill -USR1`
stops after the current cell. PCI COMMAND, the hugepage reservation, MSR
0x1a4 and 0x620 are read as found, changed for the phase, restored and
re-read. `--reduce <phase dir>` rebuilds `summary.csv` without hardware.

Output: `result.csv` is schema v2 (09-11 ds §7: the 09-10 fields plus
`profile_id … operating_point`); `summary.csv` groups by the ds key minus the
rep and reports median/min/max (p50/p95/p99, three GB/s frames, duty) over
valid reps, `incomplete` below three.

## Known blind spots

- **No wire capture.** Nothing on this rig sees a D2H message. The strobe is
  witnessed on the AXI W handshake (per port: `TGEN_PW_WITNESS` and the
  `TGEN_PW_PBEATS` delta), and the DRAM opcode follows from the IP's documented
  mapping; HDM rows claim the interface only.
- **Latency is a task envelope.** Each sample is one device write run as its
  own traffic-generator task (`--dev-batch off`); the timer frame is
  `task_cycles`, not a calibrated AW→B. `timer/` holds the AW→B trace on the
  I-state DRAM topologies for comparison. The actor's default batching would
  have given every line the page MEAN, so its percentiles would have been
  percentiles of means.
- **Three bandwidth frames.** `useful_GBps` counts updated bytes,
  `line_equiv_GBps` counts 64 B per write, `achieved_mops` counts writes. None
  is wire bandwidth. The link is counted only on the two stream profiles (P2,
  P4), as CXL CM flits (`rx_flits_per_op` / `tx_flits_per_op` in
  `analysis/bw_summary.csv`), and a flit count per write depends on the rate
  and the port count: it is a packing result, not a message size.
- **`lo63` → `full64` is an opcode change**, and under `nc_push` also a change
  of where the data lands. A step there is not "one more byte".
- **Holder profiles are service rates.** They rebuild the M state before
  every pass; the active frame excludes the rebuild, `duty` and
  `wall_useful_GBps` put it back. `drain_s` is NA: `bw_run` has no drain frame,
  and the rebuild time is never written there.
- **Two keys.** `topology_id` names a latency cell, `profile_id` a bandwidth
  cell. `p3_lat_control` and `hb_dram_m` share one latency topology (`ls_rs_m`)
  and never share a bandwidth number.
- **The mask register is sticky** past soft reset and process exit. Every
  launch path rewrites it, every actor disarms it on exit, and each phase
  refuses to start unless both banks read `full64` — but a tool killed mid-run
  can leave one armed: `bin/tgen_pw_probe` prints both banks.
