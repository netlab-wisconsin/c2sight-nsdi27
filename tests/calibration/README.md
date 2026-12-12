# tests/calibration — what does this instrument actually measure?

## What this directory is for

Everything here answers one question: **what does this instrument actually
measure?** Not "does the code work", and not "what is the coherence protocol
doing" — those are `tests/unit/` and the experiments.

The answer is meant to be **recorded, not re-measured**. It goes into a header
constant and into this file. The programs exist so the answer
can be *re-derived* when something changes, not so it can be produced fresh on
every run. Read the settled answer below first; run the program only when one
of the triggers in "When to re-run" applies.

Both programs need root and the CXL BAR. Read `tests/smoke/README.md` first —
the device wedge notice and the "before you run anything" checklist apply here
too, unchanged.

---

## `pld_clock_calib` — the FPGA application clock

### Settled answer

**The FPGA application clock (`ip2hdm_clk`, the PLD clock) is 400 MHz, i.e.
2.5 ns per cycle.** It is hardware-verified against the calibrated host TSC to
**+24 ppm**. `TGEN_TIMER_HZ` in `include/device/traffic_generator.h` is
`400000000`, and that constant is correct.

This matters because host and device latencies come from two different clocks.
Host numbers are real nanoseconds: `host_timer` calibrates TSC to ns against
`CLOCK_MONOTONIC` at startup. Device numbers are **nominal**:
`tgen_cycles_to_ns()` is just `cycles * 1e9 / 400e6`. If the real PLD clock
were not 400 MHz, every device-frame nanosecond would be off by a uniform
scale factor, and any host-versus-device comparison would be contaminated.

**History:** an earlier `TGEN_TIMER_HZ` bug used 16 MHz and **overstated every
device operation time by 25x**. That is the failure mode this calibration
exists to catch. It is silent — nothing errors, every number is simply 25 times
too big, and it looks like a slow device rather than a broken constant.

### Method, in one line

The CLST monitor's free-running `CLST_GLOBAL_TIMER` (BAR2 `0x0090`) ticks the
**same net** as the traffic generator's latency counter (`axi_clk` =
`ip2hdm_clk`, wired together in `traffic_monitor.sv`). So: read TSC and CLST,
sleep, read both again, and divide. Preemption during the window does not bias
the ratio, because both counters advance through it in lockstep.

```bash
sudo ./bin/pld_clock_calib [--bdf BDF] [--trials N] [--window-ms W] [--cpu C]
# defaults: bdf 0000:bd:00.1, trials 20, window 100 ms, cpu 0
```

It issues a CLST global START and STOP. **Do not run it during a CLST
capture.**

---

## `snoop_resp_bin_probe` — which SNOOP_RESP bin a snoop response lands in

### Settled answer

On this Sapphire Rapids **2-socket** part, for CHA event `SNOOP_RESP` (0x5C):

| Snoop | Hits holder state | Lands in bin |
|---|---|---|
| `SnpData` | **M** | `Rsp*Fwd*WB` = **0x20** |
| `SnpData` | E | `RspSFwd` = **0x08** |
| `SnpInvOwn` | M / E / S | `RspIFwd` = **0x04** |

Two corrections to the documentation, both load-bearing:

- **The uncore manual's note that 0x20 is "4-socket only" is WRONG here.** On
  this 2S part a `SnpData` hitting M lands in 0x20, at about 0.99 per op.
- **The documented `Rsp*WB` bin (0x10) fires exactly 0.000 times.** Treat it as
  **never-firing** on this part. It is a dead counter, not a rare event.

`RspCnflct` (0x40) is real but background-swamped, so it is not usable as a
per-op signal.

### The bug this created, and which runs it poisons

The sweep's `snoop_resp_lnd` mask was `0x1C` (`RspIFwd | RspSFwd | Rsp*WB`).
Because 0x10 never fires and the real M response lands in 0x20, that mask
**missed the M-holder response entirely**. It was corrected to **`0x3C` on
2026-07-24**.

**Every run dated before 2026-07-24 undercounts M-holder snoop responses** —
about **0.2 per op instead of about 1.2**. That includes the
**`20260720_161402`** matrix. Do not re-derive an M-corner conclusion from
those numbers; either re-run, or state the undercount explicitly.

### Method, in one line

A bucket of lines on **one** home CHA of node 1 (LS), located by the
`TOR_INSERTS.IA` hash hammer. Two arms — build E@S0, then build M@S0 — each
followed by a timed S1 read. Three counter-slot configs cover all eight
`SNOOP_RESP` bins plus a `SNOOP_RESP_LOCAL` (0x5D) cross-check and a 0xFF
total. WORK minus IDLE per pass, both sockets' home CHA reported.

```bash
sudo ./bin/snoop_resp_bin_probe [--node N] [--pages N] [--lines N] \
     [--reps N] [--passes N] [--cpu-main N] [--cpu-s0 N] [--cpu-s1 N]
# defaults: node 1, pages 8, lines 8, reps 40, passes 4,
#           cpu-main 32, cpu-s0 4, cpu-s1 36
```

---


## Verified against hardware 2026-08-09

Both calibrations were re-run on FPGA image `0x0000202606262153`. Every
recorded answer reproduced, so the numbers below are measurements, not
inherited claims.

