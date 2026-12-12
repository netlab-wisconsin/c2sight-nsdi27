# `src/experiments/latency_breakdown/` — where does a latency number go?

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer?

A cache-line latency measured end-to-end is one number that hides several
legs: the core's own measurement frame, the L1/L2 miss, the mesh route to the
home CHA, the home pipeline, the snoop round trip to a holder, and the DRAM
access. These probes cut that number apart. Each one holds every variable
fixed except the leg under test, then reports either a host-TSC bracket, a CHA
TOR residency (Little's law), or an iMC CAS count — so a leg is named by a
*measured difference*, never by subtracting two numbers from different runs.

## Historical campaign references

- `doc/opened_issues/event_latency.md`
  — the primary breakdown model. It is the event table these tools feed, and
  the successor to the retired leg model.
- `doc/opened_issues/cxl_cache_protocol_latency.md`
  — the parent latency test; `latency_refs` produces its `references.csv`.
- Per-event closures that cite a specific tool here:
  event 1 (L1 hit) ·
  event 2 (L1/L2 miss front end) ·
  event 6 (mesh route) ·
  events 7/8/9 (home memory pipeline) ·
  event 11 (DRAM write) ·
  event 21 (clean downgrade) ·
  bucket 5 plan ·
  device DRAM residual / mesh route.
- Superseded, kept for provenance only:
  `doc/discard/latency_breakdown.md`
  and `doc/discard/legs_verify/leg_t_devx.md`.
- Drivers, analysers and plotters live in `python/experiments/latency_breakdown/`
  (`analyze_cha_mesh.py`, `analyze_holder_dist.py`, `tor_recut.py`,
  `imc_cas_corner_probe.py`, `run_bucket{2,4,5,7}.sh`, …).

## How to run it

| binary | command | root | FPGA BAR | flag that is mandatory in practice |
|---|---|---|---|---|
| `latency_refs` | `sudo bin/latency_refs [--cpu N] [--node-local N] [--node-remote N] [--hdm-node N \| --no-hdm] [--out FILE]` | yes — MSR `0x1a4`, cpufreq sysfs, `mlock` | no | `--no-hdm` when NUMA node 2 is absent or busy, else the HDM rows abort the run |
| `tor_residency_probe` | `sudo bin/tor_residency_probe [--case local\|remote\|write\|wbevict\|llchit\|clflush\|all] [--cpu N] [--k N] [--passes N] [--home-filter rddata\|rddatamig\|all] [--write-op …] [--csv PATH]` | yes — per-CPU MSR | no | `--case`: the default `all` runs only local+remote+write; `wbevict`, `llchit` and `clflush` must be asked for by name |
| `cha_mesh_probe` | `sudo bin/cha_mesh_probe [--cpu N] [--node N] [--pages N] [--k N] [--passes N] [--residency on\|off] [--dev-read on\|off] [--bdf BDF] [--csv PATH]` | yes — per-CPU MSR, `mlock`, pagemap | only with `--dev-read on` (`setpci -s <BDF> COMMAND=0x006` first) | `--node` must name the requester's own socket, or the "local read" is a UPI crossing |
| `holder_dist_probe` | `sudo bin/holder_dist_probe [--req-cpu N] [--node N] [--pages N] [--k N] [--arms N] [--cha C0,C1] [--holders …] [--reverse] [--csv PATH]` | yes — per-CPU MSR | no | `--cha` when comparing two requesters: both runs must use the *same* home-CHA arms or the medians are not comparable |
| `s1_mem_pressure` | `bin/s1_mem_pressure [--node 1] [--level idle\|light\|medium\|heavy \| --threads N] [--cpu-base 32] [--mb 256] [--sec 0]` | no — no MSR, no pagemap, no `mlock` | no | `--cpu-base` must point at cores on `--node`; `--sec` (or a SIGTERM) or it runs forever |
| `imc_cas_workload` | `sudo perf stat -a -e uncore_imc/cas_count_read/ -- bin/imc_cas_workload <dram\|hot\|remote> <iters_millions> [cpu] [node]` | the `perf stat -a` wrapper does; the binary itself does not | no | run `hot` too — it is the ambient-CAS baseline the other modes are differenced against |
| `imc_cas_corner` | `sudo perf stat -a -x , -e uncore_imc/cas_count_read/ -- sudo bin/imc_cas_corner <mode> <ops_millions> <cpu> <node> [bdf] [nlines] [cosharer_cpu] [home]` | yes — BAR2 MMIO, `mlock`, pagemap | yes for every device mode (all except `host_sfmiss` and `idle`) | `[home]` must be `HDM` for HDM PAs — the `target_hdm` bit is what it drives, and misdriving it wedges the DCOH MSHR until a power cycle |

All of these are singletons with respect to the uncore PMON and the traffic
generator. Two processes on either one is the failure that needs a power cycle
— check `ps` before starting.

## Known blind spots

**Two time frames, and they are not the same ruler.** The *leg / e2e* frame is
the host TSC critical path: what the core actually waits for. The
*TOR-residency* frame is `TOR_OCCUPANCY / TOR_INSERTS`, raw CHA occupancy in
uncore cycles, and it scales with the uncore clock. Residency strictly
contains the leg, so the two absolute numbers never match — local DRAM reads
as 69 ns in the leg frame and 108 ns in the residency frame for the same
access. Only *deltas* may be compared across the frames, and only with the
uncore ratio pinned for both arms.

**`cha_mesh_probe` cannot give ns/hop.** No CHA-index → mesh-coordinate map
exists on this rig, so there is no way to know how many hops separate two CHA
slices. The probe therefore yields a near/far delta and a per-rank slope, both
explicitly a proxy. Anything phrased as "ns per mesh hop" is an over-read.

**Device-side timing is a different clock again.** `cha_mesh_probe --dev-read`
and `imc_cas_corner` report FPGA-frame cycles (400 MHz, 2.5 ns) with no
`T_floor` and no host `T_req`. Never subtract a device number from a host one.

**`tor_residency_probe` still carries its own CHA PMON block.** It is the one
tool here that did not move to `plat_pmon_cha`, because the `remote` case must
count two *different* event sets on the two sockets in one window (requester
IRQ filter vs home RRQ filter) and the L0 API programs one event set across
all open sockets. Consequence: its counter differences are **not** masked to
48 bits, so a glitched CHA read-back can still put a ~1e16 figure in one pass.
Discard a pass whose counts are absurd rather than trusting it.

**Buffers here are still hand-rolled, not `plat_buf_alloc`.** Every probe in
this directory allocates with `numa_alloc_onnode` + `madvise` + `mlock`
directly. None was converted, and each for a stated reason: `latency_refs`,
`tor_residency_probe`, `cha_mesh_probe` and `holder_dist_probe` never prefault
or read a physical address for their main pages, so the mapping to
`plat_buf_alloc` (which requires root and treats an off-node page as fatal) is
not 1:1; `imc_cas_corner` needs one PA *per 4 KiB page* to feed the traffic
generator and has a second allocation path through `hdm_alloc()` for
`[home]=HDM`; `s1_mem_pressure` and `imc_cas_workload` work unprivileged today
and converting them would make root mandatory. Practical effect: **the page
size of these working sets is implicit, not declared.** All of them force
4 KiB pages (`MADV_NOHUGEPAGE`), so any capacity-like knee they show is a
physical-conflict knee, not a capacity knee — the mistake that once sized the
DCOH cache at 128 KiB instead of 256 KiB.

**Numbers move after the 2026-08-08 L0 migration; old CSVs are not
comparable.** Three fixes change measured values, all in the direction of
being more correct:

1. *Prefetchers.* `latency_refs` used to write MSR `0x1a4 |= 0xF`, which left
   bit 5 (the SPR L2 AMP prefetcher) running while it walked 16 lines inside
   one 4 KiB page. It now writes `0x2f`. Expect `r_dram_local` and
   `r_dram_remote` to get **slower** — re-check them against the known-good
   anchors (dram local 117 ns, dram remote 176 ns), and treat any earlier value below
   those as AMP-assisted. The same 0xF → 0x2f change reaches
   `tor_residency_probe`, `cha_mesh_probe` and `holder_dist_probe`, which
   previously went through the compat `sr_prefetch_disable()`.
2. *P-state ramp.* The old `sr_warmup_op_cpu()` spun 1 ms; the PCU grants the
   top P-state only after ~2.5 s of sustained load. `plat_cpu_ramp()` spins
   until the bracket floor actually reaches turbo (≤ 26 ns), capped at 6 s.
   Every host bracket in this directory should now land on the 22 ns floor
   (`T_floor`), not 44 ns. A run may take noticeably longer.
3. *Holder pinning.* `holder_dist_probe` pins one cpufreq entry per holder
   core, and the old `freqpin.c` table held only **two**. From the third
   holder on, every point measured a downclocked snoop responder whose
   response had slowed to DRAM class. Those points were reported as if valid.
   Expect the far-holder medians to drop into the 55–105 ns `SNOOP` gate; the
   `route swing` (max − min across holders) is the figure to re-derive, and
   its anchor is `T_edwn` = a 26–38 ns span.

**One percentile rank moved.** `plat_stats` uses nearest rank,
`idx = floor(q*(n-1) + 0.5)`. That reproduces the old `sorted[n/2]` median and
`sorted[n/4]` p25 exactly, at every sample count these tools use. It does
**not** reproduce the old `sorted[(3*n)/4]` p75: for n = 256 it picks rank 191
instead of 192, and for n = 3000 rank 2249 instead of 2250. So `p75_ns` in
`latency_refs`' CSV and in `holder_dist_probe`'s output can shift by one
sample. Medians, p25 and minima are unchanged. This is a reporting-convention
change, not a measurement change — do not read it as drift.
