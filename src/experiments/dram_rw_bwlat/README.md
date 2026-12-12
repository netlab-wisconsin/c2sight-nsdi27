# `dram_rw_bwlat` — added latency against verified DRAM read **or write** bandwidth, for a read **or write** probe

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

When the **verified media traffic** on a home controller rises, how much latency
does one access pay — and does that depend on whether the access is a **read** or
a **write**, and on whether the load is a **read** or a **write** load?

Those are **two independent questions**, and rev 2 (2026-09-01) is where they
became two independent axes:

| axis | what it names | what it decides |
|---|---|---|
| `probe_dir` | the **one timed access** | what **y** is |
| `pressure_dir` | the **background media traffic** | what **x** means |

`2 figures × 2 probe_dir × 2 pressure_dir` = **eight panels**, each with the same
four lines. rev 1 had a single column called `traffic_dir` that was used to mean
both things; that name no longer exists anywhere in the code, the CSV or the CLI,
and a script that still passes `--traffic-dirs` gets a hard error rather than a
silently halved matrix.

**Getting the two axes crossed is silent.** It does not crash and it does not
fail a gate — it produces a smooth, plausible, wrong curve. ds §5.4 is the table
of which measured quantity follows which axis, and it is the section to read
before touching this code.

This is still [`../dram_bwlat/`](../dram_bwlat/README.md)'s methodology: the
vocabulary, the uniform `(CHA, IMC)` pool, the five-window bracket and the eleven
gate bits are reused verbatim. `read`/`write` still name the **DRAM traffic
direction proved by the target controller's own CAS counter** — never a CPU
instruction name, and never `offered ops × 64`.

### The four probes

| probe | opcode | completion boundary | how the opcode is witnessed |
|---|---|---|---|
| host read | `load` | dependent load returned | — |
| host write | `clflush_writeback` | `CLFLUSH` + **`MFENCE`** | — |
| device read | `RdCurr` | read task SUCCESS with data | **none on this bitstream** |
| device write | **`WOWrInvF`** | write + **Write-Barrier** ext-op | TGEN trace hint, read back from HW |

Two of those are measured facts rather than choices, and both were established
in Phase 0 on 2026-09-01:

- **`WrCur` is unreachable.** The extension plan asked for it. It is a CXL 3.0
  D2H opcode and this R-Tile IP is CXL 1.1/2.0; all three write intents on
  `a{r,w}user[3:0]` are already mapped and `doc/fpga_spec.md` §4.7 lists `WrCur`
  under *not reachable*. No capture can ever observe it. The experiment owner
  approved `WOWrInvF` — the full-line non-allocating write this IP really emits
  — on the condition that **every artifact says `WOWrInvF` and none says
  `WrCur`**, and a unit test, the extractor and the plot-time tests each assert
  that separately.
- **The host write fence is `MFENCE`, chosen by measurement.** `SFENCE` left the
  probe's p50 at the 2 ns timer floor while the write CAS stayed at 1.34 per op
  — the writeback happened, outside the timed interval. `MFENCE` reached 125 ns
  with the media account unchanged. `MFENCE` plus a dependent load reached 242 ns
  but pulled the read CAS from 0.32 to 2.61 per op, i.e. it times a flush **and**
  a refill. ds §2.2.3 carries the table.

**Two figures, four lines each** (ds §3.1). `figure` is the DRAM home socket
under another name, and the pressure pool is always pinned to that home socket:

| `figure` | home socket | probe path | probe requester | pressure | the four lines |
|---|---|---|---|---|---|
| `path2` | S1 | `IntraC`  | S1 host core | S1 host cores | `IntraC-same`, `IntraC-diff` |
|         |    | `InterD`  | CXL device   | S1 host cores | `InterD-same`, `InterD-diff` |
| `path4` | S0 | `InterC`  | S1 host core | S0 host cores | `InterC-same`, `InterC-diff` |
|         |    | `InterCD` | CXL device   | S0 host cores | `InterCD-same`, `InterCD-diff` |

