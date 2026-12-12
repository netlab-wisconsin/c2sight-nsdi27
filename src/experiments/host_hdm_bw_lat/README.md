# host_hdm_bw_lat — host→HDM bandwidth-latency knee probe

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

Does loaded host→HDM read traffic create a latency knee for a low-injection
serialized read? The probe re-uses the host-DRAM knee method
(`src/experiments/host_bw_lat/`) with both actors moved to the device HDM NUMA
node: a paced all-core read pressure produces a steady host→HDM bandwidth
while a pinned dependent-read victim measures serialized HDM media read
latency. Published figure: achieved GiB/s → loaded − matched-solo p50 latency.
This is a queue probe, not a workload-average latency.

## Historical campaign references

`doc/closed_issues/host_hdm_bw_lat/README.md` (results index, status, figures).
The experiment plan is `doc/specs/done/2026-08-14-host-hdm-bw-lat-knee-queue-plan.zh.md`
(do not cite measurement numbers from the plan). The host-DRAM sibling is
`doc/closed_issues/host_bw_lat/`.

## How to run it

```bash
make host_hdm_bw_lat_probe
sudo bin/host_hdm_bw_lat_probe \
    --out-dir log/host_hdm_bw_lat/coarse1 \
    --targets "0 2 4 6 8 10 12 14 16 18 20 unpaced" \
    --reps 3 --sample-window-s 2 --warmup-s 2 --chunk-bytes 64K
```

Needs root, the FPGA BAR armed (`setpci -s 0000:bd:00.1 COMMAND=0x006`),
and exclusive hardware access (see `ps` check — the FPGA HDM frame is a
singleton). Preflight refuses without `--out-dir`.

Key options: `--bdf` (default `0000:bd:00.1`), `--target-node` (default −1 =
`hdm_discover()`), `--victim-target hdm` (V1 refuses anything else),
`--victim-cpu`, `--pressure-cpus a:b,...`, `--host-socket`/`--host-node`
(default 1, the device socket), `--chunk-bytes`, `--ws-per-core`,
`--ring-bytes`, `--hops`, `--samples`, `--reps`, `--sample-window-s`,
`--warmup-s`, `--ring-seed`, `--pin-uncore`, `--imc-witness auto|off`.
Dry-run smoke without hardware: `bin/host_hdm_bw_lat_probe --dry-run`.

