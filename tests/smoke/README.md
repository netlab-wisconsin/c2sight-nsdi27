# tests/smoke — hardware smoke tests

> ## THE FPGA IS WEDGED (2026-08-08)
>
> The device was left with `TGEN_DEVICE_READY = 0` and the task FSM frozen at
> `DBG_STATE = 0x000001eb00000003` (task_state 3 = DONE, `LAST_TASK_DONE = 0`).
> The **entire recovery ladder failed**: `TGEN_SOFT_RESET`, the DVSEC CXL Reset
> (timed out, Status2 stuck `0x8000`), the PCIe reset (this device advertises
> neither FLR nor PM reset), and sysfs remove+rescan.
>
> **Only a physical power cycle recovers it.** Until that happens, every test in
> this directory that drives the traffic generator will fail or hang. That is
> expected, and it is not a regression in the tests.
>
> Two notes so nobody misreads the state:
> - `DBG_STATE[2:0]`: `0=IDLE 1=EXEC_REQ 2=WAIT_RESP 3=DONE 4=ERROR`. **3 is
>   DONE, not WAIT_RESP.**
> - The PCIe link stays perfectly healthy through a CAFU/DCOH wedge
>   (`LnkSta: 32GT/s x16`, no AER). **Link state tells you nothing.**
> - Do **not** try a root-port / secondary-bus reset without checking NUMA node
>   2 first. The HDM node normally holds gigabytes of live allocation, and
>   resetting that link under live memory risks panicking the host.

## What belongs here

Tests that need the real machine: root, `/proc/self/pagemap`, `mlock`, the CXL
BAR, the traffic generator, the CLST monitor, or the HDM NUMA node. They are
**not** part of `make check`, which must stay runnable with no hardware.

Run them by hand after a change that could plausibly affect the machine
interface, and after any FPGA power cycle. `doc/testing.md` gives the order.

Every test here now expresses its verdict in its **exit code**: `0` = pass,
non-zero = fail, with a one-line `FAIL:` explanation on stderr naming what was
expected and what was seen. Each also prints a final `PASS` or `FAIL` line on
stdout, so a human reading a terminal sees the same verdict the exit code
carries. Nothing else about their stdout changed.

**None of the criteria below have been executed.** They were written while the
device was wedged. Treat the first green run as the real verification, and the
numeric one (`tgen_batch_timing`) as provisional — see its row.

## Before you run anything

1. **Check nobody else owns the device.**
   ```bash
   ps -ef | grep -E 'bw_run|coh_runner|cacheline_state_latency|tgen_|clst_|dcoh_'
   ```
   There is **one** TGEN task FSM, **one** set of CLST counters (static
   globals) and **one** uncore-PMON freeze bit. On 2026-08-08 two sessions ran
   against the same BDF at once, their register writes interleaved, and the
   device wedged past all software recovery. Power cycle was the only exit.

2. **Arm the BAR.**
   ```bash
   sudo setpci -s 0000:bd:00.1 COMMAND=0x006
   ```
   Memory-Space + Bus-Master. Without them all MMIO silently fails. **A PCIe
   reset clears COMMAND back to 0**, so re-arm after every reset.

3. **Remember: 64-bit MMIO only** for TGEN and CLST registers. A 32-bit access
   to a 4-byte offset produces `byteenable=0xF0` on the AVMM bus and is
   silently dropped — status bits read back 0 and control writes are lost, with
   no error anywhere. Use `rd64` / `wr64` (`include/device/avmm.h`).

4. **Unfreeze the uncore PMON** if a previous tool exited without doing so:
   ```bash
   sudo wrmsr -p 0 0x2ff0 0 && sudo wrmsr -p 32 0x2ff0 0
   ```

## The tests

