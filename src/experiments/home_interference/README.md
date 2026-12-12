# home_interference — parallel coherence traffic vs. home (gdir) access

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

While a victim thread does a cold read (a miss that must be served by home —
DRAM or device HDM — plus the in-memory directory, called a **gdir access**
here), does parallel coherence traffic from the **other socket** change the
victim's latency and bandwidth? (On `h_hdm` and `h_s1dram` the victim is on s1
and the interferer on s0; the `h_s0dram` mirror row flips both. The two `_far`
rows added 2026-08-20 are the only ones where the victim reaches a home the
**other** socket owns — see the row table below.) The experiment
drives three classes of interferer traffic against the victim's gdir accesses: **unrelated**, **related read**,
and **related write**. Each related class splits into two variants —
**behind** (resource contention only), **inwin** (the window the victim is
inside) and **ahead** (pure line entanglement) — for nine groups total:
`none`, `unrel_rd`, `unrel_wr`, `behind_rd`, `behind_wr`, `inwin_rd`,
`inwin_wr`, `ahead_rd`, `ahead_wr`.

The design resolves an apparent paradox: a cold read's definition only
constrains **data** (no cache holds the line, so the access must be served by
home/memory) — it does **not** constrain **directory** state. A miss that goes
to memory, reads back `dir=A`, and is forced to snoop s0 is still a cold read
and still a gdir access; that is exactly the case this experiment needs to
produce. So the design does not try to keep the interferer "related but never
touching the victim line" — instead it pins down precisely which state the
interferer leaves the victim's line in. The victim's chase is a **single-pass,
never-revisit** chain (blocked-random) that atomically publishes its progress
(`cur_block`). The interferer opens an address window relative to that
progress:

- **behind** touches only lines the victim has **already** measured (window
  `[cur-Wb, cur-1]`). The line under test (ahead of `cur`) is never touched by
  s0, so it stays `dir=I` — a pure cold read. The lines s0 does touch were
  just read by the victim and are still hot in s1's cache, so a real snoop
  lands on s1 and the directory install lands at the same home: the addresses
  are fully related and the measurement isolates resource contention.
- **ahead** touches each line exactly once, just before the victim arrives
  (window `(cur, cur+Wa]`). When the victim reaches the line it is
  remote-S (read worker) or remote-M (write worker), so the
  snoop/forward/writeback lands ON the measured path: a single, controlled
  entanglement type, not a mixture.
- **inwin** (added 2026-08-18) touches random lines in the window the victim
  is *inside*, `[cur, cur+W_in-1]`, **paced** like `unrel`/`behind`.
  It keeps each touched line until eviction. It is the group that can hold a commanded
  GiB/s while still aiming at the lines the victim is about to read, which
  `ahead` cannot: `ahead` touches each line once and is therefore rate-limited
  by the victim's own line-consumption rate (~0.5 GiB/s measured), so it can
  neither be set to a target nor swept along a bandwidth axis. The price of
  pacing is that the entanglement becomes probabilistic rather than certain —
  see the blind spots.

`unrel_wr` is a fairness control the plan adds beyond the user's original
5-group design: a store is naturally RFO + writeback (~2x the iMC traffic of a
read), so without it "related" cannot be separated from "write is just
expensive."

## The rows

`HI_ROWS[]` in `home_interf_probe.c` is the **only** place a topology is
declared; adding one is a single line there. It used to be eight scattered
`strcmp` chains (validation, socket pair, memory node, default mid rung, config
print, iMC-witness gate, `imc_open` hint), and two of them were missed — which
is how `victim_pkg` came to be written from the row *name* instead of from where
the threads actually ran.

| row | home | victim + pressure | interferer | paper panel |
|---|---|---|---|---|
| `h_s1dram` | node-1 DRAM | s1 | s0 | Intra-C |
| `h_s0dram` | node-0 DRAM | s0 | s1 | Intra-C, far-socket mirror |
| `h_s0dram_far` | node-0 DRAM | **s1** | s0 | **Inter-C** |
| `h_hdm` | device HDM | s1 | s0 | Host→HDM, near |
| `h_hdm_far` | device HDM | **s0** | s1 | Host→HDM, far |
| `p1_intraC` | node-1 DRAM | s1 | **s1** | path1 v3 Intra-C |
| `p1_interC` | node-0 DRAM | s1 | **s0** | path1 v3 Inter-C |

The first three keep the home **local** to the victim, which is ds §5's
placement rule and the reason `h_s0dram` is a *mirror* of `h_s1dram` rather than
its remote twin. The two `_far` rows break that rule on purpose: without them
the campaign yields two Intra-C curves and no cross-socket one.

**Placement mismatch is a warning, not a refusal** (the socket ids are a
property of the rig, not of the CLI), so a command line reused verbatim on
another row still runs. That is why the manifest carries both the asked-for and
the actual packages — an analysis must read `*_pkg_actual`.

### The path1 v3 rows (added 2026-08-20)

`p1_intraC` and `p1_interC` change **what the probe reads**, not how it is
measured. A **holder pool** sweeps the extent ahead of the probe — the same
`ahead_wr` machine as the interferer, with `HI_MAX_SWEEPERS` lifted by
`cfg.sweep_all` — so every line the probe reaches is dirty in a *different
core's L2* and the read is a cache-to-cache forward instead of a home access.
Design authority:
`doc/specs/done/2026-08-20-path1-l2-forward-bwlat-ds.zh.md`.

Three things follow, and all three are declared in `HI_ROWS[]`:

- **The interferer follows the HOLDERS, not "the other socket".** The conflict
  has to land on the cache the probe reads *from*, so `interf_pkg` comes from
  `holder_pkg`. On `p1_intraC` that puts the interferer on the victim's own
  socket — the placement every `h_*` row forbids.
- **The pressure generator is a different machine.** A streaming worker reads
  cold memory, which is the wrong x axis for a forwarding curve, so these rows
  drive `hi_pair` (a consumer core + a holder core per pair, ping-ponging two
  256 KiB buffers) and refuse `--pressure-cpus`. x is then *forwarding*
  bandwidth. Measured ceiling on `p1_intraC`, 8 pairs: **83.5 GiB/s**.
- **The forwarding witness is per row.** An intra-socket forward retires as
  `MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD`; a cross-socket one is an L3 *miss* that
  the XSNP events cannot see at all, so `p1_interC` uses
  `BW_VCORE_SET_REMOTE` (`REMOTE_HITM + REMOTE_FWD`). Naming the set per row is
  what stops Inter-C from reporting "no forwards" for a run that is nothing but
  forwards.

Four gates are specific to these rows and land in `gate_flags`
(`hi_plan.h`): `HI_GATE_NO_FORWARD` (G1, `none` cells only — a conflict group
legitimately turns a forward into a plain L3 hit), `HI_GATE_HOLDER_LATE` (G2),
`HI_GATE_PAIR_RATE` (G3) and `HI_GATE_PAIR_TORN`. **On the `sfb_*` rows G2 is
graded by RATE, not by presence** (`HI_SFB_GATE_CELL_VOID` in `hi_sfb.h`): the
criterion `holder_late_blocks == 0` is unchanged and a cell that trips it is
voided, but the sweep stops only above `HI_SFB_G2_MAX_FRAC` of the run,
because the bit is tested at ~43000 ring-block boundaries per cell. G5, the three repetitions'
`co_p50` spread, is a *run-level* check and is reported after the sweep instead
(a cell cannot see its siblings). Ten CSV columns were **appended** for them
and `HI_SCHEMA_VERSION` is now 2; every schema-1 column keeps its position, and
the new ones are **empty** — not zero — on every other row.

## How to run it

