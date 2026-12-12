# Device op saturation supplement

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Locate the offered-load knees missing from the six device demand ops on
Path1–Path4, and supplement HDM Host-Bias demand-op curves. Authority:
`design spec`.
Uses the existing `bin/bw_run`; there is no new C actor.

## How to run it

```bash
python3 python/experiments/device_op_saturation/run_device_op_saturation.py --phase paths --dry-run
sudo python3 python/experiments/device_op_saturation/run_device_op_saturation.py --phase smoke
sudo python3 python/experiments/device_op_saturation/run_device_op_saturation.py --phase paths
sudo python3 python/experiments/device_op_saturation/run_device_op_saturation.py --phase hdm
python3 python/experiments/device_op_saturation/run_device_op_saturation.py --reduce log/device_op_saturation/<run>
```

The shared rig lock, per-cell gates, prefetch/uncore save-and-restore, and HDM
smoke are automatic. Invalid cells stop the batch and remain in the output.

To stop a run cleanly, ask it to finish the cell it is in and then leave:

```bash
touch log/device_op_saturation/<run>/STOP   # or: kill -USR1 <runner pid>
```

The actor completes its own flush, the ledger and manifest are written, and the
prefetch/uncore restore runs on the normal path. `SIGINT`/`SIGTERM` remain the
hard stop: they terminate the actor mid-cell. There is no resume; a stopped run
keeps its directory, and the next attempt is a full re-run in a new one.

## Known blind spots

Holder rows measure repeated initial-state throughput with per-pass BSTAT and
iMC. Their CXL link utilisation is unavailable because the existing actor
cannot exclude rebuild/warmup traffic. HDM streaming process counts include
allocation/flush traffic, so `process_link_util_*` is only an upper bound.
Bandwidth shape coverage and limiter evidence must be reported separately.
`owned` completion is AXI B completion, not media persistence. Byte rates are
64 B per completed operation, not wire payload. Device Bias is excluded.
