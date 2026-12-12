# device_bw_lat — device-side bandwidth-latency curve

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**When the CXL device drives its own load up, what happens to the latency of
one device read on that same path?**

Four rows, one per path, all with the allocating `RdShared` hint:

| row | target |
|---|---|
| `d__s1dram` | host DRAM on node 1 (the device socket) |

> `d__s1dram` was disabled for two days on the DIMMA1 theory. That theory is
> void since 2026-08-20 — the host resets are the device's Device Bias
> implementation — so the row is runnable again with no precondition and
> `--allow-dimma1-risk` is a no-op. The frozen dataset above stays valid;
> it is simply no longer the *only* way to get that row.

| `d__s0dram` | host DRAM on node 0 (the remote socket) |
| `d__hdm_hb` | device HDM, host bias (`d2h_bypass = 0`) |
| `d__hdm_db` | device HDM, device bias (`d2h_bypass = 1`) |

They are the device half of the paper's seven-group bandwidth-latency figure;
the three host groups come from `host_bw_lat` and `host_hdm_bw_lat`.

**Two more rows, added 2026-08-20 (path1 v3).** They ask a different question
of the same instrument: what does one CXL.cache read cost when the line is
dirty in a **host core's L2** instead of in memory? Design authority:
`doc/specs/done/2026-08-20-path1-l2-forward-bwlat-ds.zh.md`.

| row | target | holders | re-dirty | poll cpu |
|---|---|---|---|---|
| `d1_interD` | node-1 DRAM, held M by **S1** cores | 40-59 | 32-39 | 4 |
| `d1_interCD` | node-0 DRAM, held M by **S0** cores | 8-27 | 0-7 | 36 |

Three host-side pieces the device knows nothing about:

- **the holder pool** (`--holder-cpus`) — an `ahead_wr` sweep slaved to the
  victim's own AR cursor, so every line port 1 reaches was just written by one
  of those cores;
- **the re-dirty pool** (`--redirty-cpus`) — port 0 wraps a small active set
  (`--press-bytes`, 8 MiB) and these cores loop stores over it, one contiguous
  slice each, so the *pressure* stays a host-held-line pressure at every rate
  rung rather than decaying into a plain DRAM stream;
- **`--poll-cpu`** — this process's own BSTAT loop, pinned off the holder
  socket. v2 measured the curve rising 5 ns when it landed on the probe's core.

Port 0 is always `nc`, whichever hint port 1 measures with: an allocating
pressure engine would also fill the 256 KiB DCOH and the `c` line would be
measuring DCOH pressure on top of the forwarding. `--hit` and `--host-hold`
name two *other* caches and are refused on these rows.

**The instrument.** One two-port batch per cell. Port 0 runs open-loop under a
`TGEN_RATE` cap and IS the load. Port 1 runs `TGEN_MODE_SERIALIZE` — one
outstanding request, ever — and is the victim. A serialized engine's throughput
is the reciprocal of its latency, so

```
victim latency = delta BAT_CYCLES / delta P1_AR_FIRE      [PLD cycles, 2.5 ns each]
```

comes out of that port's own counter with no host clock and no joint counter.
The issue mode is per-engine because it rides in the `CONFIG_Pn` command packet
(`traffic_generator_csr.sv:322`), which is what `tgen_dual_launch_modes()`
exists to reach.

**Why giving a whole port to the victim is free.** `RdShared` is clamped by the
DCOH's allocation path far below one engine's structural ceiling — 127 Mops/s to
host DRAM, 266 Mops/s to HDM, against 398 Mops/s of AXI handshake — and the
two-port arm measures x1.00 of the one-port arm with ~82 % `ar_stall` on both
(`doc/closed_issues/source_located_curves.md`). One port covers the
entire reachable bandwidth range, so the second one costs nothing to spend.

## How to run it

Needs root, the BAR armed, exclusive FPGA access, and 1 GiB hugepages on the
target node.

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006          # a PCIe reset clears it
echo 2 | sudo tee /sys/devices/system/node/node1/hugepages/hugepages-1048576kB/nr_hugepages
ps -ef | grep -E "coh_runner|tgen|bw_run|_probe"   # the FPGA is a singleton

make device_bw_lat_probe

# the HDM wedge gate first — one op, and it costs a second
sudo bin/device_bw_lat_probe --row d__hdm_hb --hdm-smoke --out-dir log/device_bw_lat/smoke

# a row
sudo bin/device_bw_lat_probe --row d__s1dram --reps 3 \
     --out-dir log/device_bw_lat/s1dram_$(date +%Y%m%d_%H%M)
```

Key options: `--row`, `--rates` (comma list of per-engine Mops/s; `0` =
unpaced), `--hint nc|shared|owned`, `--reps`, `--duration-s`, `--ws-bytes`,
`--victim-frac`, `--max-windows`, `--pin-uncore`, `--hdm-smoke`, `--no-flush`.
`--dry-run` smokes the argument handling with no root and no FPGA.

### The path1 v3 rows (added 2026-08-20)

Every placement comes from `DBL_ROWS`, so a command line only names the row.
Four defaults are row-dependent: `--rates` (`off,25,50,100,200,300,0`),
`--duration-s` (2.0 — ds §3.2 sizes the victim region against a 2 s window),
`--wa-blocks` (2) and `--interf-threads` (4). `--press-bytes` (8 MiB) is
carved off the front of `--ws-bytes`, so both regions come out of one
physically contiguous 1 GiB page and neither needs a second allocation proved
contiguous.

```bash
# ds §7 step 5: the G6 anchor, one cell
sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh --smoke
# ...then the real top of the x axis (port 0 unpaced, 8 re-dirty cores):
sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh --ceiling
# the campaign: 2 rows x 2 hints x 5 interference groups
sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh
```

Four columns were **appended** to `DBL_CSV_HEADER` for them —
`hold_covered_lines`, `hold_overruns`, `hold_done_block`, `redirty_lines` —
and every earlier column keeps its position. `check_p1_l2f.py` prints the G2
and G6 breakdown per run directory.

### The optional host interferer (added 2026-08-18)

A pool of host threads can run against the victim's **own** PA range while the
rate ladder sweeps. It is off by default, and `--interf-group none` reproduces
the pre-2026-08-18 behaviour exactly — the frozen no-interference curves were
taken that way.

```bash
sudo bin/device_bw_lat_probe --row d__hdm_hb --hint shared \
     --rates "off,5,10,25,50,75,100,130,160,190,220,235,250,260,270,290,330,0" \
     --reps 3 --interf-group inwin_rd --interf-cpus 36-51 --interf-target 2.0 \
     --out-dir log/device_bw_lat_interf/inwin_rd_shared_d__hdm_hb_$(date +%Y%m%d_%H%M)
