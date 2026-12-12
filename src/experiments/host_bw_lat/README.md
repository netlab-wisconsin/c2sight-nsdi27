# host_bw_lat — host DRAM bandwidth-latency knee probe

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**Two questions, two ladders.** The binary has two modes and they set the load
in different ways; a row says which one produced it in `ladder_mode`.

**`--threads` — the SELF-LOAD THREAD LADDER (2026-09-03, the mode new work
uses).** Design spec:
`doc/specs/2026-09-03-host-selfload-threads-ds.zh.md`. What does ONE request
wait for, at every load its own kind of traffic can produce? There is no pacer:
N pressure threads run flat out, the bandwidth of a rung IS what N threads
deliver, and the probe runs the SAME kernel one line at a time with a fence
after each line. Every probe line lands on ONE CHA X, so X's counters minus a
matched no-probe window are the probe's own residency at EVERY rung — not only
at the parked one, which is as far as a hash-spread probe can be read. Three
kernels: `rd` (two AVX2 loads + `LFENCE`), `nt` (two streaming stores +
`MFENCE`), `wb` (seed a sub-batch dirty, `MFENCE`, `CLFLUSH` each line +
`MFENCE`). The probe's operation is not a separate option — it follows
`--pressure-dir`, because a probe timing a different opcode from the load is
measuring another experiment's request inside this one's queue.

**`--threads` + the counter sets — the QUEUE-CHAIN CENSUS (2026-09-04).**
Design spec: `doc/specs/2026-09-04-selfload-queue-chain-ds.zh.md`. A variant of
the thread ladder, run only at the points the ladder's own curves already
picked, and asking a narrower question: of the time one request waits, how much
of it sits in a queue that has a counter? Every queue between the probe core
and the memory controller that publishes BOTH an occupancy event and an inserts
event is measured on the same rungs — the source tile's mesh egress and the
destination tile's ingress (CMS, request AD and data BL), the CHA's ingress and
TOR class window (as before), the M2M's AD ingress, its tracker and its two
write trackers, the iMC's read and write queues, and on Path 4 the M3UPI
ingress and flow queues, the UPI link layer and the home CHA's remote and
writeback queues. A queue with no such pair is not measured. Each pair's mean
residency is sum(occupancy) / sum(inserts) / that box's clock; laid end to end
in chain order they make `sum_visible_ns`, and the deliverable is
`gap_ns = p50 - sum_visible_ns` plus which side of the chain the gap is on.
The counters are chosen by five new option groups — `--m2m-set`, `--upi-set`,
`--vcore-set`, `--press-set`, and seven CMS names for `--cha-group` — one set
per run, because one PMU may carry only one handle. Rows are schema 10.

**`--probe-op-burst` — the write-combining-buffer probe.** One segment of
the `nt` chain has no counter at all: a streaming store's life inside the core.
Golden Cove publishes no outstanding event for it, so the count of buffers and
how long one is held cannot be read from the PMU. This probe measures them with
the TSC instead. The probe core writes k DIFFERENT lines back to back with no
fence between them, closes the burst with one `MFENCE`, and brackets the whole
burst with `rdtscp`; `--burst-k` gives the list of k to sweep and is required.
Below the number of write-combining buffers the burst grows by one line's issue
cost per line; above it a new line must wait for the oldest buffer to be pulled,
so the burst advances at the recycling rate. The knee of that curve gives the
buffer count and the slope after it, times the count, gives one buffer's
lifetime. It runs on the `nt` kernel only.

**Why the paced mode does not answer it.** `--targets` sets the load with a
wave pacer: every worker runs one 256 KiB chunk flat out and then waits with
the others for a shared deadline. A rung at half the ceiling is therefore half
a period at full rate and half a period idle, and the probe's p50 there is the
probability of landing inside a burst, not the depth of a queue. `--targets`
stays for reproducing every run taken before 2026-09-03; it takes no new data.

**`--targets` — the paced knee ladder (the original).** The plan's question
(doc/specs/done/2026-08-14-host-bw-lat-knee-queue-plan.zh.md):
does loaded host DRAM read latency show a knee (a stable, counter-backed
nonlinearity) as achieved bandwidth rises? A pinned dependent-read latency
victim on the device socket measures serialized DRAM read latency while paced
read-pressure workers on the other same-socket cores command a bandwidth
target. The published x axis is ALWAYS the measured achieved bandwidth, never
the CLI target.

**`--threads` + `--pool-cha` + `--probe-kind` + `--mem-kind hdm` — the RSF
MODULE PRESSURE (2026-09-05).** Design spec:
`doc/specs/2026-09-05-rsf-bwlat-ds.zh.md`. The thread ladder with the
pressure's ADDRESSES pinned too: every pressure line lands on the probe's home
CHA X (`--pool-cha same`), or on CHA Y = X XOR 16 at the same concentration
(`--pool-cha diff`), or is hash-spread (`--pool-cha spread`, the control). The
pool is `--pool-windows k` 1 GiB hugepage windows on the memory node, each
hammered once on the HOME socket for its base CHA and solved for X's family
(`hbl_fam.h` walks the families in Gray-code order and re-splits them per
rung). `--mem-kind hdm` accepts the HDM node and resolves the home socket from
`--bdf`'s `numa_node`; `--press-node` puts the pressure threads on a different
socket from the probe (`--host-node`), which also parks the probe socket's
other 31 cores (`--interf-group parked`) so it does not sit at single-core
turbo. `--pressure-dir st` (ds rev 4) is a fourth pressure kernel: plain cached
stores, two per line, no fence and no flush, so the pressure socket keeps the
lines until its caches evict them — the RSF-capacity pressure that `wb`
(seed + `CLFLUSH`) deliberately avoids. `--probe-kind rd_ls|wr_rs` pins the probe independently of the pressure
— a module figure asks what one structure costs under two kinds of load, so
only the diagonal lines are self-load; `wr_rs` is the new `wr_rfo_wb` victim
op (`store; MFENCE; CLFLUSH; MFENCE`, three `rdtscp`, `t_rfo` and `t_wb`
histograms). Rows are schema 11; the runner is
`python/experiments/rsf_bwlat/run_rsf_bwlat.py`.

## How to run it

```bash
make bin/host_bw_lat_probe
sudo bin/host_bw_lat_probe --out-dir log/host_bw_lat/<tag>/ \
    --targets "0,25,50,75,100,125,150,175,200,unpaced" \
    --reps 3 --sample-window-s 2 --warmup-s 2
# refine pass around the coarse knee (plan section 7.2):
sudo bin/host_bw_lat_probe --out-dir log/host_bw_lat/<tag2>/ \
    --targets "<knee-30..knee+30 in 5-10 steps>" \
    --reps 5 --sample-window-s 4 --warmup-s 2
```

