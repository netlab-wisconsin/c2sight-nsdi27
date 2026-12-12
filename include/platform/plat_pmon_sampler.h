/**
 * File: include/platform/plat_pmon_sampler.h
 * Author: Peichen Guo
 * Description:
 *   A periodic CHA uncore sampler: a background thread that reads every
 *   active CHA on both sockets at a fixed interval and accumulates per-socket
 *   per-event totals for the whole capture window.
 *
 *   THIS IS NOT plat_pmon_cha. The two answer different questions and both
 *   are L0:
 *
 *     plat_pmon_cha      caller-driven WINDOWS. You open the shutter, snap,
 *                        run the thing under test, snap again, and difference.
 *                        Use it when you know exactly which region to measure.
 *     plat_pmon_sampler  a free-running TIMELINE. It samples on its own clock
 *                        and totals as it goes. Use it when the region is not
 *                        yours to bracket -- a whole coh_matrix cell, or an
 *                        interactive capture where a human decides when to
 *                        stop.
 *
 *   Programs four counters on every active CHA: SNOOPS_SENT.ALL,
 *   DIR_LOOKUP.SNP, TOR_INSERTS.IA, TOR_INSERTS.IA_MISS -- or a caller-supplied
 *   table via plat_cha_sampler_start_ex(). The creator reads end-of-window
 *   totals with plat_cha_sampler_snapshot(), and per-interval rows through the
 *   optional row_log file.
 *
 *   Counter values are masked to 48 bits before differencing, because CHA
 *   read-backs on this part glitch with bit-55 garbage and one bad sample
 *   would otherwise poison the running total for the rest of the capture.
 *
 *   Needs root (per-cpu MSR device). ONE sampler per machine: it programs
 *   every CHA and uses the global PMON freeze, both of which are shared state.
 *
 *   Callers: src/experiments/coh_matrix/coh_runner.c (in-process, per cell),
 *   bin/cha_monitor (a thin CLI shim, src/tools/cha_monitor_main.c), and
 *   src/bandwidth/ through the include/cha_mon.h shim.
 */
#ifndef __PLAT_PMON_SAMPLER_H__
#define __PLAT_PMON_SAMPLER_H__

#include <stdint.h>
#include <stdio.h>

#define PLAT_CHA_SAMPLER_MAX_EVENTS   4
#define PLAT_CHA_SAMPLER_MAX_SOCKETS  2
/* Boxes a per-CHA read-out reports. Matches plat_pmon_cha.h's PLAT_CHA_MAX so
 * the two modules' row arrays are the same shape; the sampler itself programs
 * NUM_CHA of them and the rest read 0. */
#define PLAT_CHA_SAMPLER_MAX_CHA      64
/* CHA counters are architecturally 48-bit and this part returns GARBAGE above
 * bit 47 (plat_pmon_cha.h says why at length). Mask BOTH sides before
 * subtracting, then mask the difference so a wrap stays a small positive.
 * Exported because a caller that differences a per-CHA read-out itself has to
 * use the same rule, and the alternative is a second copy of it. */
#define PLAT_CHA_SAMPLER_CTR_MASK     0x0000FFFFFFFFFFFFULL

typedef struct plat_cha_sampler plat_cha_sampler_t;

typedef struct {
    int   core_s0;        /* CPU to open /dev/cpu/N/msr against (sock 0).   */
    int   core_s1;        /* same for sock 1; -1 = skip socket 1.           */
    int   interval_ms;    /* sampling period; >=10.                          */
    FILE *row_log;        /* per-interval table; NULL = no rows logged.      */
    int   row_log_header; /* if non-zero, emit a column header before rows.  */
} plat_cha_sampler_cfg_t;

/* One programmable CHA event. umask_ext carries the already-shifted
 * extended-umask bits (see include/pmon_msr.h TOR_XTRA_* / LLC_LOOKUP
 * encodings) — it is OR'd into the control register verbatim. */
typedef struct {
    const char *name;
    uint8_t     event;
    uint8_t     umask;
    uint64_t    umask_ext;
} plat_cha_sampler_evt_t;

/* Returns NULL on failure (errno set). On success spawns a sampler
 * thread; counters are unfrozen and the first row will appear after
 * interval_ms. Uses the built-in default event set. */
plat_cha_sampler_t *plat_cha_sampler_start(const plat_cha_sampler_cfg_t *cfg);

/* Same, but programs a caller-supplied event table (@nevts <=
 * PLAT_CHA_SAMPLER_MAX_EVENTS). The table must outlive the monitor. */
plat_cha_sampler_t *plat_cha_sampler_start_ex(const plat_cha_sampler_cfg_t *cfg,
                            const plat_cha_sampler_evt_t *evts, int nevts);

/* Stop sampler, freeze counters, close MSR fds, free state.
 * Returns 0 on success. */
int plat_cha_sampler_stop(plat_cha_sampler_t *m);

/* Number of sockets actually being sampled (1 or 2). */
int plat_cha_sampler_nsockets(const plat_cha_sampler_t *m);

/* Number of events programmed (≤ PLAT_CHA_SAMPLER_MAX_EVENTS). */
int plat_cha_sampler_nevents(const plat_cha_sampler_t *m);

/* Symbolic event name for slot @e. Returns "?" on bad index. */
const char *plat_cha_sampler_event_name(const plat_cha_sampler_t *m, int e);

