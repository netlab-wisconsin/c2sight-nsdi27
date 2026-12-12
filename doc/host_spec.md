# Host-Side Spec

Reference for the **host side** of the CXL cache-coherence test stack: the four
code layers, what each module owns, and the four contracts every experiment
follows.

This document is the **reference**. Three companions own the other jobs, and
this one does not repeat them:

| You want… | Read |
|---|---|
| Why the layers exist and how to add code | [`../src/README.md`](../src/README.md) |
| How to run things, and how to re-baseline | [testing.md](testing.md) |
| What the platform *is* | [design_spec.md](design_spec.md) |
| BAR offsets, AVMM register fields, AXI/FSM semantics | [fpga_spec.md](fpga_spec.md) |
| How to build the host binaries | [build.md](build.md) |

The layer map, in one block:

```
   L3   experiments/   one directory per investigation      <- the science
        tools/         operating and diagnostic entry points
   ---------------------------------------------------------------------
   L2   coherence/     this project's experiment vocabulary
   ---------------------------------------------------------------------
   L1   device/        the FPGA and the CXL link
   ---------------------------------------------------------------------
   L0   platform/      the host machine
```

**A layer may only use layers below it.**

**Socket naming.** `s0` / `s1` are machine-readable and never change: CLI flags,
CSV columns, corner strings, C and Python identifiers, and anything printed to
stdout. `RS` / `LS` are display names for prose and charts only. RS is the
remote socket (socket 0). LS is the local socket (socket 1, the one the CXL
device attaches to).

**This document lists modules, not files.** The headers are heavily commented,
and several of them encode a fact that cost a day; read the header for the
function-level detail. A per-file list in a doc goes stale — that is why the
previous version of this document was rewritten.

---

## 1. `platform/` (L0) — the host machine

Everything about this x86 box, carrying no experiment semantics. No module here
knows what a "corner" or a "cell" is, and none of them touches the FPGA.

Headers: `include/platform/`. Sources: `src/platform/`.

| module | responsibility | key constraint |
|---|---|---|
| [`plat_timer`](../include/platform/plat_timer.h) | TSC calibration, `host_tsc_begin/end`, ticks → ns | must be calibrated **before** anything ramps a core. An uncalibrated TSC makes `host_tsc_to_ns()` return 0, which silently satisfies the ramp's exit condition |
| [`plat_ops`](../include/platform/plat_ops.h) | the four timed host cache-line primitives: cacheable load and store, non-temporal store, load + clflush | the caller must already be pinned to one CPU |
| [`plat_stats`](../include/platform/plat_stats.h) | `plat_dist_t` = min / p25 / p50 / p75 / max / mean / n | nearest-rank percentiles, so `p50` reproduces the pre-refactor `sorted[n/2]` exactly. Copies first — the caller's array is never sorted in place |
| [`plat_cpu`](../include/platform/plat_cpu.h) | topology, affinity, cpufreq pin, the P-state **ramp**, HW-prefetcher control | `plat_cpu_pin_and_ramp()` is the entry point for **any thread that is timed, or that holds a line**. An un-ramped holder answers *snoops* at DRAM class, so the error shows up in a different thread's number |
| [`plat_mem`](../include/platform/plat_mem.h) | the only test-buffer allocator: mmap, NUMA bind, prefault, `mlock`, node verify, VA→PA | **the `page` argument has no default.** A failed hugepage request is an **error**, never a silent fall back to 4 KiB |
| [`plat_msr`](../include/platform/plat_msr.h) | raw `/dev/cpu/N/msr` access plus the PMON register layout and encodings | the encodings here are authoritative, not the vendor manual's |
| [`plat_pmon_cha`](../include/platform/plat_pmon_cha.h) | the one CHA uncore-PMU implementation: open, program, shutter, snap, delta, sum | `plat_cha_delta()` **already masks to 48 bits and clamps** negatives. Do not mask again, and never subtract two raw CHA reads yourself |
| [`plat_pmon_sampler`](../include/platform/plat_pmon_sampler.h) | the free-running CHA sampler: a background thread on its own clock, totalling as it goes | answers a **different question** from `plat_pmon_cha` — a timeline for a region that is not yours to bracket (a whole `coh_matrix` cell), versus a window you open and close. One sampler per machine |
| [`plat_perf`](../include/platform/plat_perf.h) | `perf_event_open` wrapper: L1d / LL / NODE × read/write × access/miss around a bracket | core-side counters, not the uncore CHA ones. A tiny bracket gives noisy counts |
| [`plat_cli`](../include/platform/plat_cli.h) | the declarative option table | rejects an unknown option instead of ignoring it, checks every conversion, and never uses `atoi`. The table is walkable at runtime, which is what lets the manifest record resolved values |
| [`plat_report`](../include/platform/plat_report.h) | the run-artifact contract (§6.1) | `plat_report_say()` writes stdout **verbatim** — no prefix, no added newline — so a ported tool's stdout stays byte-identical and existing Python parsers keep working |
| [`plat_preflight`](../include/platform/plat_preflight.h) | root / MSR / PCIe COMMAND / PMON-freeze checks, recorded into the manifest (§6.2) | it **clears** a leaked PMON freeze bit rather than failing the run, and records that it found one |
| [`plat_log`](../include/platform/plat_log.h) | `DEBUG` / `DEBUGn(level, …)`, gated by `DEBUG_EFFORT` | **stderr only.** stdout is a machine-readable surface; a debug line landing there corrupts a run |

Two of these encode a mistake this project actually made:

- `plat_mem`'s mandatory `page` argument exists because sizing a working set by
  shrinking the allocation forces 4 KiB pages below 2 MiB. That is how the DCOH
  host cache was reported as 128 KiB when it is 256 KiB — a conflict knee, not a
  capacity knee.
- `plat_cpu`'s combined pin-and-ramp exists because pinning without ramping
  leaves a core near 800 MHz, where the fixed ~89-core-cycle timing bracket
  reads 113 ns instead of 22 ns. The number still looks plausible.

---

## 2. `device/` (L1) — the FPGA and the CXL link

Everything that talks to the device. No module here reads a NUMA node or knows
what an experiment is measuring.