The two direction axes multiply that into **eight** panels, named
`<figure>_probe_<read|write>_pressure_<read|write>`. The eight line names above
are the only ones the CSV, the extractor, the plot scripts and the captions may
use — and note that **no line name carries a direction**: the two directions are
the facet position, so all eight legends read identically and cannot drift apart.

**`same` / `diff` is a controller relation and nothing else.** Both arms draw
from **one** common home-CHA set `C` with **one** uniform weight template and
one worker sharding; the only thing that moves between them is which controller
the pressure targets (`M` = the probe's own, `D` = the alternate). That is the
whole reason this experiment is separate from
[`../cha_imc_bottleneck/`](../cha_imc_bottleneck/README.md), which deliberately
concentrates pressure on a single home CHA to answer a different question. A
common set of size 1 is **refused** here, not run. There is no `mixed` arm, and
`SS`/`SD`/`DS`/`DD` are the sibling's tokens — this CLI refuses them.

**Only two actors** (ds §3.2): a low-injection probe, and a home-local host
pressure pool. No holder, no pin pool, no device pressure, no second TGEN port,
no HDM row. rev 2 adds exactly one state construction — the host write probe's
line has to be **dirty in a private cache** before the timed `CLFLUSH`, and that
seeding happens with the PMON shutter closed and the pressure parked. Seeding
inside the window would put the stores' RFO traffic into an x axis whose entire
meaning is a direction.

**y is always `delta_latency_ns`** — loaded p50 minus bracketed solo p50 — but
**what it estimates changes with `probe_dir`**, and there are four different
microoperations across the eight panels: a host dependent load, a host
`CLFLUSH`+`MFENCE` writeback, a device `RdCurr`, and a device `WOWrInvF` plus its
Write-Barrier. Absolute y is comparable only inside one
`(probe_dir, requester)`; across rows, compare **where the knee falls**.

> The 2026-08-31 design that stood here before (five lines per figure, HDM rows,
> device-generated pressure, same-requester pressure, `mixed` and
> `imc_placement` arms, soft x) is **withdrawn**; ds §11 holds its provenance.
> Its runs are kept in place but carry neither the `experiment` nor the
> `rw_schema_version` column, which is how the reducer refuses them.

## How to run it

```bash
make dram_rw_bwlat_probe
./bin/dram_rw_bwlat_probe --selftest                     # no root, no FPGA
./bin/dram_rw_bwlat_probe --dry-run --out-dir /tmp/drw   # option table + cell count

# Phase 0, the construction smoke. Read its gates before spending the machine.
sudo python3 python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py --phase 0

# Phase 1 (the per-direction controller ceilings) and Phase 2 (the ladder) are
# ONE invocation: both need the same pools, the same pinned probe core and the
# same pressure pool.
sudo python3 python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py --phase 2 \
    --figures path2,path4 --probe-dirs read,write --pressure-dirs read,write \
    --opcode-observed "hostread=load,hostwrite=clflush_writeback,devread=RdCurr,devwrite=WOWrInvF"
python3 python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py --run log/dram_rw_bwlat/<run_id>
```

**`--opcode-observed` is not optional for a formal run.** It carries the Phase-0
capture's answer, and it is deliberately NOT defaulted: with it empty,
`G_PROBE_OPCODE` fails every cell, because an opcode nobody watched go out may
not be named in a figure. Defaulting it to the requested value would make the
gate compare a string with itself and pass unconditionally.

Then freeze and draw the eight panels:

```bash
python3 doc/writing/plots/mod_imc/extract_probe_pressure.py --run-id <run_id>
python3 doc/writing/plots/mod_imc/plot_probe_pressure.py   # NOT under sudo
```

The Python runner owns the rig lock, the tenant wait, the MSR `0x1a4`
before/after witness and the BAR enable; the C probe owns the matrix, the gates
and the CSV.

Driving the probe by hand is fine for a one-off, but then the rig discipline is
yours. **Check the rig is free first** — the FPGA and the CHA PMON are process
singletons, and `plat_cha_program()` rewrites all 64 boxes on both sockets:

```bash
ps -eo pid,etime,user,args --no-headers | grep -E '_probe|coh_runner|bw_run' | grep -v grep
sudo setpci -s 0000:bd:00.1 COMMAND=0x006     # the BAR, or every MMIO read is silent

sudo ./bin/dram_rw_bwlat_probe \
    --figures path2 --traffic-dirs read,write \
    --probe-paths IntraC,InterD --imc-rels same,diff \
    --rates parked,0.10,0.25,0.50,0.70,0.85,0.95 --reps 3 --calib-reps 3 \
    --probe-cpu 36 --press-cpus-s1 44-59 --press-cpus-s0 12-27 \
    --press-group 32 --arena-mib 1024 --pool-page 1G \
    --imc-box-m 2 --imc-box-d -1 \
    --mapping-json log/imc_pa_mapping/<stamp>/mapping.json \
    --reach-csv    log/imc_pa_mapping/<stamp>/reachability.csv \
    --out-dir log/dram_rw_bwlat/<run_id>
```

Then the same with `--figures path4 --probe-paths InterC,InterCD`. A figure's
**two probe paths must be in one invocation**, on one mapping epoch, one pool
and one ladder — otherwise the two lines are not drawn against the same x axis
(ds §4 Phase 2). A path that belongs to no selected figure is dropped by name,
loudly.

Needs root (MMIO via sysfs `resourceN`, `/proc/self/pagemap`, `/dev/cpu/*/msr`,
`mlock`, hugetlb). `exp_init()` runs preflight, records every resolved option in
`manifest.json`, brackets MSR `0x1a4` and restores the **as-found** value on
every exit path including SIGINT/SIGTERM.

### The flags that are contracts, not tuning

- `--figures` / `--traffic-dirs` / `--probe-paths` / `--imc-rels` — the four
  axes. `--imc-rels` takes `same`,`diff` only; `SS`/`SD`/`DS`/`DD` and `mixed`
  are refused by name.
- `--rates` — `parked`, `unpaced`, or a fraction in (0,1]. `unpaced` is the
  Phase-1 ceiling measurement, **not a formal rung**: its two arms reach
  different bandwidths, so putting it in a figure breaks the common x axis.
- `--press-cpus-s0` / `--press-cpus-s1` — the two pressure pools. The probe
  reads each cpu's `physical_package_id` and **refuses** a cpu that is not on
  that socket, and refuses two pools of different size (path2 and path4 must put
  the same number of awake cores behind their cells). `--probe-cpu` may not be
  one of them.
- `--press-group` — lines per pacing token, frozen for the whole campaign and
  recorded in the manifest. The token size is a first-order term near
  saturation, and **both panels must use one value** or the read-vs-write knee
  comparison compares the pacer. Above `RW_PRESS_GROUP_WR_MAX` (64) it is
  refused.
- `--imc-box-m` / `--imc-box-d` — the probe's controller `M` and the alternate
  `D`; `-1` picks the `D` that maximises `|C|`. `|C| ≤ 1` is a hard refusal.
- `--no-calib` needs `--ceiling-gbps s1read_m=..,s1read_d=..,s1write_m=..,…`,
  or a fraction rung has no absolute target.
- `--pool-page` — `1G` or `2M`. 4 KiB pages cannot carry a 1 GiB map window and
  are refused.

### The mapping artifact is per BOOT

`--mapping-json` and `--reach-csv` point at an `log/imc_pa_mapping/<stamp>/`
artifact. Its `mapping_epoch` is boot id + SNC mode + the PA→CHA map's digest,
and the probe **refuses to build any pool on an epoch mismatch** rather than
silently classifying addresses with a stale model. After a reboot (or a BIOS,
DIMM or SNC change) re-run [`../imc_pa_mapping/`](../imc_pa_mapping/README.md)
first — the census, then `fit_imc_map.py` — and point the two flags at the new
directory.

### The files

| file | holds |
|---|---|
| `rw_plan.{h,c}` | PURE: `traffic_dir`, `figure`, `line_id`, the cell id, the seeded cell order, the two added gate bits, and the frozen 105-column CSV schema. `tests/unit/rw_plan_test.c` links this file and nothing else. |
| `rw_pressure.{h,c}`, `rw_nt.h` | the host pressure pool — N pinned workers, one disjoint slice each, one L0 token bucket, three modes: `BALLAST` (register-only, for the matched solo windows), `READ` (one cold volatile load per line) and `WRITE_NT` (a full-line non-temporal store, two `_mm256_stream_si256` per line plus one `SFENCE` per token). |
| `dram_rw_bwlat_probe.c` | the runner: the axes, the five-window cell, the direction-aware arithmetic, the CSV row and the manifest. |

**Linked from elsewhere, not copied** (see `module.mk` for the reason on each
line — a foreign source compiles once into `build/<path>.o` and is shared, which
is why the two experiments cannot drift):

| from | files | why |
|---|---|---|
| [`../dram_bwlat/`](../dram_bwlat/README.md) | `db_plan.c` | the vocabulary, the eleven gates, the 89-column row block |
| | `db_pool.c` | the uniform `(CHA, IMC)` arena and its three round-robin buckets |
| | `db_dev.c` | the port-1 serialized `RdCurr` device probe, its BSTAT witness and cleanup |
| [`../cha_imc_bottleneck/`](../cha_imc_bottleneck/README.md) | `gd_map.c` | the fitted PA → `imc_box` XOR model |
| | `gd_probe.c` | the blocked-random dependent chase and its percentile reduction |
| | `gd_pmon.c` | the one shutter over CHA + per-box iMC + M2M, and the unscaled WORK−IDLE arithmetic |
| [`../home_interference/`](../home_interference/README.md) | `hi_chain.c` | the chain builder and the `clflushopt` shim |
| [`../imc_pa_mapping/`](../imc_pa_mapping/README.md) | `ipm_class.c`, `ipm_topo.c`, `ipm_vector.c` | the host PA → box classifier, boot/SNC/NUMA topology, vector purity |
| L0 | `plat_pace.c`, `plat_pmon_imc.c` | the issue-paced token bucket; the `uncore_imc_N` / `uncore_m2m_N` handles (not in `PLAT_FULL_SRCS`) |

**`gd_press.c` is deliberately NOT linked.** It is the predecessor's pressure
pool, it has no write mode, and its achieved GB/s **is** the frozen `dram_bwlat`
figure's x axis. Giving it one would enable AVX2 on that directory, where gcc
may auto-vectorise its four-accumulator load loop and change the read actor's
issue pattern under a published figure. `rw_pressure.c` is instead one pool for
**both** directions — one set of workers, one ballast, one park protocol, with
the issue statement as the only difference between the panels — so no pool
difference can hide inside the read-vs-write comparison. The two pools share the
pacer by having it moved **down** to L0 (`src/platform/plat_pace.c`), which is
additive, and they both consume the `gd_slice_t` that `db_pool` hands out.

## Known blind spots

Carried from ds §10; the four figure captions say the same things.

1. **Eight panels, one estimator, FOUR different microoperations.** y is always
   loaded p50 minus bracketed solo p50, but what it estimates changes with
   `probe_dir` and with the requester. Absolute y is comparable only inside one
   `(probe_dir, requester)`; across rows compare only **where the knee falls**.
   In particular:
   - the host write probe measures a `CLFLUSH`-triggered **dirty writeback**, not
     store latency — a store's retirement and its arrival at media are not the
     same instant and the gap is unobservable from the core;
   - the device write probe's timed interval **includes the Write-Barrier**, so
     its being higher than the device read is a consequence of the definition,
     not evidence that "writes are slower".
1b. **A write probe can measure nothing and still look fast.** If the pressure
   back-invalidates the probe's dirty private copy between the seed and the
   flush, the timed `CLFLUSH` flushes an absent line — and that happens most
   readily exactly where the pressure is highest, so it would bend the curve the
   wrong way at the interesting end. Two witnesses stand against it: a residency
   sample just before the window (`G_PROBE_STATE`) and ~1 write CAS per timed op
   (`G_PROBE_MEDIA`). The slice is kept small and frozen per campaign for the
   same reason.
2. **A panel's name is not a pure traffic mix.** The write-pressure column
   certainly carries reads — directory writes, underfill, other tenants — and the
   read-pressure column carries writes. Both directions' counters are published
   for every cell, and a conclusion may only say what the **selected** direction's
   verified bandwidth was.
2b. **The probe's own CAS is subtracted from x, and the correction is
   published.** On the four panels where `probe_dir == pressure_dir` the probe
   deposits its own traffic on the very counter that is the x axis — and a write
   probe deposits a whole line per sample. `net_imc_cas_sel_raw` (before) and
   `probe_own_cas_sel` (what came off) sit beside the corrected value so a reader
   can undo it rather than trust it.
2c. **The device read probe has NO hardware opcode witness on this bitstream.**
   The TGEN trace records write ops only — measured three times on 2026-09-01,
   with a deliberate throwaway capture first to rule out an arming race. So
   `RdCurr` rests on the driven CSR value, the vendor map and the 2026-08-25 CHA
   TOR-opcode census, and `opcode_witness` says `none` rather than pretending to
   a capture. The device *write* opcode is witnessed: `hint=0x0`, read back from
   the hardware trace.
3. **Host and device latency frames are different.** Host is a TSC dependent-load
   p50. Device is an FPGA issue→complete p50 on the 400 MHz PLD clock (2.5 ns
   quantum, and it does not include the host MMIO round trip). Across those two,
   compare only **at which verified bandwidth the knee falls** — never the
   absolute y heights.
4. **x is a memory-side CAS count, not any stage inside the controller.**
   `CAS_COUNT.RD` (0xcf) includes underfill reads. It proves how many commands
   reached media; it is not the occupancy of any queue.
5. **One controller pair, one boot, one mapping epoch.** The PA → `(CHA, box)`
   model is seed-relative, so a new boot needs a new calibration and a
   `mapping_epoch` mismatch refuses the run. The box number is an XOR parity, not
   an absolute controller index — never write "box 2 is the Nth controller".
6. **The curve covers only the pace-able range.** The common ladder is bounded by
   `min(ceiling_M, ceiling_D)`, and `unpaced` is not plotted. No knee on the
   figure does not mean the path has no knee.
7. **`same`/`diff` is a controller relation, not a CHA relation.** The two arms
   share one `C` and one weight template, and `G_CHA_MATCH` checks their CHA
   vectors against each other in the reducer. Any reading of these arms as
   "different CHA" is wrong.
7b. **On the write arm the CHA uniformity is the pool's claim, not the
   traffic's.** A full-line non-temporal store reads no in-memory directory —
   measured at 0.001-0.066 lookups per pressure op against a cold read's
   1.00-1.06 — so no per-CHA counter on this machine can witness where write
   pressure landed. `G_CHA_COVER` / `G_CHA_UNIFORM` therefore judge the
   **address list** on that arm (`cha_witness = planned`, ds §5.4) and
   `G_IMC_TARGET` is what still judges the traffic. A pool whose addresses are
   uniform but whose traffic is not would pass here.
7c. **The device path's per-op witnesses are recorded, not judged.** The dir,
   CAS and HitMe ratios all have a 128-sample denominator on a device cell; the
   HitMe one came back NEGATIVE on four Phase-0 cells, which is not a small
   effect measured badly but a quantity whose ambient subtraction exceeds it
   (ds §5.5). The device's cold claim is its 200 ns latency floor plus the
   no-allocation oracle and the BSTAT identities — a device read answered by
   some cache and still slower than 200 ns would not be caught.
8. **The device lines have one port and one hint.** `InterD` / `InterCD` are
   serialized `RdCurr` on TGEN port 1, each sample its own MMIO-launched task
   (about a 10 µs host round trip, which is not counted in the device latency).
   Nothing here extrapolates to pipelined device reads or to another cache hint.
9. **This experiment does not attribute the write mechanism.** It says at what
   write media load a read starts to queue. Splitting that into write-pending
   queue, bus turnaround and refresh needs a counter set this run does not
   program.
10. **Shared machine.** The ambient bracket subtracts the other tenants' rate,
    but it subtracts the **mean of the two brackets**. A cell whose ambient moved
    between windows is caught by `G_IDLE` and `witness_blind`, not by a wider
    threshold — "the gate failed" and "the question could not be asked" are two
    different outcomes and are recorded separately.