```

| flag | default | meaning |
|---|---|---|
| `--interf-group` | `none` | `none` · `unrel_rd` · `unrel_wr` · `behind_rd` · `behind_wr` · `inwin_rd` · `inwin_wr` · `ahead_rd` · `ahead_wr`. Same semantics as `home_interference`, whose pool this links in rather than reimplements. |
| `--interf-cpus` | *(none)* | cpu list, e.g. `36-51`. Required unless the group is `none`, and must hold at least `--interf-threads` cpus. |
| `--interf-target` | `2.0` | aggregate GiB/s for the pool; `<0` = unpaced. `0` is refused (a parked pool writes a `none` cell under another group's label). |
| `--interf-threads` | `16` | pool size |
| `--interf-bytes` | `256M` | the `unrel_*` arena, a **separate** allocation on the row's own node |
| `--wb-blocks` / `--w-in-blocks` / `--wa-blocks` | `2` / `1` / `4` | the three window widths, in 2 MiB blocks |

**How the interferer knows where the device is.** The device victim walks
`victim_pa + i*64` strictly sequentially, one pass, one outstanding request,
so its position *is* its AR-fire count — and the sampling loop already reads
that count once per window. The probe publishes `Σ p1_ar / 32768` as the
block cursor the pool's window pickers consume. No extra MMIO, and no new
register: the device cannot publish an address, but it does not need to,
because its address order is fixed and its progress is already on the host's
side of the link. Five CSV columns are appended — `interf_group`,
`interf_target_gib_s`, `interf_achieved_gib_s`, `interf_skipped`,
`interf_overruns` — the third being the witness that the commanded rate
actually landed.

**The pool's threads are created once; its `go` flag is flipped per cell.**
That is not tidiness, it is required twice over. The `ahead_*` sweeper walks
the extent **exactly once per `go` edge** and then idles, so a pool released
once for the whole run would interfere in cell 0 and do nothing in every cell
after it — silently. And `hi_interf_release()` **zeroes the counters**, so a
snapshot taken before a release cannot be differenced against one taken after
it. The 20 ms settle between release and launch is also what gives the
`ahead_*` sweeper its `Wa`-block head start, since the victim's cursor is 0
until the device is launched.

### The latency decomposition (added 2026-08-18)

Two independent instruments, both off by default so `--cha-group none
--trace-rates` unset reproduces the frozen curves exactly.

**`--cha-group {none,torq,prq,torq_cxl,prq_occ,all_occ}`** — a CHA PMON group sampled around
every cell, socket 0 and socket 1, written to `cha_s{0,1}_ev{0..3}`. Only one
occupancy event can be programmed per group (they are counter-0-only), so a
decomposition is one run per group, not one run with everything:

| group | slots | answers |
|---|---|---|
| `torq` | host IA residency pair + device TOR occupancy/inserts | the host-vs-device comparison the queueing work used |
| `prq` | device TOR residency pair + `RxC_INSERTS.PRQ` / `PRQ_REJ` | how long the device's request sits in the host TOR, and how often it is bounced at the door |
| `torq_cxl` | the device pair filtered to CXL-memory accesses + its unfiltered control | **what the undocumented filter bit means** — run it on an HDM row and a host-DRAM row before quoting it |
| `prq_occ` | `TOR_OCCUPANCY.PRQ_NON_IOSF` over `TOR_INSERTS.PRQ_NON_IOSF` + `TOR_INSERTS.ALL` + `PRQ_REJ` (added 2026-08-21) | **the device's own TOR residency** — the umask Table 2-125 sheet 7 lists; alive in silicon (58–165 ns, flat under load; admission-split ds §12) |
| `all_occ` | `TOR_OCCUPANCY.ALL` over `TOR_INSERTS.ALL` + the device's and the cores' insert shares (added 2026-08-21) | the un-masked reference: mean residency of every request in the window, a bound on any class that owns most of the inserts |

**`--trace-rates <ladder>`** — extra per-op media-traced cells, HDM rows only.
Each one decomposes the victim's read using the device's own event frames on
their shared 48-bit timer:

```
t0 TGEN issue --[ pre: DCOH + link + host coherence ]--> t1 HDM AR
t1 HDM AR     --[ media: EMIF service               ]--> t2 HDM R
t2 HDM R      --[ post: return path                 ]--> t3 TGEN complete
```

`media` is per-op and survives under load, because the HDM monitor has a
hardware address filter and the victim walks its own PA range — the
antagonist's beats are dropped before they reach the ring. `pre` and `post`
need the TGEN frame, which has no filter, so they exist only on the solo cell.

```bash
# one run per CHA group, each carrying the same two traced cells
for G in prq torq_cxl; do
  sudo bin/device_bw_lat_probe --row d__hdm_hb --hint shared \
       --rates "off,5,25,60,120,200,0" --reps 3 \
       --cha-group $G --trace-rates "off,0" \
       --out-dir log/device_bw_lat/decomp1_${G}_$(date +%Y%m%d_%H%M)
