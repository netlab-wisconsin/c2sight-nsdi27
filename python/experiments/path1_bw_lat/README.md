# path1_bw_lat — cache-hit bandwidth–latency curves

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

> **v3 (2026-08-20) REDEFINED THIS DIRECTORY'S QUESTION.** Everything below the
> "v3" heading is the live experiment; everything above it describes v1/v2,
> which measured a probe looping its **own** ring — so every "hit" was a
> self-hit in its own L1/L2/LLC, not the cache-to-cache forward path1 is meant
> to measure. The user rejected that framing on 2026-08-20. The v1/v2 scripts
> and their 24 figures are superseded; they stay because a few methodology
> results still cite them.
> **Methodology authority for v3:**
> `doc/specs/done/2026-08-20-path1-l2-forward-bwlat-ds.zh.md`.

## v3 — what question does this answer

**What does it cost to read a cache line that is dirty in ANOTHER CORE's L2,
and how does that cost change as the machine does more of the same
forwarding?**

Same instrument as path2, same single-pass issue window, same interference
conditions. The only thing that changes is where the data starts: path2's line
is in DRAM, path1 v3's line is M in another core's L2. There is **no** L1 /
L2 / LLC axis.

Four panels: `p1_intraC` and `p1_interC` (host probe, `bin/home_interf_probe`),
`d1_interD` and `d1_interCD` (device port 1, `bin/device_bw_lat_probe`).

### v3 — how to run it

```bash
# ds §7 step 2: the host shakedown -- G1 (forwarding witness), G2 (holders
# not late), G3 (pair pressure).  Read it before spending a campaign.
sudo python/experiments/path1_bw_lat/run_p1_l2f_host.sh --smoke

# the host campaign: 2 rows x 9 pressure rungs x 5 groups x 3 reps, ~40 min/row
sudo python/experiments/path1_bw_lat/run_p1_l2f_host.sh

# the device side: the G6 anchor, then the ceiling, then the campaign
sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh --smoke
sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh --ceiling
sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh

# per-gate breakdown of any run directory (what --strict's exit code cannot say)
python3 python/experiments/path1_bw_lat/check_p1_l2f.py <run-dir> [...]

# freeze + draw
python3 doc/writing/plots/path1_bw_lat_curve/extract_p1_l2f.py <run-dir> [...]
python3 doc/writing/plots/path1_bw_lat_curve/plot_path1_bwlat.py
python3 doc/writing/plots/path1_bw_lat_curve/make_preview.py
```

