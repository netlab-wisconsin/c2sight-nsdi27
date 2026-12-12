# `coh_matrix/` — the 5-axis coherence matrix

[Experiment index](../../../artifact/docs/experiments/README.md) · [Hardware prerequisites](../../../artifact/hardware/README.md)

## What question does this answer

**Which host/device operation pairs generate coherence snoops, and how many?**

One *cell* is one host operation and one device operation, run against the same
cache line, in a controlled order. Sweeping the product of five axes exercises
the host↔device coherence interactions systematically. The primary signal is
the **H2D snoop count** the FPGA actually observes, filtered to the test
buffer's physical-address range. The sweeper predicts that count per cell from
a device-cache lifecycle model, so a protocol or FPGA-path regression shows up
as a prediction mismatch at sweep time.

This is a **counting** experiment, not a timing one. Latency lives in
[`../cacheline_latency/`](../cacheline_latency/).

## How to run it

Two entry points. The sweeper is the normal one.

```bash
# whole sweep (one coh_runner subprocess per cell)
sudo python3 python/experiments/coh_matrix/coh_matrix.py \
     --bdf 0000:bd:00.1 --include host

# one cell, by hand (the BDF is positional; the repeat count is --repeats)
sudo ./bin/coh_runner 0000:bd:00.1 --cell RAR.A.Hc.RD_SHARED.host --repeats 4
```

Both need root: MMIO through sysfs `resourceN`, `/proc/self/pagemap`,
`/dev/cpu/*/msr`, and `mlock`.

