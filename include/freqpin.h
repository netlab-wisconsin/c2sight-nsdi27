/**
 * COMPAT HEADER -- superseded by include/platform/plat_cpu.h.
 *
 * The implementation is src/compat/freqpin.c and it is BROKEN, not merely old:
 * FREQPIN_MAX is 2, so it silently ignores every pin past the second cpu, and
 * freqpin_ramp_op_cpu() returns instantly when the TSC is uncalibrated -- which
 * makes every later sample a downclocked lie that still passes the validity
 * check. Use plat_cpu_pin_and_ramp(). See src/compat/README.md.
 * Do not add new callers.
 *
 * File: include/freqpin.h
 * Author: Peichen Guo
 * Description:
 *   Core-clock pinning shared by the host-timed latency tools
 *   (cacheline_state_latency, latency_refs). Pins a CPU to cpuinfo_max_freq
 *   via cpufreq sysfs (scaling_min_freq = scaling_max_freq) so the governor
 *   cannot park or downclock the core mid-measurement.
 *
 *   Why it matters: the rdtscp/fence timing bracket is a FIXED number of CORE
 *   cycles (~89) while the TSC is invariant, so a downclocked core inflates
 *   every host sample (hot floor 44 ns @2 GHz vs 22 ns @4 GHz). Without the
 *   pin a "latency" number is partly downclock, not protocol.
 *
 *   Best-effort: a non-root caller (no cpufreq write permission) gets a WARN
 *   and the clock is left dynamic. Saved scaling_min/max are restored on
 *   every exit — wire freqpin_restore_all() into atexit() AND the
 *   SIGINT/SIGTERM handler (it uses async-signal-safe pwrite).
 *
 *   host_timer_calibrate() must have run before freqpin_ramp_op_cpu().
 */

#ifndef __FREQPIN_H__
#define __FREQPIN_H__

#include <stdint.h>

/* Pin `cpu` to cpuinfo_max_freq via cpufreq sysfs. Idempotent per cpu,
 * best-effort. Tracks up to FREQPIN_MAX cpus; further cpus are ignored. */
void freqpin_cpu(int cpu);

/* Restore every pinned cpu's saved scaling_min/max. Async-signal-safe.
 * Idempotent — safe to call from both atexit and the signal handler. */
void freqpin_restore_all(void);

/* Spin real measured loads on the CURRENT (already-pinned) cpu until the
 * bracket floor reads turbo-class (<= 26 ns) or 6 s elapse. Returns the
 * achieved floor in TSC ticks — the validity reference for a hot-floor read.
 * The PCU grants the top P-state only after ~2.5 s of sustained load; a plain
 * rdtscp spin does not ramp it, so this spins host_load_cacheable. */
uint64_t freqpin_ramp_op_cpu(void);

/* Read-only accessors for a pin report (the tools print which cpus pinned and
 * at what kHz). idx in [0, freqpin_count()). */
int         freqpin_count(void);     /* number of recorded pin attempts      */
int         freqpin_ok(int idx);     /* 1 if that cpu's pin write succeeded   */
int         freqpin_cpu_at(int idx); /* the cpu index of attempt idx          */
const char *freqpin_khz(int idx);    /* cpuinfo_max_freq (kHz) string, or ""  */

#endif /* __FREQPIN_H__ */
