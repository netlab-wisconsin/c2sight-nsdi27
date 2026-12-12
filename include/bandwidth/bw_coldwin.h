/**
 * File: include/bandwidth/bw_coldwin.h
 * Author: Peichen Guo
 * Description:
 *   Per-phase counter windows for bw_run --cold-pass, the instrument of
 *   doc/specs/2026-09-11-cold-read-window-ds.zh.md.
 *
 *   WHAT IT FIXES. The old --cold-pass --imc bracket opened the iMC counters
 *   once around the whole call, so a cold row's CAS read/write counts covered
 *   every flush AND every read (notes: imc_bracket=wall_incl_flush) while the
 *   rate divided by the read time alone. Nothing in such a row can say which
 *   phase a CAS write or a directory update belongs to.
 *
 *   HOW. bw_host_stream() calls bw_cw_edge() at the five boundaries of every
 *   round (bw_host.h, "Cold-pass counter windows"), with all workers parked.
 *   For the selected @phase one boundary OPENS the window and a later one
 *   CLOSES it. Everything is opened once; each window's delta is folded into
 *   a per-(kind, pmu, box, event) accumulator, and the snapshots themselves
 *   stay in memory until the stream has returned.
 *
 *   THE SWITCH -- two of them, and the default is the freeze.
 *
 *   freeze (default). The perf events stay enabled for the whole run and the
 *     home package's uncore global control, MSR 0x2ff0 FRZ_ALL (the L0
 *     pmon_freeze_all() shutter), is the gate: ONE write stops or starts every
 *     iMC and M2M box of the package at the same instant, in microseconds. The
 *     window's length is the conductor's clock between the two writes (their
 *     midpoints), the same for every box. The snapshot is taken at boundary 4,
 *     the end of the round, for every phase -- the counters are frozen from the
 *     close to the next open, so the snapshot can wait, and every phase replay
 *     then has the same round shape. bw_cw_open() PROVES the gate before it is
 *     trusted (ds §5.1 "必须验证 iMC 与 M2M 都真正覆盖 read"): a frozen 20 ms must
 *     leave every (box, event) exactly unchanged, and an open 20 ms must count
 *     ambient CAS reads and M2M reads. Either failure refuses the run.
 *
 *   ioctl. PERF_EVENT_IOC_ENABLE / DISABLE on each of the 32 fds, one after
 *     another; each event's window is its own perf enabled_ns. Kept because it
 *     is the switch that needs no MSR and leaves no package state behind -- but
 *     measured in the 2026-09-11 smoke, the enable walks the whole perf context
 *     once per fd and costs milliseconds per edge, so the boxes open far apart
 *     and a read replay's actual flush -> read gap is the edge, not the settle.
 *     The numbers are in the results document.
 *
 *   PAIRED ROUNDS (ds §4 B2). bw_cw_set_paired() splits every accumulator by
 *   round parity: even rounds fold into WORK / IDLE, odd rounds into
 *   WORK_ALT / IDLE_ALT. The caller alternates a boundary parameter by the same
 *   parity (bw_host_cfg_t.cold_alt_on), so ONE process measures both values and
 *   a property fixed for the life of the process -- the directory-write
 *   fraction that failed B's cross-process G5 -- cancels in their difference.
 *
 *   WHAT NEITHER SWITCH CAN DO. Stopping a counter does not stop a memory
 *   transaction: a write the flush posted and the controller completes later is
 *   counted in whichever window is open then, or in none. That is the ds §10
 *   blind spot; the two tails and the phase-sum check (G6) expose it, they do
 *   not remove it.
 *
 *   THE FREEZE IS PACKAGE STATE. bw_cw_close() always reopens it; a process
 *   killed mid-run leaves it frozen, and the campaign driver clears MSR 0x2ff0
 *   on both packages on every exit path (ds §9).
 */
#ifndef __BW_COLDWIN_H__
#define __BW_COLDWIN_H__

#include <stdint.h>
#include <stdio.h>
#include "platform/plat_pmon_imc.h"