done
```

**The `d__hdm_db` half of this is NOT runnable and must not be attempted.**
Device bias would be the natural negative control — the host resolves nothing,
so the CHA columns should collapse to zero — but that row has hard-reset the
host four times (crashes 3/4/5/6, both hints, with and without an interferer)
and the probe refuses it at any hint. The control has to come from somewhere
else, or wait for that bug. See `doc/opened_issues/hdm_db_nc_host_reset.md`.

| flag | default | meaning |
|---|---|---|
| `--cha-group` | `none` | see the table above |
| `--trace-rates` | *(off)* | rate ladder for the traced cells, same tokens as `--rates`; refused on non-HDM rows |
| `--trace-vic-mops` | `0.02` | victim pace inside a traced cell. The drain does ~4 MMIO round trips per beat and one read makes two beats, so the ceiling is ~150–200 K beats/s — and **neither ring reports drops**, so the margin is deliberate and `hdm_cov` is the only way to find out it was too small |
| `--trace-secs` | `2.0` | traced cell length |
| `--trace-cap` | `262144` | captured beats per traced cell; `cap_lost > 0` invalidates the cell |

Every traced cell also dumps its raw beats to `raw/trace_cell<N>.csv`
(`src,phase,dir,addr_line,id,aux,ts_ticks,ts_ns`).

Analysis: `python3 python/experiments/device_bw_lat/analyze.py <run-dir>...`
writes `analysis/summary_<row>.csv` in the same shape the merged plot script
eats, plus `analysis/trace_<row>.csv` (one line per traced cell, with the
segments, the residual, and the three drop witnesses) when the run has any.

### Cache-hit mode: `--hit` (added 2026-08-20)

The path1 twin of the four rows above. They measure what a device read COSTS
when it reaches memory; `--hit` holds the device's working set inside the
device's own **256 KiB DCOH host-memory cache** and measures what a device
cache HIT costs as the load on that same path rises. Capacity, associativity
and the per-hit service rate are in
`../../../doc/closed_issues/dcoh_hit.md`.

```bash
sudo bin/device_bw_lat_probe --row d__s0dram --hit \
     --ws-bytes 196608 --victim-frac 0.8 \
     --rates "off,5,25,60,120,200,0" --reps 3 \
     --out-dir log/path1_bw_lat/device_$(date +%Y%m%d_%H%M)
```

**The order of the cell is the measurement.** Each cell, under `--hit`, is:

1. a `clflush` sweep of the whole working set — host copies gone, device
   copies gone;
2. one **warm** device pass, its result discarded — the device caches the set,
   and the host, which never touches the buffer again, does not;
3. the **measured** pass.

The flush is **per cell**, not per rep. Without that, from cell 1 onward the
set is still resident from the previous cell and the warm pass is itself a
hit; the gate below then compares a hit against a hit and rejects a good cell.
Observed on hardware before the per-cell flush existed:
`measured 116 ns vs warm(miss) 125 ns = 0.93`. A 192 KiB sweep is 3072
`clflush`es and costs nothing.

**The gate is the warm/measured ratio, and it had to be.** The obvious gate —
invert the existing `imc_cas_rd/op` check, since a hit should not reach DRAM —
is **inert here**, for a reason that is arithmetic rather than policy. A
`--hit` cell is one victim pass over a cache-sized region, about 2500 ops,
which is 400x below `DBL_IMC_GATE_MIN_OPS`; below that threshold the
socket-wide counter is ambient traffic divided by a tiny denominator. The
first hardware cell read **198.8 cas/op while provably hitting**. So the gate
is `measured_p50 / warm_p50 < 0.70` instead: the warm pass ran on a
just-flushed buffer and is a **known miss** on the same lines through the same
engine, which makes the comparison self-contained and immune to whatever else
is on the socket. First hardware cell, `d__s0dram`: warm 837 ns/op, measured
271 ns/op, ratio 0.32. `warm_lat_p50_ns` is published in the CSV so a reader
can see why a cell passed.

Zero-load result of that first ladder cell, with the per-cell flush in place:
**p50 120.4 ns, p95 121.0 ns** — matching the 133 ns DCOH hit measured
independently in
`../../../doc/opened_issues/dcoh_allocation_rate_and_eviction.md`.

Four refusals, each naming its reason: `--ws-bytes` above 192 KiB, `--no-flush`,
an HDM row (the HDM$ is a separate 64 KiB structure and the host-cache flush
does not run there), and a shape `tgen_pressure_validate()` rejects.

The 192 KiB cap is not a round fraction. 192 KiB is 3072 lines, and a
contiguous 3072-line walk lands exactly **3 lines in each of the 1024 sets** —
three of the four ways, evenly, with one way spare everywhere. 4096 lines
would fill all four with no slack, so a single stray allocation would start
evicting the working set.

**Which engine bounds the cell, and why that is the v1 limitation.** With a
192 KiB working set an unpaced antagonist would walk its region in a few
microseconds — shorter than one BSTAT shutter. So under `--hit` the
antagonist runs in `TGEN_MODE_PRESSURE`, where `TIMES` becomes the
**active-set size** and the engine **wraps** over it, with the op count moving
to `TGEN_PRESSURE_OPS`. The victim cannot do the same: the RTL refuses
`PRESSURE` combined with `SERIALIZE`, and `SERIALIZE` is what makes the
victim's throughput the reciprocal of its latency. **So the victim still walks
its region once, and the cell is only as long as that walk** — ~2400 lines at
a ~130 ns DCOH hit is ~320 us, about 26 shutters. Hence the large
`--victim-frac`. Lifting this needs the victim re-launched per pass while port
0 keeps running, which has not been shown to work on this hardware.

### Host-cache-hold mode: `--host-hold` (added 2026-08-20)

The OTHER path1 twin, and it is a different measurement from `--hit`. `--hit`
holds the working set in the **device's** own 256 KiB DCOH cache and asks what
a device cache hit costs. `--host-hold` holds it in a **host core's**
hierarchy and asks what a device read costs when the host, not memory, is the
source. The two flags refuse each other.

```bash
sudo bin/device_bw_lat_probe --row d__s0dram --hint nc \
     --ws-bytes 1048576 --victim-frac 0.5 \
     --host-hold "host_dirty_split:32:0,1,...,31" \
     --rates "off,25,50,100,200,300,0" --reps 3 \
     --out-dir log/path1_bw_lat/dev_$(date +%Y%m%d_%H%M)