The RSF module pressure (2026-09-05) is driven by its runner, which reserves
the 1 GiB HDM hugepages per cell, takes the rig lock, checks MSR 0x1a4 before
and after, and reduces each phase:

```bash
sudo python3 -u python/experiments/rsf_bwlat/run_rsf_bwlat.py --phase0 --stamp <stamp>   # 11 short runs
sudo python3 -u python/experiments/rsf_bwlat/run_rsf_bwlat.py --stamp <stamp>            # phase 1, 48 runs
sudo python3 -u python/experiments/rsf_bwlat/run_rsf_bwlat.py --phase2 --stamp <stamp>   # the DRAM twin
# one cell by hand (reserve 9 x 1 GiB pages on the HDM node first):
sudo bin/host_bw_lat_probe --out-dir log/rsf_bwlat/<tag> --threads 0,1,4,31 \
    --host-node 0 --host-socket 0 --press-node 0 --mem-kind hdm --mem-node 2 \
    --bdf 0000:bd:00.1 --pressure-dir wb --probe-kind wr_rs --pool-cha same \
    --pool-windows 8 --probe-cha 6 --stripe-split pool --map-in <xor map> --cha-group occ
```

Cross-socket row (cores here, memory there — added 2026-08-17 for the paper's
seven-group bandwidth-latency figure):

```bash
sudo bin/host_bw_lat_probe --out-dir log/host_bw_lat/<tag> \
    --host-node 1 --mem-node 0 --targets "..." --reps 3
```

`--mem-node` moves BOTH the pressure buffer and the victim ring (splitting them
would measure two paths at once) and follows the iMC witness to the socket that
homes the memory. It defaults to `--host-node`, so every run taken before
2026-08-17 reproduces byte for byte.