/* The counter window, i.e. the ds §2 `phase`. flush..read_tail are the four
 * segments of a round (same numbering as BW_COLD_SEG_*), cycle is all four,
 * none is the matched no-PMON construction (ds §4 "timing_only"). */
enum {
    BW_CW_FLUSH      = 0,
    BW_CW_FLUSH_TAIL = 1,
    BW_CW_READ       = 2,
    BW_CW_READ_TAIL  = 3,
    BW_CW_CYCLE      = 4,
    BW_CW_NONE       = 5,
    BW_CW_NPHASE     = 6,
};

/* How a window is opened and closed; see the header comment. */
enum {
    BW_CW_SW_FREEZE = 0,      /* MSR 0x2ff0 on the home package -- default */
    BW_CW_SW_IOCTL  = 1,      /* PERF_EVENT_IOC_ENABLE/DISABLE per fd       */
    BW_CW_NSW       = 2,
};

/* "flush" | "flush_tail" | "read" | "read_tail" | "cycle" | "none", or NULL. */
const char *bw_cw_phase_name(int phase);
/* The inverse; -1 for anything else (including NULL). PURE. */
int bw_cw_phase_parse(const char *s);
/* "freeze" | "ioctl", or NULL; and the inverse (-1 if unknown). PURE. */
const char *bw_cw_switch_name(int sw);
int bw_cw_switch_parse(const char *s);

/* What happens at round boundary @k (0..4) for @phase: +1 = open the window,
 * -1 = close it, 0 = nothing. Exactly one open and one close per round for
 * every counted phase, open first; the window covers segment s iff
 * open_boundary <= s < close_boundary. PURE. */
int bw_cw_edge_action(int phase, int k);

/* 1 when @phase's window has zero length at this (settle, drain): a tail of
 * 0 us has no window, and the ds §4 records it as `not_sampled`, never as a
 * zero count. PURE. */
int bw_cw_phase_empty(int phase, int settle_us, int drain_us);

/* ---- one window's fold (PURE, the part tests/unit/bw_coldwin_test pins) --- */
typedef struct {
    uint64_t raw;          /* sum of the clean windows' raw deltas            */
    uint64_t window_ns;    /* sum of the COUNTED window lengths: the conductor
                            * clock under freeze, perf enabled_ns under ioctl.
                            * This is the length every rate and every IDLE
                            * scaling divides by.                             */
    uint64_t enabled_ns;   /* perf enabled / running between the two
                            * snapshots: the multiplexing witness (G1). Under
                            * freeze they span the whole round, not the window */
    uint64_t running_ns;
    uint64_t windows;      /* clean windows folded in                         */
    uint64_t bad_windows;  /* a read failed, a value went backwards, or the
                            * event was never live (enabled delta 0)          */
    double   min_frac;     /* worst running/enabled over the clean windows;
                            * 1.0 before the first                            */
} bw_cw_acc_t;

void bw_cw_acc_init(bw_cw_acc_t *acc);
/* Fold the snapshot pair a -> b of (box, evt) into @acc as one window of
 * @window_ns nanoseconds; @window_ns = 0 takes the perf enabled delta as the
 * window (the ioctl switch). Returns 1 when the window was clean and folded,
 * 0 when it was counted as bad (and NOT folded: a missing count is never a
 * zero). */
int bw_cw_acc_add(bw_cw_acc_t *acc, const plat_imc_status_t *a,
                  const plat_imc_status_t *b, int box, int evt,
                  uint64_t window_ns);

/* ---- the counters ------------------------------------------------------- */
#define BW_CW_PMU_IMC 0
#define BW_CW_PMU_M2M 1
#define BW_CW_NPMU    2
/* Accumulator kinds. The _ALT kinds are used only when paired (odd rounds). */
#define BW_CW_KIND_WORK     0
#define BW_CW_KIND_IDLE     1
#define BW_CW_KIND_WORK_ALT 2
#define BW_CW_KIND_IDLE_ALT 3
#define BW_CW_NKIND         4

/* The kind a window of round @round falls into. PURE. */
int bw_cw_kind_of(int idle, uint64_t round, int paired);