Before the first run of a session:

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006          # arm the BAR
sudo wrmsr -p 0 0x2ff0 0 && sudo wrmsr -p 32 0x2ff0 0   # clear a leaked PMON freeze
```

Full running procedure, health gates and re-baselining rules:
[`doc/testing.md`](../../../doc/testing.md).

## Known blind spots

| blind spot | consequence |
|---|---|
| **The CLST ring drops about 50 % of beats** (IP errata p45). | Use the per-beat census in the run directory's `clst_<id>_test_<cell>.log` / `clst_<id>_dealloc_<cell>.log` files, not the raw counter, whenever the exact count matters. Do not expect two beats on the same address to both survive. |
| **CLST is a state-change notification port, not a passive wire tap.** | It is silent on events that change no state — `RdCurr`, an S→S clean hit — and on `ip=I->I` beats when the noise filter is on. A zero is not proof that nothing crossed the link. |
| **State construction here is a second, parallel implementation.** `coh_cell.c` builds its start states independently of [`../cacheline_latency/`](../cacheline_latency/). "The S state" can therefore mean two different things in the two experiments. Merging them is gated on a hardware discriminator — see [`doc/testing.md`](../../../doc/testing.md) Tier 3a. | Do not compare a `coh_matrix` corner against a `cacheline_latency` corner of the same name without checking how each built the state. |
| **The timing fields are un-ramped.** `coh_run_cell` pins the core with a raw `sched_setaffinity` (`--pin-cpu`, default 1). It never ramps the P-state and never disables the hardware prefetchers. | `host_op_ns` and `cell_total_ns` may be measured on a downclocked core: at 800 MHz the ~89-core-cycle timing bracket alone reads 113 ns instead of 22 ns. Treat them as a sanity check, not a latency measurement. Latency belongs to [`../cacheline_latency/`](../cacheline_latency/). |
| **The `CHA` output line is a cumulative snapshot, not a WORK−IDLE net.** | It includes ambient traffic over the whole cell window. It is good for "did the host CHA send the snoop at all", and for the host-side-vs-FPGA-side loss comparison against `CHA_DEALLOC`. It is not per-op attributable. |
| **The test/dealloc split of the snoop count jitters.** | Compare `clst_h2d_combined` against `predicted_clst_h2d_combined`. The per-phase numbers move between buckets depending on `Hc` vs `Hn` and on the test/dealloc-boundary race. |
| **A PA drift warns and continues; it does not fail the cell.** | If the buffer migrates mid-test (AutoNUMA, THP collapse, compaction), the CLST filter is left pointing at the old PA and the dealloc CLFLUSHes target a page the DCOH never cached. Grep the runner log for `PA DRIFT`. `--numa-node N` (the default, node 0) makes it impossible. |
| **`coh_runner` does not yet use `exp_init`.** | It has its own `getopt_long` loop and prints to stdout only. There is no `manifest.json`, so the run's resolved options are not recorded. Conversion is [`doc/testing.md`](../../../doc/testing.md) Tier 3c. |

---

# Reference

Everything below moved here from `doc/host_spec.md` §1–§3 during the four-layer
refactor. It is the detailed guide to the two programs.

## 1. The matrix, end to end

`python/experiments/coh_matrix/coh_matrix.py` sweeps the axes and spawns one
`bin/coh_runner` subprocess per cell. `coh_runner` owns a single cell from
buffer allocation to report.

```
┌──────────────────────────────────────────────────────────────────────┐
│  coh_matrix.py           — matrix sweeper (axes, retries, CSV)        │
│      │  one subprocess per (ordering, direction, host_var, dev_var,    │
│      ▼  origin) cell                                                   │
│  bin/coh_runner          — single-cell driver                          │
│   ├─ coh_alloc(origin, hdm_node, buf_size, numa_node, h) ── scratch buf│
│   ├─ clst_mon_start(filter = PA range of buf) ─ CLST H2D snoop counter │
│   ├─ cha_mon_start()                          ─ CHA PMU sampler        │
│   ├─ for r in 0..repeats: coh_run_cell(buf, line_index = r)            │
│   ├─ coh_buf_clflush_touched()   ── dealloc CLFLUSH burst (drain DCOH) │
│   ├─ coh_buf_readback_touched()  ── verify-from-memory after flush     │
│   ├─ snapshot CLST + CHA dealloc deltas; coh_free(buf)                 │
│   └─ print RESULT/CHA/CLST/DEALLOC_READBACK/SUMMARY                    │
└──────────────────────────────────────────────────────────────────────┘
```

### 1.1 The 5-axis cell name

Every cell is a 5-tuple `ORDERING.DIRECTION.HOST_VAR.DEV_VAR.ORIGIN`, parsed by
both the sweeper and `coh_runner --cell`.

| Axis | Values | Defined in (enum) |
|---|---|---|
| `ORDERING` | `RAR`, `RAW`, `WAR`, `WAW` | `coh_ordering_t` ([`coh_cell.h`](../../../include/experiments/coh_matrix/coh_cell.h)) |
| `DIRECTION` | `A` (host op first), `B` (device op first) | `coh_direction_t` |
| `HOST_VAR` | `Hc` (cacheable), `Hn` (non-cacheable) | `coh_host_var_t` |
| `DEV_VAR` | `RD_NC`, `RD_SHARED`, `RD_OWNED`, `WR_NC`, `WR_OWNED`, `WR_NC_PUSH` | `coh_dev_var_t` |
| `ORIGIN` | `host` (host DRAM), `hdm` (device HDM) | `coh_origin_t` |

Ordering uses the "X after Y" convention. `RAW` = read-after-write, so op 1 is
a write and op 2 is a read. `DIR_A` makes the host run op 1; `DIR_B` makes the
device run op 1. `coh_run_cell()` rejects any cell whose `DEV_VAR` read/write
direction does not match what ordering + direction implies for the device side.

The device-hint mapping is in `coh_cell.h`: `RD_NC` = RdCurr, `RD_SHARED` =
RdShared, `RD_OWNED` = RdOwn, `WR_NC` = WOWrInvF, `WR_OWNED` = RdOwnNoData,
`WR_NC_PUSH` = ItoMWr.

---

## 2. `bin/coh_runner` — the single-cell driver

Source: [`coh_runner.c`](coh_runner.c) plus
[`coh_cell.c`](coh_cell.c) / [`coh_cell.h`](../../../include/experiments/coh_matrix/coh_cell.h).

One process owns the whole cell, so the test buffer's PA, the CLST filter, the
CHA sampler and the FPGA driver all share one address space.

### 2.1 `main()` flow

1. Parse `<BDF>`, the required `--cell ORD.DIR.HV.DV.ORIG`, and the per-cell
   flags (below). Validate `--buf-size`.
2. `check_pcie_command()` → `tgen_open()` → `avmm_check_version()` →
   `host_timer_calibrate()`. `hdm_discover()` runs when `origin=hdm` and no
   `--hdm-node` was given.
3. `coh_alloc(origin, hdm_node, buf_size, numa_node, h)` — the scratch buffer.
4. `clst_mon_start()` with the buffer PA as the filter (or `(0,0)` under
   `--no-clst-filter`); `cha_mon_start()`; sleep `--trigger-delay-ms`.
5. For `r` in `0..repeats-1`: `coh_run_cell(spec, buf, line_index=r)`, read the
   CLST delta, print a `RESULT` line, sleep `--repeat-gap-ms` — *including
   after the last repeat*, so in-flight beats settle into the test bucket.
6. Snapshot CHA totals (the test/dealloc boundary) and CLST totals.
7. **Dealloc phase**: swap the CLST beat log to the dealloc file →
   `coh_buf_clflush_touched()` (one spaced CLFLUSH per touched line, draining
   the DCOH) → sleep `--dealloc-settle-ms` → `coh_buf_readback_touched()`
   (loads that now necessarily miss to memory / HDM) → second CLST + CHA
   snapshot → stop monitors → `coh_free(buf)`.
8. Print `CHA`, `CHA_DEALLOC`, `CLST`, `CLST_DEALLOC`, `CLST_DEALLOC_FLUSH`,
   `CLST_DEALLOC_RB`, `DEALLOC_READBACK` and `SUMMARY`.

Exit code: `0` on PASS, `1` on a setup or usage error, `2` if any repeat failed.

### 2.2 Flags

`--cell` (required), `--repeats`, `--repeat-gap-ms`, `--trigger-delay-ms`,
`--dealloc-settle-ms`, `--dealloc-flush-gap-us`, `--inter-op-delay-us`,
`--buf-size` / `--buf-lines`, `--numa-node`, `--pin-numa`, `--pin-cpu`,
`--hdm-node`, `--no-clst-filter`, `--cha-interval-ms`, `--cha-core-0`,
`--cha-core-1`, `--clst-beat-log-test`, `--clst-beat-log-dealloc`,
`--cha-row-log`, and the four trace flags in §4.

### 2.3 Output format

Parsed by the sweeper. One `RESULT` line per repeat:

```
RESULT cell=… repeat=… page=… phys=0x… host_op_ns=… dev_op_ns=…
       dev_op_cycles=… cell_total_ns=… tgen=… rc=PASS|FAIL clst_h2d=…
