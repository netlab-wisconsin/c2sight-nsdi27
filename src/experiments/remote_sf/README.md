# remote_sf — the cap on remote-socket caching of device memory

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

> **Migration note (2026-08-13):** these two probes were migrated into the
> paper re-test suite as `src/re/re_rsf_probe.c` and
> `src/re/re_rsf_share_probe.c` (same core behaviour, plus `--out-dir` /
> `--dry-run` / per-mode CSV). The paper's plan, run layout and old-result
> index live in
> `doc/writing/appendix/bg_spr_coherence/re_tests/`.
> The binaries here remain built and unchanged; new runs should use `bin/re_*`.

## 1. What question does this answer?

A remote host socket can cache only about **18 MiB** of HDM before its own
copies start getting back-invalidated. What structure imposes that cap?

The investigation started as "does the device keep a coherence directory for
HDM lines, and where does it live?" and concluded:

- **There is no device / in-HDM directory.** The RTL ties the EMIF metadata
  sideband to zero; traces show no directory traffic.
- **The host tracks HDM copies, and the cap is the host Remote Snoop Filter**
  in the home agent (CXL spec Appendix A §A.3.1). It is device-memory-specific
  (remote host-DRAM is not capped, only LLC-limited), per-socket, and
  NUMA-asymmetric: only the socket *remote* to the device caps.
- **The Remote SF is lazily maintained.** A silent eviction leaves a stale
  entry — and so does a coherent CLFLUSH. Only capacity back-invalidation
  prunes it. Per-op costs: install premium ~75 ns; a stale-entry spurious
  snoop ~79 ns, exposed.

Two probes, both host-only victim+fill latency sweeps (no BAR, no traffic
generator, no `target_hdm`):

- **`dcoh_dir_probe`** — how big is the cap?
- **`sf_rsf_share_probe`** — does the Remote SF share a capacity pool with the
  socket's own LOCAL snoop filter? Pressure only the Remote SF (a socket-0 fill
  of HDM) and watch a socket-1 core's private-cache lines at the same time.
  **Answered 2026-08-11: no.** The Remote SF goes 4.4 % → 93.2 % invalidated
  while the local SF's victims never leave L1/L2 (25 ns at every fill size).
  So device caching does not spend the host's private-cache tracking budget —
  but the test cannot tell two arrays from one hard-partitioned array.

`dcoh_dir_probe` is the capacity probe:
Hold V victim HDM lines on the victim CPU, have the fill CPU touch N distinct
HDM lines, re-read the victims — a cache hit is ~50 ns, a re-fetch through the
device is ~600–1200 ns — and the N where victims start missing is the cap.

## 3. How to run it

`dcoh_dir_probe` needs **root** (MSR for `--sf-pmon`, pagemap, mlock) but
**no FPGA, no BAR, no `target_hdm` bit** — it is pure host-side traffic
against the HDM NUMA node, which is why it was safe to build while the device
was wedged.

**The capacity sweep is `scripts/run_rsf_capacity.sh`** — it runs all four arms
(HDM on 2 MiB and on 4 KiB pages, plus both host-DRAM controls) with one shared
`--slow-ns`, checks for a competing PMON owner, and clears the uncore freeze
bit first:

```bash
sudo OUT=log/rsf_capacity_v2 ./scripts/run_rsf_capacity.sh
python3 python/experiments/remote_sf/plot_rsf_capacity.py log/rsf_capacity_v2   # NON-root
```

Key flags (see the file header for the full set): `--step0`, `--optime`,
`--snoop-cha`, `--victim-cpu/-node`, `--fill-cpu/-node`, `--victims`,
`--max-lines`, `--reps`, `--slow-ns`, `--sweep a,b,c`, and the two that decide
whether the sweep can report a capacity as **one number** instead of a
threshold-crossing bracket:

