# ldir_bw_lat — campaign driver, gate checker, salvage

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

Design doc (the methodology authority, written before any number):
`doc/specs/done/2026-08-21-ldir-bwlat-ds.zh.md`.
Execution plan: `doc/specs/done/2026-08-21-ldir-bwlat-plan.zh.md`.
Probe code: [`src/experiments/home_interference/`](../../../src/experiments/home_interference/)
(rows `ldir_intraC` / `ldir_interC`).

## What question does this answer

What does one read cost when the **LDir** (the local snoop filter) resolves it
— the line is `M` in another core's L2 and is answered by a cache-to-cache
forward — as a function of load, where load is one of two things:

| `press_mode` | the third party does | mechanism hit |
|---|---|---|
| `unrel` | same path, **disjoint** addresses | queueing |
| `shared` | same path, **the probe's own lines**, a fixed `Wa` blocks ahead | coherence state on arrival |

Three workers: **probe** (timed, read-only, single pass), **holder** (puts the
line in `M` ahead of the probe; `once` or `redirty`), **pressure** (the load;
its achieved GiB/s is the x axis). There is no `interferer`.

## How to run it

Everything here is a host-row tool; the device rows are not run in this round
(plan D4 — port 0 cannot be re-aimed at a moving window while port 1 runs).

```bash
make tests                                                   # bin/home_interf_probe

# 1. smoke (ds §4.3 step 2): ldir_intraC, shared_rd, rungs 0 and 10, 1 rep, --strict
sudo python/experiments/ldir_bw_lat/run_ldir_host.sh --smoke
#    ... and the `shared` ceiling, which cuts the campaign ladder (ds §4.2):
RUNGS="0 unpaced" sudo python/experiments/ldir_bw_lat/run_ldir_host.sh --smoke

# 2. the campaign: two rows x {shared_rd, shared_wr} x the ladder x 3 reps
RUNGS="0 2 5 10 20 40 unpaced" sudo python/experiments/ldir_bw_lat/run_ldir_host.sh

# 3. the `unrel` curve: salvage the path1 v3 `none` group read-only into schema 3
#    (ds §4.1's three checks) -- AND, since 2026-08-21, re-measure it the same
#    day so all three curves of a panel share one day and one thread
#    population (the salvage then serves as the cross-day check, results
#    README §6.2):
python3 python/experiments/ldir_bw_lat/salvage_unrel.py \
    --dst log/ldir_bw_lat/<campaign> \
    log/path1_bw_lat/l2f_host_20260820_2216/p1_intraC \
    log/path1_bw_lat/l2f_host_20260820_2216/p1_interC
PRESS_MODE=unrel sudo python/experiments/ldir_bw_lat/run_ldir_host.sh
#    rung-0 control with the redirty holder (3 cells per row):
PRESS_MODE=unrel HOLDER_MODE=redirty RUNGS=0 sudo python/experiments/ldir_bw_lat/run_ldir_host.sh

# 4. per-gate counts and the per-rung table, for any schema-3 directory
python3 python/experiments/ldir_bw_lat/check_ldir.py log/ldir_bw_lat/<campaign>/*
```

`run_ldir_host.sh` holds an `flock`, waits for the rig to be clear of every
probe binary for 60 s before starting, records MSR 0x1a4 before and after, and
stops at the first row whose probe exits non-zero. The probe itself brackets
the prefetchers, pins the uncore and the participating cores, and restores
all of it on exit and on SIGINT/SIGTERM.

## Known blind spots

Copied from the spec's §10, which is the authority; plus the plan's decisions.

1. `press_op` (`rd`/`wr`) is the **pressure's** operation. The probe always
   reads.
2. The x axis is generated two ways — pair-forwarding bandwidth on the host
   rows, TGEN port 0 on the device rows. Same unit, different generator: **x
   is not comparable across rows.**
3. `unrel` and `shared` are same-day runs with the same cores awake; the
   salvaged 2026-08-20 `unrel` is the cross-day check (agrees at rung 0 to
   0.0 / 0.1 ns). The two 0-rungs of a panel must agree within 3 %.
4. Under `shared` the line's state on arrival is a **race**. Each point is a
   mixture, reported by `fwd_frac_fwd` / `fwd_frac_none` / `fwd_frac_dram`.
   Do not read it as "the probe found S".
5. `press_cover` is a dose, not an outcome. With `holder_mode = redirty` the
   holder rewrites the window at L2 speed, so at low rungs most of a line's
   touches are undone before the probe arrives: `press_cover` saturates near
   1 from the first non-zero rung while the arrival mixture keeps moving.
   Read `fwd_frac_*` for the outcome.
6. The ≤ 512 KiB holder share is an LRU estimate; nothing verifies L2 rather
   than LLC. `XSNP_FWD` only proves "another core".
7. Socket-wide iMC counters cannot separate probe from pressure; the iMC
   witness is judged only at the `off` rung, and only on device rows.
8. `shared`'s rung ceiling is below `unrel`'s (a 4 MiB window against eight
   independent arenas). The curves do not span the same x. Physics, explained
   in prose, not fixed by loosening a gate.
9. **A pressure re-read can be a self-hit.** A consumer that re-reads a line
   before the holder has re-dirtied it hits its own cache, and that touch
   still counts in the achieved GiB/s. The redirty holder makes this rare but
   not zero; the smoke records the consumer cores' load-level split so the
   fraction is known (plan, after the GDir session's finding of 2026-08-21).
10. The device rows' `shared` curve does not exist in this round (plan D4).
    Their `unrel` curve is salvaged from `l2f_dev_*`.
11. Only p50 + sample-level p25/p75 are drawn; p95/p99 are in the CSV and the
    full distribution in `raw_data/`.
12. **Thread population moves the probe's clock.** Idle cores let the probe
    turbo higher (ramp floor 21 vs 24–25 ns, 2.3 ns at rung 0); `hi_pair`'s
    shared shape now parks spinners on the pair-holder cpus, and
    `check_ldir.py` prints `victim_ramp_floor_ns` — compare it across runs of
    one row before reading a rung-0 difference.