Headers: `include/device/`. Sources: `src/device/`.

| module | responsibility | key constraint |
|---|---|---|
| [`avmm`](../include/device/avmm.h) | BAR mmap and PCIe config-space access, plus the `rd*` / `wr*` MMIO accessors | **64-bit MMIO only** for traffic-generator and CLST registers. A 32-bit access to a 4-byte-offset address makes the PCIe-to-AVMM bridge set `byteenable=0xF0`: status bits read back 0 and control writes are silently dropped. The rule is stated where the accessors are declared |
| [`traffic_generator`](../include/device/traffic_generator.h) | the device-side actor: single-beat 64 B reads and writes with a 4-bit coherence hint; the completion poll; the reset ladder; device bias, active-set pressure and the BSTAT counter file (below) | the **`target_hdm` bit (`TGEN_CACHE_HINT[6]`) is mandatory** for any PA inside the device HDM range. Misdriving `a{r,w}user[5]` wedges the DCOH MSHR, and only a **power cycle** recovers it — not a CXL reset, not FLR, not sysfs remove + rescan. A second, quieter trap now shares that register bank: `TGEN_MODE[3]`, `TGEN_RATE` and `TGEN_PRESSURE_OPS` are all sticky and survive `tgen_reset()`, so a leaked pressure bit or rate cap breaks the *next* run rather than this one |
| [`clst_mon`](../include/device/clst_mon.h) | the device-side observer, threaded: polls all four AXI-stream channels for the life of a test, applies the PA filter, counts H2D snoops, writes per-beat logs | **one monitor per process.** The underlying counters in `clst_monitor_host.c` are static globals. Two processes driving the device at once have wedged it past every software recovery path |
| [`clst_monitor_host`](../include/device/clst_monitor_host.h) | the low-level CLST driver: the per-channel BAR2 register map at `0x100 + 0x40*channel`, beat decode, the global RESET/START/STOP broadcast, the ingress filter | 64-bit MMIO only. The broadcast is what gives all four channels one shared `t=0` |
| [`hdm_discover`](../include/device/hdm_discover.h) | find the CPU-less HDM NUMA node, allocate on it, and **verify** each page landed there | `numa_alloc_onnode` only *requests* placement. Without `hdm_verify_page()`, a spill to a fallback node reads as HDM and is not |
| [`compliance_test_algo1a`](../include/device/compliance_test_algo1a.h) | the vendor CXL compliance "Algorithm 1a" sequence against the CAFU | uses PF0 BAR0, not BAR2 |
| [`cafu_cfg.h`](../include/device/cafu_cfg.h) · [`clst_trace.h`](../include/device/clst_trace.h) · [`hdm_monitor.h`](../include/device/hdm_monitor.h) | header-only: the CAFU register map, the unified trace event record, the HDM-monitor frame layout | `hdm_monitor.h` and the `TGEN_TRACE_*` block are **hand-mirrored** from the RTL `*_pkg.sv`. There is no codegen; `tests/unit/trace_decode_test.c` is what catches a drift |

Before any of this works, the BAR must be armed:

```bash
sudo setpci -s 0000:bd:00.1 COMMAND=0x006
```

A PCIe reset clears it back to 0, so it re-breaks on its own, and so does
**reprogramming the FPGA** — after which every 64-bit MMIO read returns
`0xFFFF_FFFF_FFFF_FFFF` rather than 0, which reads as a dead device.
`plat_preflight()` checks the register and records the raw value in the run
manifest.

### Device bias, active-set pressure, and BSTAT

Three things the bitstream loaded on 2026-08-13
(`TIMESTAMP = 64'h2026_0813_0359`) added, and that the L1 driver now mirrors.
What follows is the **contract** — which duty belongs to the host, which number
a row is allowed to publish, which trap is silent. The function-level detail is
in [`traffic_generator.h`](../include/device/traffic_generator.h), which is
where the register semantics live and where an edit has to stay in step with
`traffic_generator_pkg.sv`.

**Evidence level.** The register semantics below are official documentation —
[fpga_spec.md](fpga_spec.md) §4.5 and §4.10–§4.12, plus the RTL package the
header is hand-synced against. **Nothing here is a measurement.** None of it
has run on the FPGA yet: the RTL half is simulated and mutation-tested only,
and the hardware bring-up ladder
(specs/done/2026-08-13-tgen-devbias-pressure-host-impl-plan.md
§7) is open. Treat every mechanism named here as untested silicon.

#### Device bias — `tgen_config_t.d2h_bypass`

`d2h_bypass = 1` sets `TGEN_CACHE_HINT[7]`, which the RTL forwards to
`a{r,w}user[4]` (D2HReq control): the device resolves coherence locally instead
of asking the host. Before this bitstream the bit was hard-wired to 0, so every
result in `results/` is a **Host Bias** result.

The hint word is now packed in exactly one place, `tgen_pack_hint_reg()`. The
two call sites (`tgen_run_timed()` and `tgen_write_cfg_regs()`) used to build it
independently, both masking `& 0xFu`, which silently dropped everything above
bit 3 — the bug that made bit 7 unreachable.

Two duties are the **host's**, and neither is verifiable from the host side:

1. **HDM PAs only, and the RTL does not check.** Unlike `target_hdm`, a wrong
   `d2h_bypass` wedges nothing, so there is nothing for the hardware to protect
   and it protects nothing. Set bit 7 only on a PA already *proven* to lie
   inside the device HDM window — the same `--allow-device-hdm` range proof that
   gates `target_hdm=1` — and set both bits together.
2. **Flush afterwards, not beforehand.** Device-bias lines left valid or dirty
   in the DCOH can corrupt HDM coherency when the host next touches that range
   (Intel R-Tile CXL IP User Guide §2.2.2.3, p20). `tgen_ext_flush_dev()` must
   run at the **end** of every device-bias run. The existing `cold_hdm` setup
   flush (`bw_host.c:948`) does not cover this: it cleans *before* a cell, and
   the residue is created by the timed run itself.

Proof that the mode engaged is the device's own trace beat —
`tgen_evt_t.d2h_bypass`, packed at trace bit `[60]`, already unpacked by
`tgen_trace_decode()` and printed as `bypass=` in the TGEN detail field (§7).
**A latency delta is not proof.**