| Test | What it tests | Pass criterion | root | BAR armed | If it fails, check this first |
|---|---|---|---|---|---|
| `prefetch_guard_test` | The guarded HW-prefetcher control (`plat_cpu_prefetch_off` / `plat_cpu_prefetch_restore_all`): the OR-not-assign write of 0x2f, per-cpu idempotence, and that restore puts the exact as-found value back. | All checks PASS and MSR 0x1a4 reads back its as-found value (this host: `0x20`). Exit code is the verdict. | yes | no | `modprobe msr`. This test needs no FPGA and no BAR: it writes one MSR on one cpu and puts it back, so it is safe to run at any time. If it fails part way it prints the exact `wrmsr` line to restore the machine by hand. |
| `avmm_test` | The BAR MMIO path end to end: PF1 config space, BAR2 mmap, and the RTL build tag. | BAR2 mmaps, and `TIMESTAMP` (BAR2 + `0x0010`) reads back **neither 0 nor all-ones**. All-ones = the BAR is mapped but nothing answers on the AVMM bus. 0 = dead fabric, or no CAFU in this bitstream. | yes | yes | PCIe COMMAND. `sudo setpci -s 0000:bd:00.1 COMMAND=0x006`, then re-run. If `TIMESTAMP` is 0, you are on the wrong bitstream; if all-ones, the BAR window is mapped to nothing. |
| `tgen_test` | The whole host stack against one device task: alloc, host ops, `tgen_run`, readback. Runs cell `WAW.B.Hc.WR_OWNED.host`. | The device task reports `TGEN_STATUS_SUCCESS`, and `coh_run_cell` returns rc 0 with `res.status == 0`. | yes | yes | Device wedge. Read `TGEN_DEVICE_READY` / `TGEN_DBG_STATE` **read-only** first — MMIO reads do not move the FSM. A frozen `DBG_STATE` while something is driving the device is the wedge fingerprint. Then check nobody else owns the TGEN. |
| `tgen_test --reset-only` | The recovery ladder: CXL DVSEC reset, then PCIe reset, then sysfs remove+rescan. | The ladder reports rc 0. | yes | yes | If all three rungs fail, the device needs a **power cycle**. Re-arm COMMAND after any reset that did land. |
| `tgen_test_back2back` | The back-to-back `WR_NC_PUSH` (ItoMWr) wedge. Two ItoMWrs to two pages in one process. | **ItoMWr #1 only**: it returns `TGEN_STATUS_SUCCESS` and page A reads back `VALUE_B1`. ItoMWr #2 is a **diagnostic, not a criterion** — with no mitigation flag it is *expected* to hang, and no mitigation is known to reliably unblock it. | yes | yes | If **#1** fails, the write path itself regressed — run `tgen_matrix_test` to see whether all writes or only ItoMWr are affected. If only **#2** fails, that is the known open bug; nothing is broken. |
| `tgen_matrix_test` | Every safe TGEN hint once, on a fresh page each, to localise a "no response" failure by request type. | Zero `ERROR` outcomes, zero `TIMEOUT` (hang) outcomes, and **at least one case actually ran**. `RECOVERED` counts as a pass. | yes | yes | Read the summary column, not the totals. Only `WR_OWNED` failing = cacheable-write path. Everything after the first case hanging = global IP wedge. Reads pass, writes fail = write data path. Three consecutive hangs abort the matrix early and mark the rest skipped. |
| `tgen_batch_timing` | Whether the generator pipelines or serialises a batch. | Every task succeeds, **and** a 64-op batch shows a pipelining speedup of at least **20x** vs 64 serial round trips. Measured 2026-08-09: 35–47x over eight runs. | yes | yes | A ~1.0x speedup means the engine stopped pipelining. Check the RTL `TIMESTAMP` is the image you think, and that nothing else is driving the device. |
| `tgen_serial_batch_cmp` | `TGEN_MODE_SERIALIZE`: does a serialised batch give the same per-op latency as N single tasks, and how much host round-trip time does batching save? | `TGEN_MODE_REG` reads back `0x3` after writing `0x3`, **and** every single / serial-batch / parallel-batch run completed. **No threshold** on `agree`, on `serial cyc(N)/(N*cyc(1))`, or on the wall speedup — see below. | yes | yes | A `TGEN_MODE_REG` readback of 0 means the bitstream predates the mode register, so `TGEN_MODE_SERIALIZE` was silently ignored and the numbers are meaningless. The version tag alone does not prove the register exists — that is why this readback is a criterion. |
| `touch_device_memory_test` | Traffic source for a CLST correlation run. Hammers clflush+reload on HDM pages so the monitor in another terminal sees M2S `MemRd` at known PAs. | Node populated, every page has a real PFN, **and** every touched page is confirmed resident on the requested node via `get_mempolicy(MPOL_F_NODE\|MPOL_F_ADDR)`. **No criterion on the correlation** — that verdict is produced by `clst_monitor` in the other terminal, and this program cannot observe it. | yes | no (this one only touches memory, not the BAR) | A residency failure means `numa_alloc_onnode` spilled to a fallback node, so the PAs it printed are host DRAM, not device memory. Check free memory on node 2 (`numactl -H`). Start `clst_monitor` **before** the hammer; `-d N` is the delay that gives you time. |
| `hdm_discover_test` | The HDM discovery ladder, and that a page allocated on the discovered node really lands there. | The node exists, has **no CPUs**, is **8..24 GiB** total, and `hdm_alloc` + `hdm_verify_page` succeed. With no `--hdm-node` override the discovered node id must be **2**. | no | no | If discovery finds nothing, the CXL driver may not be loaded (`/sys/bus/cxl/devices/region*/target_node` is step 1 of the ladder). If the size band fails, the ladder picked a DRAM node — those are ~126 GiB here, so the band separates them cleanly. |
| `dcoh_probe` | Open question: after a host load of an HDM line the device cached in M, is the device-side Shared state a **resident** DCOH line or just a Meta0/directory entry? | **Mechanical only**: every device task (WR_OWNED, probe RD_SHARED, baseline RD_SHARED) returns `TGEN_STATUS_SUCCESS`, and every baseline cycle count is non-zero. The **HIT/MISS verdict is the finding, not a criterion** — no expected answer is on record. | yes | yes | A zero baseline cycle count used to fall back to ratio 1.0 and print a confident "MISS" from no data at all; that is now a hard failure. If tasks time out, treat it as a wedge, not a result. Only one CLST monitor may exist per process. |
| `tgen_bstat_smoke` | The 45-counter **BSTAT** snapshot frame (`TGEN_BSTAT_CTRL/SEL/VAL`, BAR2 `0x2E8/F0/F8`), new in bitstream `0x2026_0813_0359`. Arms the counters around **one** 64-read `RdCurr` task on host DRAM, so every op count is a number the test chose. | `BAT_OPS_ISSUED == BAT_OPS_DONE == 64`; every relation in `tgen_bstat_check_identities()` holds; `P0 AR_FIRE == 0` **and** `P1 AR_FIRE == 64`; `tgen_bstat_p0_engaged()` reads `TGEN_P0_NEVER_OFFERED` (the raw counter and the *verdict* are different statements — `fire == 0` is also what a downstream refusal looks like); `INFLIGHT_UNDERFLOW == 0`; the task itself returns `TGEN_STATUS_SUCCESS`; and `TGEN_DEVICE_READY` reads 1 at exit. All 45 counters are printed **before** the criteria are evaluated. | yes | yes | An **all-zero** snapshot means the counters were disarmed, not that the batch was empty. A soft reset disarms BSTAT (the CSR pushes `TGEN_SOFT_RESET` as `RESET_BOTH`, and the AXI controller folds an idle-state reset into the disarm strobe), and so does a CLST global `START` — so check that nothing else reset or traced the generator between the arm and the launch. A **shutter timeout** is a wedge (the AXI clock domain is not advancing), not a slow batch. |
| `tgen_walk_shadow_test` | **The TGEN walker (M2)**: `TGEN_WALK_BANK(p)` at `0x0400`/`0x0500`, new in `0x2026_0822_0529`. Eight rungs, each gated on the previous; all shadow (no AXI) except rung 6. Vectors are the two demonstration families of the walker test-ds §2 -- no address map, no PMON. | All 8 rungs. **0** `TGEN_WALK_ID == 0x0018_3306_1001_574B` on both banks. **1** RAZ/WI: `BASIS <- ~0` reads `0x000F_FFFF_FFFF_FFC0`, `BASE` reads `~0`, `CTRL` reads `0x1FF`, `STEP` reads 0. **2** the driver's 18-register write-back matches, and a mask with bit 5 set is refused with `EINVAL` before any MMIO. **3** `SHADOW_FREE` for m in {0,1,9,16} x gray x {2^m, 2^m-1}: `cnt == TIMES`, `acc == plat_walk_acc()`, `addr_rb == addr(TIMES-1)`, latched CTRL equal (the `TIMES = 2^m, m >= 8` cells print `DEGENERATE`: acc is identically 0 there and proves nothing). **4** `SHADOW_STEP` 32 addresses exact for both families and both code orders; one extra STEP after completion does not move `cnt`. **5a** the five host-guard rows refuse with a reason and leave the bank untouched; **5b** the same five rows launched RAW (driver bypassed) come back `TGEN_STATUS_REFUSED` with `DEVICE_READY` still 1. **6** a `walk.en = 0` stride read still works, both banks' `CTRL` read 0, `STATUS.cnt == 64`. **7** `tgen_walk_disarm` + the recovery ladder read back clean. | yes | yes | **`TGEN_WALK_ID` reading 0 at rung 0** is either an old image (check `TIMESTAMP`) or -- more often after a reboot/reflash -- `setpci -s <BDF> COMMAND` back at `0x0140`: all-ones reads unpack as "no magic". Arm the BAR first. **Rung 3 `acc` wrong with `cnt` right** is the tree/latch (run rung 4 to find the first differing `i`; the XOR names the mask). **Rung 4 STEP timeout** means the pulse was dropped: the launch must be `tgen_dual_launch` (non-blocking), never `tgen_run`. **A rung-5b row NOT refused** stops the ladder on purpose -- `STOP_BOTH` + `tgen_pressure_disarm` are issued before it returns. |
| `pw_bytes_test` | **Byte correctness of a device PARTIAL write** (`WOWrInv`/`WrInv`, fpga_spec §4.14), on port 1, port 0 or both (`--port`), each port with its own mask (`--p0-wstrb`) and its own device pattern, on host DRAM or HDM (`--target hdm`, Host Bias). The ONLY thing in this repo that reads all 64 bytes back after a device write — every other instrument counts completions or cycles. Layout: 2N + 2 lines, port 1 writes `[0,N)`, port 0 writes `[N,2N)`, the rest are sentinels. Every line: fill with `OLD` and CLFLUSH so **memory** holds it; optionally overwrite with `HOLDER` from `--holder-cpu` and leave it dirty; one two-port task writes the active regions; a barrier per active port; flush and read back EVERY line. | Selected bytes == that port's pattern; unselected bytes == the **current** data (`HOLDER` when there is one, `OLD` otherwise); every sentinel untouched. Per port, from BSTAT and the witness: AW = W = B = N, PBEATS delta N (partial) or 0 (`full64`), witness == its own mask; an idle port silent. HDM: `target_hdm` is derived from the PA proof (`hdm_pa_membership`), DRAM is proven outside HDM. Verdict is the exit code; the sweeper parses the `PWB_PORT` / `PWB_RESULT` lines. A partial mask on an image without `TGEN_PW_ID` is **refused**, not run. | yes | yes | **Refused with "no partial-write bitstream"** means the image predates 2026-09-10; `bin/tgen_pw_probe` confirms, and `--wstrb full64` still works there as a control. **Unselected bytes read `OLD`**: the merge used memory rather than the holder's line — that is a real finding, not a test bug, so keep the raw output. **`buffer is fragmented`** means the 2 MiB allocation split; lower `--lines`. The test leaves both strobe banks full-line on every exit path, including the failing ones. |
| `tgen_pressure_smoke` | **Active-set pressure**: `TGEN_MODE[3]` plus `TGEN_PRESSURE_OPS` (`0x0260`), also new in `0x2026_0813_0359`. A four-rung ladder, each rung gated on the previous one. | All four rungs. **1 manual:** `tgen_pressure_start` and `tgen_pressure_stop` both return 0, and the BSTAT window has nonzero issued/done ops with every identity holding. **2 finite:** `TGEN_STATUS_SUCCESS` with `req_counter == resp_counter == 4096`, `cycles_ovfl == 0`, and the driver's own BSTAT snapshot showing `BAT_OPS_ISSUED == BAT_OPS_DONE == 4096` with every identity holding. **3 recovery:** an ordinary read succeeds with `skip_reset=1` — no soft reset anywhere before it. **4a:** the host mirror refuses an unaligned stride *and* an out-of-contract `max_ms` (0, and above `TGEN_PRESSURE_MAX_MS`), each with a named reason, leaving `TGEN_MODE` / `TGEN_RATE` / `TGEN_PRESSURE_OPS` / `DEVICE_READY` bit-identical. **4b:** an RTL-refused launch reports `TGEN_STATUS_REFUSED` and the next plain read succeeds with no reset. After **every** rung, and at exit, all three sticky registers read 0. | yes | yes | **Rung 3 timing out is the signature of a leaked `TGEN_MODE` bit 3** — the "ordinary" task ran as infinite pressure. **A nonzero `TGEN_RATE` in any `state after ...` line is the silent leak**: it caps the issue rate of every later device task on this machine with no error anywhere. All three are sticky across a soft reset *and* across process exit, so clear them by hand: 64-bit write of 0 to BAR2 `0x0218` (MODE), `0x0238` (RATE) and `0x0260` (PRESSURE_OPS). **Rung 1 failing at `start`** is most likely `TGEN_STATUS_REFUSED` from the one guard term the host mirror cannot see: a unified trace is running. Stop the trace and retry — a refusal issues no AR and needs no reset. |
| `plat_mem_test` | The one buffer allocator (`platform/plat_mem.h`). | Assert-based, already exit-code carrying. The chunk list **tiles** the buffer exactly, every chunk carries a real cache-line-aligned PA, a 2 MiB request that succeeds really is one contiguous huge page, and an unsatisfiable hugepage request **fails loudly** instead of downgrading to 4 KiB. | yes (skips the alloc tests and says so without) | no | The silent-downgrade case is the important one: that downgrade is how the DCOH host-memory cache came to be reported as 128 KiB (a conflict knee of a PA-scattered 4 KiB-paged set) instead of its real 256 KiB. If the 2 MiB case says SKIP, reserve hugepages: `echo 8 \| sudo tee /sys/devices/system/node/node0/hugepages/hugepages-2048kB/nr_hugepages`. |

