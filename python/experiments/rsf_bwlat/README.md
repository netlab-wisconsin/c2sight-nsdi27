# rsf_bwlat — targeted pressure on one home CHA's Remote Snoop Filter

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

When the Remote Snoop Filter (RSF) of one home CHA is busy, how much more does
a request that passes through that CHA pay?  Two kinds of pressure disturb the
RSF in two ways: LS cores reading HDM (a lookup per read, no insert, no
back-invalidation) and RS cores writing HDM with the `wb` kernel (an RSF insert
per RFO, a back-invalidation of a random stale entry once the RSF is full, and
a media write on the writeback).  Two probes, each pinned to home CHA X, are
timed under each: an LS read of HDM and an RS write of HDM (RFO + writeback,
three timestamps).  The pressure's lines are either all on X (`same`) or all on
another CHA Y at the same concentration (`diff`); `same − diff` is the home
CHA's local share.  Eight lines, two figures, plus a three-rung DRAM twin that
separates "the CHA is busy" from "the RSF is busy".
Design spec: `doc/specs/2026-09-05-rsf-bwlat-ds.zh.md`.

## How to run it

```bash
make tests                                   # bin/host_bw_lat_probe with the rsf options
sudo python3 python/experiments/rsf_bwlat/run_rsf_bwlat.py --phase0          # ~30 min, seven gates
# read the gate table; paste PROBE_CHA and CEILING into run_rsf_bwlat.py; then
sudo python3 python/experiments/rsf_bwlat/run_rsf_bwlat.py --stamp <stamp>   # phase 1, ~5 h
sudo python3 python/experiments/rsf_bwlat/run_rsf_bwlat.py --phase2 --stamp <stamp>   # the DRAM twin
python3 python/experiments/rsf_bwlat/reduce_rsf_bwlat.py --stamp <stamp> --phase p1
```

The runner takes the shared rig lock, waits for a clear tenant census,
brackets MSR 0x1a4, reserves `--pool-windows + 1` 1 GiB hugepages on the HDM
node (restored at exit), forwards signals, hands the tree back to the invoking
user and reduces.  One probe run by hand is what `--dry-run` prints.

## Known blind spots

Copied from the design spec's section 10; the results doc carries the full
list.

- **No direct RSF counter.**  `same − diff` is the home CHA's whole local
  contention (TOR, ingress, SF/RSF pipeline, snoop issue), not the RSF's alone.
  Only the HDM-minus-DRAM difference of that gap (the twin) is attributable to
  the RSF, and the twin runs three rungs.
- **The link and the device are shared by both arms.**  `diff` is the path's
  baseline, not zero; both `diff` lines rise.
- **The whole campaign sits in the RSF-full steady state.**  The pool is far
  larger than the RSF and lazy maintenance never prunes an entry, so even the
  parked write probe carries one insert and one back-invalidation.
- **No media-side witness.**  The HDM AXI monitor overflows under load; the
  writeback is witnessed at the home's WBQ and its landing on the device is
  inferred.
- **The two pressures' reach witnesses differ** (per-thread `L3_MISS` for the
  read pressure, socket-level home RRQ/WBQ inserts for the write pressure) and
  the latter is judged only above 1 GiB/s.
- **The x axis may end at one CHA's ceiling**, not the link's; phase 0
  measures the ratio against a hash-spread pressure and the caption says which.
