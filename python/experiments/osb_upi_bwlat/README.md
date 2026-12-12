# python/experiments/osb_upi_bwlat

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Campaign runner, reducer and diagnostic plot for the UPI-pressure × OSB
experiment.

**The pressure is a peer-memory COLD READ** (design spec §3.2, rewritten
2026-08-29), and `fwd` / `rev` name the **request** direction while the 64 B
response comes back the other way:

| direction | readers | memory read | x axis = returned data |
|---|---|---|---|
| `fwd` | S1 | node 0 | **S0** Tx `TxL_FLITS.ALL_DATA` |
| `rev` | S0 | node 1 | **S1** Tx `TxL_FLITS.ALL_DATA` |

The clean-E cache-to-cache forward is a **retired** traffic class. Its
`result.csv` is schema v1 and `reduce_osb_upi_bwlat.py` refuses it by version
*and* by column count — v2 keeps some v1-shaped column names while reading the
**other socket's** counter, so a mechanical rename would parse cleanly and
point the wrong way. v1 and v2 rows may not share a campaign, a fit or a
figure.

The C side is [`src/experiments/osb_upi_bwlat/`](../../../src/experiments/osb_upi_bwlat/README.md);
the methodology authority is
`doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md`.

| file | what it does |
|---|---|
| `run_osb_upi_bwlat.py` | takes the rig lock, refuses on a conflicting process or a full disk, records MSR 0x1a4 as-found, runs **one process per rep**, merges the reps and calls the reducer |
| `reduce_osb_upi_bwlat.py` | schema check → pair gdir with hitme → median over reps → the three-part verdict |
| `plot_osb_upi_bwlat.py` | the three-panel diagnostic figure |
| `test_reduce_osb_upi_bwlat.py` | unit tests: H0 / H3 / H5 / H5′ must be told apart, exposed_gdir-up-with-p_osb-flat is queueing and not backoff, a v1 file is refused rather than converted, a rejected arm poisons its pair, empty ≠ zero, a duplicate cell is a hard fail |

## Phase 0 — the go/no-go oracle

Pressure parked or unpaced, all three counter passes (`C` is what lets one
socket's Tx be cross-checked against the peer's Rx). It answers, on the record:

* do the two constructions actually differ — `HITME_HIT ≈ 0` with
  `DIR_LOOKUP.SNP ≈ 1/op` for `gdir`, and the reverse for `hitme`?
* does `SNOOPS_SENT.LOCAL` stay at 1/op in **both**?
* does the pressure alone stay out of `OSB.LOCAL_READ` at CHA X — **and**,
  separately, out of CHA X's `TOR_INSERTS.IA`? The second is not implied by
  the first: in the `fwd` shape the lines are homed on S0, so the OSB
  qualifier is clean by construction and proves nothing about whether the
  requester-side proxy CHA was flooded.
* do both pool sieves hold — `rev`'s node-1 **home**-side CHA histogram and
  `fwd`'s node-0 **requester**-side (S1) CHA histogram, each with zero X and
  Z bins? The two are judged on different sides; look at both.
* does the target socket's iMC read CAS per pressure op land in the
  cold-memory band (`G_PRESS_MEMORY`) — S0 for `fwd`, S1 for `rev`, each
  against **its own** direction's completed ops?
* are all three UPI boxes alive on **both** sockets?
* does the frozen gap really count nothing? (The report prints the
  frozen-gap witness: it is the direct evidence for whether MSR 0x2ff0 gates
  the perf uncore boxes, rather than an assumption.)

```bash
MAP=log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt
RUN=log/osb_upi_bwlat/$(date -u +%Y%m%d_%H%M%S)_p0
sudo flock -n /tmp/cxl_hw.lock ./bin/osb_upi_bwlat_probe \
  --map-in "$MAP" --cha-x 15 --cha-z 31 \
  --regimes gdir,hitme --dirs off,fwd,rev,bidir --rates parked,unpaced \
  --passes O,Q,C --reps 2 --press-lines-per-reader 65536 \
  --micro-windows 40 --micro-window-us 360 --out-dir "$RUN"
python3 python/experiments/osb_upi_bwlat/reduce_osb_upi_bwlat.py --run "$RUN"
```

## Phase 1 — calibration

Two things have to be frozen before the rate ladder means anything.