```

`page` is a historical alias for the line index `r mod n_lines`.

Then one `CHA` and one `CHA_DEALLOC` line per active socket, then `CLST`,
`CLST_DEALLOC`, `CLST_DEALLOC_FLUSH`, `CLST_DEALLOC_RB`, then

```
DEALLOC_READBACK cell=… lines=… total_ns=… values=…
SUMMARY cell=… repeats=… pass=… fail=… clst_h2d_total=… clst_h2d_dealloc_total=…
```

`CHA` is the cumulative test/dealloc-boundary snapshot. `CHA_DEALLOC` is the
delta across the dealloc burst — the CHA monitor runs continuously, with no
stop/restart gap — which is what lets you tell host/CHA-side snoop loss from
FPGA/IP-side loss. `CLST_DEALLOC_FLUSH` and `CLST_DEALLOC_RB` split the dealloc
bucket into the CLFLUSH burst and the readback; the sweeper ignores them.

### 2.4 `coh_cell` — buffer and per-repeat primitive

- **`coh_alloc(origin, hdm_node, buf_size, numa_node, h)`** — allocate the test
  buffer. The OS-level allocation is **always one 4 KiB page**, so the test PA
  range never straddles a page; the test window is the first `buf_size` bytes
  (64..4096, 64-aligned).
  - *Host origin*: `aligned_alloc` + `memset(0)` + `madvise(MADV_NOHUGEPAGE)`
    (defeats a THP collapse that would reassign the PFN) + `mbind(MPOL_BIND |
    MPOL_MF_MOVE | MPOL_MF_STRICT, numa_node)` when `numa_node >= 0` (on by
    default, node 0; this is what keeps the PA stable against AutoNUMA) +
    `mlock` + CLFLUSH of every line.
  - *HDM origin*: `numa_alloc_onnode` + `hdm_verify_page()`. No mbind is needed
    — the HDM node is CPU-less and immune to AutoNUMA. `h` is required here so
    `coh_alloc` can issue "flush single DCOH cache line" extended ops: the same
    HDM PFN is recycled across cells, and a device-cache eviction emits no D2H,
    so stale DCOH state would otherwise survive invisibly.
  - `coh_buf_phys()` returns the base PA — the `(filter_addr, filter_size)`
    pair handed to the CLST monitor.
- **`coh_run_cell(h, spec, buf, line_index, out)`** — drive one
  `(host_op, device_op)` pair. Validates the spec (dev_var R/W must match
  ordering + direction, else `-1`), pins the CPU when `spec->pin_cpu >= 0`
  (a raw `sched_setaffinity` — no P-state ramp), resolves the line's PA and
  checks it against what `coh_alloc` captured (**warns on drift and continues**
  at the new PA — it does not fail), opens a best-effort perf-counter group
  (`plat_perf`), brackets a cell-total TSC timer, runs the two ops in `DIR_A` /
  `DIR_B` order with `usleep(inter_op_delay_us)` between them, and fills the
  result struct.
- **`coh_buf_clflush_touched(buf, n_repeats, flush_gap_us)`** — the dealloc
  burst: one CLFLUSH per touched line over `min(n_repeats, n_lines)` lines,
  with `mfence` + `usleep` between each. The spacing matters: back-to-back
  CLFLUSHes on adjacent 64 B lines get coalesced by the FPGA/IP into 128 B
  sector snoops, and half the expected beats disappear.
- **`coh_buf_readback_touched(buf, n_repeats, …)`** — one
  `host_load_cacheable()` per touched line after the flush burst. Every line is
  Invalid everywhere at that point, so these reads hit memory / HDM and reveal
  what the test persisted.

Each repeat `r` lands on cacheline `r mod n_lines` (`n_lines = buf_size / 64`).
A small `--buf-size` re-warms the same lines; `--buf-size = 64 * repeats` gives
each repeat its own line, capped at 64 lines (one page).

---

## 3. `coh_matrix.py` — the sweeper

Source: [`python/experiments/coh_matrix/coh_matrix.py`](../../../python/experiments/coh_matrix/coh_matrix.py).

### 3.1 What it is, and is not

A pure **driver** around `bin/coh_runner`. It enumerates cells, builds the
right `coh_runner` command line per cell, runs it as a `sudo` subprocess,
parses the machine-readable stdout, retries on failure with a reset between
attempts, and writes CSV. It does **no** MMIO, allocation or FPGA work of its
own. All of that lives in the C runner so the buffer's PA, the CLST filter, the
CHA sampler and the FPGA driver share one address space.

### 3.2 Run lifecycle (`main` → `_run_sweep`)

1. Require `euid == 0` — the subprocesses need root.
2. Create `log/coh_matrix_<tag>_<ts>/`, where `tag` is the `--include` origins
   joined by `_`. Tee all stdout and stderr into `coh_matrix.log` inside it.
   Under `sudo`, the run directory is `chown`ed back to `$SUDO_UID` both
   up-front and in a `finally`, so partial state and Ctrl-C are covered.
3. Build the cell list with `build_matrix(args)` (§3.3); apply `--limit`.
4. Print a full parameter dump.
5. For each cell `i`:
   1. `run_cell()` → `sudo bin/coh_runner <BDF> --cell <name> <flags…>` with a
      computed timeout. Raw stdout is archived to `runner_<id>-<cell>.log`.
   2. `parse_runner_output()` extracts `RESULT` / `DEALLOC_READBACK` / `CHA` /
      `CHA_DEALLOC` / `CLST` / `CLST_DEALLOC` / `SUMMARY` (§3.5).
   3. PASS iff `rc == 0` **and** `SUMMARY.fail == 0`. Otherwise mark `HANG` and
      retry up to `--per-cell-retries` times; each retry is preceded by
      `issue_reset()` → `sudo bin/tgen_test <BDF> --reset-only`. A retry that
      passes is recorded as `RECOVERED`.
   4. After `--max-consecutive-hang` cells `HANG` in a row, abort the sweep.
      The remaining cells are written as `SKIPPED` — only a power cycle clears
      a deep IP wedge.
   5. Append one row via `make_row()`.
6. `write_csv()` the full `coh_matrix.csv` and the `*_slim.csv` digest, then
   print a terminal summary table with status tallies.

### 3.3 Matrix construction

- `build_matrix(args)`: if `--cell` / `--cells` was given, it flattens the
  comma-separated and repeated values and yields each, validating that it has 5
  dotted fields. Otherwise it iterates
  `orderings × directions × host_vars × (dev_writes or dev_reads) × origins`.
- `device_runs_write(ordering, direction)` decides which pool the device
  variant comes from. Op 1 is a write for `RAW` / `WAW`; op 2 is a write for
  `WAR` / `WAW`. `DIR_A` → the device runs op 2; `DIR_B` → the device runs op 1.

### 3.4 CLI flags

**Axis selectors.** `--orderings`, `--directions`, `--host-vars`,
`--dev-reads` and `--dev-writes` each take a comma-separated subset and default
to the full set. `--include` picks the origins and defaults to **`host`** only —
pass `host,hdm` for both. `--cell` / `--cells` names explicit cells instead and
bypasses the product; `--limit N` truncates the list.

**Forwarded to `coh_runner`:**

| Python flag | `coh_runner` flag | Default |
|---|---|---|
| `--bdf` | positional `<bdf>` | `0000:bd:00.1` |
| `--repeats N` | `--repeats N` | 4 |
| `--repeat-gap-ms N` | `--repeat-gap-ms N` | 1000 |
| `--trigger-delay-ms N` | `--trigger-delay-ms N` | 1500 |
| `--cha-interval-ms N` | `--cha-interval-ms N` | 500 |
| `--dealloc-settle-ms N` | `--dealloc-settle-ms N` | 1000 |
| `--dealloc-flush-gap-us N` | `--dealloc-flush-gap-us N` | 1000 |
| `--inter-op-delay-us N` | `--inter-op-delay-us N` | 100000 (0.1 s) |
| `--buf-size BYTES` | `--buf-size BYTES` | 4096 |
| `--buf-lines N` | resolved to `--buf-size N*64` | — |
| `--numa-node N` | `--numa-node N` | 0 |
| `--pin-cpu N` | `--pin-cpu N` | 1 |
| `--no-clst-filter` | `--no-clst-filter` | off |
| `--pin-numa` | no-op (back-compat; the bind is on by default) | — |
| `--trace` | `--unified-trace-log <run_dir>/trace_<id>_<cell>.csv` | off |
| `--hdm-filter-addr A` | `--hdm-filter-addr A` (implies `--trace`) | unset |
| `--hdm-filter-lines N` | `--hdm-filter-lines N` (implies `--trace`) | 0 |

`--buf-size` must be a multiple of 64 in `[64, 4096]`, validated in
`parse_args`; `--buf-size` wins over `--buf-lines`. The beat-log and row-log
paths are constructed per cell and passed as `--clst-beat-log-test`,
`--clst-beat-log-dealloc` and `--cha-row-log`.

**Sweep-only (Python side):**

| Flag | Behaviour | Default |
|---|---|---|
| `--per-cell-retries N` | retries, each preceded by a reset, before `HANG` | 3 |
| `--max-consecutive-hang N` | sweep-abort threshold | 5 |
| `--csv PATH` | override the CSV output path | run dir |
| `--log-dir DIR` | parent of `coh_matrix_<tag>_<ts>/` | `log` |
| `--bin-dir DIR` | where to find `coh_runner` / `tgen_test` | `bin` |
| `-v`, `--verbose` | echo each runner invocation | off |

### 3.5 Output parsing

`parse_runner_output(text)` matches each line against a set of compiled regexes
(`RE_RESULT`, `RE_DEALLOC_READBACK`, `RE_CHA_DEALLOC` / `RE_CHA`,
`RE_CLST_DEALLOC` / `RE_CLST`, `RE_SUMMARY`) and returns a dict with the keys
`repeats[]`, `dealloc_readback`, `cha`, `cha_dealloc`, `clst`, `clst_dealloc`,
`summary`. The `_DEALLOC` variants are tested **before** their prefixes (`CHA`,
`CLST`) so the more specific line matches first.

### 3.6 CSV columns

`coh_matrix.csv` (`CSV_COLUMNS`) carries, per cell:

- `id`;
- the cell tuple: `cell`, `ordering`, `direction`, `host_var`, `dev_var`,
  `origin`;
- `status`, `repeats_pass`, `repeats_fail`;
- per-repeat averages: `host_op_ns_avg`, `dev_op_ns_avg`, `dev_op_cycles_avg`,
  `cell_total_ns_avg`;
- the dealloc readback: `dealloc_readback_ns`, `dealloc_readback_values`;
- `phys_first`;
- the CHA test-phase and dealloc-delta counters per socket:
  `cha_{snp,dir,miss}[_dealloc]_s{0,1}`;
- the test-phase prediction and measurement: `predicted_clst_h2d`,
  `clst_h2d_total`, `clst_axis{td,th}{0,1}`;
- the dealloc-phase prediction and measurement: `predicted_clst_h2d_dealloc`,
  `clst_h2d_dealloc_total`, `clst_dealloc_axis…`;
- the phase-independent **combined** prediction and measurement:
  `predicted_clst_h2d_combined`, `clst_h2d_combined` (= test + dealloc);
- `elapsed_s`.

A sibling **slim** CSV (`*_slim.csv`, `CSV_SLIM_COLUMNS`) repeats the same rows
with just `id, cell, phys_first, clst_h2d_total, clst_h2d_dealloc_total,
clst_h2d_combined, predicted_clst_h2d_combined` — the snoop-count digest you
usually scan first.

### 3.7 The predicted snoop-count model

The sweeper predicts how many H2D snoops the CLST filter *should* see, so an
FPGA-path regression is visible at sweep time. The model is the **device-cache
lifecycle**, not the older "count a host SnpInv" heuristic — see the long
`NOTE (2026-05-29)` comment in the script for why the old model under-predicted
on HDM and on host reads of device-owned lines.

Helpers:

- `_DEV_ALLOC_STATE` — the DCOH end state of an *allocating* device op, before
  any host op touches it: `RD_SHARED → S`, `RD_OWNED → E`, `WR_OWNED → M`. The
  non-allocating variants (`RD_NC` = RdCurr, `WR_NC` = WOWrInvF, `WR_NC_PUSH` =
  ItoMWr) are absent, so they predict 0.
- `_host_op_is_write(cell)` — is the host's op a write? The ordering string is
  `"{op2}A{op1}"`. `DIR_A` → the host runs op 1 (`ordering[2]`); `DIR_B` → the
  host runs op 2 (`ordering[0]`).

`predict_clst_h2d` (**test** phase, × repeats):

- non-allocating device op → `0`;
- `DIR_A` → `0` — the host op precedes the device's allocation, so there is
  nothing to snoop;
- `DIR_B`, host op is a write → `repeats` (a store or MOVNTI invalidates the
  device copy);
- `DIR_B`, host **cacheable** read (`Hc`): device `S` → `0` for `host` origin
  (S + S coexist, no snoop), `repeats` for `hdm`; device `E` / `M` → `repeats`
  (E→S downgrade or M→I invalidate);
- `DIR_B`, host **non-cacheable** read (`Hn` = load + clflush): device `M` on
  `hdm` → `2 * repeats` (the load drives M→I, then the clflush invalidates the
  Shared copy the DCOH re-allocates while servicing the read of its own HDM);
  otherwise `repeats`.

`predict_clst_h2d_dealloc` (**dealloc** phase, × repeats — one CLFLUSH per
touched line, counted iff the device still holds a copy at cleanup):

- non-allocating device op → `0`;
- `DIR_A` → `repeats` (the device caches *after* the host op and retains the
  line to cleanup);
- `DIR_B`, host write or `Hn` load_nc → `0` (already invalidated in-test);
- `DIR_B`, `Hc` read, device `S` / `E` → `repeats` (the device retains S);
- `DIR_B`, `Hc` read, device `M` → `0` for `host` (the host read already
  invalidated it), `repeats` for `hdm` (the DCOH re-allocates its own line in
  S, which the cleanup CLFLUSH then invalidates).

`predict_clst_h2d_combined` = test + dealloc. Because the *split* between the
two buckets jitters — when a CLFLUSH or invalidation lands depends on `Hc` vs
`Hn` and on the test/dealloc-boundary race — the **combined** number is the
stable one to compare against `clst_h2d_combined`.

### 3.8 Worked example

```bash
sudo python3 python/experiments/coh_matrix/coh_matrix.py \
    --bdf 0000:bd:00.1 --include host \
    --orderings WAW --directions B --host-vars Hc \
    --dev-writes WR_OWNED --repeats 4 --buf-lines 4
