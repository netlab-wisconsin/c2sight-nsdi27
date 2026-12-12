/**
 * File: include/platform/plat_cpu.h
 * Author: Peichen Guo
 * Description:
 *   L0 platform layer: everything that decides WHICH core a measurement runs
 *   on and AT WHAT CLOCK it runs. Three concerns that were previously spread
 *   over freqpin.{c,h}, sr_probe_common.c and a dozen copy-pasted static
 *   helpers in individual probes:
 *
 *     - topology   : logical cpu -> physical package (socket), and back
 *     - affinity   : pin the calling thread to one logical cpu
 *     - core clock : cpufreq pin + the P-state ramp, plus HW-prefetcher control
 *
 *   This module exists to fix two traps that kept costing whole measurement
 *   campaigns. Both are documented here because the API shape IS the fix.
 *
 *   -------------------------------------------------------------------------
 *   (a) plat_cpu_pin_and_ramp() is the ONLY supported entry point for a
 *       measuring or holder thread.
 *   -------------------------------------------------------------------------
 *   Splitting "pin" and "ramp" into two calls is exactly how the trap keeps
 *   recurring: someone adds a new helper/holder thread, pins it, forgets the
 *   ramp, and the thread sits at 800 MHz. Two independent things then go wrong
 *   and neither announces itself:
 *
 *     1. Every host SAMPLE on that core inflates. The rdtscp/lfence timing
 *        bracket is a fixed ~89 CORE cycles while the TSC is invariant, so the
 *        same bracket reads 22 ns at turbo, 44 ns at the 2.0 GHz base, and
 *        113 ns at 0.8 GHz. A "latency" measured on an un-ramped core is
 *        partly downclock, not protocol.
 *     2. That core's own snoop RESPONSE slows to DRAM class. This one is
 *        nastier because the *victim* of the error is a different thread: a
 *        downclocked holder answers a cross-core snoop so slowly that the
 *        result misreads as "only cpu0/1 forward" — a fake topology finding.
 *
 *   So: pin and ramp are one call, and the call RETURNS THE EVIDENCE. The
 *   return value is the achieved bracket floor in TSC ticks; convert it with
 *   host_tsc_to_ns() and compare against PLAT_CPU_TURBO_FLOOR_NS (26 ns).
 *   <= 26 ns means turbo-class and the data from that core is trustworthy;
 *   44+ ns means the core is downclocked and the numbers must be distrusted,
 *   not published. It returns 0 if pinning itself failed.
 *   host_timer_calibrate() must have run first (see plat_timer.h).
 *
 *   NOTE: plat_cpu_pin_and_ramp deliberately does NOT touch cpufreq sysfs.
 *   The cpufreq pin (plat_cpu_freq_pin) mutates SYSTEM-WIDE state, needs root,
 *   and carries a restore obligation; making it an invisible side effect of
 *   pinning a thread would leave the machine's governor limits changed after a
 *   crash. Tools that want it call plat_cpu_freq_pin() explicitly from main()
 *   and wire plat_cpu_freq_restore_all() into atexit() AND the signal handler.
 *
 *   -------------------------------------------------------------------------
 *   (b) plat_cpu_prefetch_disable() MUST write MSR 0x1a4 = 0x2f, NOT 0xf.
 *   -------------------------------------------------------------------------
 *   Bits 0-3 are the four classic prefetchers; BIT 5 IS THE L2 AMP (Adaptive
 *   Multi-Path) prefetcher, which only exists from Sapphire Rapids on and is
 *   therefore missing from every older 0xf recipe on the internet. With 0xf
 *   the AMP kept prefetching whole pages, and a "first-touch remote read"
 *   measured 50 ns — a DRAM-class access served out of a line AMP had already
 *   pulled in (hitme_warm_cold_probe smoke, 2026-07-02). Any sweep that walks
 *   more than one line per page is silently invalidated by this.
 *   The call returns the PRIOR MSR value so the restore is exact, or -1 on
 *   failure (restore is then a no-op). Needs /dev/cpu/<cpu>/msr, i.e. root.
 */

#ifndef __PLAT_CPU_H__
#define __PLAT_CPU_H__

#include <stdint.h>