## Caveat on the one numeric criterion

`tgen_batch_timing` is the only test here with a number in its criterion, and
that number is **unverified**.

The printed `cycles/op` column is `cycles(N) / N`. It still carries the
one-time round-trip latency: the engine's model is
`cycles(N) = L + (N-1) * interval`, with `L` about 460 ns (about 184 PLD
cycles) for a host-DRAM `RdCurr`. So the printed column lands near 3.9 at
N = 64 and **can never** equal 1.0008. The quantity that does equal the
handshake rate is the slope, so the test computes

```
interval = (cycles(N_max) - cycles(1)) / (N_max - 1)
```

which is the same estimator used elsewhere (`cycles/task - (N-1) = 48.00`
recovers `interval` = 1 PLD cycle = 2.5 ns).

Two things to watch on the first real run:

- The sweep tops out at N = 64, so the lever arm is 63 ops. A one-cycle wobble
- **`tgen_batch_timing` no longer tries to measure the handshake rate.** It used
  to assert `1.0008 +/- 0.05` PLD cycles/op for RD_NC. Hardware refuted that
  criterion on 2026-08-09: five consecutive runs gave two-point slopes of
  1.746 / 2.270 / 1.365 / 1.444 / 1.381, with 25–91 cycles of spread on the
  individual points. Each point is one unrepeated task and the sweep stops at
  N=64, so a 63-op lever arm carries about +/-1 cycle/op of uncertainty — the
  entire quantity being measured. The 1.0008 figure is real but comes from
  `bw_run` in open loop over millions of operations, where steady state
  dominates the start-up transient; a 64-op burst never gets there. The test
  now asserts pipelining (>= 20x speedup, measured 35–47x), which is immune to
  that noise, and prints the slope as informational only.