```

The argument is a `bw_host` setup string (`include/bandwidth/bw_host.h`), so
the placement vocabulary is the one `bw_run --setup` already uses:
`host_dirty_split:k:cpus` gives k cores one contiguous slice each — the
CAPACITY lever, so the per-core slice size picks L1 or L2 — and
`host_llc_split:k:cpus` is the flush/load/CLDEMOTE clean-LLC placement.

**Four things it changes, each load-bearing.**

1. **The placement is re-established before EVERY cell**, not once per rep.
   The previous cell's device stream and any interferer both move lines out of
   the holder's cache, so a placement built once at the top of a rep would
   decay monotonically down the rate ladder and the curve would show the decay
   instead of the load.
2. **`--hint nc` is forced.** With an allocating hint the device caches the
   line on the first pass and answers itself from the DCOH after that, so the
   host placement stops being the source. That is measured, not feared: under
   `shared` and `owned`, four different host placements return byte-identical
   rates in `log/bw_srcurve_all.csv`, with the knee at the DCOH's capacity
   rather than at any host cache's size.
3. **The antagonist wraps** (`TGEN_MODE_PRESSURE`), the same branch `--hit`
   takes and for the same reason: a host-cache-sized working set (1–24 MiB) is
   walked once in less than a single BSTAT shutter.
4. **The iMC gate is turned upside down.** The default row demands
   `cas/op ~ 1` (the device reached DRAM); this one demands `cas/op` LOW,
   because the source is a cache. The threshold is 0.35, taken from a
   2026-08-20 run where a placement too large for the structure it named read
   0.29–0.32 and a correctly sized one read near zero. The same two escapes as
   the default gate apply: it needs `DBL_IMC_GATE_MIN_OPS` before it
   discriminates, and a host interferer on the same controller destroys it, so
   the `none` cells of a row are what carry the check.

Refused: an HDM row, any hint but `nc`, `--hit` at the same time, and a setup
string `bw_setup_valid()` does not accept.

**Sizes that hold on this part** (from `run_path1_device_marks.py`, which set
them against `bw_host.c`'s own named capacities after a first attempt using
nominal cache sizes failed every CAS witness):

| level | placement | window |
|---|---|---|
| L1 | `host_dirty_split:32:<cpus>` | 32 x 32 KiB = 1 MiB (aggregate L1d is 32 x 48 KiB) |
| L2 | `host_dirty_split:32:<cpus>` | 32 x 768 KiB = 24 MiB (under `BW_DIRTY_WARN` = 32 MiB) |
| LLC | `host_llc_split:8:<cpus>` | 8 x 3 MiB = 24 MiB (the measured residency edge of a clean placement is 24–32 MiB) |

The buffer is still allocated with 1 GiB hugepages, so `--ws-bytes 1048576`
consumes one whole 1 GiB page and uses its first megabyte; the per-rep
`clflush` sweep is bounded to `ws_bytes` rather than the allocation.

Under `--host-hold` the `inwin_*` interferer groups draw **uniformly over the
victim's whole region** at every level, instead of from a sliding window. Two
reasons: at the L1 rung the region is under one 2 MiB window block, so the
block-quantised picker has nothing to aim at; and the three levels of one
figure panel have to mean the same thing, which a window that slides at 24 MiB
and degenerates at 768 KiB does not.

### The admission split: `--victim-hint` (added 2026-08-21)

`--victim-hint` gives **port 1** — the serialized latency victim — a cache hint
of its own, so it can read with a different hint from the port-0 stream.
`inherit` is the default and means "the same hint as `--hint`", which keeps every
earlier run byte-identical. The other two values are `nc` and `shared`.

The point of the flag is a probe that does **not** allocate, taken while the
allocation path is saturated: `--hint shared --victim-hint nc` runs a `RdShared`
stream at its ceiling and measures a `RdCurr` victim beside it. The reverse
(`--hint nc --victim-hint shared`) asks whether an allocating request is slowed
by a deep non-allocating queue.

The same run also records four BSTAT slots the probe had never written out, all
for port 1: `p1_ar_valid`, `p1_ar_stall`, `p1_ar_fire_bat` and `bat_cycles`,
plus `adm_identity_ok` and the resolved `victim_hint` word. They are **appended**
to `DBL_CSV_HEADER`, so every earlier column keeps its position.
`p1_ar_stall / p1_ar_fire_bat x 2.5 ns` is the victim's mean wait at the AXI AR
door; `bat_cycles / p1_ar_fire_bat x 2.5 ns` minus that is everything after the
handshake. The derived columns are computed in Python, not in C.

**Refused** with `--victim-hint` set to anything but `inherit`:
`--trace-rates`, `--hit`, `--host-hold`, and the path1 v3 rows (`d1_interD`,
`d1_interCD`) — each of those defines port hints as the thing under test, so a
second hint knob there is refused rather than merged. `--victim-hint owned` is
refused too; only `inherit | nc | shared` parse.

```bash
# the smoke: one row, off + unpaced, 1 rep -- proves the new counters read port 1
sudo -v && ./python/experiments/device_bw_lat/run_adm_split.sh smoke