```

Sweeps the single cell `WAW.B.Hc.WR_OWNED.host` four times on a 4-line (256 B)
buffer. Per repeat the line walks `0,1,2,3`, and the CLST filter is set to that
256 B PA range.

Under the model this is `DIR_B` + a host write (`Hc` store on `WR_OWNED` →
device `M`): test = `repeats` = 4, dealloc = 0, combined = 4. Compare against
`clst_h2d_total` / `clst_h2d_dealloc_total` / `clst_h2d_combined` in the
resulting CSV.

---

## 4. The unified event trace

`coh_runner --trace` extends the single `clst_mon` poll thread to also drain
the HDM monitor (BAR offset `0x0300`) and the TGEN trace (`0x02C8`) frames, and
to mirror every CLST beat into one timestamp-sorted event trace per cell. The
merged trace reads as the per-op causal chain:

```
TGEN issue → CLST state change → HDM DRAM access → TGEN complete
```

Tracing is **off by default**, so a run without `--trace` prints byte-for-byte
what it printed before and the sweeper's parsing is unaffected.

| flag | effect |
|---|---|
| `--trace` | enable HDM + TGEN-trace polling and CLST mirroring |
| `--unified-trace-log <path>` | write the merged CSV to `<path>` (implies `--trace`; keep it under `log/`) |
| `--hdm-filter-addr <byte>` | HDM filter window start — a **device-offset** address, not the PA |
| `--hdm-filter-lines N` | HDM filter window length in lines (`0` = off; implies `--trace`) |

The HDM filter window is in HDM device-offset space, not the CXL PA. The host
cannot derive it from the PA (the HDM-AXI address is post-interleave), so
discover it empirically from an unfiltered run.

Output CSV, one line per event:

```
ts_cycles,ts_ns,source,sub,dir,addr,detail,seq
```

`ts_ns = ts_cycles / 0.4` (the FPGA app clock is 400 MHz). `source` is `CLST`,
`HDM` or `TGEN`. `detail` is the source-specific decode, for example CLST
`ip=I->S host=S->S src=dev`, HDM `AR` or `R resp=0`, TGEN
`issue dir=R hint=0x2 target_hdm=1 bypass=0`.

Where the decoding lives:

| file | role |
|---|---|
| [`include/device/hdm_monitor.h`](../../../include/device/hdm_monitor.h) | HDM frame offsets + `hdm_decode()` (mirrors `hdm_monitor_pkg.sv`) |
| [`include/device/traffic_generator.h`](../../../include/device/traffic_generator.h) (tail) | `TGEN_TRACE_*` offsets + `tgen_trace_decode()` |
| [`include/device/clst_trace.h`](../../../include/device/clst_trace.h) | the unified `trace_evt_t` + the `(ts, source, seq)` comparator |
| [`src/device/clst_mon.c`](../../device/clst_mon.c) | drains all three frames into one buffer; `clst_mon_dump_trace()` |
| [`tests/unit/trace_decode_test.c`](../../../tests/unit/trace_decode_test.c) | unit test pinning the exact bit layout against the RTL packs |

The host register headers are hand-mirrored from the RTL `*_pkg.sv` files —
there is no codegen. `trace_decode_test` is what catches a drift between the
host decode and the FPGA pack. The 48-bit shared timer is TSC-calibratable with
`bin/pld_clock_calib`.

---

## Related

- Architecture and the layer rule: [`src/README.md`](../../README.md)
- Running, gating and re-baselining: [`doc/testing.md`](../../../doc/testing.md)
- Host-side reference: [`doc/host_spec.md`](../../../doc/host_spec.md)
- FPGA-side register contract: [`doc/fpga_spec.md`](../../../doc/fpga_spec.md)
