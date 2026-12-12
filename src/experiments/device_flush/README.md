# device_flush — what does the DCOH's own cache walk cost?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

The IP has **three** flush operations on `awuser[3:0]`
(Intel R-Tile CXL IP User Guide §2.2.2.2, PDF **p18-19**):

| hint | operation | what it walks |
|---|---|---|
| `0x4` | Flush Single DCOH Cache Line | one address |
| `0x5` | **Flush Entire DCOH Host Cache** (`FH`) | the whole host-memory partition — 256 KiB, 4096 lines, 1024 sets x 4 ways |
| `0x6` | **Flush Entire DCOH Device Cache** (`FD`, Type 2 only) | the whole HDM$ — 64 KiB, 1024 lines, direct-mapped |

Only the per-line one has ever been measured here.
`bin/flush_walk_probe` measures the other two.

One cell = one (home, device start state, occupancy `N`) point.
It seeds `N` lines into the device cache, then **times the bulk flush**:

```
latency(N) = intercept + slope * N
             ^^^^^^^^^   ^^^^^ the per-line eviction cost
             the empty walk (sets x ways, plus the AXI pre-drain)
```

The **slope** is the result.
A single `CleanEvictNoData` round trip costs 410 ns
(`doc/closed_issues/device_flush_test_plan.md` §2).
If the walk evicts serially the slope lands near 410 ns/line.
If it pipelines, the slope collapses toward the issue rate and a whole-cache
flush is cheap.
The same question splits `M` from `S` (is the `DirtyEvict` writeback still
posted when 4096 of them are in flight?) and host cache from HDM$ (which needs
no host round trip at all).

The **intercept is measured, not modelled**.
Every rep issues the timed flush twice: the first walk is the measurement, the
immediately-following second walk is that rep's own empty-walk floor.
It is free, it is matched, and it doubles as proof that the first walk really
emptied the partition.

Two cells are the **cross-partition negative control**, and they are the
sharpest test of the p18-19 partition contract:

| cell | resident lines | flush issued | must read |
|---|---|---|---|
| `--home hdm --op FH` | HDM$ | host cache | the empty walk |
| `--home s1 --op FD` | host cache | HDM$ | the empty walk |

Anything else means the two flushes do not own disjoint partitions, and every
`FH`/`FD` number has to be re-read.

### `--mode capacity`: is the flush engine the capacity-eviction engine?

The DCOH evicts a line for two different reasons — an **explicit flush**
command, and a **capacity eviction** forced by an allocation into a full set.
Whether those are one engine is open ("Arm D flush != Arm B capacity path" in
the todolist).

Both numbers already exist, and they are suggestively close.
The explicit **single-line** flush costs, net of the 97 ns no-op floor, 315 ns
in `S`, 325 ns in `E` and 328 ns in `M` on host-DRAM lines (HDM clean is **free**
at 0 ns, HDM dirty 123 ns).
The **capacity**-eviction term is ~309 ns.
But 315 vs 309 proves nothing: the two came from different experiments on
different instruments.

`--mode capacity` measures the capacity path with **this** timer, **this**
window, **this** allocation and **these** victim states, differing from the
flush arm only in what *triggers* the eviction:

1. fill the target device cache to occupancy `N` in the chosen victim state;
2. time **one** allocating device read of an **overflow line** whose set the
   fill has already filled;
3. subtract the same read against an empty cache (this run's `occ_lines = 0`
   cell) — the remainder is the exposed capacity-eviction term.

The overflow line sits at line index == the capacity, `pa0 + CAP*64`.
The two slices interleave on the line address, so a contiguous PA walk sees
1024 distinct sets in either cache (2 slices x 512 sets): line `i` lands in set
`i mod 1024`, and `N` contiguous lines put `N/1024` ways in **every** set.
Line `CAP` wraps back to set 0.

The **occupancy ladder** is what makes this a measurement rather than an
assertion, because it says where the term must *not* appear:

| target | capacity | default ladder | ways used in the overflow line's set | eviction expected |
|---|---|---|---|---|
| host-memory cache | 4096 lines (1024 sets x 4 ways) | `0,1024,2048,3072,4096` | 0, 1, 2, 3, **4 of 4** | only at 4096 |
| HDM$ | 1024 lines (direct-mapped) | `0,1,512,1024` | 0, **1 of 1**, 1, 1 | from the very first line |

`--probe-hint nc` is the **negative control**: `RdCurr` never allocates, so it
can never force an eviction, and its `net_ns` must read 0 at every occupancy.

## Historical campaign references

- The **plan** — phases, corner matrix, instruments, decision rules:
  `doc/closed_issues/device_flush_test_plan.md`
  (this probe is its §5 **P2**).
- The **results**:
  `doc/opened_issues/device_flush/`
  — being written; the bulk-walk numbers land in
  `flush_latency.md`.
- Feeds `doc/opened_issues/todolist.md`
  (T3, and the "Arm D flush != Arm B capacity path" caveat) and
  `doc/opened_issues/dcoh_allocation_rate_and_eviction.md`
  (the ~310 ns capacity-eviction term this slope must be compared against).