Output: `manifest.json` (git sha, argv, resolved options, preflight findings,
topology, PA proofs), `result.csv` (schema in the probe's `HBL_CSV_HEADER`),
`raw/cell.<n>.*.log` (one per cell, the audit trail), `report.txt`.

### Cache-hit mode: `--expect hit` (added 2026-08-20)

The path1 twin of this probe's normal (path2) measurement: the victim's ring
is held INSIDE the host cache, so the measured latency is a cache hit on an
**HDM-homed** line rather than an HDM media read. It is the `interD` row of
the path1 figure set (`python/experiments/path1_bw_lat/`); the DRAM rows come
from `host_bw_lat_probe --expect hit`, which refuses `--mem-node 2`.

`--expect dram` is the default and the measurement is unchanged. Under `hit`:

1. **The flush witness pass is SKIPPED.** That pass CLFLUSHes every line
   before loading it, to force a cold media miss. Against a cache-resident
   victim it would evict exactly the lines being measured, before every cell.
2. **The gate inverts onto TWO independent witnesses**, and both must agree:
   - `chase_hdm_ar_per_hop < 0.05` — the FPGA's HDM AXI monitor saw
     essentially no media request from the victim (`victim_reached_media`
     otherwise);
   - `solo_l3_miss_per_hop < 0.20` — the victim thread's own retired-load
     level mix says the loads never left cache (`victim_deep` otherwise).
3. **The ring floor drops** from 8 MiB to 64 KiB, and the victim now walks
   `ring_slots` rather than `vring->bytes / 8` — `bw_alloc` rounds up to a
   whole hugepage, so a sub-2-MiB ring used to hand the chase a zeroed slot
   and segfault. That was unreachable while the floor was 8 MiB.

**Why the AR bracket is trustworthy here and not in path2.** The chase
bracket is a *lossy lower bound* on a cold row: the drain pops ~170 K beats/s
against a ~2.8 M beats/s chase, so the ring overflows and the count is an
undercount. A hit run inverts that. The true count is near zero, nothing can
overflow, and the bound becomes tight — which is why this gate exists only
under `hit` and the cold rows still use the flush pass.

First measurement, 2026-08-20, 8 MiB ring, victim alone:
`hit_levels l1=0.849 l2=0.251 l3=0.755 miss=0.002 chase_ar/hop=0.0005`,
solo p50 **22.8 ns** — the same as a local-DRAM-homed line (22.6 ns) and
5.0 ns *below* a remote-socket-homed one (27.8 ns). The device HDM hangs off
socket 1, so its home agent is local; that is the reading the path1 results
doc carries.

## Known blind spots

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

- **Co-run media rate is NOT countable host-side.** `hdm_rd_gib_s` is always
  −1: the HDM monitor ring (1024 beats) overflows within microseconds under
  any pressure, and the drained co-run counts are lossy lower bounds only.
  A real co-run media witness needs RTL beat counters (not built — no Quartus
  on this machine). The per-hop media gate uses a SLOW witness pass (one
  flushed dependent load per ~120 µs, ≪ drain capacity) run solo, never
  during the co-run.
- **The gate counts ARs, not Rs.** The drain pops ~170K beats/s (avmm is
  ~1.5 µs/op on this frame) — easily keeping up with the ~10K beats/s the
  witness pass generates — but the flush+load pattern's R beats lag their ARs
  by up to ~86 ms in the DCOH response pipeline, so an R-based bracket reads
  ~0 even when media access works. `solo_hdm_rd_lines_per_hop` is therefore
  the drained **AR** count over the witness pass (the loads' data is
  coalesced onto the flush's media fetch, so ~1 AR per HDM$-resident hop;
  measured 0.51-0.79 across smokes and coarse1 — the non-resident half is
  served elsewhere, mechanism unresolved, ≥0.30 is the pass band).
  `flushed_hdm_rd_lines_per_hop` (R-based) is logged as informational only.
- **The witness bracket is beat-time, not host-time.** The ring is 1024 deep
  and the previous cell's chase plus its DCOH maintenance beats drain for
  seconds after the cell ends; a host-side ar0/r0 bracket counts those stale
  beats when they pop inside the witness window (measured 3.15 AR/hop,
  coarse1 cell 11, with a clean media path).  The pass therefore reads
  CLST_OFF_GLOBAL_TIMER (the shared 48-bit cycle counter — same clock as the
  beat timestamps) before launching, and the drain skips any beat created
  before it.  The R beats of the witness pass itself lag their ARs past the
  bracket; they are informational only.
- **The witness proves the media path, the p50 proves the chase.** A cell is
  `victim_shallow_hdm` (invalid) if the witness pass drains <0.30 AR/hop, and
  `chase_shallow_latency` (invalid) if the solo p50 is below 360 ns (see the
  ring-adequacy note below). Both must pass; an implausible (>2.5) witness
  count flags monitor granularity / bracketing — never interpreted as a
  queue.  Since 2026-08-14 the bracket is beat-time (ts-filter), so stale
  beats cannot inflate the count; an implausible count now means the tap
  itself is wrong.
- **Rep1-vs-rep2/3 bimodality (coarse1, open).** In the 4-16 GiB/s band rep1
  deltas are elevated, with spikes at 8 GiB/s (+4231 vs reps 2/3's ~+257) and
  12 (+3344 vs ~+607).  Witness gates are inside the band, so the spikes are
  real deltas, not gate failures.  Hypothesis (unproven): first-rep
  contamination by lazy DCOH writebacks of the 1 GiB dirty ring-construction
  lines.  Before the refined pass plots medians over reps, the cause must be
  pinned (candidates: construction-writeback drain, warmup length).
- **The ring must be reset per cell.** The witness window is poisoned by
  stale beats from the previous cell's chase (the ring overflows and takes
  ~13 s to drain). Each cell starts with
  `clst_global_reset` + `clst_global_start` + a 200 ms settle, and the
  witness pass runs FIRST on the clean ring.
- **iMC CAS is ambient sanity only.** HDM media is behind the FPGA EMIF, not
  the host iMC; `imc_cas_rd` is recorded to prove no leak to host DRAM, and
  is never a location witness.
- **cxlmem columns are not CXL.mem data.** SPR has no CXL.mem data counters;
  the `bw_h2d` counters are CXL.cache H2D request-channel beats (expected ≈0
  for a pure host→HDM read stream).
- **Ring adequacy is measured, not assumed.** The plan's first-pass 256 MiB
  ring is HDM$-absorbed: the device HDM cache holds it, and the solo chase
  p50 is 326-332 ns (a hit, not a media read). The default is now 1 GiB —
  measured solo p50 384-395 ns (cold media read through the host path on
  this frame; the repo's older "~475 ns fresh read" / "~700-900 ns" anchors
  came from corners with snoops or extra legs). The `chase_shallow_latency`
  gate (solo p50 < 360 ns) rejects an absorbed ring; ring construction at
  init warms the HDM$ with 1 GiB of dirty lines, which is why the flush
  witness stays ~0.5 AR/hop even on a nominally cold ring (mechanism open,
  within the 0.30-2.50 pass band).
- **The knee cannot be named from this probe alone.** Label carries bandwidth
  + delta only; queue attribution needs the plan's section-8 controls
  (socket-0→HDM, DRAM matched run, R/W mix, PA concentration, chunk size).
- **V1 is H-LS only** (socket 1 → HDM). Remote-socket and mixed-R/W variants
  are later passes of the same issue.
- **Hardware invariants:** 64-bit MMIO only for the HDM/CLST frame; one
  probe process per FPGA (drain thread owns the frame); a wedged monitor
  needs a power cycle, not a reset.