/* Copy out current (cumulative) totals across all CHAs per socket.
 * Indices: out[socket][event]. Safe to call while sampler is running;
 * values reflect the most-recent sample, not the live counter (which
 * would race with the sampler). */
void plat_cha_sampler_snapshot(const plat_cha_sampler_t *m,
                      uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS]);

/* Read every programmed counter NOW, on the calling thread, and publish the
 * result as the monitor's totals (so a later plat_cha_sampler_snapshot agrees).
 *
 * WHY THIS EXISTS. plat_cha_sampler_snapshot returns the sampler's LAST
 * PUBLISHED sample, so a caller measuring a bounded window has to sleep past
 * one full interval before reading — which both truncates the window by up to
 * an interval and pads it with a settle period of pure ambient traffic. On top
 * of that the sampler reads ~34 CHAs x nevts x nsockets MSRs per tick, each a
 * syscall the msr driver services with a cross-CPU call on the target socket,
 * so at a 10 ms period the instrument puts ~27 k syscalls/s inside the window
 * it is measuring.
 *
 * With this call the caller can set a sampling interval longer than the whole
 * window — the background thread then never ticks — and still get exact
 * end-of-window totals with no settle wait. Safe to call while the sampler is
 * running. Callers that want the per-interval row log keep the old behaviour
 * by leaving interval_ms small; nothing here changes it. */
void plat_cha_sampler_read_now(plat_cha_sampler_t *m,
                      uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS]);

/**
 * plat_cha_sampler_read_now_percha - the same read, WITHOUT the sum over CHAs.
 *
 * out[socket][cha][event] receives each box's raw counter; inactive boxes and
 * unprogrammed slots read 0. Zeroed first. Same cost as
 * plat_cha_sampler_read_now() -- both read every counter of every box; this
 * one simply does not add them up -- and the same safety: call it with the
 * shutter closed, outside the timed region.
 *
 * WHY A SOCKET SUM IS NOT ENOUGH (host self-load ds 2026-09-03 §1 item 4).
 * A probe whose lines are spread over 32 slices is a few parts per thousand of
 * a loaded window's traffic, so its own residency cannot be recovered from the
 * socket total. Pin every probe line on ONE slice and the difference between
 * that slice's counters and a matched no-probe window IS the probe's own
 * window -- but only if the slices are read apart. The totals array stays the
 * sum, so a caller can keep both readings from one snapshot.
 *
 * Unlike read_now(), this does NOT republish the monitor's totals: it is a
 * pure read, so a caller may take a per-CHA snapshot without disturbing what a
 * later plat_cha_sampler_snapshot() returns. Call read_now() as well when both
 * are wanted at the same instant -- they are two passes over the same MSRs and
 * a few hundred microseconds apart.
 */
void plat_cha_sampler_read_now_percha(plat_cha_sampler_t *m,
        uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_CHA]
                    [PLAT_CHA_SAMPLER_MAX_EVENTS]);

/* Number of boxes the sampler found ACTIVE on @sock (slot-0 control read back
 * nonzero at program time), or 0. The denominator of a control-group mean. */
int plat_cha_sampler_nactive(const plat_cha_sampler_t *m, int sock);

/* WHICH boxes those are, ascending, into out[max]; returns the count written.
 * A caller that means "every CHA except X" must iterate THIS and not 0..n-1:
 * an absent or disabled slice is skipped at program time, so the survivors are
 * not guaranteed to be contiguous, and assuming they are folds a dead box's
 * zeros into the control mean while leaving a live box out of it. */
int plat_cha_sampler_active_list(const plat_cha_sampler_t *m, int sock,
                                 int *out, int max);

/**
 * plat_cha_sampler_start_tid - start_ex() with the per-CHA FILTER0 tid set.
 *
 * @tid < 0 (PLAT_CHA_SAMPLER_TID_OFF) is exactly plat_cha_sampler_start_ex():
 * FILTER0 is written ZERO and no slot gets tid_en. @tid >= 0 writes it into
 * every CHA's FILTER0 and sets tid_en on every programmed slot, so all four
 * counters of every box see ONE core.
 *
 * The tid is a PARAMETER and not a field of plat_cha_sampler_cfg_t for the
 * reason plat_pmon_cha.h spells out at length: every cfg in this repo is a
 * brace initializer, a new trailing field is zero for all of them, and tid 0
 * is a legal core-ID -- so "off" has to be the value nobody writes by
 * accident. Build it with CHA_FILTER0_TID(plat_cpu_core_id(cpu), thread).
 *
 * Returns NULL on failure (errno set), or when @tid does not fit the 10-bit
 * field.
 */
#define PLAT_CHA_SAMPLER_TID_OFF (-1)
plat_cha_sampler_t *plat_cha_sampler_start_tid(const plat_cha_sampler_cfg_t *cfg,
                            const plat_cha_sampler_evt_t *evts, int nevts,
                            int tid);

/* The tid actually written, or PLAT_CHA_SAMPLER_TID_OFF. For the manifest: a
 * class-average column and a one-core column must never be told apart by
 * guessing which run it was. */
int plat_cha_sampler_tid_written(const plat_cha_sampler_t *m);

#endif /* __PLAT_PMON_SAMPLER_H__ */