/* Bracket floor at or below this many ns == turbo-class core clock == the
 * host samples from that core are trustworthy. ~89 core cycles at >= 3.4 GHz.
 * Compare against host_tsc_to_ns(plat_cpu_pin_and_ramp(cpu)). */
#define PLAT_CPU_TURBO_FLOOR_NS 26ull

/* ---- affinity ---------------------------------------------------------- */

/* Pin the calling thread to exactly one logical cpu. Returns 0 on success,
 * -1 on failure (invalid cpu index, or the cpu is not in our affinity mask).
 * Prefer plat_cpu_pin_and_ramp() for any thread that will be timed or that
 * will be snooped — see (a) in the file header. */
int plat_cpu_pin(int cpu);

/* ---- topology ---------------------------------------------------------- */

/* Physical package (socket) id of a logical cpu, from
 * /sys/devices/system/cpu/cpu<N>/topology/physical_package_id.
 * Returns -1 if the cpu does not exist or the file cannot be read. */
int plat_cpu_pkg(int cpu);

/* Physical CORE id of a logical cpu, from
 * /sys/devices/system/cpu/cpu<N>/topology/core_id.  Returns -1 if the cpu
 * does not exist or the file cannot be read.
 *
 * The id is only unique WITHIN a package, so two cpus are SMT siblings when
 * their core_id AND their plat_cpu_pkg() both match.  Comparing core_id
 * alone across sockets reports false siblings.
 *
 * It exists because "these two roles are on different logical cpus" is not
 * the property most experiments here need: two SMT threads of one core share
 * the L1 and the L2, so a placement that puts a cache holder on the probe's
 * sibling adds no cache at all and the run measures a local hit under
 * another name. */
int plat_cpu_core_id(int cpu);

/* Lowest logical cpu belonging to package @pkg, or -1 if there is none.
 * Scans upward from cpu 0 and stops at the first cpu whose topology file is
 * missing — that gap marks the end of the online cpus, so a hot-unplugged
 * cpu in the middle would truncate the scan (acceptable: this rig never
 * offlines cpus, and the alternative is parsing cpu/online ranges). */
int plat_cpu_first_of_pkg(int pkg);

/* ---- core clock -------------------------------------------------------- */

/* Pin @cpu to cpuinfo_max_freq via cpufreq sysfs (scaling_min_freq =
 * scaling_max_freq = cpuinfo_max_freq) so the governor can neither park nor
 * downclock the core mid-measurement. Idempotent per cpu, best-effort: a
 * non-root caller gets one WARN on stderr and the clock is left dynamic.
 * Note that this alone does NOT reach the top P-state — the PCU grants that
 * only after sustained load, which is what plat_cpu_ramp() supplies.
 * MUST be paired with plat_cpu_freq_restore_all(). */
void plat_cpu_freq_pin(int cpu);

/* Restore every pinned cpu's saved scaling_min/max. Async-signal-safe (plain
 * pwrite on fds opened by plat_cpu_freq_pin) and idempotent, because it is
 * wired into BOTH atexit() and the SIGINT/SIGTERM handler — leaving a
 * machine's governor limits pinned after a Ctrl-C is a system-wide side
 * effect that outlives the process. */
void plat_cpu_freq_restore_all(void);

/* Ramp the CURRENT (already-pinned) core to its top P-state by spinning REAL
 * cacheable loads, and return the best (lowest) timing-bracket floor observed,
 * in TSC ticks. Give up after ~6 s. See (a) for how to read the return value.
 *
 * It must be real loads, not an rdtscp spin: the PCU grants the top P-state
 * only after ~2.5 s of sustained load and a bare rdtscp spin does not qualify
 * as load at all. (This supersedes the old 1 ms sr_warmup_op_cpu(), which was
 * ~2500x too short to ramp anything and only looked like it worked.) */
uint64_t plat_cpu_ramp(void);

/* Pin to @cpu and ramp it, in one call. Returns the achieved bracket floor in
 * TSC ticks, or 0 if pinning failed. THE entry point for a measuring or
 * holder thread — see (a). host_timer_calibrate() must have run first. */
uint64_t plat_cpu_pin_and_ramp(int cpu);

/* ---- HW prefetchers ---------------------------------------------------- */