The consumer is **`bw_run --device-bias`**. Three refusals gate it, all hard
errors decided before any register write, because a `--device-bias` run that
quietly degrades into a host-bias run produces a number labelled with a mode it
never used:

- `--actor host` — bit 7 is an AXI user bit, so a host actor has no way to drive
  it;
- a non-HDM `--target` — `a{r,w}user[4]` has no meaning outside the HDM range;
- no `--allow-device-hdm` — the flag **rides the same PA proof** that derives
  `target_hdm`, so without that proof it is refused rather than downgraded.

`bw_dev_stream()` adds two more from the config alone: bit 7 without bit 6, and
bit 7 under `TGEN_MODE_PRESSURE` (which the RTL refuses too — the host just says
so first, in words). The post-run `tgen_ext_flush_dev()` fires from the normal
path *and* from the `out:` unwind, and is keyed on the **typed** flag rather than
the resolved bit, so a cell that died before the bit was even derived — the cell
least likely to have left a clean device — is still cleaned.

##### The host-memory twin — `host_flush_post`

The same hazard exists on **host memory**, without device bias anywhere near
it, and `bw_run` has flushed for it since 2026-09-02 (design spec
`2026-09-02-wr-saturation-ds.zh.md`
§10). Three device hints **allocate in the DCOH host cache**: a `shared` or
`owned` read fills it in S / E-M, and the `owned` **write** (`RdOwnNoData`)
leaves the line there *Modified*. `nc` and `nc_push` allocate nothing.

The table is one inline function, `bw_hint_allocates()` in
[`include/bandwidth/bw_hint.h`](../include/bandwidth/bw_hint.h), so `bw_run`
and its unit test (`tests/unit/bw_hint_test.c`) cannot drift apart. On an
allocating hint, `post_run_host_flush()` issues `tgen_ext_flush_host()` from
both cleanup paths, exactly like its device-cache twin.

Why it matters for host memory: the `host_dirty_split` / `host_dirty_shard`
setups do **not** flush the DCOH (only `cold` / `cold_hdm` do), so without the
post-run flush up to the DCOH's 256 KiB of Modified lines outlive the window's
`free()`, and a recycled page then carries a device-held copy.

Every device row records the outcome as `host_flush_post=ok|FAIL|skipped`
(`skipped` = the hint allocates nothing, which is the common case), plus
`host_flush_post_status=` on a failure. That key is a **contract**:
`python/experiments/wr_saturation/run_wr_saturation.py` greps the `bw_run`
binary for it and refuses to launch an `owned` cell without it, and the design
spec's `G_FLUSH` gate invalidates any `owned` cell whose row does not read
`ok`.

#### Active-set pressure — `TGEN_MODE[3]`

With `TGEN_MODE_PRESSURE` set, `TGEN_TIMES` stops being an op count and becomes
the **active-set size**: the engine reads `base + i*stride` for `i` in
`[0, TIMES-1]` and wraps instead of stopping. The op count moves to the new
`TGEN_PRESSURE_OPS` register at BAR `0x0260`. The mode is read-only,
host-attached, single-active-set; the RTL refuses anything else before issuing
an AR.

| shape | `PRESSURE_OPS` | API | terminus |
|---|---|---|---|
| manual | `0` | `tgen_pressure_start()` / `tgen_pressure_stop()` | `TGEN_STATUS_STOPPED` — the **expected** end, and a success for this shape |
| finite | `> 0` | `tgen_active_bw_run()` | `TGEN_STATUS_SUCCESS`, with the ordinary task counters all valid |

`tgen_wait_batch()` returns −1 on a stop **by design**, so the manual path
checks the status rather than that return code; `tgen_pressure_stop()` returns 0
for `STOPPED`.

**The duration ceiling is a host rule the RTL cannot enforce, and it is
declared up front.** `req_counter`, `resp_counter` and `task_cycle_counter` are
32-bit and wrap at ~10.7 s at the 400 MHz / 400 Mops/s structural ceiling —
silently, because a wrapped counter is not distinguishable from a small one.
`TGEN_PRESSURE_MAX_MS` (5000) is half of that, and it is the maximum a run may
*declare*: the run's own ceiling is `tgen_pressure_cfg_t.max_ms`, a required
field that `tgen_pressure_validate()` refuses when it is 0 or above the maximum.
That refusal happens in a pure function, before the device is opened — so a
caller who asks for a 6 s window is told at validate time instead of after
spending 6 s of device time. `tgen_pressure_stop()` then judges the elapsed run
against *that* run's ceiling, and overrunning it is a **hard error**, not a
warning. A manual run's window belongs to BSTAT, not to the task counters, which
is why `_stop()` takes a `tgen_bstat_t` — and the shutter fires **before** the
stop, so the drain cycles stay outside the window.

**The finite shape uses the same field twice**: as its completion deadline
(`max_ms + TGEN_PRESSURE_DRAIN_MS`, through `tgen_wait_batch_timeout()`) and as
the window an op budget is admitted against. `tgen_active_bw_run()` refuses, up
front, any `total_ops` that cannot finish inside it at the rate the hint
achieves — `TGEN_PRESSURE_RATE_NC_MOPS` (398) for `RD_NC`,
`TGEN_PRESSURE_RATE_ALLOC_MOPS` (126) for the allocating hints, or a lower
caller-supplied `mops` cap. Those two numbers are **this project's own
measurements**, used only as an admission bound and quoted in
the refusal message, never published. Sizing that test on the engine's
structural 400 Mops/s instead is what used to accept an ordinary allocating
budget, run it past the completion wait, and report a healthy engine as a
suspected wedge.

`tgen_pressure_validate()` is a pure host-side mirror of the RTL's launch guard,
so a refusal reads as "stride 96 is not 64-byte aligned" instead of a bare
`TGEN_STATUS_REFUSED`. It cannot check one term — a running unified trace, whose
state lives in the CLST monitor, a sibling L1 module — so the launch paths name
that one first when the hardware refuses a config the mirror passed.
`TGEN_STATUS_REFUSED` is decided before `CTL_START`: no AR issued, nothing in
flight, retryable after fixing the config. It is a **config error, never a
wedge**.