## What is deliberately left without a criterion

Honest gaps, recorded rather than papered over with an invented tolerance:

| Where | What has no criterion | Why |
|---|---|---|
| `tgen_test_back2back` | ItoMWr **#2** | It is the open bug the program exists to characterise. Gating on it would make the baseline run always "fail", and no mitigation is known to reliably unblock it. |
| `tgen_serial_batch_cmp` | `agree`, `serial cyc(N)/(N*cyc(1))`, wall speedup | These are the numbers the probe was written to **produce**. No tolerance for them has ever been measured, so any band would be invented. The text under the table says which direction each should move. |
| `tgen_serial_batch_cmp` | parallel-batch being faster per op | Directionally expected, never measured across all three read hints. Not staked on. |
| `dcoh_probe` | The HIT / MISS verdict | That is the finding. `HIT_RATIO 0.5` is the reporting split, not a validated threshold. |
| `touch_device_memory_test` | The CLST correlation | Decided by `clst_monitor` in another terminal. This program is only the traffic source. |
| `avmm_test` | `EXAMPLE_AVMM_REG` and `BAR2[0x000]` write-then-read-back | It is not established that either is a plain RW scratchpad, so a mismatch would not be a reliable failure signal. |
| `avmm_test` | `BAR2[0x004]` | The original comment marks it "should fail" — it is the 32-bit-access-to-a-4-byte-offset trap being demonstrated on purpose. Its exact read-back has never been pinned down, so asserting on it could produce a false FAIL. |
| `tgen_bstat_smoke` | the achieved `Mops/s` | A 64-op burst is start-up transient from end to end, and the armed window also carries the host's `TASK_DONE_ACK` before the shutter — so the number is far below the engine's steady-state ceiling **by construction**. Printed, never asserted. Rates come from `bin/bw_run` over millions of ops. |
| `tgen_pressure_smoke` | rung 1's terminus being `TGEN_STATUS_STOPPED` *specifically* | `tgen_pressure_stop()` consumes and ACKs that completion and does not return the code, so from outside the driver the strongest available assertion is its return value — which is 0 iff the aggregate was `STOPPED` **or** `SUCCESS` and the run was inside the ceiling the run declared in `tgen_pressure_cfg_t.max_ms`. The two cannot be told apart here. Both are healthy for the manual shape, and every unhealthy terminus (`REFUSED`, `SLVERR`, `DECERR`, and the `INVALID` timeout) is caught. |
| `tgen_pressure_smoke` | a **pressure-guard** refusal from the RTL | `tgen_pressure_validate()` mirrors that guard term for term and is *stricter* on the four hint bits, so the only pressure config the host passes and the hardware refuses is one issued while a unified trace is running (`global_running`). Reaching it needs the CLST monitor — a sibling L1 module — and a CLST global `START`, which would itself disarm BSTAT. Rung 4b provokes the **command port's** own refusal instead (`START_BOTH` with no port armed) and tests the property that matters for both kinds: a refusal is decided before `CTL_START`, issues no AR, and therefore needs no recovery. |
| `tgen_pressure_smoke` | any rate or latency figure | It is a liveness ladder. `--ms` and `--lines` exist to reach the plan's bring-up steps 8 and 9, not to produce a measurement. |