/* Disable the core HW prefetchers on @cpu: MSR 0x1a4 |= 0x2f — bits 0-3 (the
 * four classic prefetchers) AND BIT 5 (L2 AMP). See (b) for why 0xf is wrong.
 * Returns the prior MSR value for plat_cpu_prefetch_restore, or -1 on failure
 * (no /dev/cpu/<cpu>/msr, i.e. not root, or the module is not loaded). */
long long plat_cpu_prefetch_disable(int cpu);

/* Write @orig back to MSR 0x1a4 on @cpu. A no-op when @orig < 0, so the
 * failure return of plat_cpu_prefetch_disable can be passed straight through
 * without a guard at every call site. */
void plat_cpu_prefetch_restore(int cpu, long long orig);

/* Read MSR 0x1a4 on @cpu WITHOUT changing it; -1 if the read failed. This is
 * the value a run must record in its manifest: the prefetcher bit field
 * decides how much of a sequential working set is resident and how fast the
 * stream cycles, i.e. it moves the very axis a bandwidth probe measures.
 * Runs that did not record it cannot be compared against runs that did --
 * which is why every host bandwidth number taken before 2026-08-18 in this
 * repo is un-comparable with the ones taken after. */
long long plat_cpu_prefetch_read(int cpu);

/* ---- prefetch off, with an automatic restore --------------------------- */

/* Disable the HW prefetchers on @cpu (same MSR write as
 * plat_cpu_prefetch_disable) AND remember the prior value, so
 * plat_cpu_prefetch_restore_all() puts it back on every exit path.
 * Idempotent per cpu; the first call's saved value is the one restored.
 *
 * Prefer this over the plain disable/restore pair whenever the disable and
 * the restore are separated by a measurement: a probe that dies on a Ctrl-C,
 * an assert, or a REFUSED path in between leaves MSR 0x1a4 = 0x2f on a
 * SHARED machine, and every later measurement on that box -- including other
 * people's -- is then silently unprefetched. exp_init() wires the restore
 * into atexit() and SIGINT/SIGTERM for you.
 *
 * NOTE MSR 0x1a4 is per PHYSICAL core: the two SMT siblings share one copy
 * (measured 2026-09-11: a write on cpu 94 changed cpu 30).  The table
 * de-duplicates by cpu, NOT by core, so when both siblings register, the
 * SECOND one saves the 0x2f the first has just written.  That is why
 * plat_cpu_prefetch_restore_all() restores last-in-first-out: the first,
 * true value is written last.  Registering the primary alone is enough.
 *
 * Returns the prior MSR value, or -1 on failure (not root, msr module not
 * loaded, or the table is full). */
long long plat_cpu_prefetch_off(int cpu);

/* Restore MSR 0x1a4 on every cpu registered by plat_cpu_prefetch_off(), in
 * REVERSE registration order (see the NOTE above).  Async-signal-safe (the msr fds stay open, so this is a bare pwrite) and
 * idempotent, because it is wired into BOTH atexit() and the SIGINT/SIGTERM
 * handler installed by exp_init(). */
void plat_cpu_prefetch_restore_all(void);

/* Read-only accessors over the same table, so a tool can report which cores
 * it actually unprefetched and what it will put back. idx in
 * [0, plat_cpu_prefetch_count()). */
int       plat_cpu_prefetch_count(void);
int       plat_cpu_prefetch_cpu_at(int idx);    /* -1 when idx is out of range */
long long plat_cpu_prefetch_saved_at(int idx);  /* -1 when idx is out of range */

/* ---- freq-pin report --------------------------------------------------- */
/* Read-only accessors so a tool can print which cpus it actually pinned and
 * at what kHz. Report it: a silently-unpinned cpu is the (a) trap in another
 * costume. idx in [0, plat_cpu_freq_count()). */

int         plat_cpu_freq_count(void);     /* recorded pin attempts           */
int         plat_cpu_freq_ok(int idx);     /* 1 if that cpu's pin write worked */
int         plat_cpu_freq_cpu_at(int idx); /* the cpu index of attempt idx     */
const char *plat_cpu_freq_khz(int idx);    /* cpuinfo_max_freq in kHz, or ""   */

#endif /* __PLAT_CPU_H__ */