Runs go under `log/`, never `results/`.

## How to run it

Needs **root** (MMIO through sysfs `resourceN`, `/proc/self/pagemap`, `mlock`)
and an **armed BAR**:

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006      # or every MMIO write is dropped
python3 scripts/dev_ready.py                    # read-only: is the FSM idle?
ps -ef | grep -E 'bw_run|cacheline_state|coh_runner'   # the FPGA is a SINGLETON
```

The main sweep (host-cache walk, the occupancy ladder from the plan):

```bash
sudo bin/flush_walk_probe --home s1 --op FH \
     --states I,S,E,M --occ-lines 0,1,64,256,1024,2048,4096 \
     --reps 12 --out-dir log/device_flush_p2/s1_fh
```

The HDM$ walk (`FD`). `--allow-device-hdm` is mandatory, and the probe still
refuses unless every chunk's PA is *proven* to be inside the HDM node's window:

```bash
sudo bin/flush_walk_probe --home hdm --op FD --allow-device-hdm \
     --states I,S,E,M --occ-lines 0,1,64,256,512,1024 \
     --reps 12 --out-dir log/device_flush_p2/hdm_fd
```

The two negative controls:

```bash
sudo bin/flush_walk_probe --home hdm --op FH --allow-device-hdm \
     --states M --occ-lines 1024 --reps 12 --out-dir log/device_flush_p2/neg_hdm_fh
sudo bin/flush_walk_probe --home s1 --op FD \
     --states M --occ-lines 4096 --reps 12 --out-dir log/device_flush_p2/neg_s1_fd
```

The **capacity arm** (`--mode capacity`). `--op` is unused here; the ladder
defaults to the ways-based one for whichever cache `--home` selects, so leave
`--occ-lines` alone unless you want a finer sweep. Run the `nc` control beside
every allocating hint:

```bash
sudo bin/flush_walk_probe --home s1 --mode capacity --probe-hint shared \
     --states I,S,E,M --reps 12 --out-dir log/device_flush_p2/s1_cap_shared
sudo bin/flush_walk_probe --home s1 --mode capacity --probe-hint nc \
     --states I,S,E,M --reps 12 --out-dir log/device_flush_p2/s1_cap_nc
sudo bin/flush_walk_probe --home hdm --mode capacity --probe-hint owned \
     --allow-device-hdm \
     --states I,S,E,M --reps 12 --out-dir log/device_flush_p2/hdm_cap_owned