- **`--page 4K|2M`.** The tracker is physically indexed, so its sets are filled
  by the fill's *PA* layout. On 4 KiB pages a VA-contiguous walk is chopped into
  64-line pieces scattered over physical memory, the sets fill binomially, and
  the transition smears into a ramp whose midpoint moves with the threshold you
  pick — which is exactly why the old run could only bracket the answer. On
  2 MiB pages each chunk is 32768 physically consecutive lines, so every set of
  a tracker with ≤ 32768 sets is covered once per chunk. Same lesson as the DCOH
  capacity: allocation layout, not allocation size.
- **`--bi-pmon`.** Counts the back-invalidations instead of inferring them.
  A capacity eviction *is* a snoop — the home must invalidate the remote copy it
  is about to stop tracking — so `TOR_INSERTS.IPQ` on the caching socket and
  `SNOOPS_SENT.ALL` on the home socket see it directly. The shutter is open over
  the **fill only**. The vote sees just the V victims and reports a fraction;
  the counter sees every back-invalidation the fill causes, so above the
  capacity C it grows as (N − C) and the **x-intercept is C**.
  `SF_EVICTION` rides along as the "is this the *local* SF instead?" control.

**The memory-type control is the decider**, so always run it: repeat the sweep
with `--victim-node/--fill-node` set to 0 (local DRAM), 1 (remote DRAM), and
2 (HDM). Only node 2 caps ⇒ the tracker is device-memory-specific ⇒ Remote SF.
It is also what rules out the obvious alternative — that a multi-MiB fill simply
evicts the victims from the host LLC — since both DRAM arms apply identical LLC
pressure at identical N.

Analysis and plotting live in
[`python/experiments/remote_sf/`](../../../python/experiments/remote_sf/):
`plot_dcoh_4corner.py` (latency-vs-N, four corners), `plot_dcoh_sf.py` (the
SF-vs-LLC discriminator chart), plus the per-op trace and PMON side-branch
tools — the full list is in
[`README_python.md`](../../../python/experiments/remote_sf/README_python.md).

## 4. Known blind spots

- **No counter names the Remote SF.** Nothing counts its hits, misses, or
  occupancy. `--bi-pmon` does not fix that; it counts the *snoops* a capacity
  eviction must produce, which is a consequence of a back-invalidation and not
  the structure itself. Read a rise there as "back-invalidations happened",
  never as "the Remote SF now has a performance counter".
- **`SF_EVICTION` (CHA event 0x3D) counts the LOCAL per-CHA snoop filter**,
  not the Remote SF in the home agent. It is programmed as a *control*, so a
  flat 0x3D while the snoop counters climb is the useful reading; a flat 0x3D
  on its own is not evidence either way. `LLC_VICTIMS` cannot discriminate the
  two at all.
- **The fill re-touches the same lines every rep**, which keeps tracker
  occupancy at N rather than growing it — but it also means a re-touch may make
  the home snoop the socket that already holds the line. That would add a
  per-fill-line baseline underneath the capacity signal. The host-DRAM arms
  measure that baseline; check them before reading the counter panel.
- Because of all of the above, **the conclusion rests on the memory-type
  control**, not on a counter: remote HDM caps while remote host-DRAM runs flat
  to the LLC limit. Reproduce that control before trusting a new number.
- **The high end of the ladder is confounded by the host LLC.** A fill
  approaching the ~60 MiB LLC evicts the victims by plain capacity, and on HDM
  that refetch is slow enough to be voted "evicted". The transition of interest
  sits far below that, and the DRAM arms bound the effect — but do not read a
  rise above ~48 MiB as Remote-SF pressure.
- **The device's Meta0 state is unobservable in Host Bias**, and a Device-Bias
  control does not exist on this build — the traffic generator hard-wires
  host bias (`aruser[4]=0`).
- The victim re-read discriminates hit vs re-fetch by latency threshold
  (`--slow-ns`). A downclocked victim core blurs that boundary — the probe
  ramps via `plat_cpu_pin_and_ramp()`, so treat any `bracket floor` warning
  on stderr as invalidating the run.