`GRPS`, not `GROUPS`, in those shell scripts: `GROUPS` is a bash **special
variable** (the caller's group ids) and an assignment to it is silently
ignored, so `--groups $GROUPS` expands to a gid and the probe refuses. That
cost one smoke run on 2026-08-20.

---

## v1/v2 (SUPERSEDED) — what question did this answer

**When a memory path is driven toward saturation, what happens to the latency
of an access that HITS in cache on that same path?**

This is the twin of the existing bandwidth–latency figure set, which is now
called *path2*. The two differ in exactly one thing — where the latency
victim's working set lives:

| | victim ring | victim's access is |
|---|---|---|
| **path2** | larger than the LLC | a cold read, every hop reaches memory |
| **path1** *(this one)* | cache-resident | a **cache hit** |

path2 answers "what does a queue cost a memory access". path1 answers "how
much of that cost does caching actually remove, and where does it come back".

It reuses `bin/host_bw_lat_probe` through its `--expect hit` mode rather than
adding a binary; the mode, the inverted validity gate and the measured
cache-level ladder are documented in
[`src/experiments/host_bw_lat/README.md`](../../../src/experiments/host_bw_lat/README.md).

## How to run it

```bash
make bin/host_bw_lat_probe
./python/experiments/path1_bw_lat/run_path1_host_curves.sh

# the device marks of the saturation figure: two homes x nc/shared, copy in
# the LS LLC.  Output log/path1_bw_lat/device_marks4_<ts>/.
sudo python3 python/experiments/path1_bw_lat/run_path1_device_marks.py \
     [--level LLC|L1|L2|all]
```

The script takes the three no-interference host read rows in one pass, into
`log/path1_bw_lat/host_read_<timestamp>/{intraC,interC,interD}/`. The rows
differ only in `--mem-node` (1 = LS home, 0 = RS home, 2 = HDM); everything
else is held fixed:

| knob | value | why |
|---|---|---|
| `--expect hit` | — | cache-resident victim + the inverted gate |
| `--ring-bytes 8M` | LLC | the level the figures are drawn at, from the ladder |
| `--ws-per-core 4M` | > the 2 MiB L2 | so a pressure worker really reaches the LLC |
| 8 pressure cores | 8 x 4 MiB + 8 MiB = 40 MiB | fits the 60 MiB socket LLC |
| `--reps 3` | — | repo default |

**Why 8 cores and not 31.** A pressure worker only generates LLC traffic if
its private stripe exceeds its own 2 MiB L2, and 31 workers x >2 MiB cannot
fit in a 60 MiB LLC. path1 therefore uses fewer, fatter workers. It loses
nothing: eight LLC-served cores deliver ~216 GiB/s, above the 124.6 GiB/s
that all 31 cores reach against DRAM in path2.

### The saturation run (added 2026-08-19)

The twin of `path2_bw_saturation`: same axes (x = concurrent host threads,
y = achieved read bandwidth) and the same four rows, but hot and
cache-resident instead of `--cold-pass` at 512 MiB.

```bash
make bw_run
sudo python3 python/experiments/path1_bw_lat/run_path1_saturation.py
python3 python/experiments/path1_bw_lat/analyze_saturation.py \
    log/path1_bw_lat/saturation_<ts>
```

It drives `bin/bw_run` directly, 92 cells per pass x 3 passes (~30 min), into
`log/path1_bw_lat/saturation_<ts>/{p1,p2,p3}/bw.csv`.

`bw_run --threads N --ws-bytes W` cuts W into N equal slices, so the
**per-thread stripe** is what decides which cache level serves the stream.
Fixing the total working set would slide the run down the hierarchy as threads
are added, so this run fixes the stripe instead and takes one row per level:

| level | stripe/thread | threads | why |
|---|---|---|---|
| `l1` | 32 KiB | 1..24 | inside the 48 KiB L1d |
| `l2` | 1 MiB | 1..24 | past L1d, inside the 2 MiB L2 |
| `llc` | 3 MiB | 1..16 | past L2; 16 x 3 = 48 of 60 MiB |
| `llc_fixws` | 48 MiB total | 1..24 | control: the stripe shrinks, so this row should leave the LLC and meet `l2` |

Every cell carries `--core-pmon --core-set levels`, the per-worker-core
`MEM_LOAD_RETIRED` L1/L2/L3-hit + L3-miss witness that says which level
actually served the loads. The full argument, the gate thresholds and the
runs on record are in the results doc.

### The interference matrix (Phase 4, built 2026-08-20)

```bash
./python/experiments/path1_bw_lat/run_path1_interference.sh
python3 python/experiments/path1_bw_lat/analyze.py <run>/*/ --out-dir <run>/analysis
python3 python/experiments/path1_bw_lat/plot_path1_interf.py <run>/analysis
```

Four conditions per row, into
`log/path1_bw_lat/host_interf_<timestamp>/<row>_<group>/`:

| group | the third party | what it tests |
|---|---|---|
| `none` | — | the baseline |
| `unrel_rd` | reads its own 256 MiB arena | structural / capacity only |
| `ring_rd` | reads random lines of the victim's ring | **the control** — a read only demotes to S, so the hits survive and this must land on top of `unrel_rd` |
| `ring_wr` | writes random lines of the victim's ring | the coherence traffic conflict |

The interferer runs on `--interf-cpus 41-48` at 2 GiB/s, beside the victim
(cpu 32) and the pressure (cpus 33-40) — all on node 1. Rows `intraC` and
`interC` only: the pool is wired into `host_bw_lat_probe`, not yet into
`host_hdm_bw_lat_probe`.

Roadmap — not yet built:

- device rows (`device_bw_lat_probe --hit`, DCOH cache), Phase 3.
  For the saturation figure the device half already has data:
  `log/bw_dcoh_hit_20260806/summary.md` (DCOH hit ~395-400 Mops/s at one AXI
  port, `nc` flat across the window ladder as its negative control);
- the `interD` interference row (wire the pool into the HDM probe);
- the write direction. `run_path1_saturation.py` fixes `--dir rd`; a hot
  cacheable write that never reaches memory is a legitimate path1 number and
  needs its own arm, not a flag flip.

### Sharing the rig

The device rows need the FPGA, and the FPGA is a **singleton** — two users at
once has wedged it past software recovery before (CLAUDE.md). During this
work a second session was running its own path1 experiments on it, so
`run_path1_device.sh` is written to be run by hand, after checking, rather
than from a chain.

**Do not gate an FPGA run on a process-name match.** It fails in both
directions and it failed here: `comm` truncates at 15 characters, so
`device_bw_lat_probe` appears as `device_bw_lat_p` and `pgrep -x` can never
match it; and a probe that starts between two samples is invisible to any
polling guard at all. Check the load average, or look with your own eyes
before starting. The host-only runs (`run_path1_host_curves.sh`,
`run_path1_interference.sh`, `run_path1_xsnp.sh`) do not touch the FPGA and
only need a quiet machine — but they DO need that, because a co-tenant on the
victim's core is this experiment's silent failure mode.

## Known blind spots

- **The three rows OVERLAP, and that is the finding, not a bug.** A sustained
  cache hit never consults the home, so `intraC`, `interC` and `interD` are
  the same LLC hits once resident — measured 2026-08-20, within 0.1 ns at
  every load. The home distance should reappear only when an interferer
  invalidates a resident line and forces a refill, which is Phase 4. **A run
  in which they separate is a red flag, not a discovery.** It happened once:
  on 2026-08-19 `interC` sat 5.2 ns high, and the cause was another user's
  thread running on the victim's own core. That is invisible to every counter
  this probe reads, because the gate watches the victim thread and a co-tenant
  on the same core changes its latency without changing its counters. **Check
  `ps` for foreign load on the victim's CPU before trusting a row**, and
  distrust any separation that appears before an interferer is switched on.
- **The gate proves the victim hits, not that the pressure hits.** Nothing
  in the probe checks the pressure workers' own residency. The evidence that
  they are LLC-served is indirect: the achieved ceiling exceeds the DRAM
  ceiling. Re-sizing the pressure invalidates that argument.
- **Comparing absolute latency ACROSS probe invocations carries an offset.**
  Each invocation gets its own physical allocation, and merely *having* an
  interferer pool costs the victim ~0.9 ns even while the pool is parked (8
  threads spinning at their top P-state raise package power). `none` therefore
  sits slightly low against the other three, which are mutually comparable.
  That is ~1 ns against a `ring_wr` effect of +25 to +36 ns, so it does not
  touch the headline — but it is the whole size of the `none` vs `unrel_rd`
  gap, which must not be read as an effect. `delta_p50_ns` cancels it.
- **`ring_wr` needs a value-preserving store.** The ring is 8 pointers per
  64 B line, so the interferer's usual store offset is a live pointer; the
  pool does a read-modify-write that changes no byte instead (same RFO, same
  invalidation). Observed the hard way: a plain store segfaults the victim.
- **`behind` has no path1 analogue and was deliberately dropped.** In path2
  the victim walks forward once, so touching lines it has passed is a
  position-only (structural) conflict. A path1 victim loops a small resident
  set, so any interferer touching its lines is hit on the next lap — there is
  no same-region structure-only construction, and what remains ("conflict-set
  eviction") is just unrelated interference with a different arena size.
- **One level, one PA spread.** The figures are drawn at the LLC point of the
  ladder. The L1/L2 points are measured (they are in the probe README's
  table) but no curve is taken there, and a cache-resident ring occupies a
  handful of LLC sets rather than a representative spread.
- **The prefetcher setting matters less here but is still recorded.** The
  pressure stream is sequential and the run disables the prefetchers by
  default, same as path2; the pointer-chase victim is prefetch-immune either
  way.
- **A split MSR 0x1a4 invalidates the run before it starts.** A probe that
  dies without running its per-core restore leaves *its* cores at `0x2f` while
  the rest of the machine sits at `0x20`; the per-thread rate then depends on
  which core a worker landed on. This happened on 2026-08-19 (cpus 32-40,
  96-104). `run_path1_saturation.py` refuses to start on a split machine and
  names the cpus; `run_path1_host_curves.sh` does **not** check.
- **A co-tenant on the victim's core is this experiment's worst failure
  mode**, and it is silent. See the entry above and the retraction in the
  results doc; the 2026-08-19 rows were discarded because of it.