**The reader count** — `--fwd-reader-cpus` / `--rev-reader-cpus` at 4 / 8 /
16 / 24. This is the axis the previous campaign skipped, and it is the reason
that campaign could not load the link: it used 8 cores of a 32-core socket.
Record achieved GiB/s and `TxL_FLITS.ALL_DATA` at each point and find the
knee. While you are there, answer the question the last round could not: does
the latency step follow the **link load** or the **number of cores running**?
Fix the achieved rate and vary only the core count (few cores unpaced against
many cores paced to the same rate).

**The longest one-shot window.** The pressure pool is consumed once per
counted slice; a reader that reaches the end of its shard sets `exhausted`,
and from that instant the window is only partly loaded while the actor still
reports "running". Raise `--micro-window-us` until `press_exhausted` in
`raw_data/windows.csv` stops being 0, then step back. Raising
`--press-lines-per-reader` buys a longer window and there is **no upper
bound from cache footprint** — a cold read holds nothing. The default 65536
is sized from the arithmetic: ~90 GiB/s over 16 readers is ~91 M lines/s per
reader, so a 360 µs slice needs ~33 k lines from each one before the warm-up
prefix.

**`--gate-osb-iso`.** Re-freeze it here. The default was set for the retired
traffic class and the cold read sits close to it.

**Each direction's unpaced ceiling**, in Mops/s, read off the same file
(`press_fwd_ops / counted_ns`). It becomes `--ceiling-fwd-mops` /
`--ceiling-rev-mops`, and the fractional rungs are fractions **of it**. The x
axis of every figure is still the achieved counter rate, never the rung.

Write these into a `calibration.json` with
`"traffic_class": "peer_memory_cold_read"` and pass it with `--calibration`;
the runner copies its `frozen` block over the matching arguments and
**refuses** a calibration whose `traffic_class` is anything else. A clean-E
calibration is not convertible: its ceilings are an order of magnitude lower,
so every fractional rung would target a rate the machine reaches without
pacing and the seven-rung ladder would collapse onto one x point.

## Phase 2 — the formal campaign

```bash
sudo python3 python/experiments/osb_upi_bwlat/run_osb_upi_bwlat.py \
  --map-in "$MAP" --cha-x 15 \
  --dirs off,fwd,rev,bidir --rates parked,0.10,0.25,0.50,0.75,0.90,unpaced \
  --passes O,Q --reps 7 \
  --ceiling-fwd-mops <phase1> --ceiling-rev-mops <phase1> \
  --out-dir log/osb_upi_bwlat/$(date -u +%Y%m%d_%H%M%S)_formal
python3 python/experiments/osb_upi_bwlat/plot_osb_upi_bwlat.py --run <that dir>
```

**Resume semantics.** Each rep is its own process writing its own
`rep<NN>/result.csv`; the runner merges them and rewrites the `rep` column to
the campaign index. To resume, re-run with the same `--out-dir` and
`--reps`: completed reps are simply overwritten by identical work, and an
interrupted rep is re-run whole. A rep is never *appended to* — the reducer
hard-fails on a duplicate cell, which is the check that stops a half-written
cell from being merged with its own retry.

## Reading the reducer's output

The summary table is one row per `(direction, rate)`, median over reps and
passes, and only over rows where **both** arms were admitted. The verdict
line per direction is one of:

| label | what it means |
|---|---|
| `H2+H3` | `p_osb` fell, `p_snoop` stayed ≈ 1, and `exposed_gdir_ns` rose. The wording is **covariation**, not causation: the pressure also loads the target socket's memory controller, so this is not an isolated UPI cause. |
| `H5'` | `exposed_gdir_ns` rose but `p_osb` is **flat**. iMC / link queueing, **not** backoff. This is the shape the cold-read traffic class makes possible and the HitMe control cannot subtract — the HitMe arm never reads the directory, so a busy target-socket iMC lifts the difference on its own. `rev` is the arm to watch, because its target socket is the one holding the directory. |
| `H5` | the latency rose but `p_osb` did not move, and the two arms rose together. Pure UPI queueing. |
| `H0` | nothing moved in the reachable range. A legitimate result, and bounded: this machine, this traffic class, this load. |
| `AMBIGUOUS` | `p_osb` fell but the snoop did not survive — so this is not the same transaction, and "backoff" is the wrong word for whatever happened. |
| `NO DATA` | no parked baseline, or no admitted loaded rung. |

`analysis/gates.csv` keeps every row, admitted or not, with the gate that
failed. Rejected rows are evidence and are never deleted.