**`pld_clock_calib --bdf 0000:bd:00.1`** (20 trials x 100 ms):

| figure | value |
|---|---|
| mean | **400.0078 MHz** (2.49995 ns/cycle) |
| std | 0.0001 MHz (0.1 ppm) |
| vs the assumed 400.0000 MHz | **+19.5 ppm** |

The recorded anchor was +24 ppm; +19.5 ppm is the same answer within the
method's own spread. Device-frame ns are sound.

**`snoop_resp_bin_probe`** (node 1, home CHA 4, 8 lines, 40 reps, 4 passes),
per-op net counts:

| arm | bin | count | confirms |
|---|---|---|---|
| M holder, cross-socket | `rsp_fwdwb` (0x20) | **0.999** | SnpData hitting M lands in `Rsp*Fwd*WB` — the manual's "4-socket only" note is wrong for SPR 2S |
| M holder, cross-socket | `rsp_wb` (0x10) | **0.000** | 0x10 never fires; treat it as dead |
| E holder, cross-socket | `rsp_sfwd` (0x08) | **0.997** | SnpData hitting E gives `RspSFwd` |
| M holder, cross-socket | `loc_fwdwb` | **1.000** | the local twin (0x5D) agrees |

Same-socket arms read ~0.00 across every bin, which is the control: a local
read generates no cross-socket snoop response at the home CHA.

## When to re-run

Re-run a calibration when one of these is true. Not otherwise.

| Trigger | Re-run | Why |
|---|---|---|
| **The bitstream changed** — any edit under `traffic_monitor/`, or a new `.sof` / QSPI program | `pld_clock_calib` | The PLL configuration or the clock net can change with the build. Confirm the RTL `TIMESTAMP` first: it tells you *which* bitstream is loaded, and a stale tag silently breaks that check. |
| **The hardware changed** — different FPGA board, different host, a CPU or firmware/BIOS change | both | The PLD clock is a property of the board and its build. The `SNOOP_RESP` encoding is a property of the CPU stepping and its uncore. |
| **A counter starts reading impossibly** — a device latency that is off by a suspiciously round factor, a bin that reads 0 in a guaranteed-positive control, a per-op figure far from 1.0 where 1.0 is structural | the matching one | This is exactly how both settled answers were found. The 25x device-time error and the 0.2-instead-of-1.2 undercount both looked like *results* until someone questioned the instrument. |
| **A new CHA event or umask is added to a sweep** | `snoop_resp_bin_probe` | The manual is wrong in several places on this part. Calibrate the bin before trusting it. |

Do **not** re-run either one just because a new experiment is starting. That
wastes a device window and, for `pld_clock_calib`, disturbs the CLST monitor
state.

## After a re-run

If a number changes, two places must change with it, or the next reader gets
the stale one:

1. the header constant (`TGEN_TIMER_HZ`, or the mask in the sweep),
2. this file, including which earlier runs the old value poisons.

## `tl_anchor_test` — the offline C model against the measured device corners

**What it answers:** at an issue rate low enough that no queue builds, does
`bin/tl_sim` reproduce the ten measured single-operation device corners it was
built from? This is gate 9 of
`../../doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md`
§5.3.

**Why it is a calibration and not a unit test:** it reads the frozen `v1_dcoh`
profile and the breakdown data, and its answer is a table to be RECORDED, not a
pass/fail to be re-run on every build. It needs no hardware, but it is not in
`make check`.

```bash
make tl_anchor_test
D=log/track_less_trace_sim/anchor_$(date +%Y%m%d_%H%M); mkdir -p $D
./bin/tl_anchor_test $D > $D/anchor.txt      # the directory also gets anchor.json
```

The exit status is the number of comparisons outside the pre-registered
tolerance (end-to-end ≤ max(10 %, 15 ns), TOR residency ≤ 20 ns). **A residual
is reported, never tuned away** — no model parameter is fitted to this table.

**Settled answer (2026-09-08 evening, run `anchor_20260908_0700_flows_rev2`,
flow table rev 2): three of thirty comparisons miss, and eight of the ten
corners pass on every column** — `itomwr_near` / `itomwr_far` `R_req` and
`wowrinvf_far` `R_home` remain. The rev 1 record (run `anchor_20260908_0430`):
five of thirty
comparisons miss, and seven of the ten corners pass on every column. The first
run missed nine; three chains then moved because a SOURCE said so — the
WritePull's push runs beside its return link, the far NC write forks that pull
from the requester's own TOR visit, and the far no-data ownership grant walks a
serial home visit. Every remaining miss is on a write or a push, which is the
same split the breakdown documents carry: the read chains are drawn from
measured bars, the write chains are assembled from assumptions. The table and
its reading are in
`../../doc/opened_issues/track_less_trace_sim/README.md`
§6.

**This test is only half of gate 9.** Gate 9 asks for the target *event
fingerprint* and the *time window*; the table above is the time half. The event
half — which host modules each device flow touches, and how many times — is
`python/experiments/track_less_trace_sim/smoke/run_phase_a.py`, whose
methodology is
`../../doc/specs/2026-09-08-tl-smoke-ds.zh.md`
and whose answer is §6.1 of the same results document. It reproduces this
table's five misses to 0.1 ns, so the two halves read the same corners the same
way.