Defaults: socket/node 1 (device socket), victim on the first physical core's
cpu0, pressure on the remaining 31 physical cores' cpu0 (SMT sibling idle),
256 MiB LCG-permutation chase ring (power-of-two, > the 60 MiB socket LLC),
256 KiB chunks, 2 GiB pressure buffer. All of it is overridable on the CLI;
`--help` lists the options. No FPGA: `need_bar = 0`, but root is required
(bw_alloc's pagemap, msr devices, hugepage reservation, uncore pin).

Plotting: `python/experiments/host_bw_lat/README.md` describes the pipeline;
the committed script is
`doc/writing/plots/_archive/host_bw_lat_queue/plot_host_bw_lat_queue.py`, which reads
one or more run directories and writes the paper figures per plan section 11.

### Cache-hit mode: `--expect hit` (added 2026-08-19)

The probe measures two different questions, selected by `--expect`:

| `--expect` | victim ring | question |
|---|---|---|
| `dram` *(default)* | larger than the LLC, every hop reaches memory | path2 — loaded **cold-read** latency |
| `hit` | cache-resident | path1 — loaded **cache-hit** latency |

`--expect dram` is the original behaviour and the measurement is unchanged.
Two things move under `hit`:

1. **The ring floor drops from 8 MiB to 8 KiB.** The 8 MiB floor was a
   path2 requirement (below it the chase stops being DRAM-bound), not a
   property of the permutation, which only needs `n = 2^k` slots.
   *(It was 64 KiB from 2026-08-19 to 2026-08-20. That silently made an
   L1-resident victim inexpressible: this part's L1d is 48 KiB, so the
   smallest ring the probe would accept already spilled into L2. The path1
   figure set needs an L1 rung, so the floor is now `HBL_HIT_RING_MIN` =
   8 KiB = 1024 slots = 128 lines, still 8x the chase depth of one
   `--hops 512` sample.)*
2. **The validity gate inverts, and changes instrument.** `dram` gates on
   `solo_cas_per_hop >= 0.30` (the victim reached DRAM). `hit` gates on the
   victim thread's own retired-load level mix — `BW_VCORE_SET_LEVELS`, four
   `MEM_LOAD_RETIRED` events on the victim core — and refuses a cell whose
   L3 misses per hop exceed `HBL_HIT_MISS_HOP` (0.20), with the note
   `victim_deep`. A passing cell carries `hit_levels l1=… l2=… l3=… miss=…`.

**Why the gate had to change instrument, not just direction.** `imc_cas_rd`
is socket-wide. Measured on this box on 2026-08-19 while another tenant ran
an unpinned 6-thread workload: a victim provably inside the LLC (22.6 ns,
L3 miss 0.019/hop) still read `cas/hop = 1.48`, and a genuine DRAM victim on
the same box read 9.01. The socket-wide counter cannot tell the two apart
when the socket has another tenant. The `MEM_LOAD_RETIRED` events are
per-thread (`perf_event_open(pid=0, cpu=-1)`), so they are immune to it, and
they separate the same two cases as **0.019 vs 0.991** misses per hop.

The measured cache-level ladder on this machine (2 MiB L2/core, 60 MiB
L3/socket), victim alone, `--ws-per-core 4M`:

| `--ring-bytes` | solo p50 | level mix (l2 + l3 + miss ~ 1.0 = the chase load) |
|---|---|---|
| 32 KiB | 1.3 ns | **L1** — l1 1.618, l2 0.007, l3 0.001, miss 0.000 |
| 64 KiB | 2.1 ns | L1/L2 mixture (the ring is bigger than the 48 KiB L1d) |
| 128 KiB | 3.1 ns | L1/L2 |
| 512 KiB | 3.8 ns | L2 0.910 |
| 2 MiB | 4.6 ns | L2 0.957 |
| 4 MiB | 17.2 ns | L2 0.476 / L3 0.520 |
| 8 MiB | 22.8 ns | L3 0.750, miss 0.019 |
| 256 MiB | 105.2 ns | miss 0.991 *(the `dram` default)* |

The `l1` slot also catches the sampling loop's own bookkeeping loads and is
NOT a clean per-hop figure; `l2`, `l3` and `miss` are, and the gate uses
`miss` only.

### The third-party interferer: `--interf-group` (added 2026-08-20)

Off by default; `--interf-group none` reproduces every earlier run exactly.
The pool is `src/experiments/home_interference/hi_interf.c`, linked rather
than reimplemented — the same one `device_bw_lat_probe` uses.

| group | what the third party touches |
|---|---|
| `none` *(default)* | nothing; the pool is not started |
| `parked` *(added 2026-08-20)* | nothing — the pool **is** started, on the same cores, and never released |
| `unrel_rd` / `unrel_wr` | its own arena (`--interf-bytes`, default 256 MiB) on the memory node — addresses neither the victim nor the pressure uses |
| `ring_rd` / `ring_wr` | random lines of the **victim's own resident ring** |

**`parked` is the no-interference control, and `none` is not.** Eight
spinning threads move the package off its single-core turbo point: the same
L1 victim reads 1.3 ns against a pool-free `none` and 1.5 ns against a parked
one, and that 15 % is the clock, not interference. A figure whose colours sit
on two clock points is comparing the wrong thing, so a by-level set uses
`parked` for its baseline and keeps `none` only as the clock-offset control.
It is a group name rather than `--interf-target 0` because target 0 under a
real group's name would put a no-interference cell on disk labelled
`unrel_rd`; that is still refused.

**`ring_*` works at every ring size since 2026-08-20.** It used to be refused
below 2 MiB — `hi_window`'s window is quantised to `HI_BLOCK_BYTES`, so a
32 KiB or 1 MiB ring rounded to zero blocks and there was no window to aim at,
which is exactly the two rungs a by-cache-level figure needs. `hi_interf_cfg_t`
gained `extent_lines`: non-zero, the `inwin_*` picker ignores the block
machinery and draws uniformly over the whole extent. For an 8 MiB ring that is
the SAME distribution the block path produced (cursor pinned at 0, window
opened to the whole extent, i.e. already uniform) but not the same RNG stream,
so runs from before that date reproduce their distribution and not their exact
address sequence.

Flags: `--interf-cpus` (required unless `none`), `--interf-target` (aggregate
GiB/s, default 2.0; `0` is refused under a real group's name — use `parked`),
`--interf-threads` (default 8), `--interf-bytes`,
`--interf-chunk-lines` (default 256; see the blind spot on burst granularity).

The pool comes up **with** the pressure and is parked before the recovery
pass, so the solo passes on either side stay un-interfered and the published
`delta` is pressure + interference against neither. It is started once and
released per cell: `hi_interf_release()` zeroes the counters, so a snapshot
taken before a release cannot be differenced against one after it.
`interf_achieved_gib_s` is metered over the pool's own interval, not the
sampled window, and is the witness that the commanded rate actually landed.

**Why `ring_*` and not path2's `behind`/`inwin`.** Those groups are defined
relative to a victim that walks its extent once and never returns: `behind`
touches lines it has passed (position-only, structural), `inwin` touches ones
it is about to reach. A path1 victim **loops** a small resident set, so it has
no cursor and every line it holds is one it reads again within a lap. There is
no same-region structure-only construction left to build — `behind` is
therefore absent from this vocabulary on purpose, and what would remain of it
(a conflict set that evicts by capacity) is `unrel` with a different arena
size. `ring_*` reuses the `inwin` machinery with the cursor pinned at 0 and
the window opened to the whole extent, which turns its sliding draw into a
uniform draw over the victim's entire ring — the right construction, with no
new window code.

**`--hit-vcore levels|xsnp` picks what the victim-core counters watch.**
`levels` (default) is L1/L2/L3 hit plus L3 miss — "did this load reach
memory". `xsnp` is where an on-package load came from:
`MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD` (HitM out of another core's cache),
`XSNP_NO_FWD`, `XSNP_NONE` (a plain L3 hit), and the same L3-miss slot so the
gate is unaffected either way. The second set exists because a cross-core
snoop transfer is counted under **neither** `L3_HIT` nor `L3_MISS`: under
`levels` it shows up only as an unexplained shortfall in `L3_HIT`. Measured
2026-08-20 under `--interf-group ring_wr`: `XSNP_FWD` goes 0.0007 → 0.6709 per
hop while `L3_MISS` stays at 0.0009, which is what identified the refill as a
HitM from the interferer's cache rather than a trip to memory.

Four CSV columns carry the **co-run** window's mix (`co_l1_per_hop` …
`co_miss_per_hop`), alongside the solo `solo_l3_miss_per_hop` the gate reads.
Their names are the generic slot names in both sets; the manifest's
`vcore_set` says which events actually ran.

**A sizing constraint this machine imposes on any `hit` run.** A pressure
worker only generates LLC traffic if its private stripe exceeds its own
2 MiB L2, and 31 workers x >2 MiB cannot fit in a 60 MiB LLC. So a
cache-resident run uses fewer, fatter workers: 8 x 4 MiB + an 8 MiB ring =
40 MiB. Eight such cores deliver ~216 GiB/s, above the 124.6 GiB/s that all
31 cores reach against DRAM — which is also the proof that the pressure is
LLC-served rather than DRAM-served.

### What a run keeps of its samples (added 2026-08-20)

Every pass used to leave four numbers on disk out of up to 65 536 samples.
Two artifacts now survive each pass instead, and both are written by `exp_init`
machinery rather than by this probe:

| path | what it is | size |
|---|---|---|
| `raw_data/samples.txt` | sparse histogram of **every** distribution the run summarised, captured inside `plat_dist_*` (`src/platform/plat_samples.c`) | ~0.5 MB/run |
| `raw_datadir/` | the victim's sample vector for each pass, **in measurement order**, as a bare little-endian array plus `index.txt` | ~3 MB/run |

(`raw/` is the third one and is unrelated: the reviewable per-cell logs. Both
bulk directories are in `.gitignore`.)

The histogram answers any percentile or the whole CDF; only the raw vector
answers an ordering question (drift across the window, whether the slow
samples are bunched into the interferer's wave bursts or spread evenly).
File names are `c<cell>.<t|unpaced>.rep<n>.<solo_before|co_run|recovery>.u32`,
which join back to `result.csv` on the cell/target/rep columns.

**The values are TSC ticks for a whole sample, not ns per hop.** Convert with
the manifest's `tsc_per_ns` and `victim_hops`:

```python
import sys; sys.path.insert(0, "python")
from lib.run_samples import Run
r  = Run("log/path1_bw_lat/levels_xcore_.../intraC_LLC_ring_wr")
ns = r.ns_per_hop(r.vector("c1.t.rep1.co_run"))       # ns per hop, in order
h  = r.hists(label="c1.t.rep1 pass=co_run")[0]        # or the histogram
print(h.percentile(0.25), h.percentile(0.75))         # neither existed in CSV
```

`python/lib/run_samples.py` is the reader for both artifacts; it needs no
numpy but uses it when present.

**Joining a vector back to a `result.csv` row needs `Run.hbl_cells()`, not a
guess.** A vector is named by the sweep's `order_index`, and `result.csv` has
no column for it — its rows carry `rep` and `target_bw_gib_s` only. The sweep
order is also **serpentine**: odd repetitions walk the target list upward and
even ones walk it back down, so drift over the run shows up as disagreement
*between* repetitions rather than as a slope along x. Reading the tags as
rep-major-ascending mis-pairs every even repetition — it hands the 0 rung the
unpaced rung's samples, which is ~30 ns wrong and silent.

```python
ns = r.ns_per_hop(r.hbl_pass(rep=2, target="150.000"))   # co_run by default
```

**The join is checked, not assumed** —
`python/experiments/path1_bw_lat/check_levels_xcore.py` part 3b recomputes
each attached vector's own p50 and compares it against the p50 the probe
printed for that row. The bound is derived from the print format
(`result.csv` writes `lat_p50_ns` as `%.1f`, so half an ULP is 0.05 ns), not
from the observed worst case — picking it from the observation is how a real
off-by-one-rung join survives, because a real one also produces "the largest
number I saw". The comparison uses `Run.hbl_p50_as_printed()`, which
reproduces the probe's arithmetic including `host_tsc_to_ns()`'s truncation to
whole ns *before* the division by hops; skipping that adds 1/512 ns and pushes
correct joins over the bound. Result on `levels_xcore_20260820_1719`:
**540 rows joined, 0 mismatched, worst 0.0500 ns** — exactly at the bound.

**What the raw vectors show that the frozen CSVs do not.** The figure's I-bar
is the p25–p75 of the *three repetition medians* — it measures whether the
median repeats, and its span is ~0.05 ns. The **sample-level** p25–p75 of the
same cell spans ~2.7 ns, 50x wider. Both are legitimate quantities and they
answer different questions; the raw dump is what makes the second one
available at all.

Both sinks are refused, loudly and in the manifest, when the filesystem is
nearly full (`sample_capture: off:disk-low`) — root on this box has sat at
100 %. Check `sample_capture`, `sample_capture_raw` and `samples_raw_dropped`
before trusting a run's `raw_datadir/` to be complete. Background:
`doc/opened_issues/sample_data_discarded.md`.

### The two direction axes: `--pressure-dir` and `--victim-op` (added 2026-09-02)

Both default to the historical read, so every earlier run reproduces byte for
byte. They are **separate** axes on purpose — a write victim under a read
pressure would put a writeback on a read x axis, which is the confound
`dram_rw_bwlat`'s ds §5.4 names — and the manifest records both.

| flag | values | what changes |
|---|---|---|
| `--pressure-dir` | `rd` *(default)* / `wr` / `wb` | the 31 workers' kernel: 8-chain AVX2 loads, full-line `_mm256_stream_si256` non-temporal stores, or the **self-load** writeback kernel below |
| `--victim-op` | `read` *(default)* / `write` | the timed op: a 512-hop dependent chase, or seed a batch of lines dirty (untimed), `MFENCE`, then time `CLFLUSH` + `MFENCE` per line |
| `--flush-insn` | `clflush` *(default)* / `clflushopt` / `clwb` | the `wb` kernel's flush step only; refused on `rd` / `wr` |
| `--ceiling-source` | free text | the phase-0 run directory this run's rungs were spaced on, recorded verbatim in the manifest |

Three things follow from `--victim-op write` and the probe does them for you:

1. **`--hops` is forced to 1.** One write sample is one line; a hop divisor
   would divide a whole-op latency by 512.
2. **The iMC queue group follows the victim**, not the pressure:
   `bw_imc_queue_open_wr()` programs `RPQ_INSERTS` + `WPQ_INSERTS` +
   `WPQ_OCCUPANCY_PCH0/PCH1`, and the new `wpq_occupancy` CSV column carries
   it. A read-flavour handle would report a queue a writeback never enters.
3. **The `victim_shallow` gate reads the WRITE counter.** A writeback makes
   one DRAM write and no read, so gating on `cas_rd` would refuse every cell.

`--cha-group torq_wbq` is the write-side home window: a remote write arrives
at the home CHA on the **WBQ**, not the RRQ (measured 2026-09-02 — a far NT
store stream puts 1.004 WBQ inserts per op at the home CHA and 0.000 on the
near path), and `torq_remote` spends its one occupancy slot on RRQ.

`--victim-op write` with `--expect hit` is refused: the hit gate is a
retired-**load** mix and a writeback retires no load.

#### `--pressure-dir wb`: the self-load kernel (added 2026-09-03)

Design spec: `doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md`.

**Self-load means the pressure is the probe's own operation.** `wr` is not:
the probe times a `CLFLUSH` writeback and the NT pressure never enters the
`CLFlush` TOR class at all, so a queue bar built from that run describes an NT
store in its counter segments and a writeback in its probe marker. `wb` closes
that gap. Each worker, per 64-line sub-batch (the probe's own batch size):

```
for each line:  *(volatile uint64_t *)line = tag;   # seed: ordinary store -> RFO -> M
MFENCE                                              # all M before any flush
for each line:  CLFLUSH line                        # not fenced line by line
MFENCE                                              # the sub-batch is closed
```

Two consequences, both intended:

- **The achieved GiB/s counts flushed lines only.** Every flushed line also
  paid one RFO read on the media, so this ceiling is **not** comparable with
  the `wr` ceiling or with the saturation figure's NT curve. Different
  quantity, different axis.
- **The write bar gets a `Core` segment.** With one opcode on both sides,
  `--cha-group tor_clflush` times the same class the probe inserts into, and
  the parked-rung residual `p50 − ingress − CLFlush` is a `Core` figure built
  the same way the read bar's is.

`--cha-group tor_clflush` (the writeback class) and `--cha-group tor_rfo` (the
seed's read class) are the two windows this kernel needs. **Report them
separately and never sum them**: one line pays one seed and one flush, which
are two TOR entries.

Runner and reducer:

```bash
# phase 0 -- measure this kernel's own ceiling on each path
sudo python3 python/experiments/host_bw_lat/run_wr_ladder.py \
     --pressure-dir wb --phase0 --stamp <stamp>
# write the two printed ceilings into CEILING["wb"] / WB_CEILING_SOURCE, then
sudo python3 python/experiments/host_bw_lat/run_wr_ladder.py \
     --pressure-dir wb --stamp <stamp>
python3 python/experiments/host_bw_lat/reduce_wr_selfload.py s1mem <stamp> wbladder
```

### The thread ladder (`--threads`, ds 2026-09-03; rev 2 2026-09-04)

One run is one kernel x one arm x one counter group. **Rev 2 (ds rev 2,
`doc/specs/2026-09-04-selfload-consistent-traffic-plan.zh.md`) is the shape
new data takes:** `--stripe-split pool --ws-per-core 256M`, which the runner
passes by default. The pressure pool (256 MiB x 31 = 7.75 GiB) is allocated
once and re-split among the N released workers at every rung, so a rung's
footprint is the pool whatever N is; rev 1's fixed 128 MiB per-core stripes
let the LLC keep a few tens of MiB of each and 5–21 % of the low-rung reads
hit on chip (`doc/opened_issues/host_selfload/README.md` section 7). Under
`pool` the probe GATES the read kernel's `cas_rd`/op at [0.97, 1.2] from the
first loaded rung; under `fixed` (rev 1, and the only shape `--targets` has)
it is recorded only, so old runs reproduce. Rev 2's phase 0 is two runs, about
two minutes: `rd`, both arms, N in {0, 1, 4, 31}, `occ` — it asks whether the
pool split reaches DRAM at N = 1 and arms CEILING for both arms.

```bash
sudo python3 python/experiments/host_bw_lat/run_selfload_ladder.py --phase0
# read the gate table it prints (cas_rd_op per rung), paste the two N = 31
# bandwidths into CEILING, then
sudo python3 python/experiments/host_bw_lat/run_selfload_ladder.py
```

Rev 1's phase 0 (P2, three kernels, N in {0, 31}, seven to nine runs) answered
the CHA-X construction and the three fences; those do not depend on the stripe
shape and are not repeated.

The runner takes the shared rig lock, waits for the box to be clear, forwards
signals to the probe, brackets MSR 0x1a4, hands the tree back to the invoking
user and reduces. One run by hand looks like:

```bash
sudo bin/host_bw_lat_probe --out-dir log/host_bw_lat/selfload_rd_s1mem_<stamp>_occ \
     --host-node 1 --mem-node 1 --pressure-dir rd \
     --threads 0,1,2,3,4,6,8,10,12,16,20,24,31 \
     --map-in log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt \
     --probe-cha auto --cha-group occ --reps 3 \
     --sample-window-s 2 --warmup-s 2 --samples 16000 \
     --ws-per-core 256M --stripe-split pool
python3 python/experiments/host_bw_lat/reduce_selfload_ladder.py \
     --arm s1mem --stamp <stamp>
```

`--stripe-split pool` is a `--threads`-only shape and is refused with
`--targets`. The manifest records `stripe_split`, `pool_bytes` and
`stripe_bytes_by_rung`; every cell's `notes` carries `stripe_bytes=`.

`--map-in` is mandatory and has no default that could be right: the probe's
family is a coset of that table's kernel, and **a table is valid only for the
boot it was measured on**. The probe records `map_sha` and `boot_id` in every
manifest; after a reboot re-run `imc_pa_mapping` and check `G_CHA` before
using this probe at all.

The three groups only this mode has: `tor_wcilf` (the NT kernel's own opcode
class, IDI 0x10C), `tor_own` and `irq_own` (the same TOR and ingress pairs
under `FILTER0.tid` = the probe core). The last two were meant as a SECOND,
independent algorithm for the probe's own residency, against the first one's
X-minus-control difference. **The 2026-09-03 campaign refuted that**: on this
part `FILTER0.tid` gates the TOR and ingress INSERTS but not their OCCUPANCY,
so the pair counts one core's requests and times the whole slice's. The two
`*_own` groups therefore still run and are still recorded, but their residency
is not the probe's; see `doc/opened_issues/host_selfload/README.md` section 4.

### The queue-chain census (`--m2m-set` / `--upi-set` / `nt_burst`, ds 2026-09-04)

Forty-four census runs plus two burst runs, at the rungs the thread ladder's own
curves picked, driven by their own runner. Phase 0 first — P2 `nt` only, two
rungs, one rep, all ten of that arm's census runs plus one burst run, about
fifteen minutes — because a pair whose identity
does not hold at the parked rung must be dropped from the chain sum before the
long pass, not after:

```bash
sudo python3 python/experiments/host_bw_lat/run_selfload_qchain.py --phase0
# read the identity / mux / burst verdicts it prints, then
sudo python3 python/experiments/host_bw_lat/run_selfload_qchain.py
python3 python/experiments/host_bw_lat/reduce_selfload_qchain.py --stamp <stamp>
```

The runner writes one directory per run
(`log/host_bw_lat/qchain_{kernel}_{arm}_{stamp}[_p0]_{cha_group}/`, and
`qchain_burst_nt_{arm}_{stamp}/` for the TSC probe); the reducer writes
`log/host_bw_lat/qchain_{stamp}_analysis/` with `qchain_summary.csv`,
`qchain_pairs.csv`, `qchain_burst.csv` and `perf_encodings.txt`. One run by hand
is the thread-ladder command plus the sets it carries, for example:

```bash
sudo bin/host_bw_lat_probe --out-dir log/host_bw_lat/qchain_nt_s1mem_<stamp>_cms_tx_h_bl \
     --host-node 1 --mem-node 1 --pressure-dir wr \
     --threads 0,4,6,8,31 --point-names parked,bottom,middle,plateau,top \
     --map-in log/addr_map/<table>/addr_map.txt --probe-cha auto \
     --cha-group cms_tx_h_bl --m2m-set wr_nonposted \
     --vcore-set store --press-set store --reps 3 \
     --sample-window-s 2 --warmup-s 2 --samples 16000
```

`--upi-set` is Path 4 only and is refused when `--mem-node` and `--host-node`
name the same socket. `--probe-op-burst` replaces the one-line-one-fence
probe with the burst probe and requires `--burst-k`.

### ntw_nail: `--peer-touch`, `--cha-group snoop|dir`, `--upi-set upi_flits` (ds 2026-09-05)

The campaign that nails the two host `NT W` breakdown bars
(`doc/specs/2026-09-05-ntw-nail-ds.zh.md`; runner
`python/experiments/host_bw_lat/run_ntw_nail.py`, reducer `reduce_ntw_nail.py`;
results `doc/opened_issues/ntw_breakdown.md` section 9).  Three additions to
the thread ladder's unloaded rung (`--threads 0`):

- **`--peer-touch <cpu> --peer-mode hold|stale [--peer-depth N]`** -- a PEER
  thread on the OTHER socket that walks the probe's own family (half a
  family out of phase, `N` loads in flight per batch) during the
  `press_only` and `co_run` windows only.  `hold` keeps a copy there;
  `stale` CLFLUSHOPTs each batch behind the loads, so the home's directory
  says A with no copy behind it.  The solo passes stay the probe alone, so
  `delta_p50_ns` (co_run − solo) is the peer's effect on the probe.  Its
  line count per window is in the new schema-12 columns
  (`peer_lines_po` / `peer_lines_co` / `peer_secs_*`); the state it puts the
  lines in is witnessed by the counters (the other socket's IPQ residency
  under `rs_ipq`), never assumed.  Refused on cpu 0, on the probe's own
  node, and outside the thread ladder.
- **`--cha-group snoop`** (`SNOOP_RESP.LND` / `SNOOPS_SENT.ALL` / `OSB.BCST`
  / `HITME_LOOKUP.ANY`) and **`--cha-group dir`** (`DIR_LOOKUP.SNP` /
  `NO_SNP` / `DIR_UPDATE.HA` / `TOR`), at CHA X and the home CHA X.  Neither
  has an occupancy in slot 0: the residency the probe derives from slots 0/1
  is meaningless for them.
- **`--family-m <m>`** -- clamp the probe's family to 2^m lines (the first
  m masks of the solved kernel, so every member stays on CHA X).  An
  explicit clamp WAIVES the DRAM-bound size gate (`m < 17` is refused
  otherwise): arms D/E use 13 (512 KiB) so a peer core's copy stays in its
  L2 between the probe's visits; a `rd` probe on such a family is an L2 hit.
  `family_m_clamp` in the manifest.
- **`--upi-set upi_flits`** -- the link layer's flit counts, `TxL_FLITS`
  `ALL_DATA` / `NON_DATA` on the requester socket and `RxL_FLITS` on the
  home, summed over the three links (`upi_r0/1`, `upi_h0/1`); per op they
  count the messages a request exchanges across UPI.

```bash
sudo python3 python/experiments/host_bw_lat/run_ntw_nail.py            # 69 cells, ~15 min
python3 python/experiments/host_bw_lat/reduce_ntw_nail.py --stamp <stamp>
```

## Known blind spots

### The thread ladder (`--threads`)

- **The probe and the pressure share an instruction stream, not an address
  set.** The pressure walks 128 MiB sequential stripes across all 32 slices;
  the probe walks one slice's coset in Gray-code order. "The same kind of
  traffic" is true at the instruction level; DRAM row locality and CHA
  distribution differ on both sides. That is the price of a per-CHA window.
- **CHA X reaches only half the memory controllers.** On this box CHA 0–15
  reach iMC boxes {0, 2} and 16–31 reach {4, 6}. The probe sees two
  controllers; the pressure spreads over four. X is in the manifest and the
  two arms need not pick the same one.
- **The probe core's distance to CHA X is FIXED**, not the average over 32
  slices, so every absolute number carries a constant mesh offset. Comparable
  inside a run, not across two runs with different X.
- **The knee is bracketed, not located.** N is an integer; rungs differ by one
  thread's worth of bandwidth. Report the knee as an interval.
- **The `wb` kernel cannot reach the DRAM write ceiling.** Its ceiling is
  N x one core's flush rate, which is an instruction-sequencing limit, not a
  path limit — one core retires one `CLFLUSH` at a time.
- **NEITHER probe-own algorithm works at load on this part** (2026-09-03
  campaign; `doc/opened_issues/host_selfload/README.md` section 4, prediction
  4). The X difference needs two 2 s windows to be alike, and at load the probe
  is only a few per cent of its own slice, so the difference has no resolution;
  the `tor_own` / `irq_own` pair was the independent algorithm and it turned
  out that `FILTER0.tid` gates the inserts but not the occupancy. Every loaded
  segment this probe reports is the SOCKET's average request of that class. The
  probe contributes its p50 and nothing else.
- **The tid filter only sees the IA side.** On Path 4 the home RRQ/WBQ has one
  algorithm (the X_home difference) and no second opinion.
- **The `nt` curve's y axis ends at GO, not at the media.** `MFENCE` waits for
  the streaming store to be globally observed — the CHA has taken it. That is
  not the `wb` kernel's completion point, so the two curves do not share a
  definition of "done".
- **`achieved_total` includes the probe's own bytes.** It is serialized, so its
  share is small; both halves are in their own columns and the figure uses the
  sum.
- **The first N workers are taken by cpu number**, so a small rung is not
  spread evenly on the mesh. The exact cpu list is in the manifest and in every
  row (`press_cpus_active`).
- **The CHA sampler's socket-1 MSR fd is opened against cpu 32, which is the
  probe core**, so every per-CHA read IPIs it. All such reads happen at window
  edges with the probe stopped, so none of them lands inside a measurement —
  but a future change that reads counters mid-window would be reading them on
  the core it is timing.
- **The histogram file is TRIMMED.** `raw_datadir/<cell>.<pass>.hist.u32` holds
  bins 0..n-2 as nanoseconds and the `>= 262144 ns` overflow count in the LAST
  slot. The index line says so (`fmt=hist1ns_trimmed_last_is_overflow`); a
  reader that treats the last value as a bin is off by the overflow.
- **The family lives in ONE 1 GiB window** — 32 MiB of lines, eight times a
  slice plus an L2, but smaller than the pressure's stripe. Enough for `rd` to
  be DRAM-bound; `nt` and `wb` leave no lines behind and do not care.
- **Under `--stripe-split pool` the stripe length varies with N** (pool / N),
  so a thread's DRAM row / page pattern differs between rungs. What makes the
  rungs comparable is the DRAM-side witness (`cas_rd`/op ≈ 1 at every rung),
  not the stripe length (ds rev 2 section 10 item 16).
- **The read gate's 0.97 floor tolerates up to 3 % of the pressure's reads on
  chip.** That is the socket-level counter's resolution after the ambient
  subtraction, not zero; to say "every line reached DRAM", quote the measured
  `cas_rd_op`, not the gate (item 17).
- **The rev-1 128 MiB fixed stripes were NOT DRAM-bound at low N**: the LLC
  retained roughly 25–45 MiB of the loop regardless of stripe length and the
  hit share fell as 1 / (total footprint) — 21 % at N = 1, ~1 % by N = 12.
  Rev-1 curves (stamp `20260903_211306`) carry that in their low rungs; the
  figures draw rev 2 (`doc/opened_issues/host_selfload/README.md` section 7).

### ntw_nail (ds 2026-09-05 section 10)

- The peer's coverage is statistical: two threads walk one ring at different
  speeds, and `peer_cover` (peer lines ≥ 1.5× the probe's) says only that
  the peer is faster; `peer_hold_ok` / `peer_stale_ok` (the other socket's
  IPQ residency under `rs_ipq`) are the witnesses, and they are window means.
- On a peer cell the `dir` / `snoop` counts at CHA X carry the peer's own
  share (one RRQ entry, one lookup, one update per peer line); the reducer
  reports `peer_ratio_co` and does NOT subtract -- the `press_only` window
  is the peer alone in a different steady state (no probe resetting the
  lines).  Only the probe's class residency and the IPQ residency are clean.
- `upi_flits` sums three links and includes the ambient the probe's parent
  thread makes on socket 0; read the `nt` − `wb` and `nt` − `rd` differences,
  not absolute flit counts.
- `wb` + peer cells are exploratory: the peer can take the M line between the
  seed and the timed flush.
- Socket 0's LLC does not keep remote-homed lines a core evicts from its L2
  (measured 2026-09-05: on a 32 MiB family every peer re-read went back to
  the S1 home), so a `hold` peer needs a family that fits its L2
  (`--family-m 13`); on the full family the copy is present a few percent
  of the time and `peer_hold_FAIL` fires.

### The queue-chain census (ds 2026-09-04 section 10)

Thirteen, copied from the design spec because this is where a reader of the code
meets them.

- **Every segment is a SOCKET AVERAGE, not the probe's own.** The probe still
  has no resolution of its own in a loaded window. Comparing `sum_visible_ns`
  against the probe's p50 assumes the probe is an average request of its class.
  This census cannot test that assumption; it can only check that it stays
  self-consistent on the control points, where the ladder's bar already closes
  on the tick.
- **CMS counters are per TILE, not per PATH.** The socket sum over source-tile
  egress covers every tile's every request. The few hops from the probe core to
  CHA X are not separable from it. The horizontal/vertical split is a property
  of the mesh topology; both are recorded and neither is interpreted.
- **The `nt` kernel's core-side residency has ONE algorithm.** The counters give
  a request COUNT (the re-issue witness) and two cycles-full fractions (the
  blocked witness), not a residency. The burst probe's buffer lifetime rests on
  two assumptions — buffers recycle in FIFO order, and past the buffer count the
  burst advances at the recycling rate — and both can only be checked
  indirectly, through the shape of the curve.
- **The M2M / M3UPI / UPI encodings are perf's, not the manual's.** The manual's
  M2M tables carry no tracker or write-queue-credit event; those encodings come
  from this kernel's SPR JSON. An identity check that passes says the event
  counts once per line, not that its name is right. Anything drawn from these
  must be labelled as a perf-JSON encoding.
- **Nesting.** Which segments sit INSIDE the requester's TOR window and which
  sit after it differs between `rd` and `nt`, and on Path 4 the whole home side
  is inside. The summation rule is pre-registered in the design spec; the gate
  on it can catch a segment counted twice but cannot catch one left out.
- **A write queue's residency is a DEPTH, not a latency.** A posted write is
  complete when the queue accepts it, so the iMC WPQ and the M2M posted write
  tracker measure how deep the queue ran, not how long the requester waited.
  Say "depth" wherever they appear on a bar.
- **The UPI link layer is converted with the LINK clock**, not the 2.3 GHz
  uncore clock; its own `CLOCKTICKS` is captured in the same window and gated
  against the recorded link rate.
- **The GO returning to the core has NO counter anywhere.** If the gap is not on
  the mesh side and not on the memory side, this census can only report "not
  measured".
- **The pressure cores' counters are a SUM over N cores.** Cores are released by
  cpu number, so a small rung is not spread evenly on the mesh, and the
  per-core columns are that rung's total.
- **On Path 2 the probe's CHA X reaches only half the memory controllers**,
  while the four M2M boxes summed are the socket average. The probe lands in
  two of them.
- **Six points per path, seven for the Path 2 NT write.** The shape of the curve
  still comes from the thread ladder; this census does not redraw it.
- **The M3UPI BL flow queue's class names may not match the manual's
  description column**, whose two umask tables disagree with each other. The
  identity check decides which class carries the write; the name is only a
  label.
- **The burst probe's k lines are all on CHA X.** Its buffer lifetime is a
  lifetime measured against ONE slice, not the socket average, and the `MFENCE`
  closing the burst waits for the last line's GO — a constant offset, not part
  of the slope. If the core has more write-combining buffers than the largest k
  in the list, there is no knee and the run can only report that the search was
  open-ended.

### The paced ladder (`--targets`)

- **The `wb` kernel puts an equal volume of RFO READS on the media.** Its x
  axis is the rate of bytes flushed back; each flushed line also cost one
  cold RFO read (`cas_rd/op ≈ 1`). That total is not the same quantity as the
  `wr` kernel's or the saturation figure's NT ceiling, and the three must
  never share an axis.
- **A `wb` paced rung is a BURST-TIME average.** The wave structure is
  unchanged: workers run a chunk flat out and then wait together for the
  deadline. A class window on a paced rung reports the wait inside the burst,
  not the wait "at that average rate".
- **A class window is a MEAN, the probe's p50 is a MEDIAN.** The same-op
  kernel makes the two describe the same kind of request; it does not make
  them the same statistic, and under a bimodal distribution they can differ by
  a lot. Label them separately on any figure.
- **`Core` is defined on the parked rung only.** Under load the `CLFlush`
  class is >99.9 % pressure, so `p50 − ingress − CLFlush` would subtract
  someone else's mean from the probe's median. The loaded rungs carry the
  parked `Core` forward as an assumption; no counter can see inside the core.
- **The `wb` kernel's ceiling may be limited by `CLFLUSH`'s own architectural
  ordering rather than by the path.** That is a property of the kernel, not of
  Path 2 or Path 4; phase 0 reports the per-core flush rate so a reader can
  tell which one they are looking at.
- **A loaded WRITEBACK is bimodal and its median hides the effect.** At half
  the write ceiling on Path 2 the victim's p50 moves 103 → 107 ns while 22 %
  of its samples stop for ~800 ns. Any `--victim-op write` cell must be read
  with p25/p75 and a stall share, which
  `python/experiments/host_bw_lat/reduce_wr_selfload.py` computes from the
  run's own `raw_datadir/` vectors — `result.csv` carries only p50/p95/p99.
- **A write cell has NO probe-only window.** The read victim's offcore pair
  bounds its total and is what makes the class-aggregate CHA windows usable
  for position. A writeback retires no load, so there is no offcore pair, and
  every CHA/queue counter in the run is dominated by the 31-core store
  pressure: on Path 4 at the ceiling the aggregate-IA TOR residency (526.9 ns)
  already exceeds the probe's own p50 (523.0). Those counters describe the
  loaded **path**, not the probe, and the queue-bar figure draws the write bar
  unsplit for exactly that reason.
- **The prefetcher default CHANGED on 2026-08-18, and it moves the x axis.**
  `--prefetch off` is now the default: the probe disables the four classic HW
  prefetchers plus the L2 AMP (MSR 0x1a4 |= 0x2f) on every physical core it
  uses, and restores them at exit. The pressure walk is a sequential stream,
  so with the prefetchers on the unpaced ceiling is partly the prefetcher's
  number and the two are not separable after the fact. **Every run in `log/`
  from before that date was taken with them ON and did not record the MSR** —
  check `msr_1a4_before_run` and `prefetch` in the manifest before comparing
  two runs. The victim latency axis is not affected either way: a random pointer chase
  is prefetch-immune (A/B'd in `log/host_hdm_bw_lat/decomp3_nopf`).

- **`lat_p95_ns` and `lat_mean_ns` in EVERY run of this probe are a mixture of
  two duty cycles. `lat_p50_ns` is not.** The victim samples back to back until
  it reaches `--samples`, then sleeps `HBL_VICTIM_THROTTLE_S` (20 ms) between
  bursts of 64 so its injection rate stays a few percent of the window. The
  second regime is measurably colder — a 20 ms idle can cost an L2-resident
  victim its ring — and the CSV's p95 and mean are computed over both regimes
  pooled. Measured 2026-08-20 on `levels_xcore_20260820_1719`, CSV against
  pre-throttle-only:

  | cell | p50 | p95 | mean |
  |---|---|---|---|
  | `interC_L2_none` | 4.6 → 4.62 | **22.1 → 4.69** | **8.1 → 4.70** |
  | `intraC_LLC_ring_wr` | 48.3 → 47.83 | 63.2 → 50.49 | 54.1 → 51.16 |
  | `interC_LLC_none` | 23.6 → 23.34 | 27.7 → 24.40 | 23.9 → 22.85 |

  p50 survives because ~72% of the samples are pre-throttle, so the median
  sits inside the first regime. **p95 and the mean do not, and there is no way
  to repair them for a run taken before the sample sink existed** — the split
  needs the ordered samples. Quote p50 from a historical run; do not quote its
  p95 or mean without saying they span the throttle.

  Split a current run with `Run.hbl_pass(..., pre_throttle=True)`. The
  diagnostic, if you suspect this in another probe, is to bin one pass into
  twenty by sample index and look for a step: this probe's is fourteen bins
  flat then a 3.6x jump, exactly at `--samples`. `home_interf_probe` was
  checked the same way on 2026-08-20 and has no such transition (worst decile
  ratio 1.05, scatter rather than a step) — it has no throttle at all, so this
  blind spot is specific to this probe and not general to the repo.

- **The interferer is wave-paced, so its rate is an average over bursts.** At
  the default 256 lines/thread the 8-thread pool delivers 128 KiB every 61 us
  at 2 GiB/s. A victim whose ring is smaller than one burst (the 32 KiB L1
  ring) is invalidated whole and then left alone, and a 512-hop sample
  (0.77 us) is either all-fast or all-slow: p50 reads the unloaded value while
  mean and p95 carry the conflict. `--interf-chunk-lines 16` (8 KiB every
  3.8 us) is what the path1 by-level figures use; compare only runs with the
  same chunk. The manifest records it as `interf_chunk_lines`, and runs from
  before 2026-08-20 have no such key and were all 256.

- **The victim is a queue probe, not a workload.** It reports the latency a
  low-injection-rate dependent read sees under load. Streaming workers hide
  their own latency behind MLP; do not read the y axis as "average load
  latency" (plan section 2.2).
- **One ring, one PA spread.** With a single victim ring the result speaks for
  "this ring's path", not "system memory latency". PA-concentrated / remote /
  HDM variants are the plan's later passes and are NOT this first version.
- **No calibration cell per target.** The plan's section 4.2 suggests a
  calibration cell before the official cell; this implementation uses the
  warmup window for that role and flags pacing errors/saturation in the
  validity columns instead. A cell can therefore be valid yet 1-3 % off
  target — the published x axis is achieved bandwidth anyway.
- **Bandwidth is paced, not capped.** Workers wait on a global deadline after
  each 256 KiB chunk; burstiness at low targets is bounded by one chunk's
  worth. Short-bin COV is reported per cell and gated at 3 %.
- **Solo-baseline noise.** The matched-solo design (solo_before/after per
  cell) cancels ambient drift, but a solo pass is ~100 ms of samples; the
  delta metric is p50-vs-median(solos), which is what the validity gates
  (recovery band, victim-shallow witness) protect.
- **The iMC counters are MULTIPLEXED here, and were unscaled until
  2026-09-02.** This probe holds two `plat_imc_t` handles on the same
  `uncore_imc_N` boxes (`bw_imc`'s CAS pair and `bw_imc_queue`'s RPQ/WPQ
  quad) = six events on four counters. `plat_imc_snap()` now scales a rotated
  count back up and the manifest records `imc_mux_frac` (0.667 for this
  probe), so the counts are **estimates** and the ratios are sound. **Every
  run of this probe and of `host_hdm_bw_lat_probe` from 2026-08-18 (when the
  RPQ pair arrived) to 2026-09-02 has its CAS and RPQ counts low by ~1/3** —
  measured: `cas_rd/op` read 0.665 where `bw_run` on the same stream read
  1.007. The RPQ **residency** survives, because both halves rotate alike.
- **iMC CAS / TOR counters are socket-wide.** They include ambient traffic
  and the victim's own reads. cas_per_hop in the solo passes is the "victim
  reached DRAM" proof (near 1.0 expected); the co-window counters corroborate
  the knee but are not exclusive to the pressure stream.
- **`--expect hit` blind spots.** (a) The gate proves the victim's loads did
  not reach memory; it does NOT prove the *pressure* stayed in cache. Nothing
  in the probe checks that, and the only argument on record is the ceiling
  comparison above — size the pressure yourself. (b) With a cache-resident
  ring the victim's PA spread is tiny, so the run speaks for "this handful of
  LLC sets", even less than the `dram` mode's "this ring's path". (c) `l1` in
  the `hit_levels` note includes the sampling loop's own loads and is not a
  per-hop figure. (d) The three `--mem-node` rows are expected to overlap
  under `hit`, because a sustained hit never consults the home; a run that
  shows them separated means the ring is NOT staying resident and should be
  re-checked against `miss` per hop before it is believed.
- **Uncore pin is best-effort.** A `--pin-uncore` failure is a warning, not a
  refusal; the manifest records the attempt. Check `uncore_pinned` before
  trusting small deltas.

### The RSF module pressure (`--pool-cha`, `--probe-kind`, `--mem-kind hdm`)

- **The RSF has no counter.** Everything is inferred from what a request pays
  and from the queues around it. `same − diff` isolates the CHA, not the RSF
  inside it; the `spread` control and the DRAM twin bound how much of the
  difference is any CHA's and how much is HDM's.
- **One CHA reaches a fraction of the spread ceiling** (phase 0: 0.17 for the
  read pressure, 0.42 for the write pressure). The `same` / `diff` curves end
  where one CHA ends, not where the link does.
- **The write pressure is `CLFLUSH`-bound.** Its ceiling is N x one core's
  flush rate; `CLFLUSHOPT` would triple it but inserts no CLFlush-class TOR
  entries (`wr_selfload`), so it is a different opcode, not a faster version.
- **The resident-store pressure (`st`) on one CHA delivers the same ~0.14 GiB/s
  at every thread count** (phase 0, ds rev 4): the CHA's RSF replacement is
  serialised, so on that panel the bandwidth axis is one point and only the
  thread count separates the rungs. Its write-backs are the RS cache's
  evictions, so the home WBQ ratio is recorded, not gated.
- **The core's `MEM_LOAD_RETIRED.L3_MISS` is not a reach witness here.** It
  records about a third of HDM loads and 0.86 of DRAM loads at 31 threads;
  the home CHA's `TOR_INSERTS.IA_MISS_DRD` per line is the witness.
- **`TOR_XTRA_CXL_MEM_ACC` flags every IA insert on both memories.** The
  column is recorded for the A/B and means nothing about the target.
- **The probe's class residency on X sees the TOR window only.** At the top
  rung the probe's rise is mostly outside it (as in the self-load ladder).
- **The `wr_rs` probe's requester-side rows are socket 0's** only from
  2026-09-05 on; `host_socket` follows `--host-node` for the two CPU nodes.
- **Home-socket DRAM shows unstable companion traffic at load** (0.03–0.07
  CAS per line under the read pressure; 0 to 0.2 under the write pressure,
  varying with the counter group run). Recorded, not explained.