One cosmetic wart, left alone on purpose: `avmm_test` prints
`BAR2[0x008] = ...` for a value it reads from `TIMESTAMP_OFFSET`, which is
`0x0010`. The label is wrong. It is not corrected, because these binaries had
to keep byte-identical stdout; a source comment marks it.

## 2026-08-09: the back-to-back ItoMWr hang did not reproduce

`tgen_test_back2back` exists to characterise a bug where the *second*
`WR_NC_PUSH` (ItoMWr) in a process hangs. On FPGA image
`0x0000202606262153`, **four consecutive baseline runs had #2 land correctly**
— no mitigation flags, no hang.

Do not read that as "fixed". The hang was characterised on 2026-05-20, before
that image was built, and the trigger may simply need a state this sequence
does not reach. What is established is narrower: *on this image, in this
sequence, it does not reproduce*.

To settle it, run the baseline as the very first ItoMWr after a power cycle
and record the image timestamp. The program's diagnosis block used to print
"Mitigation UNBLOCKED #2" in this case even with no mitigation active, which
would have credited a fix nobody applied; it now says the baseline did not
reproduce and tells you what to do next.

## The L2 gates (added 2026-08-09)

| test | criterion | root | BAR | if it fails, check first |
|---|---|---|---|---|
| `line_state_test` | two_core S keeper-store > 3x the E store (measured 159 vs 23 ns); S load cached-class; evict displaces the co-sharer's CORE copy while the keeper survives | yes | **no** | the floors line first (a downclocked core cannot discriminate); then whether something re-enabled the prefetchers mid-run |
| `inst_test` | one line's forced DRAM reads net 0.7–6.0 TOR IA inserts/op on the line's HOME CHA (measured 2.02–2.06 ≈ the clflush+load=2 prediction); a spin-vs-spin null nets ~0 | yes | **no** | another PMON user on the machine — the CHA PMU is a singleton |