```

| flag | default | note |
|---|---|---|
| `--bdf` | `0000:bd:00.1` | the BAR is re-checked against this resolved value |
| `--home` | `s1` | `s0` / `s1` / `hdm` — where the **seeded** lines live. It selects the NUMA node, `target_hdm`, AND (in capacity mode) which device cache is the target |
| `--op` | `FH` | `FH` or `FD`. The per-line flush `F` is not here: it is `bin/cacheline_state_latency --op F`. Unused in capacity mode |
| `--mode` | `walk` | `walk` times a bulk flush; `capacity` times one allocating read into a full set |
| `--probe-hint` | `shared` | capacity mode only: `shared` / `owned` / `nc` for the timed overflow read. `nc` is the negative control. Ignored (but recorded) in walk mode |
| `--states` | `I,S,E,M` | `I` = seed nothing, emitted once as the floor. `S` = `RD_SHARED` fill, `E` = `RD_OWNED` read fill, `M` = `WR_OWNED` write. In capacity mode this is the **victim's** state; the probed line itself always starts in `I` |
| `--occ-lines` | `0,1,64,256,1024,2048,4096` | a `0` entry is dropped under `S`/`E`/`M` — that row *is* the `I` row. Capacity mode substitutes `0,1024,2048,3072,4096` (host) or `0,1,512,1024` (HDM) when this is left at the default, and **refuses** any entry above the cache's capacity. The list that actually ran is in the manifest as `occ_lines_resolved` |
| `--reps` | `12` | walk mode: one timed flush plus one timed empty walk per rep. Capacity mode: one timed read per rep (there is no second op to floor it with) |
| `--window-bytes` | `2097152` | the **allocation**, not the working set. The walked prefix is `occ_lines * 64`; capacity mode instead needs `(capacity + 1) * 64` contiguous bytes, because the overflow line must be in the same physical run as the fill. Never shrink the allocation to size a working set |
| `--page` | `2m` | `4k` or `2m`. The CSV records the page size actually obtained |
| `--hdm-node` | `-1` | auto-discover |
| `--imc` | off | the iMC CAS witness (per-socket, per-op, over the timed flush window) |
| `--allow-device-hdm` | off | required before any HDM window is touched |
| `--out-dir` / `--dry-run` | — | added by `exp_init`; `--dry-run` prints the full plan and touches no hardware |

Artifacts under `--out-dir`: `manifest.json` (git sha, argv, every resolved
option, the PA-proof verdict, `chunk0_phys`, the RTL `TIMESTAMP`),
`result.csv` (one row per cell), `raw/samples.csv` (one row per timed op,
`phase` = `flush` or `empty` in walk mode, `probe` in capacity mode),
`report.txt`.
The `cas_*` columns are **per resident line** — the delta over the timed-flush
window, divided by `occ_lines`, averaged over reps.
On the `I` row there is no line to divide by, so they are per whole walk.

The **CSV header is the same in both modes**, so one parser reads both, but two
columns change meaning in capacity mode:

| column | walk | capacity |
|---|---|---|
| `case` | `S1.CXL_S.CXL_FH@1024` | `S1.CXL_S.CXL_R-shared@4096` — the hint is in the name because the three hints are three different measurements |
| `op` | `FH` / `FD` | `R` — the measured op really is a read; the eviction is its side effect |
| `empty_median_ns` | this cell's own second walk, per rep | this run's `occ_lines = 0` cell, latched once and reused. `0` (with a warning) if the ladder has no `0` |
| `ns_per_line` | `net_ns / occ_lines` | **empty** — capacity mode times one op, not `occ_lines` of them |

Any single failed device task **aborts the whole sweep** and records `rc != 0`
on that cell: a generator that just failed a task may be wedged, and driving it
further is how a session loses a night.

## Known blind spots

**B-complete is not data-durable.**
The flush's B-channel response fires when the *walk* completes, not when the
data has reached memory.
A `DirtyEvict` can report done with its line still in flight to DRAM, so every
`M`-arm number **understates** the true system cost.
Bound it with `--imc` (the CAS burst can outlive the reported latency) and with
the P1 read-back checks in the plan; never quote an `M` slope as "the cost of
flushing dirty data".

**The walk includes the pre-drain.**
Per IP UG p18-19 a bulk flush first waits for every outstanding request on
**all** AXI ports, then stalls those ports until it finishes.
That drain is inside the measured time.
The number is therefore only valid on an **idle generator** — one other actor
driving the same TGEN pollutes the intercept, and no amount of repetition
averages it out.

**CAS is not a location witness on a remote-homed row.**
The device is a socket-1 agent, so a socket-0-homed request is remote at its
home and the home fires a **speculative** DRAM read regardless of where the
data really came from (the `s0_llc` 1.68-services-per-op case).
Only the `--home s1` rows' CAS columns read cleanly.
On `--home s0`, use the CHA `LLC_LOOKUP` counters instead — this probe does not
collect them.

**At `occ_lines = 4096` the host cache is exactly at capacity.**
1024 sets x 4 ways = 4096 lines, and the seed walks a contiguous PA prefix, so
the last sets fill just as the first ones are still resident.
A few lines may have self-evicted before the timed op ever starts.
Read `occ_lines` as an **upper bound on residency**, not as a measured
occupancy.
The same holds for the HDM$ at `occ_lines = 1024` (64 KiB, direct-mapped, so
one line per set) — above 1024 the extra lines are unreachable and the ladder
flattens for a reason that has nothing to do with the walk.

In **capacity mode this biases the answer in a known direction**.
The last rung is exactly at capacity, and the measured hit fraction at 4.0
lines/set is 0.998, not 1.000 — so on ~0.2 % of reps the probe's
set has a free way and the read costs a plain miss with no eviction.
The reported eviction term is therefore a slight **under-count**, never an
over-count.

**Capacity mode's set-conflict argument rests on one contiguous PA run.**
"Line `i` and line `i + CAP` share a set" is only true if the two are `CAP*64`
bytes apart *physically*.
The probe already refuses to run unless `chunks[0]` covers the fill **and** the
overflow line, so the argument cannot silently fail — but if you ever relax
that check, the overflow line stops conflicting and every `net_ns` collapses to
noise rather than to an obvious error.

**Explicit flush vs capacity eviction: `--mode capacity` is the test, not the
answer.**
Whether the two triggers drive one engine is the "Arm D flush != Arm B capacity
path" row in
`doc/opened_issues/todolist.md`.
Capacity mode makes the comparison legitimate — same timer, same window, same
allocation, same victim states, same one-op-at-a-time serialization — so the
**per-line flush net** (315 / 325 / 328 ns for S / E / M) and the capacity term
from this mode may be compared directly.
Neither may be compared to the **bulk walk's** `ns_per_line`: that number is an
amortized slope over a pipelined walk, a different quantity entirely.
And per the standing rule, never derive a bandwidth claim from any of these
latencies.

**Device frame only.**
Every latency here is the TGEN's own 400 MHz PLD-clock task timer.
It carries no host `T_floor` and no `T_req`, so it may only be compared with
other device-frame numbers — decompose by differencing device corners, never by
subtracting host legs ("two clocks, never mix").

**`RD_OWNED` fills are documented as "E *or* M".**
The `E` arm's label is the hint's intent, not a proven state.
The discriminator is the D2H opcode the walk emits (`CleanEvict` vs
`DirtyEvict`), which needs a CLST trace — this probe does not capture one.
Treat an `E` slope that matches `M` as "unlabelled", not as a finding.