**Status: executed.** The `h_hdm` row has a full 90-cell dataset and the
`h_s0dram` mirror row is its DRAM control; both are indexed in
`doc/closed_issues/home_interference/README.md`.
`h_s1dram` has still never run — it was blocked by the DIMMA1 theory, which is void since 2026-08-20 (the host resets are the device's Device Bias, `doc/opened_issues/hdm_db_nc_host_reset.md`), so **it is now runnable with no precondition** and is the missing same-socket DRAM row. `d_hdm` is
not implemented.

The binary is `bin/home_interf_probe` (`make home_interf_probe`). It needs
**root** for four separate reasons:

- `bw_alloc` reads `/proc/self/pagemap` and `mlock`s the arenas;
- the prefetch bracket writes `/dev/cpu/N/msr` (MSR 0x1a4);
- `plat_cpu_freq_pin` writes the cpufreq sysfs `scaling_min_freq` /
  `scaling_max_freq` of every participating core;
- `reserve_hugepages()` writes
  `/sys/devices/system/node/node<N>/hugepages/hugepages-2048kB/nr_hugepages`.

The last two are **system-wide side effects that outlive the process**, so
after any real run check that they came back:

```bash
sudo rdmsr -a 0x1a4                    # must be back to the PRE-RUN baseline
cat /sys/devices/system/cpu/cpu36/cpufreq/scaling_min_freq   # spot-check a pinned core
```

**On this box the 0x1a4 baseline is `0x20`, not `0`** — bit 5 (the L2 AMP
prefetcher) is already disabled by something outside this repo. The probe
saves whatever it finds and restores exactly that, so `0x20` after a run is
correct and `0` would mean someone "fixed" it. Do not change it without
asking.

The restore path (`atexit` + `SIGINT`/`SIGTERM`) covers a clean exit, a Ctrl-C
and a `kill`. It does **not** cover `SIGHUP`, `SIGKILL` or a machine check —
so a dropped ssh session leaves the prefetchers off on ~32 cores and the
cpufreq limits pinned. Run it under `nohup`/`tmux`, and re-check 0x1a4 after
any abnormal exit.

Check the configuration first — `--dry-run` allocates nothing, calls no
`hdm_discover`, needs no root, prints the resolved config, the extent-budget
check and the whole cell table, and exits 0:

```bash
bin/home_interf_probe --row h_s1dram --victim-cpu 36 --out-dir /tmp/hi --dry-run
```

`make check` runs a cut-down version of that (`--groups none,behind_rd
--interf-targets 1 --reps 1`, four cells) so the gate stays quiet; the command
above is the one to run by hand when you want to see the whole 90-cell table.

Then the real run. `h_hdm` goes **first** (it does not touch DIMMA1);
`h_s1dram` only after the `ras-mc-ctl` gate in the blind spots below:

```bash
sudo bin/home_interf_probe --row h_hdm \
    --victim-cpu 36 --pressure-cpus 37-51 --interf-cpus 0-15 \
    --out-dir log/home_interference/$(date +%Y%m%d_%H%M) --strict
```

The flags, with their defaults:

| flag | default | meaning |
|---|---|---|
| `--row` | *(required)* | One entry of `HI_ROWS[]` in `home_interf_probe.c` — the single place a topology is declared. `h_hdm` = HDM from `hdm_discover` (victim s1) · `h_s1dram` = node-1 DRAM (victim s1) · `h_s0dram` = node-0 DRAM (victim **s0**), the mirror · `h_s0dram_far` = node-0 DRAM (victim **s1**) · `h_hdm_far` = HDM (victim **s0**). The row fixes the home **and** the socket placement together. `manifest.json` records `victim_pkg` / `interf_pkg` (what the row asks for) **and** `victim_pkg_actual` / `interf_pkg_actual` (where the threads really landed — read *these* in any analysis). |
| `--out-dir` | *(required for a real run)* | the run-artifact directory |
| `--groups` | all nine | comma list of `none,unrel_rd,unrel_wr,behind_rd,behind_wr,inwin_rd,inwin_wr,ahead_rd,ahead_wr` |
| `--interf-targets` | `"1 4 unpaced"` | s0 interferer GiB/s rungs; `unpaced` = full throttle. A `0` rung is refused — that is the `none` group. |
| `--victim-targets` | row-dependent: `"0 10"` for `h_hdm`, `"0 40"` for both DRAM rows | victim-socket pressure GiB/s rungs; `0` = pressure parked. The mid rung differs per row because the two media's bandwidth scales differ ~10x; node 0 and node 1 share the 40 GiB/s rung because they are the same DIMM population on this rig. The resolved value is printed and lands in `manifest.json`. |
| `--reps` | `3` | repetitions of the whole cell set |
| `--victim-cpu` | *(required)* | the **victim-socket** cpu the chase runs on — s1 on `h_s1dram` / `h_hdm` / `h_s0dram_far`, s0 on `h_s0dram` / `h_hdm_far` |
| `--pressure-cpus` | *(empty)* | victim-socket cpu list for the pressure workers; empty = no pressure |
| `--interf-cpus` | *(empty)* | **interferer-socket** cpu list for the pool; must list at least `--interf-threads` cpus |

All three are checked against the row's expected package and a mismatch is a
loud `[warn]`, never a refusal — so an `h_hdm` command line reused verbatim on
`h_s0dram` still runs, with every thread on the wrong socket, and says so three
times. Read the warnings.
| `--interf-threads` | `16` | pool size |
| `--extent-bytes` | `3G` | the co-run single-pass extent (non-zero multiple of 2 MiB) |
| `--ring-bytes` | `256M` | the solo/recovery ring (>= 8 MiB, power-of-two slot count) |
| `--interf-region-bytes` | `1G` | the `unrel_*` region |
| `--wb-blocks` | `2` | behind window `Wb` |
| `--w-in-blocks` | `1` | inwin window `W_in`, in blocks. 1 = only the block the victim is inside; every extra block halves the per-line re-touch rate and dilutes the coherence conflict. Refused at 0 (empty window). |
| `--pin-uncore` | `1` | pin MSR 0x620 min=max ratio to 0x17 (2.3 GHz) for the whole run. **Added 2026-08-18.** The bw-lat probes this experiment's curves are compared against all pin it by default; this one did not, and an unpinned uncore floats 0.8-2.3 GHz on this box. Runs before that date are **not** y-comparable with the bw-lat figures. |
| `--wa-blocks` | `4` | ahead window `Wa` |
| `--pressure-ws-bytes` | `128M` | working set **per pressure worker** |
| `--chunk-bytes` | `64K` | pressure chunk, the pacing unit |
| `--hops` | `512` | dependent loads per latency sample |
| `--min-samples` | `300` | below this the cell gets `HI_GATE_FEW_SAMPLES` |
| `--solo-s` / `--warmup-s` / `--sample-window-s` / `--recovery-s` | `1` / `1` / `2` / `1` | the four cell phases, in seconds |
| `--cha-group` | `tor_drd` | `tor_drd` (demand-read-miss TOR residency) or `snoop` (SNOOP_RESP/SNOOPS_SENT/OSB/HITME) -> `s0_e0..s1_e3` net over the co-run window (ds §6) |
| `--seed` | `1` | seeds both the ring permutation and every per-cell chain |
| `--strict` | off | exit non-zero if any cell sets a gate bit other than `SATURATED`, or if any repeated triple fails the G5 rep-spread check |
| `--holder-cpus` | row's own list | **path1 v3 rows only.** The holder pool: each core writes its stripe of the extent ahead of the probe, so the probe's read is a forward out of that core's L2. `Wa x 2 MiB / holders` must stay <= 512 KiB (one L2) or the probe REFUSES. |
| `--pair-cpus` | row's own layout | **path1 v3 rows only.** `"consumers/holders"`, e.g. `"37-44/45-52"`. Equal-length lists; one pair = one consumer core + one pair-holder core. This is the pressure generator, and it is mutually exclusive with `--pressure-cpus`. |
| `--interf-chunk-lines` | `0` (= 256); **16** on path1 v3 rows | lines per interferer thread per pacing wave. The chunk is the BURST SIZE at a fixed rate — a 256-line burst arrives too rarely for a p50 to meet it. Runs are comparable only at equal `chunk_lines`. |

Four defaults are **row-dependent** and resolve from `HI_ROWS[]`, so a path1 v3
command line only has to name the row: `--groups`
(`none,unrel_rd,unrel_wr,inwin_rd,inwin_wr` — no `behind_*`, no `ahead_*`,
because the ahead shape *is* the holder pool there), `--wa-blocks` (2, a
capacity knob rather than a head-start one), `--interf-threads` (4),
`--interf-targets` (`"2"`, one rung — the second axis is the pressure ladder),
`--extent-bytes` (`5G`) and `--interf-region-bytes` (`256M`). The extent budget
floor is also per family: 85 ns/line for a cold home read, **50 ns/line** for a
forward, because an `inwin_rd` cell runs at 57.6 ns/hop and exhausted a 3 GiB
extent that the 85 ns floor called sufficient.

Output is the standard run-artifact set: `manifest.json`, `result.csv` (one
row per cell, schema `HI_CSV_HEADER` in `hi_plan.h`), `raw/cell.*.log` (per
cell: the three distributions, the interferer's window and cell counters, the
pressure bins, and the co-run latency profile by block decile) and
`report.txt`.

The default sweep is **90 cells** (3 reps x 2 victim rungs x 15 cells).
**Measured 2026-08-18: 12 min for the 90-cell `h_hdm` row, ~8 s per cell**
(`log/home_interference/h_hdm_20260818_1556/`, default 3 GiB extent, 2 s
window). That beat both the spec's 15-20 min estimate and this file's earlier
25 min guess — the per-cell extent reset is cheaper than the budget
arithmetic assumed.

A first smoke is much shorter: 3 cells with `--extent-bytes 2G` and 1 s
windows took **18 s** end to end.

The path1 v3 rows cost more per cell (**~18 s measured 2026-08-20**, 5 GiB
extent so the reset is longer, plus a per-cell holder-pool start), so a
135-cell row is ~40 min. Drive them with
`python/experiments/path1_bw_lat/run_p1_l2f_host.sh`; `--smoke` is the ds §7
step 2 shakedown and `check_p1_l2f.py` prints the per-gate breakdown that
`--strict`'s exit code cannot.

Verified invocations (both run on 2026-08-18, `--strict` exit 0):

```bash
# smoke: 3 cells, ~18 s
sudo bin/home_interf_probe --row h_hdm --out-dir log/home_interference/smoke1 \
    --victim-cpu 36 --interf-cpus 4-19 \
    --groups none,behind_rd,ahead_wr --victim-targets "0" --interf-targets "1" \
    --reps 1 --solo-s 1 --warmup-s 1 --sample-window-s 1 --recovery-s 1 \
    --extent-bytes 2G --strict

# full h_hdm row: 90 cells, ~12 min
sudo bin/home_interf_probe --row h_hdm \
    --out-dir log/home_interference/h_hdm_$(date +%Y%m%d_%H%M) \
    --victim-cpu 36 --pressure-cpus 37-52 --interf-cpus 4-19 \
    --victim-targets "0 10" --interf-targets "1 4 unpaced" --reps 3

# smoke on the MIRROR row: 3 cells, every socket id flipped
sudo bin/home_interf_probe --row h_s0dram \
    --out-dir log/home_interference/smoke_s0dram \
    --victim-cpu 4 --interf-cpus 36-51 \
    --groups none,behind_rd,ahead_wr --victim-targets "0" --interf-targets "1" \
    --reps 1 --solo-s 1 --warmup-s 1 --sample-window-s 1 --recovery-s 1 \
    --extent-bytes 2G --strict

# full h_s0dram row (the DRAM control): 90 cells, ~12 min
sudo bin/home_interf_probe --row h_s0dram \
    --out-dir log/home_interference/h_s0dram_$(date +%Y%m%d_%H%M) \
    --victim-cpu 4 --pressure-cpus 5-20 --interf-cpus 36-51 \
    --victim-targets "0 40" --interf-targets "1 4 unpaced" --reps 3

sudo chown -R $USER:$USER log/home_interference   # the run dir is root-owned
python3 python/experiments/home_interference/quicklook.py log/home_interference/h_hdm_*
```

**Reserve the victim node's hugepages as a separate step first.** The probe's
`reserve_hugepages()` writes `nr_hugepages` only when the existing reservation
is short, and that sysfs write is the one action that preceded the third
unexplained host reset (it makes the kernel migrate pages, and a migration
READS its source). Doing it before the measurement means the 12-minute run
itself issues no sysfs write at all:

```bash
# 3232 x 2 MiB = 6.31 GiB covers the default arenas + 16 pressure workers
echo 3232 | sudo tee /sys/devices/system/node/node0/hugepages/hugepages-2048kB/nr_hugepages
sudo ras-mc-ctl --errors      # then check the box survived, before running
```

### The v2.1 pin construction (2026-08-24)

`alloc.dev(victim)` as v2 built it does not exist on this part: the DCOH holds
at most N* in [4, 8) lines of one host SF set, so a 64-per-set device arena
runs out of the *device's* capacity long before the set's 25 ways fill, and the
measured `ins/op` was 1.99 — the DCOH releasing its own lines, not a snoop
filter victim. v2.1 inverts it. The device keeps a family it demonstrably holds
(4 lines per set), and a HOST pool pins the other P ways by RFO ping-pong;
`P + N_dev >= 26` leaves no free way, and the entry the filter takes is the
oldest, which is the device's — a DCOH hit never reaches the host to refresh
it. The twin `pinfit` line removes one pin line per set (21 + 4 = 25), so
everything fits and nothing is released: its near-zero insert rate is what
proves the pool holds its ways.

```bash
# the enumeration only -- no traffic, no device (ds §14.5 step 2)
PINWAYS=22 python/experiments/ldir_sf_busy/run_sfb_host.sh --calib \
    sfb_intraC alloc.dev:victim

# the two lines, quick campaign (ds §14.5 step 5).  PINGIBS comes from the
# pin-rate smoke, NOT from this line: 5 is only the ds §14.12 starting point.
PINWAYS=22 PINGIBS=5 python/experiments/ldir_sf_busy/run_sfb_host.sh --quick \
    sfb_intraC alloc.dev:victim
PINWAYS=21 PINGIBS=5 python/experiments/ldir_sf_busy/run_sfb_host.sh --quick \
    sfb_intraC alloc.dev:pinfit
```

Both lines force `PINWAYS` — a `victim` line without a pin pool is v2's
construction, which this machine has measured not to exist — and both default
`--arena-lines 128 --arena-band-k 32`, which is exactly 4 device lines per set.
The run emits **schema 6** (schema 5 plus `pin_ways,pin_lines,pin_gib_s,`
`pin_rfo_per_s,f_dev`); a run without a pin pool still emits schema 5.

### The MIXTURE campaign: a band that is 1:1 with the DCOH (2026-08-26)

The pin construction above passed all five of its gates on 2026-08-25 while the
device was **thrashing** the arena, and nothing host-side could see it: a host
snoop-filter set is `PA[16:6]`, a DCOH bucket is `PA[6] + PA[8..16]`, so two
sets that differ only in `PA[7]` are ONE bucket and a 32-**adjacent**-set band
collapses into 16 buckets of 8 against `W = 4`
(`doc/closed_issues/device_cached_not_tracked/README.md` §12).

`--arena-band-bits` fixes the band and two new gates prove it:

- **G23**, at calibration, projects the family onto the bucket bits and
  REFUSES unless it lands in exactly `--arena-band-k` buckets of at most 4.
  It refuses only when `--arena-band-bits` is non-zero — that flag is the
  promise; a run that asked for the adjacent band is the negative control and
  gets its bucket count RECORDED instead.
- **G22**, per cell, reads the device's own closed-loop time per op and
  requires it under 300 ns (`geometry.json`: `t_hit` 120, `t_cold` 517,
  `t_thrash` 769). It is judged only with `--pin-ways` **and**
  `--arena-mode serialize`, because only a closed loop's rate is a latency.

```bash
# the whole campaign: victim, its pinfit twin, and the collapsed control
sudo -v && python/experiments/ldir_sf_busy/run_mixture.sh          # ~15 min

# one cell by hand (the `nonres` control -- note the band-bits 0)
SFB_CAMPAIGN_DRIVER=byhand ROWS=sfb_intraC SFB_LINES=alloc.dev:victim \
  RELS=same REPS=3 RUNGS="0 10" PASSES=4,5 HINT=RdOwn ARENA=128 BANDK=32 \
  PINWAYS=22 PINGIBS=5 SOLO_S=0.5 WARMUP_S=0.3 WINDOW_S=1.0 RECOV_S=0.5 \
  EXTRA_FLAGS="--arena-band-bits 0 --arena-mode serialize --arena-port 0 --clst --poke-us 200 --poke-cpu 62" \
  python/experiments/ldir_sf_busy/run_sfb_dev.sh

python3 python/experiments/ldir_sf_busy/check_mixture.py --g22 <arm dir>
python3 python/experiments/ldir_sf_busy/check_mixture.py <campaign dir>
```

`run_mixture.sh` reads G22 **before** the snoop-filter columns and stops the
campaign if it fails — that ordering is the whole lesson of §11 and §12, both
of which produced complete, clean, meaningless CSVs.

### The MIXTURE LINE: two alloc generators in ONE cell (2026-08-26)

> **THE 2026-08-26 RUN OF THIS LINE DOES NOT ANSWER ITS OWN QUESTION.** The
> device half described below — the pure `alloc.dev:cleanevict` generator,
> 8192 lines over the whole set-half — folds onto **512 DCOH buckets at 16
> lines each against W = 4** (`PA[7]` is a set-index bit but not a bucket
> bit, so two sets share a bucket). Four times the ways of a bucket means the
> device evicts itself with **CleanEvict** on every lap and the snoop filter
> is never asked to choose between the two owners, so there is **no owner
> crossing to price**. The mechanics below are accurate; the experiment they
> build is not the one the design spec asks for. Read
> `doc/closed_issues/sfb_mixture_line/README.md`
> §0 and the ds's `§-1` before running this line again. In particular §0 item
> 3: the `--arena-band-k` refusal documented below has to be **inverted** — a
> resident device family needs a 1:1 band on BOTH halves, not the whole
> set-half.


> **SUPERSEDED by the MIXTURE-RESIDENT line (2026-08-27).** `--mix-arm`
> selects it, and it is the version whose device family FITS: 512 SF sets 1:1
> onto 512 DCOH buckets, `--arena-lines 2048` = N_dev 4 = W, the host pool
> confined to the SAME 512 sets, `--arena-mode serialize` so the device's t_op
> is a latency, and THREE ARMS interleaved inside the rung
> (`host_only` / `resident` / `nonres`) so the reading is one arm minus
> another instead of an interpolated prediction. Runner
> `python/experiments/ldir_sf_busy/run_sfb_mixres.sh`, spec
> `doc/specs/done/2026-08-26-sfb-mixture-resident-ds.zh.md`, results
> `doc/closed_issues/sfb_mixture_resident/README.md`. The v1 flags below still
> work and still produce schema 8; adding `--mix-arm` switches to schema 9 and
> inverts the `--arena-band-k` / `--clst` / hint rules.

`--victim-owner mix` is a THIRD value of the `victim_owner` axis, not a second
axis. Under `host` every snoop-filter victim is a core's; under `dev` every
victim is the device's; under `mix` the 16-core cold-read pool and the device's
port-0 walker run **in the same cell, on the same set-half of the same CHA**,
so a set holds both owners' entries and an insert can take the *other* owner's
— which is the thing this line prices.

The design spec is
`doc/specs/done/2026-08-26-sfb-mixture-line-ds.zh.md`
(execution sheet: `2026-08-26-sfb-mixture-line-plan.zh.md`); results live in
`doc/closed_issues/sfb_mixture_line/`.

**The two halves are the two PURE lines' generators, unchanged**, and that is
what makes the comparison possible at all: the host half is 65536 enumerated
lines over the whole set-half at 16 cores (the `alloc.host` line's arena to the
line), the device half is a 2^13-line port-0 family over the same half with
`RdShared` (the `alloc.dev:cleanevict` control's). The probe refuses
`--arena-band-k`, `--pin-ways`, `--poke-us` and `--clst` here for that reason:
each one would make a half into a different generator, and the additive
prediction would then be comparing three experiments.

**The rung is the HOST half's GiB/s**, and the device's Mop/s is solved from it
and `--mix-ratio r` so the two deliver bytes in the ratio `r : 1-r`
(`hi_sfb_mix_dev_mops()`). That puts the mixture's host share on rungs the pure
host line already measured, so the prediction's host term never extrapolates.

Four gates are new (`hi_sfb.h`, ds §5.2):

- **G-M1 / G-M2** share one bit, `HI_SFB_GATE_MIX_RATE`: each half within
  ±5 % of its command, and `r_achieved` within ±0.05 of `r`. They void a cell
  for one reason — its x, or its mixture, is not the one designed — and the
  failure they exist for is one generator throttling the other.
- **G-M3** refuses the whole line at calibration if any set the device family
  touches holds no host-pool line. Two arenas that share no sets are two pure
  lines side by side, and they would come out perfectly `additive` — the most
  convincing possible version of the wrong answer, because `additive` is the
  hypothesis under test.
- **G-M4** is G14 read on the device half, and it is **RECORDED, NOT JUDGED**
  here: on this construction (port 0 under `TGEN_MODE_PRESSURE`) CHA X's PRQ
  inserts read a flat 0 while the device delivers exactly its commanded rate.
  That is `mixture_pressure` §5's zero-PRQ anomaly, and ds §10 item 5 writes it
  down in advance as a blind spot with a named fallback — `SF_EVICTION`'s shape
  and the device's own rate. For the same reason G8/G10 are judged on **pass 1
  only** (the pool's IRQ) and pass 5 records instead of judging.

The CSV is **schema 8** = schema 7 + `mix_ratio`, `mix_host_gib_s`,
`mix_dev_mops`, `press_bytes_per_s_host`, `press_bytes_per_s_dev`.
`press_achieved_gib_s` carries the **sum** of the two halves, so a mixture point
lands on the same x axis as the two pure lines it is compared with. (The ds
calls this schema 7; 7 was taken by the `--clst` columns the same day.)

```bash
# calibration only: build both arenas, sample G7, judge G-M3, run no cell
sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh --calib

# the two same-day PURE-line anchors (ds §4.3), then the campaign
sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh --anchors
ANCHOR_HOST=<...>/sfb_intraC__alloc_host_anchor \
ANCHOR_DEV=<...>/sfb_intraC__alloc_dev_anchor \
  sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh     # ~25 min

python3 python/experiments/ldir_sf_busy/check_sfb.py <run dir>   # + a mixture
                                                                 # delivery table
```

The anchors are **recorded, never verified**: the two pure lines on the figure
were taken on different days and their rung-0 bases differ by ~4 ns, which is
most of this line's ±5 ns resolution, so the campaign re-measures one rung of
each on its own day and the manifest says which run.

### The v2.3 QUEUE CENSUS: `--pmon-passes` up to 35 (2026-08-25)

`--pmon-passes` used to take 1..5. It now takes **1..35**: passes 6–35 are the
queue census of `doc/specs/done/2026-08-25-ldir-sf-busy-update-ds.zh.md` §5 — the
probe's own counters through CHA FILTER0, the ISMQ, the retry dose, the CHA
mesh stop, and the home side of a device-initiated remote read. **Nothing else
changes**: the actors, the pools, the ladders and the gates are identical, an
old command line parses to the same list, and `result.csv` stays schema 5/6
byte for byte (that reproduction is gate U9). The new readings go to
`raw/pmon_passes.csv`, long format, one row per (cell, CHA, slot).

```bash
# one line with the census passes appended (passes 1-4 FIRST -- they are the
# tenant canary, and a run whose canary disagrees says nothing about the rest)
PASSES=1,2,3,4,26,23,17,6,7,11,9     python/experiments/ldir_sf_busy/run_sfb_host.sh sfb_intraC alloc.host

# the whole ds §6.1 campaign, one block at a time
sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block A   # ~40 min
sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block C   # ~50 min
sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block B   # ~2.6 h

python3 doc/writing/plots/mod_sf/bwlat/extract_sfb_passes.py <campaign dir>
```

Three passes are REFUSED rather than silently degraded, because each would
return a plausible wrong number:

* **29–34** (the Q-D opcode filters) only on the **home** side of a
  cross-socket row. A TOR opcode filter does not match a PRQ entry, and on
  counter 3 it manufactures a hit.
* **6 and 7** (FILTER0 on the probe's core) never on a device probe row: the
  uncore guide's Core-ID table for non-iA sources is truncated in the PDF, so
  there is no value to aim at. Use pass 12 for the class-average split.
* **8** (FILTER0 on a pressure core) only on a line that has a pressure pool.

### The pool is shared, and it grew one opt-in knob (2026-08-20)

`hi_interf.c` is linked by three probes now: `home_interf_probe`,
`device_bw_lat_probe`, and `host_bw_lat_probe` (path1's `--interf-group`).
One field was added to `hi_interf_cfg_t` for the third of them:

`preserve_store` — **0 is the default and reproduces every earlier run
byte for byte.** With 0, a `*_wr` group stores one byte at `+HI_STORE_OFF`
(32), which this experiment's chain layout leaves dead: `hi_chain` puts one
pointer per 64 B line, at offset 0. With 1, that store becomes a
value-preserving read-modify-write at the same offset — the same RFO, the same
invalidation of every other copy, no byte changed.

It exists because path1's victim is a different shape. Its chase ring is 8
pointers per 64 B line, so `+HI_STORE_OFF` is a **live pointer**, not dead
space: a plain byte store corrupts it and the victim segfaults following it.
That was observed on hardware on 2026-08-20 before the flag existed. Any
future caller whose victim buffer has no dead offset must set it.

## Known blind spots

- **ldir_sf_busy device rows (`sfb_interD_*` / `sfb_interCD_*`, 2026-08-23):
  a latency sample is a BSTAT-window MEAN over ≥ 64 device ops, not one op.**
  The device's serialized latency is read as cycles / port-1 AR fires per
  merged window, so the co-run p25/p75 are the spread of window means (≈ ±1
  ns) and cannot be set beside a host row's single-chase IQR; the p50 can.
- **Device rows: the cursor is one BSTAT window coarse (~18–45 µs) and the
  holder's lead is judged on it.** G2's `late_blocks` counts the poller's
  observation of a block entry, not the device's AR; with a 1024-line block
  (≈ 350 µs) that is fine, with a much smaller `--ring-block` it would not be.
- **Device rows: port 0's family (`alloc.dev`) is shadow-compared through
  PORT 1's bank.** Port 0's own bank is proven only by the driver's 18-register
  read-back and the post-run `cnt == req_counter mod 2^24`; its `ACC` is
  judged only when the run stayed under 2^24 ops.
- **Device rows: G8 / G10 are not judged under a host pressure.** Pass 1 counts
  the PRQ the device arrives on; a host pool's inserts are IRQ, so the
  concentration witness cannot see them (`gate_witness_queue.md`). They ARE
  judged on `alloc.dev`, whose inserts are PRQ too.
- **Device rows: G1 is the iMC form and is judged only at rung 0 on an LS-home
  `nc` row** (`imc_cas_rd` per holder-swept line < 2.2, the d1_interD control
  of 2026-08-20); a `c` (RdShared) row and the RS-home rows record the ratio
  and are not judged, because the control was measured for RdCurr on LS.
- **Device rows: `solo` / `recovery` read the ring after a host flush, not a
  separate arena.** They are the device's cold-DRAM read of the same lines
  (the host rows use a second 256 MiB chase ring); comparable to each other,
  not to the host rows' solo.
- **G22 proves the family FITS, not that the host is tracking it.** A
  resident arena and a tracked arena are different claims and neither implies
  the other; the tracking question is what the mixture campaign's SF and CLST
  columns are for (mixture_pressure ds §10 item 3).
- **`HI_LISTS_ALLOW_DCOH` (0x7fd) assumes the set index starts at PA[6] and
  has no self-check.** It is `dcoh_geometry`'s measured `bucket_bits` written
  as a constant; on another part the bucket bits must be re-measured before
  G23 means anything, and G23 would happily pass a wrong band built from a
  wrong mask.
- **`dev_ops_per_s` is ops over the WALL window and is not a latency when a
  `serialize` leg runs out of TIMES.** The leg's TIMES is `2^24 - 2^k` and the
  probe holds the window open for `window_s` + 5 s of slack, so the engine can
  idle for most of it: measured 401 ns/op from the column against 164 ns/op
  from the busy time on the same cell (2026-08-26). G22's own log line carries
  the busy-time figure (`hi_dev.h`, `p0_busy_s`) and `check_mixture.py`
  prefers it; **the frozen column does not change**, so any per-device-op
  ratio taken from it on a run-out cell — G14's `dev_ins_per_op` included — is
  inflated by the same factor and must be corrected by hand.
- **Not built on the device rows:** `--cha-rel same_set` (ds §12 band sizes
  unsettled for the host rows either).
- **v2 (2026-08-24): the third axis is `victim_owner ∈ {host, dev}`, and v1's
  `press_owner` did not exist.** CHA X's snoop filter tracks the home socket's
  own cores and — when the home is the device's socket — the device, and
  nothing else; a core across UPI has only a bit in the in-memory directory.
  So `xsock` was never an owner. It survives as `--press-site`, a PATH control
  that is not on the axis and not in the main figure, and its data is v1's,
  reused. The retired `--press-owner` spelling still maps onto the pair
  (`home → host/home`, `xsock → host/xsock`, `dev → dev/home`) until the v2
  normal campaign has run (ds §11 item 8).
- **v2: `p50` flat across the two owners is a RESULT, and so is p50 rising.**
  The axis asks whether a bystander queues longer when the back-invalidated
  entry belongs to the device (a CXL link round trip) than when it belongs to
  a core (one mesh hop). Both answers are written down in advance as V2, and
  neither may be reported without the slope figure's two regressions.
- **v2: "the evicted entry is the device's" is CONSTRUCTED, not counted.**
  `SF_EVICTION` does not say whose entry went. The claim rests on the arena:
  a K = 32 band inside set-half 1 holding 2048 device lines and nothing else,
  packed 64 to a set (over the measured 25 ways) so every insert victimises,
  and under the DCOH's 4096 lines so the DCOH releases nothing itself. G14
  checks both halves of that — the measured per-set histogram at calibration
  and one PRQ insert per device op at run time — and REFUSES rather than
  degrades. CLST's H2D snoop count would be the direct witness and is not
  wired in (ds §11 item 5).
- **v2: the two `alloc(victim)` lines are comparable PER VICTIM, not per
  GB/s.** Their requester paths differ (IRQ vs PRQ) and their footprints
  differ (65536 vs 2048 lines). Figure A's heights must not be read as an
  owner difference; only figure B's slope against `sf_evict_per_s` can.
- **v2: `victim_owner = host`'s back-invalidate target may already be gone.**
  64 lines per set overflows a 16-way L2 too, so some SF victims hit a core
  that had silently dropped the line. "One mesh round trip per victim" is an
  upper bound for the host line and not for the device one (2048 < 4096, the
  lines are all still in the DCOH) — which biases the dev/host ratio HIGH.
- **v2: `fwd.dev`'s ceiling is its PRESSURE HOLDER, not the CHA and not the
  device.** A second `ahead` pool keeps the arena M in front of port 0; when
  it falls behind, G15 voids the cell by the same per-block rule as G2, and
  the top rung has to be reported with its void rate. The line answers "is a
  device requester's hitting stream more expensive for a bystander than a host
  requester's", not "how fast can a device forward".
- **v2: a host probe row now drives the device too.** `sfb_intraC` with
  `--victim-owner dev` arms port 0 alone (port 1 unarmed) and needs the FPGA
  exclusivity gate, the BAR, the walker map and the M2/M3 evidence like any
  device row. Whether the RTL accepts a half-armed `START_BOTH` is a hardware
  fact answered by `tests/smoke/tgen_p0_only_test`; its `[answer]` line names
  which path `hi_dev.c` must take.
- **path1 v3: `holder share <= 512 KiB` is an LRU ESTIMATE, not a measurement.**
  The gate arithmetic says each holder keeps at most `Wa x 2 MiB / holders`
  lines pending, and 512 KiB is one L2 — but nothing verifies that the line is
  in L2 rather than LLC when the probe arrives. G1 counts forwards and proves
  the data came from *another core*; `XSNP_FWD` does not distinguish L1 from
  L2, and neither event separates an L2 hit from an LLC hit that happened to
  snoop. Read the panels as "another core's cache", not "another core's L2".
- **path1 v3: the holder pool's own DRAM traffic is not zero.** It RFOs every
  line it sweeps and its evicted M lines write back, so a `p1_intraC` cell
  reads ~24 M CAS on the home node against 17 M probe loads. That traffic is
  the *holders'*, not the probe's, and it means the iMC columns of these rows
  say nothing about the probe.
- **path1 v3: the two families put different generators on one x axis.** An
  `h_*` row's x is a cold streaming rate; a `p1_*` row's x is forwarding
  bandwidth from `hi_pair`. Same column, same unit, different mechanism —
  never compare x across the two.
- **~~DIMMA1~~ — VOID since 2026-08-20.** The `h_s1dram` row used to carry a
  startup warning telling you to run `ras-mc-ctl` first, because node-1 DRAM
  was believed to hold a bad DIMM behind several unexplained host resets. It
  does not. Those resets are the device's Device Bias implementation
  (`doc/opened_issues/hdm_db_nc_host_reset.md`, closed 2026-08-20). `h_s1dram`
  and every other node-1 row are ordinary runs with no precondition, and the
  warning has been removed from the probe.
- **The `h_s0dram` mirror controls for the home's MEDIA, not for the node.**
  It exists to test whether `h_hdm`'s inversion (a cross-socket cache forward
  beating a media read, so `ahead_wr` makes the victim *faster*) is specific to
  slow HDM media. It reproduces `h_s1dram`'s topology exactly — home local to
  the victim, forwarder remote, one UPI hop — on a home whose cold read is
  ~92 ns instead of HDM's ~360 ns. Three things it does **not** do:
  it is **not** the DIMMA1 discriminator (that needs node-1 pressure, i.e.
  `h_s1dram`); its interferer runs on **s1, the device socket**, so s1's CHAs
  also track the CXL device as a local agent even while the device is idle —
  a difference from `h_s1dram`'s s0 interferer that only matters if anything
  ever drives the FPGA during the row; and node 0 and node 1 are separate DIMM
  populations (128583 MB vs 129002 MB here), so their absolute bandwidth is
  close but not identical.
- **The probe reserves hugepages before it does anything else, and never
  gives them back.** `reserve_hugepages()` writes
  `node<N>/hugepages/hugepages-2048kB/nr_hugepages` up to what the arenas
  need — >= ~4.3 GiB of 2 MiB pages with the three fixed arenas, ~6.2 GiB with
  the documented 15 pressure workers — before any traffic runs, and it never
  lowers the count on exit. This matters beyond tidiness: `CLAUDE.md` records
  that the only preceding write before the **third** unexplained host reset
  was a hugepage reservation, because reserving pages makes the kernel migrate
  pages and a migration READS its source. So on `h_s1dram` the reservation is
  itself inside the suspect window, not merely setup for it.
- **The behind group's supply-rate ceiling.** The rate of transactions that
  actually snoop an s1 holder is capped by the victim's own line-consumption
  rate. At high interferer target rates `behind` converges toward `unrel` —
  that convergence is expected physics, not a bug.
- **A fixed shape offset between ring and single-pass chain.** The victim
  uses a ring (solo/recovery phases) and a single-pass blocked-random chain
  (co-run phase); their TLB and block-locality behavior differ, so the
  co-minus-solo delta carries a fixed absolute offset unrelated to
  interference. The `none` group measures this offset.
- **The `ahead_*` s0 footprint is CUMULATIVE over the cell, not `Wa` x 2 MiB.**
  The spec (§8.4) and earlier drafts of this file said s0's footprint of the
  victim's home stays at the ahead window, `Wa` x 2 MiB = 8 MiB by default.
  That is wrong. `Wa` bounds only the **pending** part — the blocks s0 has
  swept that the victim has not reached yet. The ahead sweeper deliberately
  never flushes (ds §2: the line must still be remote-S / remote-M when the
  victim arrives) and nothing else drops s0's copies afterwards, so every line
  s0 has ever touched stays in s0 for the rest of the cell. Over a 3 GiB
  extent that footprint grows to gigabytes, not megabytes.
- **On `h_hdm` the Remote SF then decides how much of the entanglement
  survives, and it is a coin flip at the default `Wa`.** s0 copies of HDM are
  tracked by the host Remote SF, whose eviction this project measured as
  *probabilistic*, `p = 1 - exp(-K/N)` with `N` ~ 2.3e5 entries (~14 MiB)
  (`doc/closed_issues/rsf_apparent_ways_revisit.md`).
  At `--wa-blocks 4` the pending set alone is `K` ~ 1.3e5 lines, i.e. **~40 %
  of pending ahead lines are back-invalidated before the victim reaches
  them** — which is close enough to 50 % that `co_p50` can flip between the
  entangled and the plain-cold mode. **Raising `--wa-blocks` makes this worse,
  not better**: `--wa-blocks 8` puts `K` ~ 2.6e5 and the loss near 68 %. The
  real repair is a trailing flusher behind `cur_block`; that is a design
  change and it belongs to the Task 8 decision, not to this branch.
- **The `ahead_*` entanglement duty factor is UNMEASURED.**
  `interf_covered_lines` only proves s0 *touched* the line; the `OVERRUN` and
  `COVERAGE` gates only check block ordering. Neither shows whether the line
  was still remote-S / remote-M when the victim's load arrived. With the
  default `--cha-group tor_drd` there is nothing in the CSV that can tell an
  entangled hop from a cold one. **Do not quote an `ahead_*` number without a
  second pass at `--cha-group snoop`** giving a measured `SNOOP_RESP`-per-hop
  ratio; that ratio is the duty factor, and without it the group's delta is
  an unknown blend of the two modes.
- **Historical group names.** The old `bhold_rd/wr` and `hold_rd/wr` groups
  are now `behind_rd/wr` and `inwin_rd/wr`, respectively. For both families,
  the interferer keeps the line after each touch. The rate sweep in
  [run_rate_scan.sh](../../../python/experiments/device_bw_lat/run_rate_scan.sh)
  accepts a 2 GiB/s rung for comparing these conditions.
- **Behind** accumulates copies of the victim's already-measured trail.
  Fresh lines enter the window as the victim advances, so the rate of new
  coherent traffic depends on victim speed. Writes also acquire ownership.
- **Inwin** touches the victim's current window and keeps the line.
  Commanded GiB/s measures issue volume. First touch installs
  the copy; every later touch of a held line is a local hit with no home
  traffic. What the issue rate R controls is the CONFLICT DUTY FACTOR:
  with victim line rate V, the chance a victim line was pre-touched is
  ~1-e^(-R/V), saturating for R over ~3V. Two bookkeeping consequences:
  (a) `interf_achieved_gib_s` for hold groups is issue volume — do not read
  it as memory traffic; (b) V varies along the pressure ladder, so a fixed R
  means the duty factor DRIFTS along the curve (R/V ~3.4 at the ladder floor,
  ~1 at the DRAM ceiling). `ahead_*` is this axis's guaranteed-100% endpoint.
  The hold footprint is cumulative like ahead's, LLC-bounded by natural
  eviction.
- **`inwin` deliberately violates the invariant `behind`'s clamp protects.**
  `hi_window_pick_behind()` exists partly to guarantee the measured line stays
  `dir=I`; `hi_window_pick_inwin()` aims at exactly the lines that guarantee
  cannot cover. A line the victim measures having been touched by the
  interferer is the group working, not the clamp failing.
- **Flushed controls.** The paced `unrel_*`, `behind_flush_*` and
  `inwin_flush_*` groups issue `clflushopt` after each touch. When comparing
  older runs, check the group semantics for that revision. Early versions
  used the shorter `behind_*` and `inwin_*` names for flushed controls.
- **Prefetch bracketing changes the comparison baseline.** The probe disables
  hardware prefetchers via MSR 0x1a4 on every participating core
  (`plat_cpu_prefetch_disable`) and records the state in the manifest. Because
  pressure here is a sequential stream, achieved bandwidth will read lower
  than pre-2026-08-18 numbers taken with prefetchers on — do not compare
  across that boundary.
- **FPGA singleton.** The `h_*` rows do not drive the FPGA (`hdm_discover` is
  read-only discovery); the `d_*` row (Part 2) has exclusive use of it. Check
  `ps` for a live probe/tgen/coh_runner process before any hardware run, as
  usual.
- **The s1 pressure pool spins during the solo and recovery phases.** It is
  created once in `main` (the donor's shape, and what the brief asks for) and
  its workers park on `_mm_pause`, so they burn package power during
  `solo_before` and `recovery_after` — the two phases the co-run delta is
  measured against. The s0 interferer pool does not have this problem: it is
  created inside the cell and destroyed before recovery, deliberately.
- **`ahead`'s p95 is contaminated.** It mixes block-boundary effects with
  sweeper-thread jitter. Quicklook plots should check the distribution by
  block position; the caption should report only p50 + IQR, never p95.
- **A real (non-`--dry-run`) invocation touches MSR 0x2ff0.** It clears a
  leaked global PMON freeze bit on the way in (during preflight, before
  anything else runs) and again on the way out, if this run opened a CHA
  sampler or an iMC counter (`plat_cha_sampler_stop()` freezes it as part of
  its own shutdown). `--dry-run` never does either, even as root — this
  probe deliberately diverges from the donor probes here because this rig
  runs concurrent campaigns, and a "just checking the config" invocation
  must never issue an MSR write.
- **The s1 `BW_PMON_TOR_DRD` pair is a class aggregate, not a victim signal.**
  With the prefetchers off, the demand-read-miss TOR residency counted on s1
  is dominated by the 15 pressure workers' demand loads; the single victim
  thread contributes a small share of it. So the **absolute** value of
  `s1_e0`/`s1_e1` says nothing about the victim. Only **group-to-group deltas
  at a fixed victim rung** are interpretable, because that is the only
  comparison in which the pressure contribution is held constant.
- **`interf_threads` in the CSV is the POOL SIZE, not the number of threads
  that sweep.** In `ahead_*` cells only `min(HI_MAX_SWEEPERS, nthreads)` = at
  most **4** threads sweep (`hi_interf.c:375`, ds §4); the rest idle for the
  whole cell. A per-thread rate computed from that column is therefore **4x
  too low** for the ahead rows at the default `--interf-threads 16`. Related,
  and it affects the comparison itself: in the ahead groups 12 s0 cores sit
  spinning in the park loop while 4 sweep, so `ahead` and `none` differ in s0
  *spin load* as well as in traffic.
- **The CHA/iMC counter window is a hair wider than `[t0,t1]`.**
  `plat_cha_sampler_read_now()` sweeps ~34 CHAs x 4 events x 2 sockets over
  MSR reads, and the read at `t0` happens before `t0` is stamped while the
  read at `t1` happens after `t1` is stamped, so the counted window is
  symmetric but slightly wider than the exact latency/bandwidth window.
  Negligible against a multi-second co-run window; worth remembering at a
  very light interference target where the window itself is short.

### The v2.1 PIN construction's blind spots (ds §14.11, items 19-24)

These belong to `--pin-ways` only — the `alloc.dev:victim` / `alloc.dev:pinfit`
pair (`doc/specs/done/2026-08-21-ldir-sf-busy-ds.zh.md` §14). They are copied from
the design doc rather than restated, because the ds is the methodology
authority and a paraphrase here is a second version of it.

19. **`f_dev` is inferred, not counted.** Every device PRQ insert is taken to
    stand for one earlier device victim, which holds only while the DCOH is
    not releasing lines on its own. The `pinfit` twin (G16) is the gate on
    that premise — but what it proves is that nothing is released at P = 21.
    At P = 22, in the thrashing state, the DCOH's behaviour is seen only
    indirectly, through `ins/op` landing near 1 rather than near 2. A CLST H2D
    snoop count would be the direct witness; it is not wired.
20. **The snoop filter's replacement policy is unknown.** Whether an RFO hit
    refreshes the LRU, and how fast the pin pool must run for it to, are
    measured by the pin-rate smoke (ds §14.5 step 3) and by nothing else. The
    conclusion may only be worded "at `pin_gib_s` = X, `f_dev` = Y" — never
    "the SF is LRU".
21. **The pin pool is itself a same-CHA hit stream** (an RFO plus a cross-core
    snoop per line per touch), and its cost is inside every cell. `victim`
    minus `pinfit` subtracts it, but it raises the noise floor, and it is the
    same class of pressure the `fwd.host` caveat above describes.
22. **The victim line aligns with `alloc.host` per-victim only where
    `f_dev` ~ 1.** Points below that are either read through ds §14.4's linear
    mixture or left out of the slope regression; `plot_sfb_slope.py` drops
    them at `f_dev < 0.8` and the panel box says `n/N` when it did.
23. **`RdOwn` (E) and `RdShared` (S) device entries are both SF entries, but
    their SnpInv may not cost the same.** `RdOwn` is the default; `RdShared`
    is tried only if ds §14.7's M2 does not hold.
24. **P is computed against 25 ways.** If ED/TD floating ways exist
    (`doc/specs/done/2026-08-23-ed-td-floating-ways-ds.zh.md`, not yet run), the
    effective count could move with the pin lines' own state. The twin design
    — one line per set apart — exists so the result does not depend on the
    exact number: if BOTH lines thrash or BOTH stay silent, suspect the way
    count first and the pin pool second.

### `--arena-port` / `--arena-mode` / `--poke-us`, and the one interlock that decides whether they work (2026-08-25)

The `device_tracked_driver` options (`doc/specs/done/2026-08-25-device-tracked-driver-ds.zh.md`)
let the `alloc.dev` arena be launched on either AXI port under either mode, and
add a host thread that stores one byte to the next arena line and CLFLUSHes it
every `--poke-us` microseconds inside the measured window.

**`--clst` and `--arena-mode pressure` are mutually exclusive on this
bitstream, and the probe does not refuse the pair.** `--clst` starts the
unified trace ring; `doc/fpga_spec.md` §4.12's pressure launch guard refuses
any `TGEN_MODE_PRESSURE` launch while a trace is running (`global_running ==
1`). The cell still completes — it just runs with **no device traffic at all**,
which every host-side counter reports as a clean zero. Before reading any
`--clst` + pressure cell, check its `co_run: device port ...` log line for
`ended stopped ... cnt_ok=1`; `ended invalid` or `ended refused` with `0 ops`
means the arm measured nothing. This is what voided
`log/ldir_sf_busy/clst_20260825_1554/`.

The blind spots of the test those options were built for are ds §10 items 1-7,
copied into `doc/closed_issues/device_cached_not_tracked/README.md` §8 rather
than restated here.

---

## Successor design (2026-08-21)

Two designs add **rows** to this probe rather than a new experiment directory.

| new rows | structure under test | state | spec | results |
|---|---|---|---|---|
| `ldir_intraC`, `ldir_interC` | LDir — line held `M` in another core's L2 | **built + run 2026-08-21** | `../../../doc/specs/done/2026-08-21-ldir-bwlat-ds.zh.md` (plan `-plan.zh.md`) | `ldir_bw_lat/` |
| `gdir_intraC`, `gdir_interC`, `gdir_hdm` | GDir — home memory + in-memory directory | **built + run 2026-08-21** | `../../../doc/specs/done/2026-08-21-gdir-bwlat-ds.zh.md` | `gdir_bw_lat/` |
| `sfb_intraC`, `sfb_interC` | the LDir again, with the pressure **aimed at the probe's own CHA** | **built 2026-08-22; campaign 1 attempted 2026-08-22, `alloc.home` failed its gates, tooling fixed 2026-08-23** | `../../../doc/specs/done/2026-08-21-ldir-sf-busy-ds.zh.md` | `ldir_sf_busy/` |

### The LDir rows, as built

**What question they answer.** What does a read that the **LDir** resolves —
the line is `M` in another core's L2 and is answered by a cache-to-cache
forward — cost under load, when the load is (a) the same kind of forwarding
traffic on **disjoint** lines (`unrel`) or (b) a third party touching **the
very lines the probe is about to read** (`shared`), and how does that cost
move with the *dose* of (b)?

**What they inherit and what they change.** The probe / holder / pair layout
is the `p1_*` rows' (cpu 36 probe, 11 or 20 holders, 8 consumers), so the
`unrel` curve is the `p1_*` `none` group re-reduced read-only
(`python/experiments/ldir_bw_lat/salvage_unrel.py`) and is **not re-run**.
Two things are new:

- `--press-mode shared` switches `hi_pair` to its shared shape: the consumers
  draw random lines from the probe's lead window `[cur+1, cur+Wa]`, no
  pair-holder runs, and one **retire thread** (`--cover-cpu`, row default 60)
  counts the union of the consumers' cover bitmaps for block `c` the moment
  the probe enters it — that is `press_cover` (`hi_cover.h`, a ring of `Wa+1`
  slots; the spec's `Wa`-slot bitmap has a slot-reuse race at every block
  boundary, plan D5).
- `--holder-mode redirty` (the default under `shared`) makes the holder
  **loop over its stripe of the lead window** until the probe enters a block,
  so a consumer's re-read is a fresh forward and not its own cache hit. Under
  `unrel` the default is `once`, the `p1_*` construction word for word.

`--press-op rd,wr` is a **ladder**, expanded rep → op → rung by `hi_plan`
(ds §4.2 wants rep outermost), so one invocation carries both ops.

**How to run them.**

```bash
# smoke (ds §4.3 step 2): ldir_intraC, shared_rd, rungs 0 and 10, 1 rep, --strict
sudo python/experiments/ldir_bw_lat/run_ldir_host.sh --smoke
# the campaign: two rows x {shared_rd, shared_wr} x the ladder x 3 reps
RUNGS="0 2 5 10 20 40 unpaced" sudo python/experiments/ldir_bw_lat/run_ldir_host.sh
# one ladder by hand
sudo ./bin/home_interf_probe --row ldir_intraC --out-dir log/ldir_bw_lat/try \
    --press-mode shared --press-op rd,wr --victim-targets "0 10 40" --reps 1 --strict
```

**Three things about these rows that are easy to get wrong.**

1. **`press_cover` is a dose, not the state the probe found.** The redirty
   holder rewrites the window at L2 speed, so a touched line is usually `M`
   again before the probe arrives; `press_cover` saturates near 1 from the
   first non-zero rung while the *arrival mixture* — `fwd_frac_fwd` /
   `fwd_frac_none` / `fwd_frac_dram`, three buckets of the probe's own
   per-core counters over its loads — keeps moving. Read the mixture.
2. **G1 (fwd/hop ≥ 0.80) is judged under `unrel` only.** Under `shared` its
   fall is the measurement (ds §5). On Inter-C a demoted line moves from
   `REMOTE_HITM` to `REMOTE_FWD` and the *sum* does not move — so
   `fwd_frac_fwd` vs `fwd_frac_none` is what to read there, not `fwd_per_hop`.
3. **A consumer re-read can be a self-hit that inflates x.** Every cell's raw
   log carries the consumer cores' `MEM_LOAD_RETIRED` level split and the
   self-hit fraction `(L1+L2 hits) / touches` (loads only; N/A on `wr`). The
   GDir twin's prior is 0 (its at-most-once rule); here it is a measured
   number, not an assumption.

The device rows (`ldir_interD` / `ldir_interCD`) are **not built**: their
`shared` mode needs port 0 re-aimed at port 1's moving lead window, and the
TGEN has only `START_BOTH` / `STOP_BOTH` (plan D4; two ways forward in the
ds §11.4). Their `unrel` curves are salvaged from the `d1_*` `none` runs.

### The ldir_sf_busy rows, as built (2026-08-22)

**What question they answer.** The `ldir_*` rows found that a forward costs
+1.8 ns at 83 GiB/s of the same traffic — but that pressure was spread over 32
CHAs by the PA→CHA hash, which is one request per snoop filter per 23 ns. No
snoop filter was ever busy, so "does a busy SF make a bystander queue" was not
asked. These rows **aim** the pressure at one slice and ask it.

**What is new, and it is one idea.** The pressure's addresses are
**enumerated** rather than allocated: `hi_lists`
([`include/coherence/hi_lists.h`](../../../include/coherence/hi_lists.h)) picks,
out of ordinary hugepages, every line that homes to one CHA and lands in a
chosen band of its SF sets. Everything else follows from that:

- The probe's extent becomes a **wrapping list ring** (`hi_chain_build_list`),
  because the lines that satisfy a bucket are scattered. Its cursor is
  **counted**, not computed — `block = consumed / ring_block` — and the holder
  pool addresses ring *entries* and follows the probe round the wrap
  (`hi_interf.h` list mode).
- `--cha-rel` says where the pressure lands relative to the probe: `diff` (the
  control CHA Y), `same` (CHA X, the other half of its sets), `same_set` (the
  probe's own sets). Probe and pressure are separated by **PA[16]** in the
  first two, which is what keeps a capacity `alloc` from evicting the holder's
  lines; in `same_set` they share the sets and the `alloc` release must be
  bounded (`flush` on the host, `CleanEvict` on the device).
- `--press-sf` picks the generator: `fwd` is the pair pool over an aimed list
  (its consumer's read of a line the pair-holder just wrote IS an SF hit plus a
  forward), `alloc` is the cold-read pool over an aimed list (its read misses
  and inserts). Exactly one of them runs.
- **It also picks the rung ladder**, and that is not cosmetic: a `fwd` pair
  stream reaches ~12 GiB/s, while an `alloc` cold-read stream aimed at ONE CHA
  saturates at **2.60 GiB/s**. `cfg.victim_targets` carries a default per
  `press_sf` (`0 0.25 0.5 1 1.5 2 2.5` for `alloc`), with the measurement that
  set it written beside it. Pass `--victim-targets` only to override.
- The counters are **per-CHA** (`plat_cha_t`), not the socket sums the sampler
  gives: the pressure is aimed at one slice, so a 34-slice sum moves by a few
  percent while the slice moves by orders of magnitude. Four PMON passes over
  the same cell carry seven counters through four registers, and `pmon_pass`
  says which one a row holds.

**Schema 5** (`hi_sfb.h`) is schema 4 with v2's axis: `press_owner` renamed
`victim_owner` in place, and six columns appended —
`press_site,press_hint,arena_lines,arena_band_k,press_holder_late_blocks,dev_ops_per_s`.
Schema 4 is schema 3 plus 40 columns; the first 57 keep their position and
meaning. A unit test compares each header against the one below it column by
column, and `extract_sfb.py` reads schemas 4 and 5 into one summary so the v1
runs ds §4.4 reuses land in the same groups as the v2 ones.

**How to run them.**

**Go through `run_sfb_host.sh`, not the probe.** The script is what takes the
rig locks and waits for a quiet window; a direct probe call takes nothing, and
on 2026-08-23 one produced a complete, plausible, entirely contaminated result
set (`doc/closed_issues/ldir_sf_busy/README.md`, "the contaminated run").

```bash
# ds §4.3 step 2: build and verify the address lists, run no cell
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --calib
# the queue smoke, then campaign 1
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --smoke
sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh
# one line -- SFB_LINES, and in front of the SCRIPT, never in front of sudo
sudo -v && SFB_LINES="alloc.host" REPS=1 \
    python/experiments/ldir_sf_busy/run_sfb_host.sh
# v2 (ds §4.4): the two campaigns, and they are two directories that never mix
sudo -v && python/experiments/ldir_sf_busy/run_sfb_v2.sh --quick   # 7 lines
sudo -v && python/experiments/ldir_sf_busy/run_sfb_v2.sh           # 9 lines
```

**The v2 cells, by name.** One invocation is one line of the figure:

| line | flags |
|---|---|
| `fwd.host` | `--press-sf fwd --victim-owner host` |
| `alloc.host` | `--press-sf alloc --victim-owner host` |
| `fwd.dev` | `--press-sf fwd --victim-owner dev` (RdShared, forced) |
| `alloc.dev(victim)` | `--press-sf alloc --victim-owner dev` (RdOwn, K = 32, 2^11) |
| `alloc.dev(cleanevict)` | `… --press-release cleanevict` (RdShared, whole half, 2^13) |
| `*.xsock` (control) | `--victim-owner host --press-site xsock` |

**Four things about these rows that are easy to get wrong.**

1. **`--cha-rel same,diff` in ONE run is the method, not a convenience.**
   `same` minus `diff` on `TOR_OCCUPANCY` is a primary signal and its unit is
   uncore cycles; collecting the two in blocks puts minutes of drift inside
   that subtraction (measured: +1196 vs +700 cycles for one quantity on an
   unpinned uncore). `hi_sfb_plan` makes `cha_rel` the innermost loop, and
   `tests/unit/hi_sfb_test.c` pins that.
2. **A flat `p50` is not "free".** `sf_evict_ack` proved the SF eviction's cost
   is **posted**: the inserting core waits 0 ns while the CHA's TOR stays busy
   ~300 ns. So `p50` answers the critical-path half and `chaX_occ_per_ins`
   answers the throughput half, and a conclusion needs both.
3. **G10 is what makes the x axis mean anything.** It checks that CHA X's
   insert rate really is the pool's rate plus the rung-0 baseline. Without it a
   pressure that failed to concentrate produces the flattest, most convincing
   possible version of the wrong answer.
4. **The map is an input and it goes stale.** `--walk-map` must carry a fitted
   high table; the lists are re-hammered against the machine (G7 ≥ 0.99) before
   any traffic runs, and `--calib-only` is the cheap way to find out first.

The **device** lines (`--press-owner dev`) are not built here: ds §8 puts them
in `device_bw_lat_probe` driven by the TGEN walker, and ds §4.3 step 0 gates
them on the walker's M2 + M3 smokes, which need a bitstream that is not built.
The probe refuses the option with that reason rather than running a partial
path.

### The GDir rows, as built

**What question they answer.** What does a genuinely cold read cost under load —
a read of a line no cache holds, which home must answer by reading the directory
and the media — and what happens to it when the load is *on the same lines*
rather than merely on the same path.

**How to run them.**

```bash
# the whole host campaign: 3 rows x {shared_rd, shared_wr} + the unrel_wr control
sudo -v && ./python/experiments/gdir_bw_lat/run_gdir_host.sh

# one cell ladder by hand
sudo ./bin/home_interf_probe --row gdir_intraC --out-dir log/gdir_bw_lat/try \
    --press-mode shared --press-op rd --wa-blocks 2 \
    --victim-targets "0 0.05 0.10 0.20 0.36 0.54" --reps 3
```

`--press-mode unrel` is **not run** for the read curve: the `none` group of the
2026-08-20 `p2_*` runs already is that curve, and
`python/experiments/gdir_bw_lat/reduce_gdir.py` salvages it read-only.

**Three things about these rows that are easy to get wrong.**

1. **`shared`'s x axis is 200x shorter than `unrel`'s, and that is physics.**
   The sweeper must touch each line at most once — a second touch is a hit in
   the pressure core's own cache and would inflate the achieved GiB/s that *is*
   the x axis. At-most-once caps the pressure at the probe's own extent rate:
   0.57 / 0.36 / 0.15 GiB/s on the three rows, against `unrel`'s 140. So the
   `shared` rate axis is really a **dose** axis, and `press_cover` is the
   quantity the curve is a function of.
2. **`--wa-blocks` on a gdir row is the lead distance, i.e. the AGE of a
   covered line when the probe reaches it** — not a head start and not a
   capacity cap. It defaults to 2 and it dominates the result: at Wa=64 the
   effect disappears entirely (smoke, `log/gdir_bw_lat/smoke_wa*`).
3. **`--press-op` names the third party's operation. The probe is always a
   read.**

**Known blind spots** are the ones in
`gdir_bw_lat/README.md` —
above all that in `shared` mode the access being measured **stops being a GDir
access**, which is the answer rather than a defect, and must be said that way in
any caption.

### What changed here, and what must not

- The **`interferer` is retired**. Three workers remain — `probe` (what the
  existing code still calls the *victim*), `holder`, `pressure` — and the third
  party *is* the pressure. One switch, `--press-mode unrel|shared`, decides
  whether it walks the probe's own addresses.
- `hi_interf` gains a `redirty` holder mode; `hi_pair` gains the shared shape
  (in-window picker, `rd`/`wr` op, the `press_cover` retire thread) with the
  bitmap in `hi_cover.{h,c}`; the GDir rows keep their own sweep and bitmap in
  `hi_press.{c,h}`.
- **The existing rows must keep behaving byte-for-byte**, and must keep emitting
  CSV schema 2. The new rows emit schema 3. This is not tidiness: the salvage
  that saves the whole `unrel` half of both campaigns is a re-reduction of the
  old `none` cells, and it is only valid while the old construction is intact.
  `make check` gets a regression that pins it.

**A naming trap that has already cost one reading.** In schema 2,
`victim_target_gib_s` / `victim_achieved_gib_s` do **not** hold the measured
party's rate — they hold the *pressure* rung. The evidence is in the data:
`victim_achieved_gib_s` matches `pair_achieved_gib_s` to four decimals in every
`p1_*` row, while the probe's 67 ns p50 corresponds to about 1 GB/s. Schema 3
splits them into `press_*` and `probe_*`. Do not "fix" schema 2 with a blind
rename — it would relabel the pressure rung as the probe's speed.
