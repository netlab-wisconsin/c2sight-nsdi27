# `src/compat/` — superseded code that something still links

Everything in this directory has a replacement in `src/platform/`. It survives
only because a caller has not migrated yet. **Do not add anything here, and do
not call anything here from new code.**

One file is left. When it goes, delete this directory, the five shim headers
at `include/{avmm,traffic_generator,clst_monitor_host,hdm_discover,cha_mon}.h`,
`include/util.h`, and `COMPAT_FREQPIN_SRCS` in `src/layers.mk`.

| file | replaced by | who still links it | delete when |
|---|---|---|---|
| `freqpin.c` | `plat_cpu_freq_pin` / `plat_cpu_ramp` / `plat_cpu_freq_restore_all` | `src/bandwidth/` only | bandwidth migrates (plan Task 4.7) |

**One file left.** `sr_probe_common.c` is gone -- it reached zero callers and was
deleted. `cha_mon.c` was not retired but **promoted**: it moved to
`src/platform/plat_pmon_sampler.c` as a first-class L0 module, because it was
mis-filed rather than broken. A periodic uncore sampler is a legitimate host-
platform concern, and it answers a different question from `plat_pmon_cha`
(a free-running timeline, versus a caller-bracketed window). It picked up the
48-bit counter mask on the way.

## Why this one is not just "old" — it is wrong

This matters, because "it still works" is the reason people leave code like
this in place, and here it does not still work.

**`freqpin.c` has `FREQPIN_MAX = 2`.** It tracks at most two pinned CPUs and
silently ignores every pin past index 1. Probes that pin four cores, or one
core per holder, or one per worker thread, therefore left most of their cores
at the governor's minimum — around 800 MHz. That is not only a slow core: an
un-ramped holder answers *snoops* at DRAM class too, which is exactly the
signal several of these experiments measure. `plat_cpu` raises the table to
128 and warns when it fills.

**`freqpin_ramp_op_cpu()` exits immediately if the TSC is not calibrated.**
`host_tsc_to_ns()` returns 0 before `host_timer_calibrate()`, so the
"floor <= 26 ns" exit condition is true on the first iteration. The ramp
returns instantly, every later sample is a downclocked lie, and the sample
still passes the validity check that was supposed to catch downclocking.

**`sr_warmup_op_cpu()` spins for 1 ms.** The PCU grants the top P-state only
after roughly 2.5 seconds of sustained load. The old function was about 2500x
too short — it looked like a ramp and was not one.

**`sr_prefetch_restore()` restores through `read_msr()`, which returns 0 both
on failure and for the genuine default value of MSR 0x1a4.** A failed read
therefore writes back 0, silently re-enabling the hardware prefetchers in the
middle of a measurement campaign.

These are not hypothetical. They are why numbers measured with this file
should be re-checked against the known-good anchors rather than
trusted, and why `doc/testing.md` asks for a re-baseline.

## The shim headers

`include/avmm.h`, `include/traffic_generator.h`, `include/clst_monitor_host.h`
and `include/hdm_discover.h` are six-line forwarders to `include/device/`.
`include/cha_mon.h` forwards to `include/platform/plat_pmon_sampler.h` under
the old names. `include/util.h` is a larger shim carrying `virt_to_phys()` and
`check_pcie_command()`.

They exist for one caller: `src/bandwidth/`, which a separate active
workstream owns and which carries uncommitted work. Editing those files from
here would collide with it. Every other caller in the tree already includes
the real path.