Run `line_state_test` after ANY edit to `src/coherence/line_state.c`. A
wrongly-built state produces a plausible number for a different corner, not
an error.

## The bitstream `0x2026_0813_0359` bring-up ladder (added 2026-08-13)

`tgen_bstat_smoke` and `tgen_pressure_smoke` are the host-side gates for what
that image added: the BSTAT counter file, and active-set pressure. **Both ran
for the first time on 2026-08-13 and both PASSED**, including the optional
`--hint 1 / --hint 2 --lines 64` and `--ms 1000` rungs; `scripts/dev_ready.py`
reported the FSM idle after every one. Details, and the three §11.7 predictions
they confirmed, are in §12 of
`doc/specs/done/2026-08-13-tgen-devbias-pressure-host-impl-plan.md`.

**One measured surprise worth carrying into any pressure arm you size:** the
default 4-line active set runs `RdCurr` at **23–24.5 Mops/s**, not ~400
(`AR valid 25,308 = stall 21,212 + fire 4,096`, `RD_INFLIGHT_MAX` 2,549) —
four addresses hammered back to back serialise inside the DCOH. A 64-line
(4 KiB) set runs at the full 400 Mops/s. **A smaller active set is not a faster
one**; choose it for the residency you want and read the achieved rate off
BSTAT.