# the campaign: 2 rows x 2 stream hints x 2 victim hints = 8 runs, 3 reps each
sudo -v && ./python/experiments/device_bw_lat/run_adm_split.sh
```

The runner writes one directory per run under
`log/device_bw_lat_adm/adm_<stream_hint>_<victim_hint>_<row>_<stamp>/` (standard
`exp_init` artifacts: `manifest.json`, `result.csv`, `raw/`, `report.txt`), a
runner log `log/device_bw_lat_adm/adm_split_<stamp>.log`, and then calls
`python/experiments/device_bw_lat/adm_split.py` to reduce them into
`log/device_bw_lat_adm/summary_<stamp>/`.

`adm_split.py` writes `adm_split.csv` (one row per row x stream_hint x
victim_hint x rate cell, with the derived `adm_wait_ns` / `lat_bat_mean_ns` /
`post_adm_ns` / `adm_share` medians) and `adm_verdict.md` (the Q1/Q2 verdict
table). On stdout it prints, in order:

- one **`WARN`** line per cell that fails a slot- or frame-sanity check
  (an `off` cell whose `p0_ar_valid` is not 0 or whose `p1_ar_valid` is 0 —
  the counters are being read from the wrong port; `p1_ar_fire_bat` below the
  kept-window `p1_ar_fire`; an `off` cell whose `lat_bat_mean/lat_p50` falls
  outside 0.5-2.0). In the smoke, any WARN means stop and fix the read.
- one verdict line per row x hint pair: `Δ`, `adm`, the `Q1` label
  (`A` / `B` / `C` / `flat`), the `drag` ratio and the `Q2` label
  (`dragged` / `not_dragged` / `no_data`).
- a **`FLAG`** line under a verdict whose `adm_wait` exceeds the total growth —
  a self-contradicting `A`.
- **`no_data`** as the Q1/Q2 label when one side of a pair has no valid,
  identity-clean rows. Fix that run before reading anything else on the line.

Results: the "Admission split (2026-08-21)" section of
`doc/closed_issues/device_bw_lat/README.md`.
Design: `doc/specs/done/2026-08-21-device-bw-lat-admission-split-ds.zh.md`.

## Known blind spots

- **path1 v3: the two existing measurements of what a device read leaves
  behind DISAGREE, and `d1_interCD` is the row that decides it.** The
  2026-07-24 single-line probe (`doc/findings.md`, "Final state of a host M
  holder after a device read") says a DRAM-homed `RdCurr` leaves the host's M
  copy **intact on both sockets**. The 2026-08-20 bandwidth 2x2
  (`doc/writing/plots/path1_bw_lat_curve/log.md` §5.1.1) says an **S0** holder's
  copy is written back and destroyed by the device's first read. The re-dirty
  pool is built so the pressure is correct either way — if the copy survives
  the loop is an L2 hit and costs nothing, if it is destroyed the loop RFOs it
  back — but which one is true changes how `d1_interCD`'s x axis must be
  described. `judge_cell()` therefore RECORDS `imc_cas_rd_per_op` on that row
  and judges nothing by it; the G6 gate applies to `d1_interD` alone, at the
  zero-load anchor alone.
- **path1 v3: G2 is the sweeper's side of the story, not the probe's.** The
  device publishes its cursor at ~2 MiB granularity from the host's sampling
  loop, so this probe cannot check "was block c swept before I entered it" the
  way `home_interf_probe` can. What it has is `hold_overruns` — a block the
  sweep reached only after the victim had passed — and a cell with any is
  judged invalid.
- **path1 v3: the spec's G6 threshold was corrected in implementation.** The
  holder pool RFOs every line it sweeps, so the iMC read counter carries one
  CAS per line whether or not the device took the forward, and
  `imc_cas_rd/device_op` cannot discriminate — measured 35.56 M CAS against
  44.47 M swept lines on the host twin. `imc_cas_rd_per_swept` — the same
  counter over the HOLDER's swept lines — does: ~1 for a forward, ~2 for a
  DRAM read after a forced writeback. Threshold 1.6, **provisional** until the
  ds §7 step 5 smoke reports where it lands.
- **`--host-hold` does not verify the placement per level, only that the
  device did not reach DRAM.** `cas/op ~ 0` proves the source was a host
  cache; it does not prove it was the L1 rather than the L2, or the L2 rather
  than the LLC. The only evidence separating the levels is the slice size and
  the latency itself, and from the device's side a snoop to a core is answered
  from wherever that core holds the line — so "hit L1" and "hit L2" may not be
  separable at all. If the two come out equal, that is the result, not a bug;
  the separable boundary is core vs LLC vs DRAM.
- **The holder never re-touches its slice.** `bw_holder_stop` keeps the cores
  spinning on a register-only chain so they hold their P-state without
  generating coherence traffic, which means the placement erodes over the cell
  under whatever the device and the interferer do to it. Per-cell
  re-establishment bounds that erosion to one cell; it does not remove it.
- **With an interferer running, the iMC CAS gate is DISABLED, on purpose.**
  `judge_cell()` normally rejects a host-DRAM cell whose `imc_cas_rd_per_op`
  falls outside `[0.6, 1.5]`, to catch a device read served from host LLC.
  That counter is socket-wide while the denominator counts only *device* ops,
  so a 2 GiB/s host pool adds ~33 M CAS/s to a cell whose device stream is a
  few million ops: the ratio lands near 7 and **every loaded cell would be
  judged invalid**, silently, with `analyze.py` then dropping them. The gate is
  therefore skipped whenever `--interf-group` is not `none`. The consequence is
  real and must not be forgotten: **on an interference run nothing checks that
  the device is reaching DRAM rather than host LLC.** The `none` run of the
  same row is the control that still carries that check.
- **The device victim has no sliding window — it is strictly sequential.** The
  host victim in `home_interference` walks a blocked-random single-pass chain,
  so "the window it is inside" is a genuine 2 MiB block with random order
  within it. The device's walk is a straight ascending sweep, so the same
  window is a *span of lines around a point*, and `inwin` against a device
  victim is a narrower, more predictable target than against a host one. The
  two actors' `inwin` numbers are the same *kind* of measurement but not the
  same construction.
- **`behind_*` against a `--hint shared` device victim is not purely
  structural.** The device caches what it reads, so lines behind the cursor are
  held by the device; a host read of one of them is a host read of a
  device-held line and a host write invalidates it. Real coherence work,
  through the CXL link, in a group whose *name* says "resource contention
  only". The `--hint nc` (RdCurr, non-allocating) run of the same row is the
  control that removes it: with nothing cached on the device, `behind_*`
  really is structural.
- **`d__hdm_db` (device bias) may have no coherence conflict to measure.** In
  Device Bias the device reaches HDM without snooping the host, so a host
  interferer aimed at the same lines contends for the HDM media and the host's
  own coherence path but need not appear on the device's path at all. That
  makes the `db` row the natural control against `hb` (host bias) rather than a
  second copy of it — and if `inwin_*` costs the same on both, the cost is
  media contention, not coherence. This is a prediction from the bias
  semantics, not something this experiment has measured.
- **HDM rows skip the per-rep clflush sweep**, so host cache state left by the
  interferer persists across cells within a rep. On host-DRAM rows the sweep
  clears it every rep.
- **The interferer arena follows the row's node.** It used to be asserted as a
  DIMMA1 safety property; that is void since 2026-08-20 (the host resets are
  the device's Device Bias, not node-1 memory), and the assertion has been
  removed. The property still matters for a different reason: the interferer
  pressures the same home the device is being measured against, which is what
  makes it interference rather than unrelated load.

- **The y axis is a windowed mean, not a per-op latency.** One sample is one
  BSTAT shutter pair — about 12 us of MMIO, a few tens of victim ops — and the
  published p50/p95 are percentiles **of those window means**. Averaging inside
  a window flattens the tail, so the p95 here is a LOWER BOUND on the per-op
  p95. The host rows' p95 is a true per-op tail; the two are not the same
  quantity and a caption that puts them on one axes must say so.
- **A per-op distribution is not reachable FROM THE TGEN FRAME under load,
  and that is still true.** The TGEN self-report ring is 1024 beats with `drop
  on full` and no overflow counter (`traffic_generator.sv:426`), it has no
  address filter to subsample with, and a two-port start under a running trace
  is refused (`traffic_generator_axi.sv:270`). So the issue/complete
  timestamps — and with them the `pre_p50_ns` / `post_p50_ns` / `total_p50_ns`
  legs — exist **only on the solo traced cell**, which runs one engine.
  *(Corrected 2026-08-18: this entry previously said a per-op distribution was
  unreachable full stop. That was too strong. The HDM-AXI monitor is a second
  per-op timer on the same clock, and unlike the TGEN frame it DOES have a
  hardware address filter — see `--trace-rates` under "How to run it". The
  media leg is therefore per-op under load; the other two legs are not.)*
- **Device frame, not host frame.** The latency is AR-handshake to R-last
  handshake on the device's AXI port. It excludes everything before the AR is
  accepted (including the pacing wait, deliberately) and every host-side
  front-end cost. The host rows are core-frame. Neither contains the other.
- **A fixed serialize turnaround rides in every sample.** `TGEN_MODE_SERIALIZE`
  gates the next AR until the previous response is in, and the FSM needs a cycle
  or two to re-present. That is <= ~7.5 ns on a ~500 ns latency (1.5 %) and it
  is NOT subtracted — the published number is what the port did.
- **`RdShared` pressures the host snoop filter.** Every device-cached
  host-memory line is tracked by the device socket's CHA as a local agent, so a
  1 GiB streaming `RdShared` walk necessarily builds SF pressure and
  back-invalidations. That is inside the measurement. It is also exactly the
  Goal-3 effect, so the row is not a clean "link only" number.
- **Victim and antagonist walk disjoint regions.** They must, or the victim
  would hit lines the antagonist just installed in the DCOH and the row would
  measure a device-cache hit. The cost is that the two streams do not interleave
  in PA, so the victim's address distribution is not identical to the load's.
- **The queue is not localized.** The row says "this much bandwidth costs this
  much latency". It does not say which structure the queue forms in. Same
  limitation as the two host rows.
- **`imc_cas_rd` is socket-wide** and includes ambient traffic. It is used as a
  DRAM-vs-LLC discriminator (~1 per op vs ~0), never as an exact count, and only
  on the host-attached rows — HDM media sits behind the FPGA EMIF and never
  reaches the host iMC.
- **The AGGREGATE media rate is still not countable on the HDM rows.** An
  unfiltered HDM ring overflows within microseconds under any load (proved by
  `host_hdm_bw_lat`). `--trace-rates` does not fix that and does not try to:
  it windows the ring to the victim's own lines in hardware, so what it
  recovers is the **victim's** per-op media time, not the co-run media rate.
  The antagonist's media traffic remains uncounted.
- **The walk cannot cross a chunk boundary.** The generator walks `base +
  i*stride` in PA space, so the probe refuses anything but a single contiguous
  chunk covering the whole `--ws-bytes`. Without 1 GiB hugepages that means a
  2 MiB working set, which the 60 MiB socket LLC absorbs entirely — the run
  would then measure "device reads host L3". The `imc_cas_rd/op` gate is the
  backstop, but reserving the 1 GiB pages is the fix.

### Blind spots of the decomposition instruments (added 2026-08-18)

These apply to `--cha-group` and `--trace-rates` only.

- **The CHA columns are the AGGREGATE device figure, never the victim's.**
  Both engines issue the same request class into the same PRQ queue at the same
  CHAs, and no counter separates them. A loaded cell's residency is therefore
  what the average device request saw, and the victim is one of thousands of
  ops inside that average. This is the same limit the host-side breakdown hit
  (`doc/writing/plots/host_bw_lat_curve_merged/log.md` §8.4), arriving by a
  different route. What is NOT a limit here: host cores cannot insert into PRQ,
  so unlike the host's IA pair there is no host/ambient term mixed in and no
  WORK−IDLE pass is needed.
- **The device ingress queue has no residency counter, at all.** SPR's
  `RxC_OCCUPANCY` (uncore guide Table 2-109) exposes IPQ, RRQ and WBQ and
  neither IRQ nor PRQ. So "how long did a device request wait at the CHA door
  before it got a TOR entry" is unmeasurable on this machine; the `prq` group
  carries the reject COUNT (`RxC_INSERTS.PRQ_REJ`) instead, which is a
  different question with a different answer.
- **The `torq`/`prq` residency pair is a documented ASYMMETRY, not a matched
  pair.** Occupancy is programmed under `TOR_UMASK_IO` (0x04, "PRQ - IOSF")
  while inserts are under `TOR_UMASK_PRQ_NON_IOSF` (0x20), because
  `TOR_OCCUPANCY` has no PRQ_NON_IOSF umask (Table 2-125) and `TOR_INSERTS.IO`
  counts none of the device traffic. The pairing was validated empirically
  (inserts track device ops 1:1, occupancy reads 232 cycles/op) but the two
  halves are nominally different queue selects, and that is worth a sentence
  wherever the ratio is quoted.
- **`torq_cxl` is a QUESTION, not a measurement, until its A/B is run.** The
  filter bit it sets is named `ia_mem_acc` in the register table and
  `CXL_MEM_ACC` in the sub-event table, with no description in either. Run the
  group on an HDM row and on a host-DRAM row before quoting any number from
  it; if the DRAM row does not read ~0, the bit is not a CXL-target filter and
  the columns mean something else. See `plat_msr.h` `TOR_XTRA_CXL_MEM_ACC`.
- **`hdm_cov < 1.0` has two causes and this instrument cannot separate them.**
  Neither ring reports drops — the HDM STATUS word carries `beat_valid` and
  `seq` and nothing else — so a missing media beat is either a full ring or a
  read the device cache served without touching media. The probe refuses a
  cell below 0.90 and publishes the ratio on every cell; `media_unmatched` and
  `cap_lost` corroborate but do not disambiguate. A strictly sequential
  single-pass walk should not hit in the device cache, which is the argument
  for reading a shortfall as drops — an argument, not a measurement.
- **The traced victim is PACED, so its own BSTAT latency columns are
  meaningless** and are left zero. Pacing withholds `valid` on the issue side
  only (`traffic_generator_engine.sv:210`) and the serialize gate is a separate
  term, so t0..t3 is unaffected — but the *gap between* ops is now the pacing
  interval, and the windowed mean measures that gap. Compare a traced cell's
  `total_p50_ns` against the ladder's unpaced solo `lat_p50_ns` to check the
  pacing really was harmless; do not compare its `lat_p50_ns` to anything.
- **A traced cell is a different cell, not an annotation of a ladder cell.**
  It has its own launch, its own duration, and (loaded) starts its trace a few
  milliseconds after the antagonist. It is compared to the ladder, never
  substituted into it.
- **The PA → device-offset mapping is discovered once per run and assumed
  stable.** `calibrate_offset()` solves it from an exact-fit walk before the
  first cell and every later filter window uses that one answer.
- **The `pre` leg is not the link.** `pre_p50_ns` is issue → media AR: DCOH
  front end, the CXL.cache round trip to the host, the host's coherence
  resolution, and the DCOH's own turnaround back onto the media bus, all in
  one segment. Splitting it needs a counter the host does not have.

### What the first hardware run changed (2026-08-19)

Every item here was learned by the instrument failing on hardware, and each one
invalidated a premise the design had been built on. Results and numbers live in
`doc/closed_issues/device_bw_lat/README.md`; this is the operator's summary.

- **The HDM media bus is NOT ours.** The HDM node is an ordinary NUMA node
  holding live host allocations, so ambient host traffic crosses the same EMIF.
  One unfiltered 512-line walk saw 268 AR / 102 R / **3282 AW / 1974 B** spread
  over 268 M lines. The hardware address filter is therefore **mandatory**, not
  an optimization, and any capture taken without it is mostly other people's
  writes.
- **Media accesses are variable-length AXI bursts.** One AR can cover 2, 4, 6
  or 8 lines and the monitor does not record `arlen`, so "one media access per
  64 B read" is false. The AR-per-op ratio is between 0.29 and 0.50 depending on
  the burst mix; the calibration MEASURES it per run and the coverage gate is a
  two-sided band around that measurement.
- **R beats never pass the address filter.** AR yes, R no — 9991 / 0 in a good
  cell. So the media service time and the return leg are not measurable, and
  the decomposition is `pre` + remainder, not the four segments the plan drew.
- **The device cache survives across runs.** The 1 GiB pool hands out the same
  physical region every run, so a fixed calibration window is re-walked and
  partly served from the DCOH — a clean 256 AR became 158 on the next run over
  the same lines. Pacing slower makes this WORSE, not better. Calibration now
  relies on the filter (a wrong candidate yields zero) instead of on the shape
  of the address run, which makes it immune to caching, bursts and ambient
  traffic alike.
- **The traced victim's BSTAT counters read zero.** The shutter is armed before
  the launch but the global trace RESET lands between them, so the coverage
  denominator comes from `br.p1.req_counter` (the batch result) instead.
- **Draining two frames needs a batch budget.** An unbounded "drain until
  empty" on the TGEN frame never returned under load and starved the HDM frame
  completely: 100030 TGEN beats and zero media beats in one cell. The drain now
  alternates fixed batches.
- **The capture buffer is in drain order, not time order.** The per-op legs are
  a causal chain across two frames, so the reducer sorts by the shared 48-bit
  timestamp first. Before that fix `pre` and `post` were silently 0.

### Blind spots of the admission split (added 2026-08-21)

From the design doc
`doc/specs/done/2026-08-21-device-bw-lat-admission-split-ds.zh.md`
§10. They bound every `--victim-hint` number.

1. **`adm_wait_ns` is a whole-batch mean and includes the ramp and the tail**,
   while `lat_p50_ns` is a median over the kept windows. The two are not in the
   same frame, which is why `post_adm_ns` is computed from `lat_bat_mean_ns` and
   not from `lat_p50_ns`. The gap between the two latency columns has to be
   reported in the owner doc.
2. **`adm_wait_ns` measures only the vendor IP's backpressure at the AXI AR
   port** (the IP that contains the DCOH — see blind spot 9). It does
   not measure the victim engine's own pacing: under `SERIALIZE` the engine
   raises `arvalid` only after the previous response returns, and that wait is
   not inside the `ar_valid` cycle count. The FSM turnaround (<= 3 cycles =
   7.5 ns) falls inside `post_adm_ns` and is not subtracted.
3. **`post_adm_ns` is still a black box.** DCOH internal queueing, the CXL link
   round trip, the host's service and the R return are all inside it; the split
   only separates it from the entry wait. Link and host cannot be separated on
   the FPGA — the DCOH's D2H/H2D wire side is not exposed in this IP
   configuration.
4. **The cross-hint victim reads its own region**, not lines interleaved with
   the stream's. It measures "a second line through the same DCOH at the same
   moment with a different hint", not a hint conflict on one line.
5. **The `nc` stream is single-port** (~398 Mops/s, not the two-port 790),
   matching the frozen curve. That `nc` ceiling is the rig's, not the hardware's
   peak.
6. **Only the two host-DRAM rows are in the matrix.** `--victim-hint` is not
   refused on an HDM row, but nothing has been measured there, so carrying the
   result to HDM is inference.
7. **The `shared` unpaced point scatters between reps by nature** (visible in
   the frozen curve's p25/p75), so the Q2 verdict is an order-of-magnitude
   judgement — a factor versus a few percent against the `off` point — and not a
   fine comparison. That is why `verdict()`'s thresholds are 2.0 and 1.2 with a
   gap between them.
8. **The victim's `shared` reads also consume entries in the host socket-1
   snoop filter** (blind spot 3 of the parent design doc). In the cross cell
   `nc`/`shared` the victim is the only allocator, so its SF pressure is far
   below the same-`shared` cell's; the two cells' `post_adm_ns` are not measured
   in the same SF environment.
9. **Who deasserts `arready` cannot be told apart on the FPGA.** `axi0_*` and
   `axi1_*` are two independent AXI manager interfaces
   (`traffic_generator.sv`), so `p1_ar_stall` is the vendor IP's backpressure on
   port 1 and not CAFU-internal arbitration. But the vendor IP may arbitrate
   between the two ports *before* the DCOH allocation path. A Q1 verdict of `A`
   could therefore only say "the queue is before the AR handshake enters the
   vendor IP", never "DCOH admission".

---

## Successor design (2026-08-21)

Two designs add **rows** to this probe (no new experiment directory).

| new rows | structure under test | state | spec | results |
|---|---|---|---|---|
| `ldir_interD`, `ldir_interCD` | LDir — host line held `M` in a host core's L2, read by the device | queued | `../../../doc/specs/done/2026-08-21-ldir-bwlat-ds.zh.md` | `ldir_bw_lat/` |
| `gdir_interD`, `gdir_interCD` | GDir — host DRAM cold read by the device | **built 2026-08-21** | `../../../doc/specs/done/2026-08-21-gdir-bwlat-ds.zh.md` | `gdir_bw_lat/` |

### The GDir device rows, as built

**What question they answer.** What does one device read of a line nobody holds
cost, as a function of how much of the *same* traffic the device is already
doing — and does the device's own earlier touch of a line make the next read of
it cheaper?

**How to run them.**

```bash
sudo -v && ./python/experiments/gdir_bw_lat/run_gdir_dev.sh 0   # smoke first
sudo -v && ./python/experiments/gdir_bw_lat/run_gdir_dev.sh     # steps 1 2
```

**The one thing that is genuinely different from every other row here: in
`--press-mode shared`, each `--rates` entry is `k`, the coverage denominator,
not a rate.** Port 0 is configured once per cell and cannot chase port 1's
cursor, so the lead is held by arithmetic instead of by feedback: port 0 strides
`k x 64 B` at `1/k` of port 1's own unloaded issue rate, so both cursors advance
through the address space at the same speed and coverage is exactly `1/k`. The
`off` cell must come first — that cell **is** the calibration of port 1's
unloaded rate, and the probe writes it back into its own config
(`probe_mops_calibrated` in the manifest).

The lead is measured, not assumed. `press_lead_min_b` / `press_lead_end_b` come
from the two AR counters the sampling loop already reads, so they cost no extra
MMIO, and a cell whose minimum lead went negative is marked **invalid**: port 0
fell behind port 1 and its touches landed on lines the probe had already read,
which is a different experiment.

**`--press-lead-lines` defaults to 1024 (64 KiB) and that number is
load-bearing.** The DCOH holds roughly 4096 lines. A lead of one 2 MiB block
would be 32768 lines, so with an allocating `--hint` every covered line would be
evicted from the DCOH again long before port 1 reached it, and the `shared`
curve would be flat *by construction* rather than by measurement. Step 2 of the
runner is the lead ladder that turns that reasoning into a number.

**The two hints are an effect and its control**, not two flavours:
`--hint shared` (RdShared) allocates, so a covered line is in the DCOH when port
1 arrives; `--hint nc` (RdCurr) allocates nothing, so covering a line leaves no
device copy behind. If the `nc` curve moves too, the effect is not device-cache
residency.

### What the device half of both designs keeps

The device half of both designs keeps this probe's existing shape — port 1 in
`TGEN_MODE_SERIALIZE` as the timed probe, port 0 in `TGEN_MODE_PRESSURE` as the
x axis — and adds one switch, `--press-mode unrel|shared`, which decides whether
port 0 draws its addresses from port 1's lead window instead of its own active
set. The `interferer` is retired.

Unchanged and non-negotiable: `--row d__hdm_db` stays refused, HDM rows keep
`TGEN_CACHE_HINT[6] = 1` and DRAM rows keep it clear, and the existing rows keep
emitting CSV schema 2 byte-for-byte — the salvage of the old `none` cells into
the new `unrel` curves depends on that.