**Three registers are sticky, not one.** `TGEN_MODE`, `TGEN_RATE` and
`TGEN_PRESSURE_OPS` all survive a task, `tgen_reset()` (which preserves the
config bank by design) and process exit, and the CSR copies all three into every
command packet. A leaked `MODE[3]` turns the next ordinary batch into an
infinite pressure run or gets it refused; a leaked `TGEN_PRESSURE_OPS` arms the
moment anything sets bit 3; and a leaked `TGEN_RATE` is the quiet one — the
engine's `pace_off = (cfg_rate_inc == '0)` has no mode qualifier, so a cap from
a paced pressure run throttles ordinary tasks with a clean completion, an
`imc_cas_rd/op` witness that still reads ~1.00, and no symptom beyond a
bandwidth number that is simply too low.

The containment is fourfold:

- `tgen_pressure_disarm()` clears **all three**, and it is the single point every
  pressure return path goes through. It is exported so the smoke tests' recovery
  ladder calls it instead of re-typing the list — three copies of that list once
  existed and all three named only two registers;
- every ordinary launch path writes `TGEN_RATE` and `TGEN_PRESSURE_OPS`
  unconditionally, from `tgen_config_t.mops` / `.pressure_ops`, so a task that
  says nothing about pacing or budgets is explicitly unpaced and unbudgeted
  rather than inheriting what the last run left behind;
- `tgen_pressure_stop()` is idempotent and safe with no session open, which is
  the recovery lever for a run whose owner died;
- and `tgen_pressure_start()` installs an **owner-death guard** — an `atexit`
  hook plus handlers for SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGSEGV, SIGBUS and
  SIGABRT — because it is the one call in this API that outlives itself, and a
  return-path guarantee says nothing about a process that never returns. The
  handler does three volatile BAR stores, one `write(2)`, restores the previous
  disposition and re-raises, so the exit status and any core dump are unchanged.
  `tgen_pressure_stop()` removes it.

#### Batch stats (BSTAT)

45 counters, 64-bit, in the AXI clock domain, behind three registers:
`TGEN_BSTAT_CTRL` `0x02E8`, `_SEL` `0x02F0`, `_VAL` `0x02F8`. The sequence is
**arm → run → shutter → read**: `tgen_bstat_arm()` zeroes and arms, counting
starts at the *first task launch after arming* (so the host's MMIO ramp-up is
never in the window), and `tgen_bstat_snapshot()` latches all 45 onto one edge
and walks `SEL = 0..44`. A shutter is a sample, not a stop, so mid-run interval
snapshots are legal and each is internally consistent.

**BSTAT is the only instrument that can prove port 0 fired.**
`TGEN_DBG_AXI_CHAN` cannot, on three structural counts: it is wired to port 1
only, so a two-port batch is half invisible to it; it is a live snapshot rather
than a counter, so any rate derived from it is an estimate whose *n* must be
quoted; and each of its ten bits crosses 400 → 125 MHz through its own
synchronizer, so the `arvalid && !arready` conjunction can be assembled out of
two different cycles. Use `DBG_AXI_CHAN` to eyeball a wedge, BSTAT to measure.

Three traps in the sequence, all silent:

- **a CLST global START wipes and disarms BSTAT** — the RTL folds
  `global_start_pulse` into the same strobe as `global_reset`, so the canonical
  trace-start pair zeroes the counters. Arm *after* starting a unified trace,
  never before;
- **`CLEAR_ARM` does not clear the shadow bank.** A `VAL` read taken between an
  arm and a shutter returns the *previous* snapshot, with nothing to say so.
  Read `VAL` only through `tgen_bstat_snapshot()`;
- a `RESET_BOTH` accepted **mid-run** leaves BSTAT armed and counting.

**The achieved rate is `BAT_OPS_DONE / BAT_CYCLES`** (`tgen_bstat_mops()`).
Never quote the `TGEN_RATE` cap as a measurement — it is an upper bound on
*offered* load and nothing more. `BAT_OPS_ISSUED / BAT_CYCLES` is the companion
figure and answers a different question; the gap between the two is
backpressure, not an error. On a **short** window prefer `BAT_BUSY_CYCLES`:
`counting` is cleared only by an arm or a disarm, so `BAT_CYCLES` keeps
advancing from the batch's completion until the shutter lands one MMIO round
trip later, which makes `tgen_bstat_mops()` a lower bound there.

**`tgen_active_bw_run()` arms and shutters BSTAT itself**, and it has to. The
call soft-resets internally before programming anything, and the RTL folds
`ctl_state == CTL_IDLE && cmd_is_reset` into the BSTAT disarm strobe — so a
caller who armed immediately before the call would get 45 zeros and a
diagnostic naming two causes that are not the real one. There is no window
between that reset and the launch a caller can reach, which is why the snapshot
is an out-parameter.

**`tgen_bstat_p0_engaged()` answers the dual-port question** the counters cannot
answer on their own. `P0 AR valid = 0` and `P0 AR valid = 50000, fire = 0` both
satisfy `VALID == STALL + FIRE`, both pass the identity checker, and both give a
plausible port-1 rate — but the first is a host/RTL configuration bug whose row
must be discarded, and the second is a real finding about the CXL IP / DCOH.
The three verdicts are `TGEN_P0_ENGAGED`, `TGEN_P0_REFUSED_DOWNSTREAM` and
`TGEN_P0_NEVER_OFFERED`, stated verbatim from §7 of the command-port spec.

`tgen_bstat_check_identities()` re-derives the relations the RTL guarantees by
construction: `VALID == STALL + FIRE` for all five channels on both ports, the
four one-hot residency terms summing to `BAT_CYCLES`,
`BAT_BUSY_CYCLES == ST_EXEC + ST_WAIT + ST_PUSH`, `INFLIGHT_UNDERFLOW == 0`, and
a nonzero `BAT_CYCLES` as the empty-batch guard. Two further relations are
checked as **bounds** rather than equalities, because as equalities they are
false in the RTL: `BAT_OPS_ISSUED` excludes fence barriers that the channel bank
counts, and `BAT_OPS_DONE` qualifies R by `rlast` while the bank does not.
**A row that fails an identity is not a measurement** — drop it or flag it, and
publish no figure from it, headline rate included.

#### What has actually been checked

[`../tests/unit/tgen_abi_test.c`](../tests/unit/tgen_abi_test.c) covers the pure
half of all three features — the hint packer, the issue-rate conversion, the
pressure launch guard (including the `max_ms` rows), the BSTAT index map, the
identity checker and the port-0 engagement classifier — and runs in `make check`,
with no root and no BAR. That is possible only because every one of those
functions was written pure: no handle, no MMIO.

The two hardware gates — `tests/smoke/tgen_bstat_smoke` (plan §4.4) and
`tests/smoke/tgen_pressure_smoke` (plan §6) — **have never been run.** Neither
has any other part of this feature set. Until the bring-up ladder executes, the
driver's evidence is compile-time and pure-logic only, and every mechanism above
is a prediction from documentation and RTL source.

### The walker — the fourth sticky config

The 2026-08-22 RTL adds a per-engine **walker**: a second source for the
engine's address cursor that enumerates an XOR-affine family
`BASE ⊕ span{K_0…K_{m-1}}` instead of `address + i*stride`, so one launch can
hammer every line of a chosen `(CHA, set)` bucket. Its registers are a new
bank per port at `0x0400`/`0x0500` ([fpga_spec.md](fpga_spec.md) §4.13); the
host-side manual is [`tgen_walker_host_guide.md`](tgen_walker_host_guide.md).

**The host half of it now exists** (M0, 2026-08-22) — the L0 solver and the L1
register mirror. The L3 probe does not.

L0, `include/platform/plat_walk.h` — **pure**, no I/O:

| | |
|---|---|
| `plat_walk_solve(map, cha, set, w)` | compile a `(CHA, set)` bucket into `a0` + up to 16 basis masks, by augmented Gaussian elimination over GF(2) on a measured `plat_addr_map_t`. `-1` map unusable, `-2` CHA unreachable |
| `plat_walk_addr(w, i, gray)` | **the golden model** — the reference for the unit test, the Verilator vectors, `SHADOW_STEP` and the `ACC` check |
| `plat_walk_acc(w, n, gray)` | the `rotl1`-XOR digest the hardware computes |
| `plat_walk_verify(map, w, first_bad)` | run all `2^m` addresses back through `plat_addr_cha_of` / `plat_addr_set_of` |
| `plat_walk_split(w, p1, p0)` | two disjoint half-cosets, one per port |
| `plat_walk_print(w, fp)` | the dump for `raw/basis_*.txt` |

L1, `include/device/traffic_generator.h` — the register mirror, hand-synced
with `traffic_generator_pkg.sv` `TGEN_WALK_*`: `tgen_walk_pack_ctrl`,
`tgen_walk_unpack_id`, `tgen_walk_unpack_status`, `tgen_walk_validate` (pure);
`tgen_walk_probe`, `tgen_walk_readback`, `tgen_walk_step`, `tgen_walk_disarm`
(MMIO); and one new `tgen_config_t.walk` field carried by value.

Four contracts that concern this section directly:

- **`walk_en` is the fourth sticky register group**, alongside `TGEN_MODE`,
  `TGEN_RATE` and `TGEN_PRESSURE_OPS`, and it is the one whose leak is silent:
  a leftover `walk_en` turns the *next* process's stride task into a walk of a
  stale address family, with a SUCCESS status and the right op count. So every
  launch path writes `TGEN_WALK_CTRL` unconditionally — `0` when the task does
  not walk. That is `tgen_walk_arm()`, called from `tgen_run_timed()` (bank 1,
  the legacy port) and from `tgen_write_cfg_regs()` (the port that leg arms),
  so a zero-initialised `tgen_config_t` disarms the walker and every caller
  written before it existed keeps working unchanged. `pressure_disarm()` and
  the owner-death guard clear both banks.
- **The bitstream must be probed, not assumed.** On an image without the
  walker the bank decodes to `SLAVE_NONE`: writes vanish, reads return 0, and
  the task silently degrades to a stride run. `tgen_walk_probe()` (magic
  `"WK"`, `TGEN_WALK_ID == 0x0018_3306_1001_574B`) plus the bank readback
  compare inside `tgen_walk_write_bank()` is the required gate.
- **`tgen_walk_validate()` takes `mode` explicitly.** Two of the seven guard
  rows depend on `TGEN_MODE`, which is a separate sticky register rather than
  a field of `tgen_config_t` — same shape as `tgen_pressure_validate()`. The
  driver reads `TGEN_MODE_REG` once per *walking* launch; a `walk.en == 0`
  task pays nothing.
- **Never read `STATUS`/`ADDR_RB`/`ACC` during an `ISSUE` run.** They cross
  domains unsynchronized and are quasi-static by protocol; a mid-run read is
  torn — not an approximation, a value that never existed. The valid window is
  from completion (ACK included) to the next `START`.

Evidence level: the RTL passes the Verilator K-family gate (13/13);
`tests/unit/plat_walk_test` and the walker cases in `tests/unit/tgen_abi_test`
are green. **No bitstream carrying the walker has been built, so nothing above
has touched silicon.** The hardware bring-up ladder is planned but not written
— `doc/specs/done/2026-08-22-device-cha-set-walker-plan.zh.md` Task 8.

---

## 3. `coherence/` (L2) — the experiment vocabulary

Built 2026-08-09. Headers: `include/coherence/`. Sources: `src/coherence/`.
Each module sits behind its own gate, because this layer is where a bug does
not crash — it changes what a measurement *means*.

| module | responsibility | key constraint |
|---|---|---|
| [`corner`](../include/coherence/corner.h) | the 5-axis corner name: `loc_e`/`state_e`/`op_e`, `corner_parse` / `corner_format` / `corner_display`, and the historical `case_name()` | `corner_format` is bit-for-bit the historical formatter — every recorded corner name in `results/` came from that line. Machine names (`s0`/`s1`) never change; `RS`/`LS` is `corner_display()` only. Gate: `tests/unit/corner_test` (486 round trips, in `make check`) |
| [`line_state`](../include/coherence/line_state.h) | THE start-state construction: `ls_seed_line` (I/E/M), `ls_build_shared` (the four host-S builds; mode values = the historical `--s-construct` encoding), `ls_share_with_dev` (Sd) | moved **verbatim** from `cacheline_latency`'s `host_arm.c`, which now adapts onto it — the PMON replay re-drives these entry points, so an edit here silently changes counter windows too. Gate: `tests/smoke/line_state_test`, run it after ANY edit |
| [`instruments`](../include/coherence/instruments.h) | one WORK−IDLE window over the CHA PMU: `inst_begin/end/mark_idle/net` | the header carries the 2026-06-15 IDLE definition (runs before/after that date are not comparable). NET is signed — a negative net is information, not an error. Gate: `tests/smoke/inst_test` (known-answer: ~2 TOR inserts per forced DRAM read on the line's home CHA) |

Two measured conditions the gates enforce, recorded in
[testing.md](testing.md): a sequential store sweep with HW prefetchers on
measures the prefetcher, not the upgrade (median 23 ns vs the true 174 ns);
and a holder core left idle a few ms sheds clean lines in C6, so
discriminators keep holder cores awake.

**A finding that corrected the plan.** The refactor plan assumed
`cacheline_latency` and `coh_matrix` carried two parallel state-construction
implementations that had to be merged, and gated Tier 3a on that merge. They
never did: `coh_matrix` derives its start states from op1-then-op2 ordering
and owns no construction code. `line_state` is the ONE implementation,
extracted rather than merged, and the historical claim "the S state can mean
two different things in the two experiments" is withdrawn.

## 4. `experiments/` (L3) — one directory per investigation

Each directory answers one question and owns its own `README.md` with exactly
four sections: **what question / which doc owns the results / how to run it /
known blind spots**.

**This table lists directories only.** For what is inside one, open its README.
A per-file list here cannot be kept true, and keeping it true is not worth the
attempt.

| directory | question |
|---|---|
| [`cacheline_latency/`](../src/experiments/cacheline_latency/README.md) | what does one coherence transition cost, for every corner? |
| [`coh_matrix/`](../src/experiments/coh_matrix/README.md) | which host/device operation pairs generate snoops, and how many? |
| [`latency_breakdown/`](../src/experiments/latency_breakdown/README.md) | where does a latency number go — which leg is which? |
| [`device_tracking/`](../src/experiments/device_tracking/README.md) | how does the host track a device-cached host line? |
| [`host_line_state/`](../src/experiments/host_line_state/README.md) | what state is the host line *actually* in? |
| [`host_directory/`](../src/experiments/host_directory/README.md) | the host's in-memory directory and the HitMe cache in front of it |
| [`hdm_coherence/`](../src/experiments/hdm_coherence/README.md) | coherence on device-attached memory, where the rules differ |
| [`remote_sf/`](../src/experiments/remote_sf/README.md) | the ~18 MiB cap on remote-socket caching of device memory |
| [`home_interference/`](../src/experiments/home_interference/README.md) | does parallel coherence traffic change a victim's home access? — and, since 2026-08-20, the path1 v3 rows: what does reading **another core's L2** cost as forwarding bandwidth rises? Since 2026-08-21 also the **LDir** (`ldir_*`, schema 3, `--press-mode unrel\|shared`, plan `doc/specs/done/2026-08-21-ldir-bwlat-plan.zh.md`) and **GDir** (`gdir_*`, schema 3, `--press-mode` / `--press-op` / `--holder-mode` / `--wa-blocks`, plan `doc/specs/done/2026-08-21-gdir-bwlat-plan.zh.md`) bw-lat rows, where the third party *is* the pressure and may walk the probe's own lines |
| [`device_bw_lat/`](../src/experiments/device_bw_lat/README.md) | what does one CXL.cache read cost as the device's own load rises? — incl. the path1 v3 rows where the line is held M in a **host** core's L2 |
| [`src/bandwidth/`](../src/bandwidth/README.md) | sustained throughput (Goal 2) — **not yet migrated**, see below |

Python drivers, analysers and plotters live in `python/experiments/<same name>/`.
Shared Python helpers are in `python/lib/`.

**Partial writes have no directory here, by design** — they add one axis to
three existing programs, driven by
[`python/experiments/partial_write_paths/`](../python/experiments/partial_write_paths/README.md)
(ds `doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md`). What each program
gained on 2026-09-11, all in their own READMEs:
`bin/pw_bytes_test` drives port 1, port 0 or both with per-port masks and
patterns, reads back sentinel lines, and on `--target hdm` derives `target_hdm`
from `hdm_pa_membership()` (new in L1 `device/hdm_discover`);
`bin/bw_run --repeat-with-setup` now merges the per-pass W-handshake witness
(`pw_ok`, per-port `pw_pbeats`) and writes a per-port `bstat_p<N>_b_fire`;
`bin/cacheline_state_latency` accepts `--pmon-reps 0` (no PMON replay), pins
the device-op MMIO thread to `--op-cpu`, writes `device op control:` into
`result.rpt`, and disarms both strobe banks on exit.

### `src/bandwidth/` is not migrated

It still sits outside `experiments/` and is the last caller of
`src/compat/freqpin.c`. A separate active workstream owns those files and has
uncommitted work in them, so moving them would collide. Shim headers at the old
include paths keep it building, each carrying its own deletion trigger.

Its module map, CLI, CSV schema, the two time frames and the safety envelope are
in [`../src/bandwidth/README.md`](../src/bandwidth/README.md). The results live
in opened_issues/bandwidth/README.md, one
document per traffic class.

---

## 5. `tools/`, `tests/` and `compat/`

### `src/tools/` — operational entry points

**Nothing here produces measurement data.** These are the diagnostic and
operating entry points: dump a config-space structure, drive the traffic
generator by hand, run a monitor in the foreground. Keeping them out of
`experiments/` is what makes "everything under `experiments/` is an experiment" a
true statement.

The binary list, their root and BAR requirements, and the pre-run checklist are
in [`../src/tools/README.md`](../src/tools/README.md).

### `tests/` — three kinds, three different jobs

| directory | job | the rule that defines it |
|---|---|---|
| [`tests/unit/`](../tests/unit/README.md) | logic tests | **no root, no MSR, no BAR.** They must pass on a laptop with a fresh clone. That constraint is what makes `make check` a gate rather than a ritual |
| [`tests/smoke/`](../tests/smoke/README.md) | hardware smokes | each expresses its verdict in its **exit code**, not only in printed numbers, so `set -e` works |
| [`tests/calibration/`](../tests/calibration/README.md) | "what does this instrument actually measure?" | the answers are **recorded** in that directory's README, not re-measured on every run |

`make check` runs everything that needs neither root nor the FPGA. The hardware
tiers, in the order that finds problems earliest, are in
[testing.md](testing.md).

### `src/compat/` — superseded code that something still links

**One file left**: `freqpin.c`, linked only by `src/bandwidth/`, which a
separate workstream owns. **Do not call anything from here in new code.**

It is not merely old: it silently ignored every CPU pin past index 1, and its
ramp returned instantly on an uncalibrated TSC. Numbers measured with it
should be re-checked against the known anchor values rather than
trusted.

The other two compat files are gone: `sr_probe_common.c` reached zero callers
and was deleted; `cha_mon.c` was **promoted** to
`src/platform/plat_pmon_sampler.c` — it was mis-filed, not broken, and it
picked up the 48-bit counter mask on the way up.

Details, the delete-when conditions, and the shim headers:
[`../src/compat/README.md`](../src/compat/README.md).

---

## 6. The four contracts

This is the section to read before adding an experiment.

### 6.1 Run artifacts

With `--out-dir D`, an experiment writes:

| file | content |
|---|---|
| `D/manifest.json` | git sha, full `argv`, **every option's resolved value**, hostname, kernel, date, and the preflight findings (BAR COMMAND, PMON freeze on entry, root, MSR) |
| `D/result.csv` | one row per cell; the header is written once, as the first line |
| `D/raw/*` | traces and per-rep samples, opened on demand. The directory is flat by contract |
| `D/report.txt` | a verbatim mirror of everything `plat_report_say()` printed |

Without `--out-dir`, stdout only. The report object still exists and
`plat_report_say()` still reaches stdout, so no call site needs a special case,
and interactive debugging keeps its feel.

**Why resolved option values, when `argv` is already recorded.** `argv` records
what the user *typed*. It says nothing about the options the user did not type,
and those carry the defaults — the page size, the repeat count, the pinned core,
the NUMA node. Six months later the question is "was `2M` the default page size
back then?", and only the resolved values can answer it. Several claims have
had to be retracted because a stale CSV could not be audited: nobody could
tell whether the core was pinned, which page size the working set used, or
which default was in force at the time.

Two manifest value kinds, and downstream code depends on the difference:
`plat_report_kv()` writes a **quoted string**; `plat_report_kv_int()`,
`_kv_dbl()` and `_kv_bool()` write **bare** JSON numbers and booleans. Use the
bare forms for anything a plotting script does arithmetic on or tests as a
condition.

Run output goes to `log/`, **never** `results/`. The user reviews `log/`, picks
the good runs by hand, and promotes them.

### 6.2 Preflight

`plat_preflight()` turns the recurring run traps into checks a run performs on
itself, and lands the answers in the manifest.

| check | requested by | manifest key |
|---|---|---|
| running as uid 0 | `need_root` | `root` |
| `/dev/cpu/0/msr` opens | `need_msr` | `msr` |
| PCIe COMMAND has Memory-Space + Bus-Master | `need_bar` | `bar_command` (bare int), `bar_armed` (bool) |
| the global uncore PMON freeze bit (MSR `0x2ff0` bit 0) | `unfreeze_pmon` | `pmon_frozen_on_entry` |

A check that was *not* requested is still recorded when it can be observed
cheaply. A manifest that says what the machine looked like is worth more than one
that says only what was demanded. The verdict itself is recorded as
`preflight_ok`.

**The PMON freeze bit is cleared, not just reported.** Finding it set means a
previous tool exited without cleaning up. Refusing to run would punish this run
for someone else's bug, so preflight clears it on both sockets and records
`pmon_frozen_on_entry: true` — which is the evidence that the *previous* run's
uncore numbers were zeros and should be distrusted.

Preflight writes diagnostics to **stderr only**. It never touches stdout.

### 6.3 `exp_init` / `exp_finish`

[`../include/exp.h`](../include/exp.h) is **a library, not a framework.** It does
not take over control flow. There is no `exp_run()` callback to fill in. The
experiment body stays in the caller's own `main()`, free to spawn threads, fork,
loop, or return early.

`exp_init()` does, in this order: append the built-in `--out-dir` and `--dry-run`
to a copy of the caller's option table → parse → calibrate the TSC → open the
report → record `argv` → walk the option table and write every option's resolved
value into the manifest → preflight. `exp_finish()` restores CPU frequency
**first**, then closes the report.

The order matters. TSC calibration must precede anything that ramps a core, for
the reason in §1.

The whole skeleton:

```c
static int g_node = 0;

static const plat_opt_t OPTS[] = {
    { "node", PLAT_OPT_INT, &g_node, "NUMA node under test" },
    { 0 }
};
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1 };

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "my_probe",
                              "one line shown by --help", OPTS, &PRE);
    if (!ctx) return 1;                    /* parse error or failed preflight */
    if (ctx->dry_run) return exp_finish(ctx);

    /* ... the experiment, in your own main() ... */
    double median = run_the_measurement(g_node);
    plat_report_say(ctx->rep, "median_ns %.1f\n", median);

    return exp_finish(ctx);                /* non-zero = an artifact failed */
}
```

`--help` prints usage and exits from inside `exp_init`. `--dry-run` sets
`ctx->dry_run` and downgrades preflight to record-only, which is what lets
`make check` smoke every binary's argument handling on a machine with no root and
no FPGA. A dry run is **not** a measurement: the experiment body is expected to
check `ctx->dry_run` and skip the hardware work.

Worked example:
[`../src/experiments/host_line_state/host_s_evict_probe.c`](../src/experiments/host_line_state/host_s_evict_probe.c)
— the simplest host-only probe in the tree, which is why it carries the full
pattern. The unit test [`../tests/unit/exp_test.c`](../tests/unit/exp_test.c)
pins the behaviour, including the failure paths.

Most probes have **not** been converted yet. They still use their own `argv`
loops and print to stdout only. Convert them one at a time — see
[testing.md](testing.md) Tier 3c.

### 6.4 Build

Three files, and nothing about the build is allowed to be special:

| file | owns |
|---|---|
| [`../build.mk`](../build.mk) | the machinery: one path-mirroring compile rule, and `make_prog` for linking |
| [`../src/layers.mk`](../src/layers.mk) | the shared per-layer source bundles: `$(PLAT_*)`, `$(DEV_*)`, `$(COH_*)`, plus the one remaining `$(COMPAT_FREQPIN_SRCS)` |
| `module.mk`, one per directory | the program declarations |

The root [`Makefile`](../Makefile) contains **no per-program rules**. Objects land
at `build/<full/source/path>.o`, so two sources with the same basename never
collide and a source shared by 30 programs is compiled once.

To add a program, put this in that directory's `module.mk`:

```make
PROG_<name>_SRCS := src/experiments/<name>/<name>.c $(PLAT_FULL_SRCS)
PROG_<name>_LIBS := -lnuma
$(eval $(call make_prog,<name>))
TESTS += <name>              # or  BINS += <name>  for an operational tool
```

Nothing in the root `Makefile` changes. `BINS` is for operational tools — things
that produce no measurement data. `TESTS` is for everything else.

A `module.mk` holds **declarations only**. If you are writing a tab-indented
recipe in one, it is in the wrong file. The one exception is a pattern-specific
variable for per-directory compile flags:

```make
$(BUILD_DIR)/src/bandwidth/%.o: EXTRA_CFLAGS += -mavx2
```

`layers.mk` is included **before** any `module.mk`, because a `module.mk`
expands the bundles immediately. A group belongs in `layers.mk` only if more
than one directory uses it.

---

## 7. The unified event trace

`coh_runner --trace` extends the single `clst_mon` poll thread to also drain the
HDM monitor (BAR offset `0x0300`) and the TGEN trace (`0x02C8`) frames
([fpga_spec.md](fpga_spec.md) §7), and to mirror every CLST beat into one
timestamp-sorted event trace per cell. The merged trace reads as the per-op
causal chain:

```
TGEN issue → CLST state change → HDM DRAM access → TGEN complete
```

It is **off by default**, so a run without `--trace` prints byte-for-byte what it
printed before, and the sweeper's parsing is unaffected.

### Flags (`coh_runner`)

| flag | effect |
|---|---|
| `--trace` | enable HDM + TGEN-trace polling and CLST mirroring |
| `--unified-trace-log <path>` | write the merged CSV to `<path>` (implies `--trace`; keep it under `log/`) |
| `--hdm-filter-addr <byte>` | HDM filter window start — a **device-offset** address, not the PA |
| `--hdm-filter-lines N` | HDM filter window length in lines (`0` = off; implies `--trace`) |

The HDM filter window is in HDM device-offset space, not the CXL PA. The host
cannot derive it from the PA — the HDM-AXI address is post-interleave — so
discover it empirically from an unfiltered run.

### Output CSV

One line per event:

```
ts_cycles,ts_ns,source,sub,dir,addr,detail,seq
```

`ts_ns = ts_cycles / 0.4` (the FPGA app clock is 400 MHz). `source` is `CLST`,
`HDM` or `TGEN`. `detail` is the source-specific decode, for example CLST
`ip=I->S host=S->S src=dev`, HDM `AR` or `R resp=0`, TGEN
`issue dir=R hint=0x2 target_hdm=1 bypass=0`.

### Where the decoding lives

| file | role |
|---|---|
| [`../include/device/hdm_monitor.h`](../include/device/hdm_monitor.h) | HDM frame offsets + `hdm_decode()` (mirrors `hdm_monitor_pkg.sv`) |
| [`../include/device/traffic_generator.h`](../include/device/traffic_generator.h) (tail) | `TGEN_TRACE_*` offsets + `tgen_trace_decode()` |
| [`../include/device/clst_trace.h`](../include/device/clst_trace.h) | the unified `trace_evt_t` + the `(ts, source, seq)` comparator |
| [`../src/device/clst_mon.c`](../src/device/clst_mon.c) | drains all three frames into one buffer; `clst_mon_dump_trace()` |
| [`../tests/unit/trace_decode_test.c`](../tests/unit/trace_decode_test.c) | unit test pinning the exact bit layout against the RTL packs |

The host register headers are hand-mirrored from the RTL `*_pkg.sv` files — there
is no codegen. `trace_decode_test` is what catches a drift between the host
decode and the FPGA pack. The 48-bit shared timer is TSC-calibratable with
`bin/pld_clock_calib`.

Spec: specs/done/2026-06-26-unified-event-trace-host.md.

---

## 8. Where the old sections went

This document used to describe the C library file by file, and to carry the full
coherence-matrix guide. Both moved.

| old content | now lives in |
|---|---|
| §1 the coherence matrix end to end; §2 the `coh_matrix.py` guide (run lifecycle, matrix construction, CLI flags, output parsing, CSV columns, the predicted snoop-count model, the worked example); §3 `coh_runner` | [`../src/experiments/coh_matrix/README.md`](../src/experiments/coh_matrix/README.md) |
| §12 the bandwidth harness | [`../src/bandwidth/README.md`](../src/bandwidth/README.md) |
| the per-file "what it does" summaries | the headers themselves, listed by module in §1 and §2 above |
| how to run anything, and the re-baseline plan | [testing.md](testing.md) |
| why the layers exist, and how to add code | [`../src/README.md`](../src/README.md) |

Documentation links are checked mechanically. `make check` runs
[`../scripts/check_doc_links.py`](../scripts/check_doc_links.py) over every
markdown file under `doc/` plus the three always-loaded index files; it must
report `0 broken link(s)`.

---

*CXL Cache-Coherence Test Platform — Peichen Guo (pguo36@wisc.edu).*