They are the only two programs here that take the BDF as an **option**
(`--bdf`), not as `argv[1]`. That is deliberate: they use the L0 declarative
option table (`platform/plat_cli.h`), which has no positional arguments, checks
every conversion, and rejects an unknown option instead of silently ignoring it.
A hand-rolled `strcmp` chain plus `atoi` is what turns `--node abc` into node 0
— a real corner on this machine, so the run does not even look wrong.

Both share `tgen_smoke_common.h`: the `FAILF` / `verdict()` idiom, the 45-counter
dump, and **the recovery ladder**. That last one is why the header exists rather
than two copies. `tgen_pressure_start()` returns with the generator *still
issuing*, and `TGEN_MODE` bit 3, `TGEN_RATE` and `TGEN_PRESSURE_OPS` all survive
a soft reset and a process exit — a program that dies without clearing them
breaks the *next* run, possibly in another session, possibly days later.

The ladder's step 3 calls the driver's `tgen_pressure_disarm()` rather than
re-typing the register list. There used to be three copies of that list (the
driver's, this ladder's, and `tgen_pressure_smoke`'s `check_clean()`); the
header said it had three entries and every copy had two, and the missing one —
`TGEN_RATE` — is the one whose leak has no symptom other than a bandwidth
number that is quietly too low.

**Death, as opposed to failure, is now the driver's problem.**
`tgen_pressure_start()` installs an `atexit` hook and handlers for SIGINT,
SIGTERM, SIGHUP, SIGQUIT, SIGSEGV, SIGBUS and SIGABRT, which clear the three
registers and re-raise. So a Ctrl-C during rung 1's sleep is safe. It does not
ACK a held completion, so run `sudo python3 scripts/dev_ready.py` afterwards.

Run them in this order, and stop at the first failure:

```bash
# every time — a reprogram or a PCIe reset clears COMMAND back to 0
sudo setpci -s 0000:bd:00.1 COMMAND=0x006

# and every time — the TGEN is a singleton; two processes on it cost a power cycle
ps -ef | grep -E 'bw_run|coh_runner|cacheline_state_latency|tgen_|clst_|dcoh_'

make tests                      # builds both into bin/

sudo ./bin/tgen_bstat_smoke                        # plan §4.4 gate
sudo ./bin/tgen_pressure_smoke                     # plan §6.3 gate: 100 ms, 4096 ops
sudo python3 scripts/dev_ready.py 0000:bd:00.1     # read-only: the FSM is idle
```

Then the optional rungs of the plan's §7 ladder, each one still a single
process on the device:

```bash
sudo ./bin/tgen_pressure_smoke --hint 1 --lines 64   # step 8: RdShared
sudo ./bin/tgen_pressure_smoke --hint 2 --lines 64   # step 8: RdOwn
sudo ./bin/tgen_pressure_smoke --ms 1000             # step 9: 1 s manual
sudo ./bin/tgen_pressure_smoke --ms 4500             # step 9: the longest legal run
```

Two limits worth knowing before you type a bigger number:

- **`--ms` stops at 4500, not 5000.** `TGEN_PRESSURE_MAX_MS` is 5000, but the
  driver measures it from the launch *write* to the stop *call*, so it covers
  the program's MMIO as well as its sleep. Past the ceiling the engine's 32-bit
  `req_counter` / `resp_counter` can have wrapped (~10.7 s at 400 Mops/s) and a
  wrapped counter reads exactly like a small one.
- **`--lines` × `--stride` must stay ≤ 4096 B.** The engine walks
  `base + i*stride` in *physical* space and knows nothing about page boundaries;
  on the 4 KiB pages these tests allocate, one page is the only contiguous run
  guaranteed. A larger active set needs a hugepage-backed buffer and a different
  tool. The test refuses rather than walking off the end.
- **`--node` cannot be the HDM node, and both tests refuse it by name.** They
  drive host-attached memory with `target_hdm=0`; on an HDM address that
  misdrives `a{r,w}user[5]` and wedges the DCOH MSHR, which nothing short of a
  power cycle clears. The check runs `hdm_discover()` before a single byte is
  allocated, and **a failed discovery is treated as a failure, not as "no
  constraint"** — if it refuses because it could not find the HDM node, load the
  CXL driver rather than working around it.