typedef struct bw_coldwin bw_coldwin_t;

/* Open the home socket's iMC CAS pair (one handle, 2 of 4 counters per box)
 * and M2M dir set (one handle, 4 of 4), close the gate with @sw, prove it
 * (freeze only), take the baseline snapshot. Returns NULL -- and says why on
 * stderr -- when either PMU has no box, ANY (box, event) failed to open, or the
 * freeze did not gate every counter: the ds §5.3 G1 says a missing counter is
 * a refused run, not a column of zeros. @phase must be a counted phase. */
bw_coldwin_t *bw_cw_open(int home_socket, int phase, int sw);

/* Split the accumulators by round parity (ds §4 B2). Call before the stream.
 * NULL-safe. */
void bw_cw_set_paired(bw_coldwin_t *w, int on);
int  bw_cw_paired(const bw_coldwin_t *w);

/* The bw_host_cfg_t.cold_edge hook. Switches, snapshots, folds, and appends
 * the snapshot to the in-memory trail. Never prints, never writes a file. */
void bw_cw_edge(bw_coldwin_t *w, int k, int idle, uint64_t round);

int bw_cw_phase(const bw_coldwin_t *w);
int bw_cw_home(const bw_coldwin_t *w);
int bw_cw_switch(const bw_coldwin_t *w);
/* Windows closed so far, per kind (G2: WORK + WORK_ALT must equal the WORK
 * rounds, IDLE + IDLE_ALT the IDLE rounds). */
uint64_t bw_cw_windows(const bw_coldwin_t *w, int kind);
/* Switch or snapshot calls that did not reach every live counter. */
uint64_t bw_cw_ioctl_short(const bw_coldwin_t *w);
/* 1 when every (pmu, box, event) opened, every window read back, every
 * window's running/enabled >= @min_frac, and (freeze) the gate check passed
 * -- the ds G1. */
int bw_cw_g1_ok(const bw_coldwin_t *w, double min_frac);

/* Sum over the home socket's boxes of event slot @evt of @pmu, @kind's clean
 * windows: raw count, and mean counted window in seconds. -1 / 0 on a bad
 * argument. */
int64_t bw_cw_sum_raw(const bw_coldwin_t *w, int kind, int pmu, int evt);
double  bw_cw_mean_window_s(const bw_coldwin_t *w, int kind, int pmu, int evt);
const char *bw_cw_event_name(int pmu, int evt);
int bw_cw_nevt(int pmu);

/* Writers, for AFTER the stream. snaps.csv: the baseline and every window's
 * cumulative raw / enabled / running per (pmu, box, event), plus the window's
 * counted length. The JSON writer emits `"switch": ..., "switch_check": {...},
 * "paired": 0|1, "counters": [...]` members (no enclosing braces): one counter
 * object per (pmu, box, event) with its encodings, availability and the
 * accumulators ("work", "idle", and when paired "work_alt", "idle_alt").
 * Return 0 on success. */
int bw_cw_write_snaps_csv(const bw_coldwin_t *w, const char *path);
int bw_cw_json_counters(const bw_coldwin_t *w, FILE *f);

/* Reopens the freeze (always), closes every fd. NULL-safe. */
void bw_cw_close(bw_coldwin_t *w);

/* ---- placement (ds §3, G7) ---------------------------------------------- */
/* Package and core id of @cpu from sysfs. Returns 0, or -1 when unreadable. */
int bw_cw_cpu_topo(int cpu, int *pkg, int *core);
/* 0 when @cpus are @n distinct PHYSICAL cores of package @socket (no two SMT
 * siblings) and @cond shares a physical core with none of them; otherwise -1
 * with the reason in @why. A conductor on the other package is accepted and
 * reported through *@cond_pkg -- the ds allows it only when the workers fill
 * their package, which is the caller's to decide. */
int bw_cw_check_placement(const int *cpus, int n, int socket, int cond,
                          int *cond_pkg, char *why, size_t cap);

#endif /* __BW_COLDWIN_H__ */
