/**
 * File: src/experiments/rsf_ws_bwlat/rsf_ws_bwlat_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   RSF working-set bandwidth/latency. A host socket runs a STEADY-STATE read
 *   or write loop over a fixed working set; four requester/target paths are
 *   swept over one 13-point working-set ladder, and the question is whether
 *   `s0_hdm` -- the remote socket caching device memory -- is the only one
 *   whose sampled latency, achieved line bandwidth and back-invalidation
 *   consequence change as the working set crosses the old Remote-SF knee.
 *
 *   Design spec:    doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md
 *   Execution plan: doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md Task 6
 *   Results owner:  doc/opened_issues/rsf_ws_bwlat/README.md
 *   Blind spots:    src/experiments/rsf_ws_bwlat/README.md
 *
 *   WHAT THIS FILE OWNS: the resolved topology, the buffers, the cell
 *   lifecycle and the artifact contract. It owns no vocabulary (rswb_plan.h),
 *   no worker (rswb_worker.h), no event encoding (rswb_pmon.h) and no reset
 *   protocol (coherence/rsf_reset.h).
 *
 *   HOST-ONLY, ds §9.5. This experiment never drives the traffic generator,
 *   never writes the BAR, never sets `target_hdm` and never enters Device
 *   Bias -- so preflight asks for `need_bar = 0`. The target being HDM is not
 *   a reason to add one unrelated MMIO access.
 *
 *   THE ORDER INSIDE ONE CELL IS ds §3.6 AND IT IS NOT NEGOTIABLE:
 *
 *       park -> cleanup previous dirty lines -> rsf_reset (OUTSIDE every
 *       window) -> rotate the active window and re-shard -> warm to
 *       stationarity -> WORK window -> matched IDLE/ambient window -> stop,
 *       dump raw -> write the row -> write-cleanup and recovery
 *
 *   THE RESET IS OUTSIDE THE COUNTER WINDOWS BY CONSTRUCTION. The shutter is
 *   closed while it runs and the WORK delta is taken between two snapshots
 *   that both happen after it, so the reset's tens of millions of uncore
 *   events cannot reach the numbers it exists to make reproducible.
 *
 *   TWO WINDOWS PER PASS, AND THE IDLE ONE RUNS BALLAST RATHER THAN PARKING.
 *   Letting the cores idle for the ambient window would raise the sampling
 *   core's turbo bin, and that difference would land in the very latency the
 *   two windows are being differenced for.
 */

#include <ctype.h>
#include <signal.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <immintrin.h>
#include <numa.h>

#include "coherence/rsf_reset.h"
#include "device/hdm_discover.h"
#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"
#include "platform/plat_samples.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

/* The repo's header-only clflushopt shim. It is INLINE ASM rather than the
 * _mm_clflushopt intrinsic on purpose: the intrinsic needs -mclflushopt, and
 * `make check` has to stay green on any x86-64 laptop. The shim declares its
 * feature flag `extern` so that whichever program uses it owns the single
 * definition -- this program does not link hi_chain.c, so it defines it here.
 * A future link that pulls hi_chain.c in as well would fail loudly at link
 * time rather than silently disagree about the flag. */
#include "../home_interference/hi_flush.h"

#include "rswb_plan.h"
#include "rswb_pmon.h"
#include "rswb_worker.h"

#define EXP_NAME "rsf_ws_bwlat"
#define MAX_CPUS 512
#define MAX_BINS 4096
/* Minimum IPQ events in a warm mark before BI/op stationarity is judged at
 * all. Below the RSF knee the whole IPQ delta IS the ambient, and a ratio
 * built from a handful of events swings by a factor of two between marks --
 * which rejected 43 of 64 formal cells on 2026-08-28 for a reason that was
 * noise, not instability. */
#define RSWB_BI_MARK_MIN 10000

int hi_flush_opt;   /* the single definition for hi_flush.h's extern */

/* A CAMPAIGN MUST BE STOPPABLE. exp_init() installs a SIGINT/SIGTERM handler
 * that restores the prefetcher and the cpufreq pin, but it does not END the
 * run -- so a Ctrl-C'd sweep kept going and had to be SIGKILLed, which skips
 * plat_cha_close() and leaves the uncore pinned and the global PMON freeze bit
 * to be cleared by hand (measured 2026-08-28). This flag is checked between
 * cells and inside both window loops, so an interrupt winds the run down
 * through the normal path: shutter closed, uncore restored, artifacts flushed. */
static volatile sig_atomic_t g_stop;

/* THE HANDLER RESTORES THE MACHINE ITSELF, and that is not belt-and-braces.
 * Installing this handler REPLACES the one exp_init() installed, and that one
 * was what put MSR 0x1a4 and the cpufreq pin back on a signal. Measured
 * 2026-08-28: with a handler that only set the stop flag, a SIGINT'd run wound
 * down through exp_finish() and still left 88 cpus at 0x2f. Both calls below
 * are async-signal-safe (bare pwrite on fds already open) and idempotent, so
 * exp_finish()'s own restore afterwards is a no-op.
 *
 * THE UNCORE PIN IS DELIBERATELY NOT TOUCHED HERE. It was taken with
 * plat_cha_uncore_pin(handle, ...), which saves the previous ratio INSIDE the
 * handle; plat_uncore_restore_all() is a different, process-global save that
 * this run never wrote. Calling it here restored nothing and only made the
 * comment claim otherwise -- MSR 0x620 was still 0x1717 after a SIGINT'd run
 * (2026-08-29). The pin's owner is plat_cha_close(), which g_stop steers the
 * run into; the runner is the outside witness that it happened. */
static void on_stop(int sig)
{
    (void)sig;
    g_stop = 1;
    plat_cpu_prefetch_restore_all();
    plat_cpu_freq_restore_all();
}

/* ---- options ------------------------------------------------------------ */

static const char *o_mode      = "ac";
static const char *o_op        = "read";
static const char *o_pattern   = "permute";
static const char *o_paths     = "s0_s0dram,s0_s1dram,s0_hdm,s1_hdm";
static const char *o_ws        = "";        /* "" -> the full 13-point ladder */
static const char *o_passes    = "";        /* "" -> mode default             */
static const char *o_label     = "";
static const char *o_lowrate_src = "";
static long long o_reps        = 5;
static long long o_dense_reps  = 7;
static long long o_workers     = 0;         /* 0 -> ds 3.3 rule-1 floor       */
static const char *o_wcand     = "22,24,26,28,30";
static long long o_batch       = 8;
static long long o_sample_per  = 256;
static long long o_samples_min = 8192;
static long long o_sample_cap  = 65536;
static double    o_lowrate     = 0.0;       /* absolute ops/s from sweep B    */
/* Spec 2026-09-11 fixed-rate-ws-rerun §3.2: the `fixed` mode's ABSOLUTE
 * offered rate for the whole pool, given by the user. No default. */
static double    o_fixed_ops   = 0.0;
static double    o_ceiling     = 0.0;       /* Mops/s; 0 -> measure it        */
static long long o_reset_lines = 1572864;   /* 96 MiB, the predecessor's pool */
static int       o_reset_node  = -1;        /* -1 -> the HDM node             */
static int       o_hdm_node    = -1;        /* -1 -> hdm_discover()           */
static long long o_l2_bytes    = 0;         /* 0 -> sysfs                     */
static long long o_uncore      = 0x17;      /* 2.3 GHz                        */
static long long o_seed        = 20260828;
static double    o_min_work_s  = 2.0;
static double    o_max_work_s  = 30.0;
static double    o_max_warm_s  = 20.0;
static int       o_core_wit    = 0;
static int       o_no_reset    = 0;
/* PLAT_CPU_TURBO_FLOOR_NS (26 ns) is the SINGLE-CORE turbo bin. This pool
 * ramps 22 physical cores at once, and an all-core-loaded package sits one
 * bin lower by design: 27 ns measured here is 89 cycles at 3.30 GHz, which is
 * turbo-class. The failure G_FREQ exists to catch is a core parked at base or
 * below -- 44 ns is 2.0 GHz and 113 ns is 0.8 GHz -- so the threshold for a
 * many-core pool is set here and written into every row and the manifest,
 * rather than inheriting a constant calibrated for one core. */
static double    o_ramp_floor  = 32.0;
/* A busy SMT sibling is a co-tenant of the very core being measured, so
 * G_TOPOLOGY has to notice one. The allowance is a FRACTION of the cell's own
 * wall time summed over the siblings, not a fixed jiffy count: a fixed count
 * is either meaningless on a long cell or unreachable on a short one. */
static double    o_sib_busy    = 0.01;
static double    o_balance_max = 1.25;
/* ---- ds rev 2 knobs ---------------------------------------------------- */
/* The epoch-lead credit. Both must be > 0 for `balanced_unpaced` to differ
 * from `unpaced` at all; Phase 0 picks them on the three control paths by the
 * <1% overhead rule and formal freezes them. */
static long long o_epoch_group = 4;
static long long o_lead_max    = 2;
/* "auto" -> rswb_mode_needs_sampling(mode): on for lowrate/queue/pilot, off
 * for the two bandwidth modes. `on`/`off` force it, which is what the §4.5
 * sampling A/B needs. */
static const char *o_sampling  = "auto";
/* The sampler's INDEX in the worker list. Fixed at pool start because only
 * that worker gets a pre-faulted sample array, so rotating it means a fresh
 * process -- exactly how §4.5 runs the rotation. */
static long long o_sample_wk   = 0;
/* worker i walks shard (i + R) mod worker_count. formal is 0; §4.5's
 * `d_shard` arm rotates it with the seed held fixed. */
static long long o_shard_rot   = 0;
/* Which of A+C's three cells to run. ds rev 2 §4.4 freezes the formal set as
 * all three; §4.5's discriminator wants `unpaced` alone, and staging a rerun
 * wants to be able to say so rather than to comment out a loop. */
static const char *o_ac_modes  = "lowrate,balanced_unpaced,unpaced";
/* ds rev 2 §4.5's two discriminator arms need to move ONE of {which shard a
 * CPU walks, which addresses a shard covers} while holding the other still.
 * Formal leaves both off: the window rotates per rep (ds §3.2) and the shard
 * assignment does not. */
static int       o_fixed_window = 0;   /* active_base stops depending on rep */
static int       o_rot_per_rep  = 0;   /* rotation becomes (R + rep) % nwk   */
/* ---- 2026-08-29 queue-load patch knobs (§3.1) -------------------------- */
/* The per-row ceiling calibration. Five cells, at least three admitted, and
 * IQR/median <= 0.05, all frozen by the patch; they are options only so a
 * smoke run can shorten the calibration and so the manifest records the
 * values that were actually enforced. */
static long long o_cal_reps    = 5;
static double    o_cal_iqr     = 0.05;
#define RSWB_CAL_MIN_N 3
/* Comma list of six own_ceiling_mops, in RSWB_QROW order, to SKIP stage 1.
 * For the dry run and the smoke only: a ceiling measured in another run is
 * not evidence about this run's machine state, and both the report and the
 * manifest say so wherever it is used. */
static const char *o_br_ceilings = "";
static double    o_br_ceil[RSWB_NQROW];
static int       o_br_ceil_n   = 0;
/* WHICH queue rows the BR phase sweeps. Empty = RSWB_QROW, the patch's frozen
 * six. A comma list of `path@ws` REPLACES them, so adding a working set is an
 * explicit, manifest-recorded act rather than a silent edit of the constant --
 * and a partial re-run of one row stays possible without pretending it was the
 * whole matrix. The row index the sampler rotation uses is the position in
 * THIS list, which is why the list itself is written to the manifest. */
#define RSWB_MAX_BRROW 12
static const char *o_br_rows = "";
static rswb_qrow_t o_qrow[RSWB_MAX_BRROW];
static int       o_nqrow = 0;

static const plat_opt_t OPTS[] = {
    { "mode",        PLAT_OPT_STR, &o_mode,       "pilot|queue|br|ac (default ac; br = the per-row relative queue load)" },
    { "op",          PLAT_OPT_STR, &o_op,         "read|write" },
    { "pattern",     PLAT_OPT_STR, &o_pattern,    "permute|sequential (formal is permute)" },
    { "paths",       PLAT_OPT_STR, &o_paths,      "comma list of path_id" },
    { "ws-mb",       PLAT_OPT_STR, &o_ws,         "comma list of ws_display_mb; empty = the 13-point ladder" },
    { "passes",      PLAT_OPT_STR, &o_passes,     "comma list of PMON pass names; empty = the mode default" },
    { "reps",        PLAT_OPT_U64, &o_reps,       "repetitions (ds 4.2/4.4: 5)" },
    { "dense-reps",  PLAT_OPT_U64, &o_dense_reps, "repetitions on 14..24 MB (ds 4.4: 7)" },
    { "workers",     PLAT_OPT_U64, &o_workers,    "worker count; 0 = the ds 3.3 rule-1 floor" },
    { "worker-candidates", PLAT_OPT_STR, &o_wcand, "pilot ladder of physical-core counts" },
    { "batch-lines", PLAT_OPT_U64, &o_batch,      "pacing token in lines" },
    { "sample-period", PLAT_OPT_U64, &o_sample_per, "serialized sample every N ops" },
    { "samples-min", PLAT_OPT_U64, &o_samples_min, "G_SAMPLE floor (ds 5.4: 8192)" },
    { "sample-cap",  PLAT_OPT_U64, &o_sample_cap, "sample slots per window; a full array truncates the vector and sets samples_capped" },
    { "lowrate-ops-s", PLAT_OPT_DBL, &o_lowrate,  "sweep A's absolute rate, selected by sweep B" },
    { "lowrate-source", PLAT_OPT_STR, &o_lowrate_src, "the B run id/hash that selected it" },
    { "fixed-ops-s", PLAT_OPT_DBL, &o_fixed_ops,  "mode fixed: the absolute offered rate, ops/s for the whole pool (spec 2026-09-11 fixed-rate-ws-rerun 3.2)" },
    { "ceiling-mops", PLAT_OPT_DBL, &o_ceiling,   "reference_ceiling(op); 0 = measure it" },
    { "reset-lines", PLAT_OPT_U64, &o_reset_lines, "RSF saturate pool, in lines" },
    { "reset-node",  PLAT_OPT_INT, &o_reset_node, "reset pool node; -1 = the HDM node" },
    { "hdm-node",    PLAT_OPT_INT, &o_hdm_node,   "HDM NUMA node; -1 = discover" },
    { "l2-bytes",    PLAT_OPT_U64, &o_l2_bytes,   "per-core L2; 0 = sysfs" },
    { "uncore-ratio", PLAT_OPT_U64, &o_uncore,    "uncore pin ratio (0x17 = 2.3 GHz)" },
    { "seed",        PLAT_OPT_U64, &o_seed,       "run seed" },
    { "min-work-s",  PLAT_OPT_DBL, &o_min_work_s, "WORK window floor in seconds" },
    { "max-work-s",  PLAT_OPT_DBL, &o_max_work_s, "WORK window ceiling in seconds" },
    { "max-warm-s",  PLAT_OPT_DBL, &o_max_warm_s, "warm ceiling in seconds" },
    { "core-witness", PLAT_OPT_FLAG, &o_core_wit, "record the sample worker's cache level mix" },
    { "no-reset",    PLAT_OPT_FLAG, &o_no_reset,  "skip the RSF saturate reset (pilot only)" },
    { "ramp-floor-ns", PLAT_OPT_DBL, &o_ramp_floor, "G_FREQ ceiling on the pool's worst ramp bracket floor" },
    { "sib-busy",    PLAT_OPT_DBL, &o_sib_busy,   "G_TOPOLOGY: max fraction of a cell an SMT sibling may be busy" },
    { "balance-max", PLAT_OPT_DBL, &o_balance_max, "G_POOL_SPLIT: max worker spread (max/min, sampler excluded)" },
    { "epoch-group", PLAT_OPT_U64, &o_epoch_group, "balanced_unpaced: publish progress every N complete epochs" },
    { "epoch-lead-max", PLAT_OPT_U64, &o_lead_max, "balanced_unpaced: groups a worker may lead the pool by; 0 = free running" },
    { "sampling",    PLAT_OPT_STR, &o_sampling,   "auto|on|off (auto = on for lowrate/fixed/queue/pilot, off for bandwidth cells)" },
    { "sample-worker", PLAT_OPT_U64, &o_sample_wk, "index of the sampling worker in the pool" },
    { "shard-rotate", PLAT_OPT_U64, &o_shard_rot, "worker i walks shard (i + R) mod worker_count; formal is 0" },
    { "ac-modes",    PLAT_OPT_STR, &o_ac_modes,   "comma list of the A+C cells to run: lowrate|balanced_unpaced|unpaced|fixed" },
    { "fixed-window", PLAT_OPT_FLAG, &o_fixed_window, "discriminator: the active window stops rotating with rep" },
    { "shard-rotate-per-rep", PLAT_OPT_FLAG, &o_rot_per_rep, "discriminator: shard rotation becomes (--shard-rotate + rep)" },
    { "cal-reps",    PLAT_OPT_U64, &o_cal_reps,   "br: balanced_unpaced calibration cells per queue row (patch 3.1: 5)" },
    { "cal-iqr",     PLAT_OPT_DBL, &o_cal_iqr,    "br: ceiling on IQR/median of a row's calibration (patch 3.1: 0.05)" },
    { "br-rows",     PLAT_OPT_STR, &o_br_rows,    "br: comma list of path@ws to sweep; empty = the frozen six queue rows" },
    { "br-ceilings", PLAT_OPT_STR, &o_br_ceilings, "br: six own_ceiling_mops in RSWB_QROW order, comma-separated -- SKIPS the calibration (dry run and smoke only)" },
    { "label",       PLAT_OPT_STR, &o_label,      "free-text run label" },
    { NULL, 0, NULL, NULL }
};

/* ---- resolved run state ------------------------------------------------- */

typedef struct {
    int    ncpu;
    int    pkg[MAX_CPUS];
    int    core[MAX_CPUS];
    int    primary[MAX_CPUS];        /* 1 = lowest cpu of its (pkg, core)   */
    int    sibling[MAX_CPUS];        /* the other SMT thread, or -1         */
    int    pcore[2][MAX_CPUS];       /* per-socket primary cpu list         */
    int    npcore[2];
    int    node_of_pkg[2];
    int    hdm_node;
    size_t l2_bytes;
} topo_t;

typedef struct {
    exp_ctx_t   *ctx;
    topo_t       topo;
    rswb_op_t    op;
    rswb_pat_t   pattern;
    int          nworker;
    /* ONE POOL PER REQUESTER SOCKET, ds §3.1. Three paths issue from S0 and
     * `s1_hdm` issues from S1, and all four must appear on ONE figure with
     * the SAME worker count, shard split and seed family -- so the socket
     * cannot be a property of the run. Both pools are started once and the
     * idle one PARKS (a _mm_pause spin, no memory traffic) while the other
     * measures. That is symmetric: every cell is measured with one socket
     * running and the other parked, on both sockets. Tearing a pool down and
     * rebuilding it per path would instead cost a ~6 s ramp per path change
     * and would make the two sockets' cells differ in machine state. */
    int          sock_used[2];
    /* The sampler's index in the pool. -1 when this run never samples, which
     * makes the balance exclusion a no-op -- the right answer, since with no
     * sampler there is no outlier to leave out. */
    int          sample_idx;
    int          sample_worker_cpu[2];
    char         worker_cpus[2][512];
    int          wcpu[2][RSWB_MAX_WORKERS];
    rswb_worker_t *pool[2];
    plat_cha_t  *cha;
    rsf_reset_t  reset;
    plat_buf_t   buf[RSWB_PATH_N];   /* one 32 MB buffer per path           */
    int          buf_ok[RSWB_PATH_N];
    long long    msr_1a4;
    char         git_sha[64], host_id[128], boot_id[64], run_id[64];
    long         cell_seq;
    double       ceiling_mops;
    /* THE LAST CELL run_cell() COMPLETED, for the one caller that has to read
     * a cell back: `B-relative`'s per-row ceiling calibration (2026-08-29
     * patch §3.1) needs each calibration cell's `uniform_progress_mops` AND
     * its uniform verdict, and only run_cell() computes either. Cleared on
     * ENTRY to run_cell, so a refused or interrupted cell leaves NAN/0 here
     * rather than the previous cell's numbers. */
    double       last_uniform_mops;
    int          last_uniform_ok;
    char         last_cell_id[128];
    double       uncore_hz;
    int          fail;
    int          interrupted;   /* a signal discarded at least one cell */
} run_t;

/* The pool that issues @p's traffic. Every cell goes through this: nothing
 * else may reach R->pool[] directly. */
static rswb_worker_t *pool_of(run_t *R, rswb_path_t p)
{
    return R->pool[rswb_path_requester_socket(p)];
}

/* One MSR of one cpu, opened and closed on the spot. Only used for the two
 * uncore-ratio witnesses, which are read twice per run and never in a window. */
static long long msr_peek(int cpu, uint32_t addr)
{
    int fd = -1;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0 || fd < 0) return -1;
    const uint64_t v = read_msr(fd, addr);
    close(fd);
    return (long long)v;
}

/* ---- small helpers ------------------------------------------------------ */

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int read_first_line(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(buf, (int)n, f)) { fclose(f); return -1; }
    fclose(f);
    buf[strcspn(buf, "\n")] = 0;
    return 0;
}

/* Parse a comma list of ints into @out; returns the count or -1. */
static int parse_ints(const char *s, int *out, int max)
{
    if (!s || !*s) return 0;
    int n = 0;
    const char *p = s;
    while (*p) {
        char *e;
        const long v = strtol(p, &e, 10);
        if (e == p) return -1;
        if (n >= max) return -1;
        out[n++] = (int)v;
        p = e;
        while (*p == ',' || isspace((unsigned char)*p)) p++;
    }
    return n;
}

/* ---- topology ----------------------------------------------------------- */

/* Discovered, never hard-coded: ds §3.1 forbids writing this rig's cpu 0/32
 * into the experiment's semantics just because that is what it happens to be
 * today. */
static int topo_discover(topo_t *t)
{
    char path[256], buf[256];
    memset(t, 0, sizeof(*t));
    t->hdm_node = -1;
    t->node_of_pkg[0] = t->node_of_pkg[1] = -1;

    for (int c = 0; c < MAX_CPUS; c++) {
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", c);
        if (access(path, R_OK) != 0) break;
        t->pkg[c]  = plat_cpu_pkg(c);
        t->core[c] = plat_cpu_core_id(c);
        t->sibling[c] = -1;
        t->ncpu = c + 1;
    }
    if (t->ncpu <= 0) return -1;

    for (int c = 0; c < t->ncpu; c++) {
        int first = c;
        for (int d = 0; d < c; d++)
            if (t->pkg[d] == t->pkg[c] && t->core[d] == t->core[c]) {
                first = d; break;
            }
        t->primary[c] = (first == c);
        if (first != c) { t->sibling[c] = first; t->sibling[first] = c; }
    }
    for (int c = 0; c < t->ncpu; c++) {
        const int s = t->pkg[c];
        if (s < 0 || s > 1 || !t->primary[c]) continue;
        if (t->npcore[s] < MAX_CPUS) t->pcore[s][t->npcore[s]++] = c;
    }
    if (t->npcore[0] <= 0 || t->npcore[1] <= 0) return -1;

    for (int s = 0; s < 2; s++)
        t->node_of_pkg[s] = numa_node_of_cpu(t->pcore[s][0]);

    if (o_hdm_node >= 0) t->hdm_node = o_hdm_node;
    else if (hdm_discover(&t->hdm_node) != 0) t->hdm_node = -1;

    if (o_l2_bytes > 0) {
        t->l2_bytes = (size_t)o_l2_bytes;
    } else {
        /* index2 is the unified L2 on this part; the value is "2048K". */
        if (read_first_line("/sys/devices/system/cpu/cpu0/cache/index2/size",
                            buf, sizeof buf) == 0) {
            char *e; const long v = strtol(buf, &e, 10);
            size_t mul = 1;
            if (*e == 'K' || *e == 'k') mul = 1024;
            else if (*e == 'M' || *e == 'm') mul = 1024 * 1024;
            t->l2_bytes = (size_t)v * mul;
        }
        if (!t->l2_bytes) t->l2_bytes = 2u << 20;   /* the rig's measured value */
    }
    return 0;
}

/* The target NUMA node of one path. -1 when it cannot be resolved (an HDM
 * path on a machine with no discovered HDM node), which is a hard refusal
 * rather than a silent fallback to node 0. */
static int path_target_node(const topo_t *t, rswb_path_t p)
{
    switch (p) {
    case RSWB_PATH_S0_S0DRAM: return t->node_of_pkg[0];
    case RSWB_PATH_S0_S1DRAM: return t->node_of_pkg[1];
    case RSWB_PATH_S0_HDM:
    case RSWB_PATH_S1_HDM:    return t->hdm_node;
    default:                  return -1;
    }
}

/* ---- SMT sibling idleness (G_TOPOLOGY) ---------------------------------- */

/* Busy jiffies of one cpu, from /proc/stat. Two SMT threads share a core's
 * execution resources, so a busy sibling is not a neighbour -- it is a
 * co-tenant of the very core being measured. This is the checkable half of
 * "SMT sibling must be idle": we can prove nothing of OURS runs there, and we
 * can measure whether anything ELSE did. */
static int siblings_busy(const topo_t *t, const int *cpus, int n,
                         unsigned long long *out)
{
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return -1;
    char line[512];
    unsigned long long busy = 0;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "cpu", 3) != 0 || !isdigit((unsigned char)line[3]))
            continue;
        int c; unsigned long long u, ni, sy, id;
        if (sscanf(line, "cpu%d %llu %llu %llu %llu", &c, &u, &ni, &sy, &id) != 5)
            continue;
        for (int i = 0; i < n; i++) {
            if (cpus[i] < 0 || cpus[i] >= t->ncpu) continue;
            if (t->sibling[cpus[i]] != c) continue;
            busy += u + ni + sy;
        }
    }
    fclose(f);
    *out = busy;
    return 0;
}

/* ---- buffers ------------------------------------------------------------ */

static int buffers_alloc(run_t *R, const rswb_path_t *paths, int npath)
{
    for (int i = 0; i < npath; i++) {
        const rswb_path_t p = paths[i];
        if (R->buf_ok[p]) continue;
        const int node = path_target_node(&R->topo, p);
        if (node < 0) {
            fprintf(stderr, "REFUSED: path %s has no resolvable target node "
                    "(HDM not discovered?)\n", rswb_path_id(p));
            return -1;
        }
        /* ds §3.2: a FIXED 32 MB maximum buffer on 2M pages, allocated once
         * and never resized. The working-set ladder moves the ACTIVE WINDOW
         * inside it -- shrinking the allocation instead is exactly the
         * mistake that once reported a conflict knee as a capacity. */
        if (plat_buf_alloc(&R->buf[p], RSWB_MAX_ALLOC_B, node,
                           PLAT_PAGE_2M) != 0) {
            fprintf(stderr, "REFUSED: %s: 32 MB of 2M pages on node %d failed. "
                    "This allocator never falls back to 4 KiB (ds 9.3).\n",
                    rswb_path_id(p), node);
            return -1;
        }
        R->buf_ok[p] = 1;
    }
    return 0;
}

static void buffers_free(run_t *R)
{
    for (int p = 0; p < RSWB_PATH_N; p++)
        if (R->buf_ok[p]) { plat_buf_free(&R->buf[p]); R->buf_ok[p] = 0; }
}

/* G_DISJOINT: the measured buffer, the reset pool and each other must not
 * share a physical page. */
static int disjoint_ok(const run_t *R, rswb_path_t p)
{
    uint64_t alo[64], ahi[64], blo[64], bhi[64];
    const plat_buf_t *b = &R->buf[p];
    size_t na = b->nchunks < 64 ? b->nchunks : 64;
    for (size_t i = 0; i < na; i++) {
        alo[i] = b->chunks[i].phys;
        ahi[i] = b->chunks[i].phys + b->chunks[i].bytes;
    }
    if (b->nchunks > 64) return 0;           /* truncated == not proved */
    const size_t nb_all = rsf_reset_pa_span(&R->reset, blo, bhi, 64);
    if (nb_all > 64) return 0;
    if (!nb_all) return 1;                   /* no reset pool: nothing to hit */
    return rswb_pa_disjoint(alo, ahi, na, blo, bhi, nb_all);
}

/* ---- the write cleanup (ds §9.4) ---------------------------------------- */

/* Ordinary writes leave dirty private lines behind. Before the next cell's
 * reset -- and before the process exits -- every active line must be flushed
 * and its payload verified, or the next cell measures this one's writeback.
 * Returns 1 when every checked line carried this worker's payload. */
static int write_cleanup(run_t *R, rswb_path_t p, long active_base,
                         const rswb_shard_t *sh, int nsh, long buf_lines)
{
    if (R->op != RSWB_OP_WRITE) return 1;
    int ok = 1;
    char *base = (char *)R->buf[p].base;
    for (int i = 0; i < nsh; i++) {
        for (long k = 0; k < sh[i].n; k++) {
            const long j = sh[i].first + k;
            long line = active_base + j;
            if (line >= buf_lines) line -= buf_lines;
            volatile uint64_t *q = (volatile uint64_t *)
                (base + (size_t)line * RSWB_LINE + RSWB_STORE_OFF);
            if (!rswb_payload_ok(*q, i, j)) ok = 0;
            hi_flush_line(q);
        }
    }
    _mm_sfence();
    return ok;
}

/* ---- one measured window ------------------------------------------------ */

typedef struct {
    double   ns;
    uint64_t ops;
    int      epochs;
    uint64_t partial;
    double   bin_cv;
    long     nsample;
    int      capped;
    /* THE SAMPLES ARE COPIED OUT HERE, INSIDE THE WINDOW. The matched IDLE
     * window that follows re-arms the pool, and arm() clears the sample
     * array -- so a caller that read the vector after the IDLE window got an
     * empty one and every latency column came out 0. */
    uint64_t *samp;
    plat_cha_delta_t d;
    int      have_counters;
    /* The 100 ms achieved-rate bins, ds section 7. They are what shows a
     * window was a steady load rather than one burst and a silence, so a
     * rate_bin_cv that fails G_RATE has to be inspectable. */
    double  *bins;
    int      nbin;
    /* The SAME bins taken on uniform progress (ds rev 2 §4.4). G_RATE judges
     * this one's CV; the aggregate's is kept beside it because under the
     * credit the two say different things and a reader needs both. */
    double  *ubins;
    int      nubin;
    double   ubin_cv;
    int      line_dirty;   /* a worker had non-zero ops at the barrier      */
    int      interrupted;  /* the window was cut short by a signal          */
    /* Per-worker balance. `measure_epochs` is a MINIMUM and `achieved_mops` is
     * a SUM, so the two disagree exactly when one worker lags -- and then the
     * question "which one, and by how much" has to be answerable from the
     * artifacts rather than by re-running with a printf. */
    int      nw;
    double   balance;      /* max/min worker ops; NAN when nw < 2 */
    /* THE SAME SPREAD WITH THE SAMPLE WORKER LEFT OUT (ds rev 2 §5.4). It is
     * what G_POOL_SPLIT judges: the sampler inserts a serialized operation
     * every `sample_period_ops`, so it is the pool's slowest worker almost by
     * construction -- and it sits in the denominator of max/min. */
    double   balance_no_sampler;
    int      w_cpu[64], w_ep[64], w_shard[64], w_lead[64];
    uint64_t w_ops[64];
    long     w_ns[64], w_lines[64];
    uint64_t w_busy_ns[64], w_wait_ns[64];
    /* Service rate in ops/s, ops / busy_ns, credit wait excluded. Under the
     * epoch-lead credit every worker ends with nearly the same op count, so
     * this -- not `w_ops` -- is what carries the split. */
    uint64_t w_rate[64];
    double   rate_q[5];    /* min, p10, p50, p90, max, in ops/s            */
    int      fast_n, slow_n;
    int      lead_worst;
    /* raw sum(ops)/t and the uniform min_i(ops_i/n_i)*lines/t, BOTH from this
     * one window and never plotted on one line (ds rev 2 §7). */
    double   raw_ops, uniform_ops;
} win_t;

/* Run ONE window with the shutter open, sampling the aggregate op counter on
 * a 100 ms bin so `rate_bin_cv` can show the load was steady rather than one
 * burst and a silence. Stops when every stop condition in ds §3.6 is met, or
 * at @max_s. @snap_a is taken with the shutter CLOSED before the window. */
static void run_window(run_t *R, rswb_worker_t *P, win_t *w,
                       double min_s, double max_s,
                       long samples_min, int mode_run)
{
    plat_cha_snap_t a, b;
    double bins[MAX_BINS], ubins[MAX_BINS];
    int nbin = 0, nubin = 0;

    memset(w, 0, sizeof(*w));

    if (R->cha) { plat_cha_shutter(R->cha, 1); plat_cha_snap(R->cha, &a); }

    /* THE TWO-PHASE BARRIER, with the shutter and the clock BETWEEN the two
     * phases: every worker is at the line with zero operations before the
     * shutter opens, and none of them runs until t0 has been taken. */
    const int up = rswb_worker_arrive(P);
    if (up == 0 && !rswb_worker_at_line_clean(P))
        w->line_dirty = 1;                 /* a worker issued before start */
    if (R->cha) plat_cha_shutter(R->cha, 0);
    const double t0 = mono_s();
    rswb_worker_release(P);

    double t_prev = t0;
    uint64_t o_prev = 0;
    double   u_prev = 0.0;
    for (;;) {
        struct timespec ts = { 0, 100 * 1000 * 1000 };   /* 100 ms bins */
        nanosleep(&ts, NULL);
        const double now = mono_s();
        const uint64_t ops = rswb_worker_ops(P);
        const double uops = rswb_worker_uniform_ops_live(P);
        if (nbin < MAX_BINS && now > t_prev) {
            bins[nbin++] = (double)(ops - o_prev) / (now - t_prev);
            if (uops >= u_prev)
                ubins[nubin++] = (uops - u_prev) / (now - t_prev);
        }
        t_prev = now; o_prev = ops; u_prev = uops;

        const double el = now - t0;
        if (g_stop || el >= max_s) break;
        if (el < min_s) continue;
        if (!mode_run) break;                     /* ballast: duration only  */
        if (rswb_worker_min_epochs_live(P) < 8) continue;
        long ns = 0; (void)rswb_worker_samples(P, &ns);
        if (ns < samples_min) continue;
        break;
    }

    const int parked = rswb_worker_end(P) || up;
    const double t1 = mono_s();
    if (R->cha) { plat_cha_shutter(R->cha, 1); plat_cha_snap(R->cha, &b); }

    w->ns      = (t1 - t0) * 1e9;
    w->ops     = rswb_worker_completed(P);
    w->epochs  = rswb_worker_min_epochs(P);
    w->partial = rswb_worker_partial_ops(P);
    w->capped  = rswb_worker_samples_capped(P);
    {
        const uint64_t *v = rswb_worker_samples(P, &w->nsample);
        if (v && w->nsample > 0) {
            w->samp = malloc((size_t)w->nsample * sizeof(uint64_t));
            if (w->samp)
                memcpy(w->samp, v, (size_t)w->nsample * sizeof(uint64_t));
            else
                w->nsample = 0;
        }
    }
    if (parked != 0) w->epochs = -1;              /* voids the cell          */

    /* BIN 0 IS STILL DROPPED. The two-phase barrier removes the release skew
     * in principle, but "the protocol is now correct" is a claim the pool's
     * stress regression has to carry, not a claim a CV should quietly depend
     * on. Re-admitting bin 0 is a separate change, gated on that test. */
    /* BIN 0 IS DROPPED FROM BOTH, for the reason above. */
#define BIN_CV(arr, cnt, out) do {                                            \
        double m_ = 0, s_ = 0; int n_ = 0;                                    \
        for (int i = 1; i < (cnt); i++) { m_ += (arr)[i]; n_++; }             \
        if (n_ > 1) {                                                         \
            m_ /= n_;                                                         \
            for (int i = 1; i < (cnt); i++)                                   \
                s_ += ((arr)[i] - m_) * ((arr)[i] - m_);                      \
            s_ = sqrt(s_ / (n_ - 1));                                         \
            (out) = (m_ > 0) ? s_ / m_ : NAN;                                 \
        } else { (out) = NAN; }                                               \
    } while (0)
    BIN_CV(bins,  nbin,  w->bin_cv);
    BIN_CV(ubins, nubin, w->ubin_cv);
#undef BIN_CV

    /* Per-worker distribution, captured while the counters are stable. */
    for (int i = 0; i < RSWB_MAX_WORKERS && i < 64; i++) {
        rswb_wstat_t st;
        if (rswb_worker_stat(P, i, &st) != 0) break;
        w->w_cpu[i]     = st.cpu;
        w->w_shard[i]   = st.shard_id;
        w->w_lines[i]   = st.shard_lines;
        w->w_ops[i]     = st.ops;
        w->w_ep[i]      = st.epochs;
        w->w_ns[i]      = st.nsample;
        w->w_busy_ns[i] = st.busy_ns;
        w->w_wait_ns[i] = st.wait_ns;
        w->w_lead[i]    = st.lead_worst;
        if (st.lead_worst > w->lead_worst) w->lead_worst = st.lead_worst;
        w->nw = i + 1;
    }

    w->balance            = rswb_balance_excl(w->w_ops, w->nw, -1);
    w->balance_no_sampler = NAN;
    w->raw_ops     = 0.0;
    w->uniform_ops = 0.0;
    w->fast_n = w->slow_n = 0;
    for (int i = 0; i < 5; i++) w->rate_q[i] = NAN;

    if (w->nw > 0) {
        for (int i = 0; i < w->nw; i++) w->raw_ops += (double)w->w_ops[i];

        long active = 0;
        for (int i = 0; i < w->nw; i++) active += w->w_lines[i];
        w->uniform_ops = rswb_uniform_progress_ops(w->w_ops, w->w_lines,
                                                   w->nw, active);

        /* The sampler's INDEX in the pool, not its cpu. -1 when sampling is
         * off, which makes the exclusion a no-op -- the right answer, because
         * with no sampler there is no outlier to leave out. */
        w->balance_no_sampler = rswb_balance_excl(w->w_ops, w->nw,
                                                  R->sample_idx);

        rswb_worker_rates(w->w_ops, w->w_busy_ns, w->nw, w->w_rate);
        {
            static const double Q[5] = { 0.0, 0.10, 0.50, 0.90, 1.0 };
            plat_dist_q_u64(w->w_rate, (size_t)w->nw, Q, w->rate_q, 5);
        }
        rswb_thresh_t tq; rswb_thresh_default(&tq);
        rswb_split_classify(w->w_rate, w->nw, tq.slow_frac,
                            &w->fast_n, &w->slow_n);
    }

    if (nbin > 0) {
        w->bins = malloc((size_t)nbin * sizeof(double));
        if (w->bins) { memcpy(w->bins, bins, (size_t)nbin * sizeof(double));
                       w->nbin = nbin; }
    }
    if (nubin > 0) {
        w->ubins = malloc((size_t)nubin * sizeof(double));
        if (w->ubins) { memcpy(w->ubins, ubins, (size_t)nubin * sizeof(double));
                        w->nubin = nubin; }
    }

    if (R->cha) { plat_cha_delta(&a, &b, &w->d); w->have_counters = 1; }
}

/* ---- warm to stationarity (ds §3.6, G_STEADY) --------------------------- */

typedef struct {
    int    epochs;
    double rate_rel, bi_rel;
    int    interrupted;   /* a signal cut the warm short                    */
    int    bi_unstable;   /* BI was MEASURABLE and still moving at timeout  */
} warm_t;

static void warm_to_steady(run_t *R, rswb_worker_t *P, warm_t *out,
                           double max_s)
{
    memset(out, 0, sizeof(*out));
    out->rate_rel = NAN;
    out->bi_rel   = NAN;

    /* THE WARM PHASE ALWAYS WATCHES THE `primary` PASS'S IPQ WITNESS.
     * The caller programs RSWB_PMON_PRIMARY before calling and programs the
     * cell's own pass afterwards, because plat_cha_snap_slot() reads a SLOT,
     * not an event: slot 0 is TOR_INSERTS.IPQ only on `primary`, and is
     * TOR_OCCUPANCY.IPQ / RxC_OCCUPANCY.IPQ / TOR_OCCUPANCY.RRQ /
     * RRQ1_REJECT.ANY on the four queue passes. Reading slot 0 regardless of
     * pass meant RSWB_BI_MARK_MIN put its floor on an occupancy counter --
     * which sails over any event floor -- and the resulting "BI/op" then
     * rejected 55 of 90 formal cells on G_STEADY (2026-08-29).
     *
     * The warm phase gets its OWN open shutter so BI/op can be sampled at
     * epoch boundaries; it is closed again, and the pass reprogrammed, before
     * the WORK snapshot pair, so none of this traffic reaches the WORK delta. */

    /* An epoch at the small end of the ladder is well under a millisecond, so
     * marking at every epoch boundary would compare two rate estimates whose
     * own jitter is larger than the 5% band G_STEADY judges. */
    const double MARK_MIN_S = 0.20;

    if (rswb_worker_arrive(P) != 0) { out->interrupted = 1; return; }
    if (R->cha) plat_cha_shutter(R->cha, 0);
    rswb_worker_release(P);

    const double t0 = mono_s();
    double t_mark = t0;
    double rate_a = 0, rate_b = 0;      /* the last two CONSECUTIVE marks   */
    double bi_a = 0, bi_b = 0;
    int    bi_a_ok = 0, bi_b_ok = 0;    /* was each of those BI-measurable? */
    uint64_t o_mark = 0, ipq_mark = 0;
    int last_ep = 0, nmark = 0;
    int rate_ok = 0, bi_ok = 0, bi_seen = 0;

    for (;;) {
        struct timespec ts = { 0, 5 * 1000 * 1000 };
        nanosleep(&ts, NULL);
        const double now = mono_s();
        const int ep = rswb_worker_min_epochs_live(P);

        if (ep > last_ep && (nmark == 0 || now - t_mark >= MARK_MIN_S)) {
            const uint64_t ops = rswb_worker_ops(P);
            uint64_t ipq = 0;
            if (R->cha) {
                uint64_t v[PLAT_CHA_MAX];
                plat_cha_snap_slot(R->cha, 0, RSWB_PM_IPQ, v);
                for (int i = 0; i < PLAT_CHA_MAX; i++)
                    ipq += v[i] & 0xFFFFFFFFFFFFULL;   /* the 48-bit mask */
            }
            if (nmark > 0 && now > t_mark && ops > o_mark) {
                rate_a = rate_b;
                rate_b = (double)(ops - o_mark) / (now - t_mark);

                /* CONSECUTIVE marks only. A BI ratio built from two marks with
                 * an unmeasurable one between them compares two different
                 * stretches of the warm, so a mark below the numerator floor
                 * SHIFTS IN as "not measurable" rather than being skipped. */
                const uint64_t dipq = (ipq > ipq_mark) ? ipq - ipq_mark : 0;
                bi_a = bi_b; bi_a_ok = bi_b_ok;
                if (dipq >= RSWB_BI_MARK_MIN) {
                    bi_b = (double)dipq / (double)(ops - o_mark);
                    bi_b_ok = 1;
                    bi_seen = 1;
                } else {
                    bi_b = 0; bi_b_ok = 0;
                }
            }
            t_mark = now; o_mark = ops; ipq_mark = ipq;
            last_ep = ep; nmark++;
        }

        /* Stationarity is judged on the rate AND -- when it is measurable at
         * all -- on BI/op. ds section 3.6 asks the warm to continue "until the
         * last warm epoch's op rate and BI/op are stationary"; stopping on the
         * rate alone and then letting the gate reject the cell on the BI it
         * never waited for is the inversion that rejected two thirds of a
         * formal sweep. */
        rate_ok = 0; bi_ok = 0;
        if (last_ep >= 3 && nmark >= 3 && rate_a > 0) {
            const double mr = 0.5 * (rate_a + rate_b);
            rate_ok = (mr > 0 && fabs(rate_b - rate_a) / mr <= 0.05);
        }
        if (bi_a_ok && bi_b_ok) {
            const double mb = 0.5 * (bi_a + bi_b);
            bi_ok = (mb > 0 && fabs(bi_b - bi_a) / mb <= 0.10);
        }
        if (g_stop) { out->interrupted = 1; break; }
        if (rate_ok && (bi_ok || !(bi_a_ok && bi_b_ok))) break;
        if (now - t0 >= max_s) {
            /* A timeout with a MEASURABLE but still-moving BI is a failure,
             * not a success: say so instead of publishing the cell. */
            if (bi_a_ok && bi_b_ok && !bi_ok) out->bi_unstable = 1;
            break;
        }
    }

    rswb_worker_end(P);
    if (R->cha) plat_cha_shutter(R->cha, 1);

    out->epochs = last_ep;
    if (rate_a > 0 && rate_b > 0) {
        const double mr = 0.5 * (rate_a + rate_b);
        out->rate_rel = fabs(rate_b - rate_a) / mr;
    }
    /* Only two CONSECUTIVE measurable marks produce a number. Otherwise the
     * witness was never taken and the column stays EMPTY -- "not asked", which
     * rswb_gates() does not read as a failure. */
    if (bi_a_ok && bi_b_ok && bi_a > 0 && bi_b > 0) {
        const double mb = 0.5 * (bi_a + bi_b);
        out->bi_rel = fabs(bi_b - bi_a) / mb;
    }
    (void)bi_seen;
}

/* ---- the cell ----------------------------------------------------------- */

typedef struct {
    rswb_path_t path;
    int         ws_mb;
    rswb_mode_t mode;
    int         rep;
    double      target_ops_s;   /* < 0 = unpaced */
    int         pass;
    const char *phase;
    /* --- the 2026-08-29 queue-load patch's per-cell fields ---------------
     * EVERY ONE OF THESE IS INERT AT ZERO, because the cells elsewhere in
     * this file are built with positional aggregate initialisers and a field
     * whose "unset" value were -1 would silently become worker 0 or a 0.0
     * target fraction in all of them. A cell that leaves them alone behaves
     * exactly as it did under schema 3. */
    const char *queue_arm;       /* NULL -> "na"                            */
    double      own_ceiling;     /* this ROW's own ceiling in Mops/s; 0 = no
                                  * relative column is written               */
    double      target_fraction; /* target / own_ceiling; only read on a
                                  * relative cell, and 0 there means unpaced */
    int         sample_idx1;     /* 1-BASED pool index of this cell's
                                  * sampler. 0 = the run's fixed one.        */
} cell_t;

/* Build this cell's slices: the seed-rotated active base, the shard split and
 * each shard's affine permutation. Returns the shard count, or -1. */
static int build_slices(run_t *R, const cell_t *c, rswb_slice_t *sl,
                        rswb_shard_t *sh, long *active_base_out)
{
    const size_t ws = rswb_ws_bytes(c->ws_mb);
    if (!ws) return -1;
    const long total = (long)(ws / RSWB_LINE);
    const long buf_lines = (long)(R->buf[c->path].bytes / RSWB_LINE);

    if (rswb_shard_split(total, R->nworker, sh, RSWB_MAX_WORKERS) != R->nworker)
        return -1;

    /* ds §3.2: the active window is a seed-rotated subset, so it is not
     * permanently the buffer's low-address prefix. All four paths use the
     * same logical rotation, so a placement effect cannot separate them. */
    /* --fixed-window drops the rep term, so every repetition of a working set
     * covers the SAME physical lines. It is one half of ds rev 2 §4.5's
     * discriminator: with the addresses held still, anything that still moves
     * between repetitions moved because the shard assignment moved. */
    const uint64_t rs = rswb_mix64((uint64_t)o_seed
                                   ^ (o_fixed_window ? 0
                                      : ((uint64_t)c->rep << 40))
                                   ^ ((uint64_t)c->ws_mb << 8));
    const long active_base = (long)(rs % (uint64_t)buf_lines);
    *active_base_out = active_base;

    for (int i = 0; i < R->nworker; i++) {
        /* ds rev 2 §3.3/§4.5: worker i walks shard (i + R) mod nworker. R is
         * 0 for every formal cell. It is not a convenience -- it is the ONLY
         * way to ask whether the fast/slow fate of a split follows the
         * shard's addresses or the CPU that walks them, because it moves one
         * of those two while holding the seed, the active window and the
         * shard split itself fixed. The seed is derived from the SHARD id,
         * not the worker id, so rotating does not also re-draw the walk. */
        const long long rot = o_shard_rot + (o_rot_per_rep ? c->rep : 0);
        const int sid = (int)(((long long)i + rot) % R->nworker);
        const uint64_t es = rswb_mix64(rs ^ ((uint64_t)sid << 20));
        sl[i].buf_base    = R->buf[c->path].base;
        sl[i].buf_lines   = buf_lines;
        sl[i].active_base = active_base;
        sl[i].sh          = sh[sid];
        sl[i].shard_id    = sid;
        sl[i].epoch0      = 0;
        sl[i].epoch_seed  = es;
        if (c->path == RSWB_PATH_S0_S0DRAM || 1) {
            /* Same derivation for every path -- ds §3.4 requires the seed
             * derivation to be byte-identical across the four paths. */
        }
        if (R->pattern == RSWB_PAT_SEQUENTIAL) {
            sl[i].perm_a = 1;             /* the optional control only */
            sl[i].perm_b = 0;
        } else {
            sl[i].perm_a = rswb_perm_a(sh[sid].n, es);
            sl[i].perm_b = rswb_perm_b(sh[sid].n, es);
        }
    }
    return R->nworker;
}

/* Sum one slot over one socket, 48-bit masked by plat_cha_delta already. */
static double cha_sum(const plat_cha_delta_t *d, int sock, int slot)
{
    return (double)plat_cha_sum(d, sock, slot);
}

/* Does THIS cell run the serialized sampler? `auto` follows ds rev 2 §3.5 --
 * on for the modes that answer a latency question, off for the two bandwidth
 * modes -- and `on`/`off` force it, which is what §4.5's sampling A/B needs.
 * A run whose sampler index is out of range never samples at all. */
static int sampling_on(rswb_mode_t m)
{
    if (!strcmp(o_sampling, "on"))  return 1;
    if (!strcmp(o_sampling, "off")) return 0;
    return rswb_mode_needs_sampling(m);
}

/* The frozen `queue_arm` tokens (patch §6). They are compared by POINTER
 * nowhere and by strcmp everywhere, so a caller may pass a literal. */
#define RSWB_ARM_COMMON   "common"
#define RSWB_ARM_RELATIVE "relative"
#define RSWB_ARM_NA       "na"

/* 1 iff this cell is on the `B-relative` ladder, which is the ONE condition
 * that switches G_RATE for G_QUEUE_RATE and writes the relative-only
 * columns. */
static int cell_is_relative(const cell_t *c)
{
    return c->queue_arm && !strcmp(c->queue_arm, RSWB_ARM_RELATIVE);
}

static void run_cell(run_t *R, const cell_t *c)
{
    rswb_slice_t sl[RSWB_MAX_WORKERS];
    rswb_shard_t sh[RSWB_MAX_WORKERS];
    long active_base = 0;
    char cid[128];

    R->last_uniform_mops = NAN;
    R->last_uniform_ok   = 0;
    R->last_cell_id[0]   = 0;

    if (g_stop) return;
    rswb_cell_id(R->op, c->path, c->ws_mb, c->mode, c->target_ops_s,
                 c->rep, cid, sizeof cid);
    const rswb_pmon_pass_t *pass = rswb_pmon_pass(c->pass);
    const int rsock = rswb_path_requester_socket(c->path);
    rswb_worker_t *P = pool_of(R, c->path);
    if (!P) {
        plat_report_say(R->ctx->rep, "# REFUSED %s: socket %d has no pool\n",
                        cid, rsock);
        R->fail++;
        return;
    }

    /* --- 1. the RSF reset, OUTSIDE every window ------------------------- */
    int reset_ok = 1;
    if (!o_no_reset) {
        if (R->cha) plat_cha_shutter(R->cha, 1);
        rsf_reset_run(&R->reset);
        reset_ok = (R->reset.runs > 0);
    }

    /* --- 2. construct ---------------------------------------------------- */
    if (build_slices(R, c, sl, sh, &active_base) != R->nworker) {
        plat_report_say(R->ctx->rep, "# REFUSED %s: slice build failed\n", cid);
        R->fail++;
        return;
    }
    const int shard_ok = rswb_shard_ok(sh, R->nworker,
                                       (long)(rswb_ws_bytes(c->ws_mb) / RSWB_LINE));
    const size_t max_shard = rswb_shard_max_bytes(sh, R->nworker);

    /* --- 3. program this pass -------------------------------------------- */
    if (R->cha && pass)
        plat_cha_program(R->cha, pass->evt, RSWB_PMON_NSLOT);

    unsigned long long sib0 = 0, sib1 = 0;
    siblings_busy(&R->topo, R->wcpu[rsock], R->nworker, &sib0);

    /* --- 4. warm --------------------------------------------------------- */
    /* Both settings are per CELL and take effect at the next arm(), so they
     * are applied here -- with the pool parked -- and cover the warm, the
     * WORK window and the matched IDLE alike. The credit is armed ONLY for
     * `balanced_unpaced`: switching it on for a paced mode would be a second,
     * undeclared throttle on top of the pacer. */
    rswb_worker_set_sampling(P, sampling_on(c->mode));
    /* Patch §3.3: `B-relative` rotates the sampler per LOGICAL CELL, so every
     * matched PMON pass of one cell gets the same index -- the caller has
     * already computed it once, outside the pass loop. Everything else keeps
     * the run's fixed sampler. */
    const int sidx = c->sample_idx1 ? c->sample_idx1 - 1 : R->sample_idx;
    if (rswb_worker_set_sample_worker(P, sidx) != 0) {
        plat_report_say(R->ctx->rep,
                        "# REFUSED %s: sampler index %d could not be armed\n",
                        cid, sidx);
        R->fail++;
        return;
    }
    if (c->mode == RSWB_MODE_BALANCED)
        rswb_worker_set_credit(P, (int)o_epoch_group, (int)o_lead_max);
    else
        rswb_worker_set_credit(P, 0, 0);

    warm_t warm;
    if (rswb_worker_arm(P, sl, RSWB_WK_RUN, R->op, c->target_ops_s) != 0) {
        plat_report_say(R->ctx->rep, "# REFUSED %s: arm failed\n", cid);
        R->fail++;
        return;
    }
    warm_to_steady(R, P, &warm, o_max_warm_s);
    if (warm.interrupted) { R->interrupted = 1; return; }

    /* --- 5. program THIS pass, then WORK --------------------------------- */
    if (R->cha && pass)
        plat_cha_program(R->cha, pass->evt, RSWB_PMON_NSLOT);

    win_t work;
    rswb_worker_arm(P, sl, RSWB_WK_RUN, R->op, c->target_ops_s);
    /* ds 3.6's stop condition is max(2 s, 8 complete epochs, 8192 samples).
     * WITH SAMPLING OFF THE THIRD TERM MUST DROP OUT: a sample floor that can
     * never be reached is not a long window, it is an infinite one, and it
     * silently pinned every bandwidth cell at --max-work-s (30 s instead of
     * ~2 s, observed 2026-08-29 on the first rev-2 run). */
    run_window(R, P, &work, o_min_work_s, o_max_work_s,
               sampling_on(c->mode) ? o_samples_min : 0, 1);

    /* AN INTERRUPTED CELL IS NEVER PUBLISHED. It has been cleaned up -- the
     * shutter is closed and the workers are stopped -- but its window is
     * short of the floor, and a truncated window that still passes the gates
     * is exactly how three 0.7-1.8 s cells got written with
     * perf_admitted = 1 (2026-08-29). Rows already on disk stay; this one
     * does not join them. */
    if (work.interrupted || g_stop) {
        free(work.samp); free(work.bins); free(work.ubins);
        write_cleanup(R, c->path, active_base, sh, R->nworker,
                      (long)(R->buf[c->path].bytes / RSWB_LINE));
        R->interrupted = 1;
        plat_report_say(R->ctx->rep,
                        "# DISCARDED (interrupted) %s %s after %.3f s\n", cid,
                        pass ? pass->name : "-", work.ns / 1e9);
        return;
    }

    /* --- 6. matched IDLE / ambient --------------------------------------- */
    win_t idle;
    rswb_worker_arm(P, NULL, RSWB_WK_BALLAST, R->op, -1.0);
    {
        const double s = work.ns / 1e9;
        run_window(R, P, &idle, s, s + 0.2, 0, 0);
    }

    siblings_busy(&R->topo, R->wcpu[rsock], R->nworker, &sib1);
    const double cell_s = (work.ns + idle.ns) / 1e9;

    /* --- 7. reduce ------------------------------------------------------- */
    const long nsamp = work.nsample;
    const uint64_t *samp = work.samp;
    plat_dist_t dist; memset(&dist, 0, sizeof dist);
    double q[2] = { 0.95, 0.99 }, qv[2] = { NAN, NAN };
    if (samp && nsamp > 0) {
        plat_samples_label("%s.%s", cid, pass ? pass->name : "?");
        plat_dist_u64(samp, (size_t)nsamp, &dist);
        plat_dist_q_u64(samp, (size_t)nsamp, q, qv, 2);
    }

    const double secs = work.ns / 1e9;
    const double mops = (secs > 0) ? (double)work.ops / secs / 1e6 : NAN;

    rswb_row_t row; rswb_row_init(&row);
    row.run_id          = R->run_id;
    row.logical_cell_id = cid;
    row.pass_id         = pass ? pass->name : "";
    row.phase           = c->phase;
    row.mode            = c->mode;
    row.rep             = c->rep;
    row.op              = R->op;
    row.pattern         = R->pattern;
    row.path            = c->path;
    row.requester_socket = rswb_path_requester_socket(c->path);
    row.target_node     = path_target_node(&R->topo, c->path);
    row.ws_bytes        = (double)rswb_ws_bytes(c->ws_mb);
    row.ws_display_mb   = c->ws_mb;
    row.max_alloc_bytes = (double)RSWB_MAX_ALLOC_B;
    row.page_policy     = "2M";
    row.seed            = (uint64_t)o_seed;
    row.epoch_seed      = sl[0].epoch_seed;
    row.worker_count    = R->nworker;
    row.sample_worker_cpu = R->wcpu[rsock][sidx];
    row.sample_worker_index = sidx;
    row.worker_cpus     = R->worker_cpus[rsock];
    row.shard_count     = R->nworker;
    row.max_shard_bytes = (double)max_shard;
    row.unpaced         = (c->target_ops_s < 0);
    row.target_mops     = row.unpaced ? NAN : c->target_ops_s / 1e6;
    row.target_ops_s    = row.unpaced ? NAN : c->target_ops_s;
    row.achieved_mops   = mops;
    /* ds §2: a 64 B LINE-EQUIVALENT rate. It is NOT the fabric bytes -- a
     * read consumes one word and a write updates one payload word. */
    row.achieved_line_gbps = isfinite(mops) ? mops * 1e6 * RSWB_LINE / 1e9 : NAN;
    row.rate_bin_cv     = work.bin_cv;
    row.uniform_rate_bin_cv = work.ubin_cv;
    row.measure_ns      = work.ns;
    row.work_ns         = work.ns;
    row.idle_ns         = idle.ns;
    row.warm_epochs     = warm.epochs;
    row.measure_epochs  = work.epochs;
    row.completed_ops   = (double)work.ops;
    row.partial_epoch_ops = (double)work.partial;
    row.sample_count    = (double)nsamp;
    if (dist.n) {
        row.sample_p25_ns  = (double)host_tsc_to_ns((uint64_t)dist.p25);
        row.sample_p50_ns  = (double)host_tsc_to_ns((uint64_t)dist.p50);
        row.sample_p75_ns  = (double)host_tsc_to_ns((uint64_t)dist.p75);
        row.sample_p95_ns  = (double)host_tsc_to_ns((uint64_t)qv[0]);
        row.sample_p99_ns  = (double)host_tsc_to_ns((uint64_t)qv[1]);
        row.sample_mean_ns = (double)host_tsc_to_ns((uint64_t)dist.mean);
    }
    row.warm_rate_rel   = warm.rate_rel;
    row.warm_bi_rel     = warm.bi_rel;
    row.git_sha         = R->git_sha;
    row.host_id         = R->host_id;
    row.boot_id         = R->boot_id;
    row.cell_seq        = (double)R->cell_seq++;
    row.order_idx       = (double)c->pass;
    row.batch_lines     = (double)o_batch;
    row.sample_period_ops = (double)o_sample_per;
    row.uncore_ratio    = (double)o_uncore;
    row.msr_1a4         = (double)R->msr_1a4;
    row.reference_ceiling_mops = R->ceiling_mops > 0 ? R->ceiling_mops : NAN;
    row.lowrate_source  = o_lowrate_src;
    row.ramp_worst_ns   = (double)host_tsc_to_ns(rswb_worker_worst_ramp(P));
    row.l2_bytes        = (double)R->topo.l2_bytes;
    row.reset_lines     = o_no_reset ? 0 : (double)o_reset_lines;
    row.active_base_line = (double)active_base;
    row.samples_capped   = work.capped;
    row.worker_balance   = work.balance;

    /* --- ds rev 2 §7: the two bandwidths and the pool distribution ------- */
    {
        const int    bounded = rswb_mode_progress_bounded(c->mode);
        const int    credit  = (c->mode == RSWB_MODE_BALANCED);
        const double raw_m   = (secs > 0) ? work.raw_ops     / secs / 1e6 : NAN;
        const double uni_m   = (secs > 0) ? work.uniform_ops / secs / 1e6 : NAN;

        row.raw_aggregate_mops = raw_m;
        row.raw_aggregate_line_gbps =
            isfinite(raw_m) ? raw_m * 1e6 * RSWB_LINE / 1e9 : NAN;
        row.uniform_progress_mops = uni_m;
        row.uniform_progress_line_gbps =
            isfinite(uni_m) ? uni_m * 1e6 * RSWB_LINE / 1e9 : NAN;

        row.worker_rate_min = work.rate_q[0] / 1e6;
        row.worker_rate_p10 = work.rate_q[1] / 1e6;
        row.worker_rate_p50 = work.rate_q[2] / 1e6;
        row.worker_rate_p90 = work.rate_q[3] / 1e6;
        row.worker_rate_max = work.rate_q[4] / 1e6;
        row.fast_worker_count = work.fast_n;
        row.slow_worker_count = work.slow_n;
        row.worker_balance_no_sampler = work.balance_no_sampler;
        /* THE OBSERVATION, SEPARATE FROM THE GATE, AND IT READS THE RATE.
         *
         * It cannot read the op balance the way G_POOL_SPLIT does. Under the
         * epoch-lead credit the op counts are held together BY CONSTRUCTION,
         * so `worker_balance_no_sampler` is ~1.0 at 16 and 18 MB even though
         * the hardware is splitting exactly as hard as it does free-running.
         * A column defined on it would report "no split" on the very cells
         * the revision exists to describe.
         *
         * The SERVICE rate still shows it, because `busy_ns` excludes the
         * credit ballast: a throttled fast worker does the same operations in
         * less running time. So the observation is "some worker ran at under
         * half the rate of the fastest", which is one definition
         * (rswb_split_classify) working in both modes. */
        row.pool_split = (work.slow_n > 0) ? 1 : 0;
        row.epoch_group    = credit ? (double)o_epoch_group : NAN;
        row.epoch_lead_max = credit ? (double)o_lead_max    : NAN;
        row.lead_worst     = credit ? (double)work.lead_worst : NAN;
        row.sampling       = sampling_on(c->mode);
        /* The EFFECTIVE rotation for this cell, not the flag: with
         * --shard-rotate-per-rep it changes every repetition, and a column
         * that recorded the flag instead would make the discriminator's own
         * independent variable unreadable from result.csv. */
        row.shard_rotate   = (int)((o_shard_rot + (o_rot_per_rep ? c->rep : 0))
                                   % R->nworker);
        (void)bounded;
    }

    /* --- schema 4: the queue arm (2026-08-29 patch §6) ------------------- */
    row.queue_arm = c->queue_arm ? c->queue_arm : RSWB_ARM_NA;
    if (cell_is_relative(c) && c->own_ceiling > 0.0) {
        /* RELATIVE-ONLY, and empty everywhere else: writing a B-common row's
         * six-row MINIMUM into `own_ceiling_mops` would re-label the shared
         * reference ceiling as this row's own maximum. */
        row.own_ceiling_mops  = c->own_ceiling;
        row.target_fraction   = row.unpaced ? NAN : c->target_fraction;
        row.achieved_fraction = isfinite(mops) ? mops / c->own_ceiling : NAN;
    }

    /* --- counters, per pass ---------------------------------------------- */
    unsigned blind = 0;
    if (work.have_counters && pass) {
        const double amb_frac = 0.20;
#define WITNESS(dst, amb_dst, sock, slot, cb)                                  \
        do {                                                                   \
            const double wv = cha_sum(&work.d, (sock), (slot));                \
            const double iv = idle.have_counters                               \
                            ? cha_sum(&idle.d, (sock), (slot)) : NAN;          \
            row.dst = wv;                                                      \
            row.amb_dst = iv;                                                  \
            if (isfinite(iv) && iv > amb_frac * wv) blind |= (cb);             \
        } while (0)

        if (c->pass == RSWB_PMON_PRIMARY) {
            WITNESS(s0_tor_ipq,     ambient_s0_ipq,   0, RSWB_PM_IPQ,   RSWB_CB_S0_IPQ);
            WITNESS(s1_snoops_sent, ambient_s1_snoop, 1, RSWB_PM_SNOOP, RSWB_CB_S1_SNOOP);
            row.s0_sf_evict = cha_sum(&work.d, 0, RSWB_PM_SFEV);
            row.s1_sf_evict = cha_sum(&work.d, 1, RSWB_PM_SFEV);
            row.clockticks_s0 = cha_sum(&work.d, 0, RSWB_PM_CLK);
            row.clockticks_s1 = cha_sum(&work.d, 1, RSWB_PM_CLK);
        } else if (c->pass == RSWB_PMON_Q_IPQ_TOR) {
            row.s0_ipq_tor_occ = cha_sum(&work.d, 0, RSWB_QT_OCC);
            row.s0_ipq_tor_ins = cha_sum(&work.d, 0, RSWB_QT_INS);
            row.s0_ipq_tor_ns  = rswb_residency_ns((int64_t)row.s0_ipq_tor_occ,
                                                   (int64_t)row.s0_ipq_tor_ins,
                                                   R->uncore_hz);
            row.clockticks_s0 = cha_sum(&work.d, 0, RSWB_QT_CLK);
            row.clockticks_s1 = cha_sum(&work.d, 1, RSWB_QT_CLK);
        } else if (c->pass == RSWB_PMON_Q_IPQ_RXC) {
            row.s0_ipq_rxc_occ = cha_sum(&work.d, 0, RSWB_QR_OCC);
            row.s0_ipq_rxc_ins = cha_sum(&work.d, 0, RSWB_QR_INS);
            row.s0_ipq_rxc_ns  = rswb_residency_ns((int64_t)row.s0_ipq_rxc_occ,
                                                   (int64_t)row.s0_ipq_rxc_ins,
                                                   R->uncore_hz);
            row.queue_reject_any = cha_sum(&work.d, 0, RSWB_QR_REJ);
            row.clockticks_s0 = cha_sum(&work.d, 0, RSWB_QR_CLK);
            row.clockticks_s1 = cha_sum(&work.d, 1, RSWB_QR_CLK);
        } else if (c->pass == RSWB_PMON_Q_RRQ) {
            row.s1_rrq_tor_occ = cha_sum(&work.d, 1, RSWB_QT_OCC);
            row.s1_rrq_tor_ins = cha_sum(&work.d, 1, RSWB_QT_INS);
            row.s1_rrq_tor_ns  = rswb_residency_ns((int64_t)row.s1_rrq_tor_occ,
                                                   (int64_t)row.s1_rrq_tor_ins,
                                                   R->uncore_hz);
            row.s1_wbq = cha_sum(&work.d, 1, RSWB_QT_AUX);
            row.ambient_s1_rrq = idle.have_counters
                               ? cha_sum(&idle.d, 1, RSWB_QT_INS) : NAN;
            row.ambient_s1_wbq = idle.have_counters
                               ? cha_sum(&idle.d, 1, RSWB_QT_AUX) : NAN;
            if (isfinite(row.ambient_s1_rrq) && row.s1_rrq_tor_ins > 0 &&
                row.ambient_s1_rrq > amb_frac * row.s1_rrq_tor_ins)
                blind |= RSWB_CB_S1_RRQ;
            /* WBQ is the WRITE dirty-return witness (ds 5.2 item 3). On a
             * read it is legitimately zero, and judging that zero against
             * ambient would mark a CORRECT reading blind. */
            if (R->op == RSWB_OP_WRITE && isfinite(row.ambient_s1_wbq) &&
                row.ambient_s1_wbq > amb_frac * row.s1_wbq)
                blind |= RSWB_CB_S1_WBQ;
            row.clockticks_s0 = cha_sum(&work.d, 0, RSWB_QT_CLK);
            row.clockticks_s1 = cha_sum(&work.d, 1, RSWB_QT_CLK);
        } else if (c->pass == RSWB_PMON_Q_REJECT) {
            row.queue_reject_any = cha_sum(&work.d, 1, RSWB_QJ_RRQ1)
                                 + cha_sum(&work.d, 1, RSWB_QJ_RRQ0);
            row.queue_retry_any  = cha_sum(&work.d, 1, RSWB_QJ_REQQ1);
            row.clockticks_s0 = cha_sum(&work.d, 0, RSWB_QJ_CLK);
            row.clockticks_s1 = cha_sum(&work.d, 1, RSWB_QJ_CLK);
        }
#undef WITNESS
    }

    /* --- 8. write cleanup and recovery ----------------------------------- */
    const int recov = write_cleanup(R, c->path, active_base, sh, R->nworker,
                                    (long)(R->buf[c->path].bytes / RSWB_LINE));

    /* --- 9. gates -------------------------------------------------------- */
    rswb_thresh_t th; rswb_thresh_default(&th);
    th.sample_min = o_samples_min;
    th.turbo_floor_ns = o_ramp_floor;
    th.worker_balance = o_balance_max;
    rswb_metrics_t m; memset(&m, 0, sizeof m);
    /* /proc/stat is in USER_HZ (100 jiffies/s). The budget is
     * o_sib_busy * cell_seconds * 100 * nworker -- i.e. each sibling may be
     * busy for that fraction of the cell. */
    {
        const double budget = o_sib_busy * cell_s * 100.0 * R->nworker;
        m.topology_ok = (sib1 >= sib0) &&
                        ((double)(sib1 - sib0) <= (budget > 1.0 ? budget : 1.0));
    }
    m.page_ok     = R->buf_ok[c->path] && R->buf[c->path].page == PLAT_PAGE_2M;
    m.disjoint_ok = disjoint_ok(R, c->path);
    m.prefetch_ok = (R->msr_1a4 >= 0);
    m.reset_ok    = reset_ok;
    m.shard_ok    = shard_ok;
    m.coverage_ok = (work.epochs >= 0);
    m.recovery_ok = recov;
    m.freq_ok     = (rswb_worker_pin_err(P) == 0);
    m.max_shard_bytes = max_shard;
    m.l2_bytes    = R->topo.l2_bytes;
    m.worst_ramp_ns = row.ramp_worst_ns;
    m.unpaced     = row.unpaced;
    /* Patch §4: a relative cell is judged by G_QUEUE_RATE and never by
     * G_RATE, and `target_fraction` is what picks which of the two rate rules
     * applies to it. */
    m.queue_relative = cell_is_relative(c);
    m.target_fraction = (m.queue_relative && !row.unpaced)
                      ? c->target_fraction : NAN;
    m.achieved_mops = mops;
    m.target_mops = row.unpaced ? 0.0 : c->target_ops_s / 1e6;
    m.rate_bin_cv = work.bin_cv;
    m.uniform_rate_bin_cv = work.ubin_cv;
    m.pool_balance = work.balance;
    /* ds rev 2 §5.4: G_POOL_SPLIT reads the SAMPLER-EXCLUDED spread, and the
     * credit's own contract. Neither is a topology fact. */
    m.balance_no_sampler = work.balance_no_sampler;
    m.progress_bounded   = rswb_mode_progress_bounded(c->mode);
    if (c->mode == RSWB_MODE_BALANCED) {
        m.lead_max   = (int)o_lead_max;
        m.lead_worst = work.lead_worst;
    }
    m.sampling_required = sampling_on(c->mode);
    m.warm_epochs = warm.epochs;
    m.measure_epochs = work.epochs;
    m.warm_rate_rel = warm.rate_rel;
    /* Only judge BI/op stationarity where the BI witness is ABOVE ambient.
     * Below the knee the IPQ delta is indistinguishable from ambient, so
     * warm_bi_rel is noise -- and failing G_STEADY on it would reject the
     * very baseline cells the treatment is measured against. NAN means "not
     * asked", which rswb_gates() already treats as not-a-failure. */
    m.warm_bi_rel   = (blind & RSWB_CB_S0_IPQ) ? NAN : warm.bi_rel;
    /* A warm that hit max_warm_s with a MEASURABLE but still-moving BI/op is
     * a steadiness failure and must say so -- a timeout is not a pass. */
    if (warm.bi_unstable) m.inherited |= RSWB_G_STEADY;
    /* A worker that had already issued operations when the barrier closed
     * means some of this window's work happened outside [t0, t1). */
    if (work.line_dirty) m.inherited |= RSWB_G_TOPOLOGY;
    m.sample_count  = nsamp;
    m.pmon_open   = (R->cha != NULL);
    /* NOT a gate any more: the raw sampler-inclusive balance is recorded and
     * reported, but G_POOL_SPLIT judges the sampler-excluded one. */
    m.delta_ok    = 1;
    m.clockticks_s0 = row.clockticks_s0;
    m.clockticks_s1 = row.clockticks_s1;
    m.blind       = blind;

    row.gate_mask       = rswb_gates(&m, &th);
    row.perf_admitted   = rswb_perf_admitted(row.gate_mask);
    row.uniform_perf_admitted =
        rswb_uniform_admitted(row.gate_mask, m.progress_bounded);
    row.split_admitted  = rswb_split_admitted(row.gate_mask);
    row.counter_admitted = rswb_counter_admitted(row.gate_mask);
    row.counter_blind   = blind;
    row.reject_reason   = rswb_reject_reason(row.gate_mask);
    /* Patch §2/§4. `load_saturated` is a RESULT and is computed for every
     * relative cell, gate or no gate; `queue_load_admitted` is the relative
     * figure's only source and is 0 on every non-relative row. */
    row.load_saturated = m.queue_relative ? rswb_load_saturated(&m, &th) : 0;
    row.queue_load_admitted = m.queue_relative
                            ? rswb_queue_load_admitted(row.gate_mask) : 0;
    /* An arrival CONSEQUENCE, not a request rate (patch §2). Derived even
     * when the counter is blind -- the blind flag travels in its own column
     * and it is the reducer's job, not the probe's, to refuse to interpret
     * it. */
    if (isfinite(row.s0_tor_ipq) && work.ns > 0)
        row.s0_tor_ipq_per_s = row.s0_tor_ipq / (work.ns / 1e9);

    /* --- 10. artifacts --------------------------------------------------- */
    R->last_uniform_mops = row.uniform_progress_mops;
    R->last_uniform_ok   = row.uniform_perf_admitted;
    snprintf(R->last_cell_id, sizeof R->last_cell_id, "%s", cid);

    char line[8192];
    if (rswb_row_fmt(&row, line, sizeof line) < (int)sizeof line)
        plat_report_csv_row(R->ctx->rep, "%s", line);
    else
        plat_report_say(R->ctx->rep, "# ROW TOO LONG for %s\n", cid);

    if (samp && nsamp > 0) {
        char nm[192];
        snprintf(nm, sizeof nm, "%s.%s", cid, pass ? pass->name : "x");
        for (char *p = nm; *p; p++) if (*p == '/') *p = '_';
        plat_samples_raw_u64(nm, samp, (size_t)nsamp);
    }

    /* ds section 7 asks for raw/rate_bins/<cell>.<pass>.csv. plat_report_raw()
     * keeps raw/ FLAT by contract (a '/' in the name is rejected so a stray
     * name cannot escape the run directory), so the bins of every cell go into
     * ONE keyed file instead of one file per cell -- same information, and it
     * stays reviewable at thousands of cells. */
    {
        FILE *bf = plat_report_raw(R->ctx->rep, "rate_bins.csv");
        if (bf) {
            if (ftell(bf) == 0)
                fprintf(bf, "logical_cell_id,pass_id,window,bin,ops_per_s\n");
            for (int i = 0; i < work.nubin; i++)
                fprintf(bf, "%s,%s,work_uniform,%d,%.6g\n", cid,
                        pass ? pass->name : "", i, work.ubins[i]);
            for (int i = 0; i < work.nbin; i++)
                fprintf(bf, "%s,%s,work,%d,%.6g\n", cid,
                        pass ? pass->name : "", i, work.bins[i]);
            for (int i = 0; i < idle.nbin; i++)
                fprintf(bf, "%s,%s,idle,%d,%.6g\n", cid,
                        pass ? pass->name : "", i, idle.bins[i]);
        }
        FILE *wf = plat_report_raw(R->ctx->rep, "worker_balance.csv");
        if (wf) {
            /* ds rev 2 §7 freezes this header. `shard_id` and `cpu` must
             * BOTH be here: §4.5's discriminator asks whether the fast/slow
             * fate follows the shard or the core, and with only one of the
             * two columns that question cannot be answered offline at all. */
            if (ftell(wf) == 0)
                fprintf(wf, "logical_cell_id,pass_id,worker,cpu,shard_id,"
                            "shard_lines,ops,epochs,samples,busy_ns,wait_ns,"
                            "rate_mops\n");
            for (int i = 0; i < work.nw; i++)
                fprintf(wf, "%s,%s,%d,%d,%d,%ld,%llu,%d,%ld,%llu,%llu,%.6g\n",
                        cid, pass ? pass->name : "", i, work.w_cpu[i],
                        work.w_shard[i], work.w_lines[i],
                        (unsigned long long)work.w_ops[i], work.w_ep[i],
                        work.w_ns[i],
                        (unsigned long long)work.w_busy_ns[i],
                        (unsigned long long)work.w_wait_ns[i],
                        (double)work.w_rate[i] / 1e6);
        }
    }

    free(work.samp);
    free(idle.samp);
    free(work.bins);
    free(work.ubins);
    free(idle.bins);
    free(idle.ubins);
    plat_report_say(R->ctx->rep,
        "%-40s %-10s ws=%2d MB %-8s ach=%9.2f Mops (%7.2f GB/s) "
        "p50=%7.1f ns ep=%3d n=%6ld gates=0x%04x %s\n",
        cid, pass ? pass->name : "-", c->ws_mb,
        row.unpaced ? "unpaced" : "paced",
        isfinite(mops) ? mops : 0.0,
        isfinite(row.achieved_line_gbps) ? row.achieved_line_gbps : 0.0,
        isfinite(row.sample_p50_ns) ? row.sample_p50_ns : 0.0,
        work.epochs, nsamp, row.gate_mask,
        row.gate_mask ? row.reject_reason : "ok");
}

/* ---- unpaced ceiling ---------------------------------------------------- */

/* One throwaway unpaced window, used for reference_ceiling(op) and for the
 * Phase-0 worker-count pilot. Returns Mops/s. */
static double measure_ceiling(run_t *R, rswb_path_t path, int ws_mb, int rep)
{
    rswb_slice_t sl[RSWB_MAX_WORKERS];
    rswb_shard_t sh[RSWB_MAX_WORKERS];
    long ab = 0;
    cell_t c = { .path = path, .ws_mb = ws_mb, .mode = RSWB_MODE_UNPACED,
                 .rep = rep, .target_ops_s = -1.0,
                 .pass = RSWB_PMON_PRIMARY, .phase = "ceiling" };

    rswb_worker_t *P = pool_of(R, path);
    if (!P) return NAN;
    if (!o_no_reset) rsf_reset_run(&R->reset);
    if (build_slices(R, &c, sl, sh, &ab) != R->nworker) return NAN;

    warm_t warm;
    if (rswb_worker_arm(P, sl, RSWB_WK_RUN, R->op, -1.0) != 0) return NAN;
    warm_to_steady(R, P, &warm, 5.0);

    win_t w;
    rswb_worker_arm(P, sl, RSWB_WK_RUN, R->op, -1.0);
    run_window(R, P, &w, 1.0, 4.0, 0, 1);
    write_cleanup(R, path, ab, sh, R->nworker,
                  (long)(R->buf[path].bytes / RSWB_LINE));
    free(w.samp);
    free(w.bins);
    const double s = w.ns / 1e9;
    return (s > 0) ? (double)w.ops / s / 1e6 : NAN;
}

/* ---- the three modes ---------------------------------------------------- */

static int passes_for(rswb_mode_t mode, int *out)
{
    if (o_passes && *o_passes) {
        int n = 0;
        char tmp[256]; snprintf(tmp, sizeof tmp, "%s", o_passes);
        for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
            const int id = rswb_pmon_pass_parse(tok);
            if (id < 0) return -1;
            out[n++] = id;
        }
        return n;
    }
    if (mode == RSWB_MODE_QUEUE) {
        for (int i = 0; i < RSWB_PMON_NPASS; i++) out[i] = i;
        return RSWB_PMON_NPASS;
    }
    out[0] = RSWB_PMON_PRIMARY;
    return 1;                       /* ds §5.2: A/C never replay the queue */
}

static void mode_queue(run_t *R)
{
    int pass[RSWB_PMON_NPASS];
    const int npass = passes_for(RSWB_MODE_QUEUE, pass);

    /* reference_ceiling(op) = MIN over the six rows. One absolute ladder for
     * all six, ds §4.2 -- binning each row against its own ceiling is what
     * made the predecessor's curves incomparable. */
    if (R->ceiling_mops <= 0.0) {
        double lo = INFINITY;
        for (int i = 0; i < RSWB_NQROW; i++) {
            const double v = measure_ceiling(R, RSWB_QROW[i].path,
                                             RSWB_QROW[i].ws_mb, 0);
            plat_report_say(R->ctx->rep, "# ceiling %-10s %2d MB = %9.2f Mops\n",
                            rswb_path_id(RSWB_QROW[i].path),
                            RSWB_QROW[i].ws_mb, v);
            if (isfinite(v) && v < lo) lo = v;
        }
        R->ceiling_mops = isfinite(lo) ? lo : 0.0;
    }
    plat_report_kv_dbl(R->ctx->rep, "reference_ceiling_mops", R->ceiling_mops);
    plat_report_say(R->ctx->rep, "# reference_ceiling(%s) = %.2f Mops/s\n",
                    rswb_op_name(R->op), R->ceiling_mops);
    if (R->ceiling_mops <= 0.0) { R->fail++; return; }

    double tgt[RSWB_NTARGET];
    if (rswb_target_ladder(R->ceiling_mops, tgt) != 0) { R->fail++; return; }

    for (int rep = 0; rep < (int)o_reps && !g_stop; rep++) {
        int ord[RSWB_NTARGET];
        rswb_target_order(RSWB_NTARGET, rep, (uint64_t)o_seed, ord, RSWB_NTARGET);
        for (int r = 0; r < RSWB_NQROW; r++) {
            for (int ti = 0; ti <= RSWB_NTARGET; ti++) {
                /* The extra rung is this row's own unpaced cell (ds §4.2). */
                const double ops_s = (ti == RSWB_NTARGET)
                                   ? -1.0 : tgt[ord[ti]] * 1e6;
                for (int pi = 0; pi < npass; pi++) {
                    cell_t c = { .path = o_qrow[r].path,
                                 .ws_mb = o_qrow[r].ws_mb,
                                 .mode = RSWB_MODE_QUEUE, .rep = rep,
                                 .target_ops_s = ops_s, .pass = pass[pi],
                                 .phase = "B",
                                 .queue_arm = RSWB_ARM_COMMON };
                    run_cell(R, &c);
                }
            }
        }
    }
}

/* ---- B-relative (2026-08-29 queue-load patch) --------------------------- */

/* Print one row's ladder: the ceiling, the ten absolute targets it produces,
 * and which pool index samples each rung in @rep. This is the "dry-run prints
 * six own ceilings, each row's absolute targets and the sampler mapping" the
 * patch's §8 asks for, and it is printed for real runs too, right after
 * calibration, so the report carries the ladder the run actually used. */
static void br_print_row(run_t *R, int r, double ceil_mops, int rep)
{
    double tgt[RSWB_NRTARGET];
    if (rswb_relative_ladder(ceil_mops, tgt) != 0) return;
    plat_report_say(R->ctx->rep, "#   %-10s %2d MB  own_ceiling %8.2f Mops\n",
                    rswb_path_id(o_qrow[r].path), o_qrow[r].ws_mb,
                    ceil_mops);
    for (int i = 0; i < RSWB_NRTARGET; i++)
        plat_report_say(R->ctx->rep,
                        "#     f=%.2f  target %8.2f Mops (%7.2f GB/s)  "
                        "sampler[rep %d] = worker %d\n",
                        RSWB_REL_FRAC[i], tgt[i],
                        tgt[i] * 1e6 * RSWB_LINE / 1e9, rep,
                        rswb_sample_worker_index(rep, r, i, R->nworker));
    plat_report_say(R->ctx->rep,
                    "#     unpaced endpoint            "
                    "                    sampler[rep %d] = worker %d\n",
                    rep, rswb_sample_worker_index(rep, r, RSWB_RUNG_UNPACED,
                                                  R->nworker));
}

/**
 * mode_queue_relative - the `BR` phase (patch §3).
 *
 * Two stages, and the second refuses to start unless the first held still:
 *
 *   1. per (op, queue_row), five `balanced_unpaced` calibration cells with
 *      sampling off. `own_ceiling_mops` is the MEDIAN of the
 *      `uniform_progress_mops` of the UNIFORM-ADMITTED ones. Fewer than three
 *      admitted, or IQR/median above 5 %, and the whole run refuses -- every
 *      `target_fraction` on that row would otherwise be a fraction of a
 *      number the machine did not hold still.
 *   2. per rep, per row, a seeded permutation of the ten fractions PLUS the
 *      row's own unpaced endpoint, with the sampler rotating per logical
 *      cell.
 *
 * IT NEVER TAKES A MINIMUM OVER ROWS. That is `mode_queue`'s
 * reference_ceiling, it belongs to `B-common`, and it is what makes the
 * common ladder unable to answer H4 at all.
 */
static void mode_queue_relative(run_t *R)
{
    int pass[RSWB_PMON_NPASS];
    const int npass = passes_for(RSWB_MODE_QUEUE, pass);
    double ceil_mops[RSWB_MAX_BRROW];
    rswb_ceiling_t cal[RSWB_MAX_BRROW];
    /* The calibration cell ids, '|'-joined, one string per row. Patch §3.1
     * puts them in the MANIFEST and not only in the report: a ceiling whose
     * cells cannot be found again in result.csv is a constant, not a
     * calibration, and the difference matters when a later reader wants to
     * know why a row's ladder was the height it was. */
    static char calids[RSWB_MAX_BRROW][768];
    int refuse = 0;

    plat_report_say(R->ctx->rep,
        "# BR -- per-row relative queue load (2026-08-29 patch)\n"
        "# stage 1: %d rows x %lld balanced_unpaced calibration cells, "
        "sampling off\n", o_nqrow, (long long)o_cal_reps);

    for (int r = 0; r < o_nqrow && !g_stop; r++) {
        memset(&cal[r], 0, sizeof cal[r]);
        cal[r].reason = "";
        if (o_br_ceil_n == o_nqrow) {
            /* Supplied ceilings: the smoke/dry-run path. The run says so in
             * the manifest and in the report, because a ceiling that was not
             * measured in THIS run is not evidence about this run's machine
             * state. */
            ceil_mops[r] = o_br_ceil[r];
            cal[r].ok = 1; cal[r].n = 0;
            cal[r].median = ceil_mops[r];
            cal[r].iqr = cal[r].iqr_over_median = NAN;
            cal[r].reason = "supplied by --br-ceilings, NOT measured here";
            continue;
        }
        double v[64];
        int nv = 0, at = 0;
        for (int k = 0; k < (int)o_cal_reps && !g_stop; k++) {
            cell_t c = { .path = o_qrow[r].path,
                         .ws_mb = o_qrow[r].ws_mb,
                         .mode = RSWB_MODE_BALANCED, .rep = k,
                         .target_ops_s = -1.0, .pass = RSWB_PMON_PRIMARY,
                         .phase = "BRcal" };
            run_cell(R, &c);
            /* The calibration cell ids go in the report AND the manifest
             * (patch §3.1): a ceiling with no traceable cells behind it is a
             * constant, not a calibration. */
            plat_report_say(R->ctx->rep,
                "# cal %-10s %2d MB rep %d  %-44s uniform=%9.2f Mops %s\n",
                rswb_path_id(o_qrow[r].path), o_qrow[r].ws_mb, k,
                R->last_cell_id[0] ? R->last_cell_id : "(refused)",
                isfinite(R->last_uniform_mops) ? R->last_uniform_mops : 0.0,
                R->last_uniform_ok ? "admitted" : "REJECTED");
            if (R->last_cell_id[0] && at < (int)sizeof calids[r] - 1)
                at += snprintf(calids[r] + at, sizeof calids[r] - (size_t)at,
                               "%s%s", at ? "|" : "", R->last_cell_id);
            if (R->last_uniform_ok && isfinite(R->last_uniform_mops) &&
                nv < (int)(sizeof v / sizeof v[0]))
                v[nv++] = R->last_uniform_mops;
        }
        if (g_stop) return;
        rswb_ceiling_calibrate(v, nv, RSWB_CAL_MIN_N, o_cal_iqr, &cal[r]);
        ceil_mops[r] = cal[r].ok ? cal[r].median : NAN;
        if (!cal[r].ok) refuse = 1;
    }
    if (g_stop) return;

    for (int r = 0; r < o_nqrow; r++) {
        char k[96];
        snprintf(k, sizeof k, "own_ceiling_mops_%s_%dMB",
                 rswb_path_id(o_qrow[r].path), o_qrow[r].ws_mb);
        plat_report_kv_dbl(R->ctx->rep, k, cal[r].median);
        snprintf(k, sizeof k, "own_ceiling_n_%s_%dMB",
                 rswb_path_id(o_qrow[r].path), o_qrow[r].ws_mb);
        plat_report_kv_int(R->ctx->rep, k, cal[r].n);
        snprintf(k, sizeof k, "own_ceiling_iqr_rel_%s_%dMB",
                 rswb_path_id(o_qrow[r].path), o_qrow[r].ws_mb);
        plat_report_kv_dbl(R->ctx->rep, k, cal[r].iqr_over_median);
        snprintf(k, sizeof k, "own_ceiling_cells_%s_%dMB",
                 rswb_path_id(o_qrow[r].path), o_qrow[r].ws_mb);
        plat_report_kv(R->ctx->rep, k, "%s", calids[r]);
        plat_report_say(R->ctx->rep,
            "# ceiling %-10s %2d MB = %9.2f Mops  n=%d IQR/med=%.4f  %s%s\n",
            rswb_path_id(o_qrow[r].path), o_qrow[r].ws_mb,
            cal[r].median, cal[r].n, cal[r].iqr_over_median,
            cal[r].ok ? "ok" : "REFUSED: ", cal[r].reason);
    }

    if (refuse) {
        plat_report_say(R->ctx->rep,
            "# REFUSED: at least one queue row did not calibrate (patch "
            "3.1: >= %d admitted cells and IQR/median <= %.3f). The relative "
            "ladder does not start -- a `target_fraction` of an unstable "
            "ceiling is not a normalized load.\n",
            RSWB_CAL_MIN_N, o_cal_iqr);
        R->fail++;
        return;
    }

    plat_report_say(R->ctx->rep,
        "# stage 2: %d rows x (%d fractions + 1 unpaced) x %lld reps x %d "
        "passes = %lld cells\n", o_nqrow, RSWB_NRTARGET,
        (long long)o_reps, npass,
        (long long)o_nqrow * RSWB_NRUNG * o_reps * npass);
    for (int r = 0; r < o_nqrow; r++) br_print_row(R, r, ceil_mops[r], 0);

    for (int rep = 0; rep < (int)o_reps && !g_stop; rep++) {
        int ord[RSWB_NRUNG];
        /* Patch §3.2: a seeded permutation WITHIN the rep, over the ten
         * fractions and the unpaced endpoint together. Seeded on (seed, rep)
         * only, so within one rep every row walks the rungs in the same
         * sequence -- any drift over the rep is then common-mode across the
         * six rows the figure compares. */
        rswb_relative_order(RSWB_NRUNG, rep, (uint64_t)o_seed, ord, RSWB_NRUNG);
        for (int r = 0; r < o_nqrow && !g_stop; r++) {
            double tgt[RSWB_NRTARGET];
            if (rswb_relative_ladder(ceil_mops[r], tgt) != 0) {
                R->fail++; return;
            }
            for (int k = 0; k < RSWB_NRUNG && !g_stop; k++) {
                const int rung = ord[k];
                const int unp  = (rung == RSWB_RUNG_UNPACED);
                const double ops_s = unp ? -1.0 : tgt[rung] * 1e6;
                /* ONE sampler for the whole logical cell, computed here and
                 * not inside the pass loop: all matched passes of a cell must
                 * sample the same shard or G_PASS_MATCH is comparing two
                 * different measurements (patch §3.3). */
                const int sidx = rswb_sample_worker_index(rep, r, rung,
                                                          R->nworker);
                for (int pi = 0; pi < npass; pi++) {
                    cell_t c = { .path = o_qrow[r].path,
                                 .ws_mb = o_qrow[r].ws_mb,
                                 .mode = RSWB_MODE_QUEUE, .rep = rep,
                                 .target_ops_s = ops_s, .pass = pass[pi],
                                 .phase = "BR",
                                 .queue_arm = RSWB_ARM_RELATIVE,
                                 .own_ceiling = ceil_mops[r],
                                 .target_fraction =
                                     unp ? 0.0 : RSWB_REL_FRAC[rung],
                                 .sample_idx1 = sidx + 1 };
                    run_cell(R, &c);
                }
            }
        }
    }
}

/* Is @m in --ac-modes? Substring matching on a comma list would accept
 * "unpaced" for "balanced_unpaced", so the comparison is token-exact. */
static int ac_mode_wanted(rswb_mode_t m)
{
    const char *want = rswb_mode_name(m);
    const size_t n = strlen(want);
    for (const char *p = o_ac_modes; p && *p; ) {
        const char *e = strchr(p, ',');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !strncmp(p, want, n)) return 1;
        p = e ? e + 1 : NULL;
    }
    return 0;
}

/* Spec 2026-09-11 fixed-rate-ws-rerun §3.2 item 2: the A+C order of one
 * (rep, ws) in a run that carries `fixed`. The wanted modes of F, A, C, Cd in
 * that order, REVERSED when the seeded rule the three-way rotation uses says
 * an unpaced cell goes first. For `--ac-modes fixed,balanced_unpaced` that is
 * F then C or C then F, so neither mode is always measured second. A run
 * without `fixed` never calls this and keeps its rotation byte for byte.
 * Fills @m / @ph (4 slots each) and returns the count. */
static int fixed_order(int rep, int wi, rswb_mode_t *m, const char **ph)
{
    static const struct { rswb_mode_t m; const char *ph; } FORD[4] = {
        { RSWB_MODE_FIXED,    "F"  }, { RSWB_MODE_LOWRATE, "A"  },
        { RSWB_MODE_BALANCED, "C"  }, { RSWB_MODE_UNPACED, "Cd" },
    };
    const int rev = rswb_ac_first_is_unpaced(rep, wi, (uint64_t)o_seed);
    int n = 0;
    for (int i = 0; i < 4; i++) {
        const int k = rev ? 3 - i : i;
        if (!ac_mode_wanted(FORD[k].m)) continue;
        m[n] = FORD[k].m;
        ph[n] = FORD[k].ph;
        n++;
    }
    return n;
}

static void mode_ac(run_t *R, const rswb_path_t *paths, int npath,
                    const int *ws, int nws)
{
    int pass[RSWB_PMON_NPASS];
    const int npass = passes_for(RSWB_MODE_LOWRATE, pass);

    /* Only the `lowrate` cell needs a rate. ds rev 2 §4.5's discriminator runs
     * `--ac-modes unpaced`, which asks no latency question at all, so
     * refusing it for a missing lowrate would refuse the one phase that must
     * run BEFORE sweep B has selected one. */
    if (ac_mode_wanted(RSWB_MODE_LOWRATE) && o_lowrate <= 0.0) {
        R->fail++; return;                            /* main() already refused */
    }
    if (ac_mode_wanted(RSWB_MODE_FIXED) && !(o_fixed_ops > 0.0)) {
        R->fail++; return;                            /* main() already refused */
    }

    const int maxrep = (int)(o_reps > o_dense_reps ? o_reps : o_dense_reps);
    for (int rep = 0; rep < maxrep && !g_stop; rep++) {
        for (int wi = 0; wi < nws && !g_stop; wi++) {
            if (rep >= rswb_ws_reps(ws[wi], (int)o_reps, (int)o_dense_reps))
                continue;
            /* Spec 2026-09-11 §3.2 item 2: a run that carries `fixed` takes
             * its order from fixed_order(). Every (path, ws, rep) gets one
             * cell per wanted mode; each cell still resets, warms and
             * cleans up on its own. */
            if (ac_mode_wanted(RSWB_MODE_FIXED)) {
                rswb_mode_t om[4];
                const char *oph[4];
                const int no = fixed_order(rep, wi, om, oph);
                for (int k = 0; k < no; k++) {
                    const double tgt = om[k] == RSWB_MODE_FIXED   ? o_fixed_ops
                                     : om[k] == RSWB_MODE_LOWRATE ? o_lowrate
                                     : -1.0;
                    for (int p = 0; p < npath; p++) {
                        for (int pi = 0; pi < npass; pi++) {
                            cell_t c = { .path = paths[p], .ws_mb = ws[wi],
                                         .mode = om[k], .rep = rep,
                                         .target_ops_s = tgt,
                                         .pass = pass[pi], .phase = oph[k] };
                            run_cell(R, &c);
                        }
                    }
                }
                continue;
            }
            /* ds rev 2 §4.4: THREE cells per (rep, ws), not two. `lowrate`
             * answers latency, `balanced_unpaced` is the published bandwidth
             * and `unpaced` is the mechanism diagnostic that shows the split.
             * The order rotates with the same seeded rule rev 1 used for two,
             * so no mode is permanently measured after the others. */
            static const struct { rswb_mode_t m; const char *ph; } ORDER[3] = {
                { RSWB_MODE_LOWRATE,  "A"  },
                { RSWB_MODE_BALANCED, "C"  },
                { RSWB_MODE_UNPACED,  "Cd" },
            };
            const int rot =
                rswb_ac_first_is_unpaced(rep, wi, (uint64_t)o_seed)
                    ? (1 + (rep + wi) % 2) : 0;
            for (int third = 0; third < 3; third++) {
                const int k = (third + rot) % 3;
                if (!ac_mode_wanted(ORDER[k].m)) continue;
                const int unp = (ORDER[k].m != RSWB_MODE_LOWRATE);
                for (int p = 0; p < npath; p++) {
                    for (int pi = 0; pi < npass; pi++) {
                        cell_t c = { .path = paths[p], .ws_mb = ws[wi],
                                     .mode = ORDER[k].m, .rep = rep,
                                     .target_ops_s =
                                         unp ? -1.0 : o_lowrate,
                                     .pass = pass[pi],
                                     .phase = ORDER[k].ph };
                        run_cell(R, &c);
                    }
                }
            }
        }
    }
}

/* Phase 0: the construction smoke and the worker/pacer/sampling pilot. */
static void mode_pilot(run_t *R)
{
    int cand[16];
    const int ncand = parse_ints(o_wcand, cand, 16);
    plat_report_say(R->ctx->rep,
        "# Phase 0 -- construction and pilot (ds 4.1)\n"
        "# worker-count candidates:");
    for (int i = 0; i < ncand; i++)
        plat_report_say(R->ctx->rep, " %d", cand[i]);
    plat_report_say(R->ctx->rep, "\n");

    /* 1-3: permutation coverage over the shard sizes the ladder produces. */
    static unsigned char scratch[(RSWB_MAX_ALLOC_LINES + 7) / 8];
    int cover_ok = 1;
    for (int wi = 0; wi < RSWB_NWS; wi++) {
        rswb_shard_t sh[RSWB_MAX_WORKERS];
        const long total = (long)(rswb_ws_bytes(RSWB_WS_MB[wi]) / RSWB_LINE);
        rswb_shard_split(total, R->nworker, sh, RSWB_MAX_WORKERS);
        if (!rswb_shard_ok(sh, R->nworker, total)) { cover_ok = 0; continue; }
        for (int i = 0; i < R->nworker; i++) {
            const uint64_t es = rswb_mix64((uint64_t)o_seed ^ ((uint64_t)i << 20));
            if (!rswb_perm_verify(rswb_perm_a(sh[i].n, es),
                                  rswb_perm_b(sh[i].n, es), sh[i].n, scratch))
                cover_ok = 0;
        }
    }
    plat_report_say(R->ctx->rep,
        "# G_COVERAGE certificate: %s -- every shard of every ladder point is a "
        "permutation\n", cover_ok ? "PASS" : "FAIL");
    plat_report_kv_bool(R->ctx->rep, "pilot_coverage_ok", cover_ok);

    /* 4-6: the two ws anchors, unpaced and paced, on s0_hdm. */
    const int anchors[2] = { 12, 28 };
    for (int a = 0; a < 2; a++) {
        const double ceil_mops = measure_ceiling(R, RSWB_PATH_S0_HDM,
                                                 anchors[a], 0);
        plat_report_say(R->ctx->rep,
            "# pilot ceiling s0_hdm %2d MB, %2d workers = %9.2f Mops/s\n",
            anchors[a], R->nworker, ceil_mops);
        char key[64];
        snprintf(key, sizeof key, "pilot_ceiling_mops_%dMB", anchors[a]);
        plat_report_kv_dbl(R->ctx->rep, key, ceil_mops);

        for (int pi = 0; pi < 2; pi++) {
            cell_t c = { .path = RSWB_PATH_S0_HDM, .ws_mb = anchors[a],
                         .mode = RSWB_MODE_PILOT, .rep = 0,
                         .target_ops_s =
                             pi == 0 ? -1.0 : ceil_mops * 1e6 * 0.20,
                         .pass = RSWB_PMON_PRIMARY, .phase = "P0" };
            run_cell(R, &c);
        }
    }

    /* 7: the PMON shutter/clock/identity smoke -- one queue pass per group so
     * every encoding is proved to program and to count. */
    for (int g = 1; g < RSWB_PMON_NPASS; g++) {
        cell_t c = { .path = RSWB_PATH_S0_HDM, .ws_mb = 28,
                     .mode = RSWB_MODE_PILOT, .rep = 0, .target_ops_s = -1.0,
                     .pass = g, .phase = "P0" };
        run_cell(R, &c);
    }
}

/* ---- dry run ------------------------------------------------------------ */

static void dry_run(run_t *R, const rswb_path_t *paths, int npath,
                    const int *ws, int nws, rswb_mode_t mode)
{
    int pass[RSWB_PMON_NPASS];
    const int npass = passes_for(mode, pass);
    const int floor_n = rswb_min_worker_count(RSWB_MAX_ALLOC_B,
                                              R->topo.l2_bytes, 0.75);

    plat_report_say(R->ctx->rep,
        "# DRY RUN -- nothing is mapped, no MSR, no hugepage, no thread\n"
        "# topology: %d cpus, S0 %d physical cores, S1 %d, "
        "node(S0)=%d node(S1)=%d hdm=%d L2=%zu B\n"
        "# ds 3.3 rule-1 worker floor = %d; resolved worker_count = %d\n"
        "# op=%s pattern=%s mode=%s reps=%lld dense=%lld seed=%lld\n",
        R->topo.ncpu, R->topo.npcore[0], R->topo.npcore[1],
        R->topo.node_of_pkg[0], R->topo.node_of_pkg[1], R->topo.hdm_node,
        R->topo.l2_bytes, floor_n, R->nworker,
        rswb_op_name(R->op), rswb_pat_name(R->pattern), rswb_mode_name(mode),
        (long long)o_reps, (long long)o_dense_reps, (long long)o_seed);

    for (int sk = 0; sk < 2; sk++) {
        if (!R->sock_used[sk]) continue;
        plat_report_say(R->ctx->rep,
                        "# socket %d worker cpus: %s (sampler cpu %d)\n",
                        sk, R->worker_cpus[sk], R->sample_worker_cpu[sk]);
    }

    size_t huge = 0;
    for (int i = 0; i < npath; i++) {
        plat_report_say(R->ctx->rep, "# path %-10s -> node %d (%s), 32 MB 2M\n",
                        rswb_path_id(paths[i]),
                        path_target_node(&R->topo, paths[i]),
                        rswb_path_target_kind(paths[i]));
        huge += RSWB_MAX_ALLOC_B >> 21;
    }
    huge += (size_t)(o_no_reset ? 0 : o_reset_lines * RSWB_LINE >> 21);
    plat_report_say(R->ctx->rep,
        "# hugepage budget: %zu x 2M pages (buffers + %lld-line reset pool)\n",
        huge, o_no_reset ? 0LL : (long long)o_reset_lines);

    rswb_shard_t sh[RSWB_MAX_WORKERS];
    for (int wi = 0; wi < nws; wi++) {
        const long total = (long)(rswb_ws_bytes(ws[wi]) / RSWB_LINE);
        rswb_shard_split(total, R->nworker, sh, RSWB_MAX_WORKERS);
        const uint64_t es = rswb_mix64((uint64_t)o_seed);
        plat_report_say(R->ctx->rep,
            "#   ws %2d MB = %7ld lines -> %d shards, max %zu B (%.2f x L2 "
            "budget), shard0 (a=%ld b=%ld n=%ld) reps=%d\n",
            ws[wi], total, R->nworker,
            rswb_shard_max_bytes(sh, R->nworker),
            (double)rswb_shard_max_bytes(sh, R->nworker)
                / (0.75 * (double)R->topo.l2_bytes),
            rswb_perm_a(sh[0].n, es), rswb_perm_b(sh[0].n, es), sh[0].n,
            rswb_ws_reps(ws[wi], (int)o_reps, (int)o_dense_reps));
    }

    plat_report_say(R->ctx->rep, "# PMON passes:");
    for (int i = 0; i < npass; i++)
        plat_report_say(R->ctx->rep, " %s", rswb_pmon_pass(pass[i])->name);
    plat_report_say(R->ctx->rep, "\n");

    if (mode == RSWB_MODE_QUEUE) {
        plat_report_say(R->ctx->rep,
            "# B: %d rows x (%d targets + 1 unpaced) x %lld reps x %d passes "
            "= %lld cells\n", RSWB_NQROW, RSWB_NTARGET, (long long)o_reps, npass,
            (long long)RSWB_NQROW * (RSWB_NTARGET + 1) * o_reps * npass);
    } else if (mode == RSWB_MODE_LOWRATE || mode == RSWB_MODE_UNPACED) {
        /* ds rev 2 §4.4: THREE cells per (rep, ws) -- lowrate,
         * balanced_unpaced and the unpaced diagnostic. */
        const int nmode = ac_mode_wanted(RSWB_MODE_LOWRATE)
                        + ac_mode_wanted(RSWB_MODE_BALANCED)
                        + ac_mode_wanted(RSWB_MODE_UNPACED)
                        + ac_mode_wanted(RSWB_MODE_FIXED);
        long long n = 0;
        for (int wi = 0; wi < nws; wi++)
            n += (long long)nmode * npath * npass
               * rswb_ws_reps(ws[wi], (int)o_reps, (int)o_dense_reps);
        plat_report_say(R->ctx->rep, "# A+C: %lld cells (%s)\n", n,
                        o_ac_modes);
        /* Spec 2026-09-11 §3.2: the offered load, and the cell plan's mode
         * order per (rep, ws), so a reader can see the alternation. */
        if (ac_mode_wanted(RSWB_MODE_FIXED)) {
            plat_report_say(R->ctx->rep,
                "# fixed: %.6g ops/s offered to the whole pool = %.3f GB/s "
                "line-equivalent, all paths and working sets\n",
                o_fixed_ops, o_fixed_ops * RSWB_LINE / 1e9);
            const int maxrep = (int)(o_reps > o_dense_reps ? o_reps
                                                           : o_dense_reps);
            for (int rep = 0; rep < maxrep; rep++) {
                plat_report_say(R->ctx->rep, "# rep %d order (ws:modes):", rep);
                for (int wi = 0; wi < nws; wi++) {
                    if (rep >= rswb_ws_reps(ws[wi], (int)o_reps,
                                            (int)o_dense_reps))
                        continue;
                    rswb_mode_t om[4];
                    const char *oph[4];
                    const int no = fixed_order(rep, wi, om, oph);
                    plat_report_say(R->ctx->rep, " %d:", ws[wi]);
                    for (int k = 0; k < no; k++)
                        plat_report_say(R->ctx->rep, "%s%s", k ? ">" : "",
                                        oph[k]);
                }
                plat_report_say(R->ctx->rep, "\n");
            }
        }
    }
    plat_report_say(R->ctx->rep, "# artifacts -> %s\n",
                    R->ctx->out_dir ? R->ctx->out_dir : "(stdout only)");
}

/* How many PMON passes @mode runs. Wraps passes_for() for the callers that
 * want the count and not the list. */
static int npass_of(rswb_mode_t mode)
{
    int pass[RSWB_PMON_NPASS];
    const int n = passes_for(mode, pass);
    return n > 0 ? n : 0;
}

/* The `BR` half of the dry run (patch §8's completion condition): the six own
 * ceilings, every row's absolute targets, the sampler mapping and the cell
 * count -- all of it pure arithmetic, so it prints with no hardware. Without
 * --br-ceilings the ceilings are not known yet and it says exactly that
 * rather than inventing them. */
static void dry_run_br(run_t *R, int npass)
{
    plat_report_say(R->ctx->rep,
        "# BR -- per-row relative queue load (2026-08-29 queue-load patch)\n"
        "# stage 1: %d rows x %lld balanced_unpaced calibration cells "
        "(sampling off, primary pass) = %lld cells\n"
        "#          admitted >= %d and IQR/median <= %.3f, or the run "
        "REFUSES\n"
        "# stage 2: %d rows x (%d fractions + 1 unpaced) x %lld reps x %d "
        "passes = %lld cells\n",
        o_nqrow, (long long)o_cal_reps,
        (long long)o_nqrow * o_cal_reps, RSWB_CAL_MIN_N, o_cal_iqr,
        o_nqrow, RSWB_NRTARGET, (long long)o_reps, npass,
        (long long)o_nqrow * RSWB_NRUNG * o_reps * npass);

    plat_report_say(R->ctx->rep, "# relative fractions:");
    for (int i = 0; i < RSWB_NRTARGET; i++)
        plat_report_say(R->ctx->rep, " %.2f", RSWB_REL_FRAC[i]);
    plat_report_say(R->ctx->rep, " + unpaced\n");

    if (o_br_ceil_n != o_nqrow) {
        plat_report_say(R->ctx->rep,
            "# own ceilings: NOT KNOWN before stage 1 runs. Pass "
            "--br-ceilings one Mops value per row, in --br-rows order, to "
            "print the absolute targets and the sampler mapping here.\n");
        for (int r = 0; r < o_nqrow; r++)
            plat_report_say(R->ctx->rep, "#   row %d = %-10s %2d MB\n", r,
                            rswb_path_id(o_qrow[r].path),
                            o_qrow[r].ws_mb);
        return;
    }
    plat_report_say(R->ctx->rep,
        "# own ceilings SUPPLIED (--br-ceilings): not measured in this run\n");
    for (int r = 0; r < o_nqrow; r++) br_print_row(R, r, o_br_ceil[r], 0);

    /* The rung order of the first two reps, so a reader can see that the
     * unpaced endpoint is not permanently last (patch §3.2). */
    for (int rep = 0; rep < 2 && rep < (int)o_reps; rep++) {
        int ord[RSWB_NRUNG];
        rswb_relative_order(RSWB_NRUNG, rep, (uint64_t)o_seed, ord, RSWB_NRUNG);
        plat_report_say(R->ctx->rep, "# rep %d rung order:", rep);
        for (int k = 0; k < RSWB_NRUNG; k++)
            if (ord[k] == RSWB_RUNG_UNPACED)
                plat_report_say(R->ctx->rep, " U");
            else
                plat_report_say(R->ctx->rep, " %.2f", RSWB_REL_FRAC[ord[k]]);
        plat_report_say(R->ctx->rep, "\n");
    }
}

/* ---- main --------------------------------------------------------------- */

int main(int argc, char **argv)
{
    static run_t R;
    rswb_path_t paths[RSWB_PATH_N];
    int npath = 0, ws[RSWB_NWS], nws = 0;
    rswb_mode_t mode;

    plat_pre_cfg_t pre = { .need_root = 1, .need_msr = 1, .need_bar = 0,
                           .bdf = NULL, .unfreeze_pmon = 1 };
    exp_ctx_t *ctx = exp_init(argc, argv, EXP_NAME,
        "RSF working-set bw-lat: steady-state read/write over a fixed working "
        "set on four requester/target paths (ds 2026-08-28-rsf-ws-bwlat)",
        OPTS, &pre);
    if (!ctx) return 1;
    R.ctx = ctx;

    if (rswb_op_parse(o_op, &R.op) != 0 ||
        rswb_pat_parse(o_pattern, &R.pattern) != 0) {
        fprintf(stderr, "REFUSED: bad --op or --pattern\n");
        return 1;
    }
    /* `br` is the 2026-08-29 patch's second queue arm. It runs QUEUE cells --
     * same mode token in the CSV, same PMON passes -- and is distinguished by
     * `queue_arm`, because the two arms differ in what a target MEANS and not
     * in what the workers do. */
    int br = 0;
    if (!strcmp(o_mode, "ac"))          mode = RSWB_MODE_LOWRATE;
    else if (!strcmp(o_mode, "br"))   { mode = RSWB_MODE_QUEUE; br = 1; }
    else if (rswb_mode_parse(o_mode, &mode) != 0) {
        fprintf(stderr, "REFUSED: bad --mode (want pilot|queue|br|ac)\n");
        return 1;
    }

    /* Resolve the BR row list before --br-ceilings, which is counted against
     * it. Empty keeps the patch's frozen six. */
    o_nqrow = 0;
    if (o_br_rows && *o_br_rows) {
        char tmp[256]; snprintf(tmp, sizeof tmp, "%s", o_br_rows);
        for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
            char *at = strchr(tok, '@');
            rswb_path_t pp;
            if (!at || o_nqrow >= RSWB_MAX_BRROW) {
                fprintf(stderr, "REFUSED: --br-rows wants up to %d entries of "
                        "the form path@ws, e.g. s0_hdm@16\n", RSWB_MAX_BRROW);
                return 1;
            }
            *at = 0;
            const int wsmb = atoi(at + 1);
            if (rswb_path_parse(tok, &pp) != 0 || rswb_ws_index(wsmb) < 0) {
                fprintf(stderr, "REFUSED: --br-rows entry '%s@%s' is not a "
                        "known path and a working set on the frozen ladder\n",
                        tok, at + 1);
                return 1;
            }
            o_qrow[o_nqrow].path = pp;
            o_qrow[o_nqrow].ws_mb = wsmb;
            o_nqrow++;
        }
        if (!br) {
            fprintf(stderr, "REFUSED: --br-rows only means anything for "
                    "--mode br\n");
            return 1;
        }
    } else {
        for (int i = 0; i < RSWB_NQROW; i++) o_qrow[o_nqrow++] = RSWB_QROW[i];
    }

    if (o_br_ceilings && *o_br_ceilings) {
        char tmp[256]; snprintf(tmp, sizeof tmp, "%s", o_br_ceilings);
        for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
            char *end = NULL;
            const double v = strtod(tok, &end);
            if (end == tok || !(v > 0.0) || o_br_ceil_n >= o_nqrow) {
                fprintf(stderr, "REFUSED: --br-ceilings wants %d positive "
                        "Mops values, one per --br-rows entry\n", o_nqrow);
                return 1;
            }
            o_br_ceil[o_br_ceil_n++] = v;
        }
        if (o_br_ceil_n != o_nqrow) {
            fprintf(stderr, "REFUSED: --br-ceilings has %d values, needs %d "
                    "(one per queue row)\n", o_br_ceil_n, o_nqrow);
            return 1;
        }
        if (!br) {
            fprintf(stderr, "REFUSED: --br-ceilings only means anything for "
                    "--mode br\n");
            return 1;
        }
    }
    /* Patch §3.1 freezes the calibration as `balanced_unpaced` with sampling
     * OFF and the relative ladder as queue cells WITH the sampler. `auto` is
     * exactly that split; forcing either way would run one of the two stages
     * against its own spec. */
    if (br && strcmp(o_sampling, "auto")) {
        fprintf(stderr, "REFUSED: --mode br needs --sampling auto. The "
                "calibration is a bandwidth cell (sampling off) and the "
                "ladder is a latency cell (sampling on); one forced setting "
                "breaks whichever stage it does not fit.\n");
        return 1;
    }

    {   /* paths */
        char tmp[256]; snprintf(tmp, sizeof tmp, "%s", o_paths);
        for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
            if (rswb_path_parse(tok, &paths[npath]) != 0) {
                fprintf(stderr, "REFUSED: unknown path_id '%s'\n", tok);
                return 1;
            }
            npath++;
        }
    }
    if (!npath) { fprintf(stderr, "REFUSED: no paths\n"); return 1; }

    if (o_ws && *o_ws) {
        int v[64];
        const int n = parse_ints(o_ws, v, 64);
        if (n <= 0) { fprintf(stderr, "REFUSED: bad --ws-mb\n"); return 1; }
        for (int i = 0; i < n; i++) {
            if (rswb_ws_index(v[i]) < 0) {
                fprintf(stderr, "REFUSED: %d MB is not on the frozen ladder\n",
                        v[i]);
                return 1;
            }
            ws[nws++] = v[i];
        }
    } else {
        for (int i = 0; i < RSWB_NWS; i++) ws[nws++] = RSWB_WS_MB[i];
    }

    /* ds §4.3: sweep A's rate is SELECTED from sweep B by a frozen rule. This
     * is checked here, before the dry run, precisely so a dry run catches it
     * -- the whole point of a dry run is to refuse a misconfiguration before
     * the machine is taken. */
    if (mode == RSWB_MODE_LOWRATE && ac_mode_wanted(RSWB_MODE_LOWRATE) &&
        o_lowrate <= 0.0) {
        fprintf(stderr, "REFUSED: --mode ac needs --lowrate-ops-s. Sweep A's "
                "rate is SELECTED from sweep B by the frozen rule in ds 4.3; "
                "picking it by hand is what that rule exists to forbid.\n");
        return 1;
    }
    /* Spec 2026-09-11 fixed-rate-ws-rerun §3.2: `fixed` runs at an ABSOLUTE
     * rate the user gives. There is no default -- a silently-zero rate would
     * run the pool free under a paced cell's name. */
    if (mode == RSWB_MODE_LOWRATE && ac_mode_wanted(RSWB_MODE_FIXED) &&
        !(o_fixed_ops > 0.0)) {
        fprintf(stderr, "REFUSED: --ac-modes fixed needs --fixed-ops-s, the "
                "absolute offered rate for the whole pool (spec 2026-09-11 "
                "fixed-rate-ws-rerun 3.2); the rate is never defaulted.\n");
        return 1;
    }
    if (o_fixed_ops != 0.0 &&
        !(mode == RSWB_MODE_LOWRATE && ac_mode_wanted(RSWB_MODE_FIXED))) {
        fprintf(stderr, "REFUSED: --fixed-ops-s only means anything for "
                "--mode ac with fixed in --ac-modes\n");
        return 1;
    }
    /* An empty --ac-modes would run nothing at all and report success. */
    if (mode == RSWB_MODE_LOWRATE && !ac_mode_wanted(RSWB_MODE_LOWRATE) &&
        !ac_mode_wanted(RSWB_MODE_BALANCED) &&
        !ac_mode_wanted(RSWB_MODE_UNPACED) &&
        !ac_mode_wanted(RSWB_MODE_FIXED)) {
        fprintf(stderr, "REFUSED: --ac-modes '%s' selects none of "
                "lowrate|balanced_unpaced|unpaced|fixed\n", o_ac_modes);
        return 1;
    }

    if (topo_discover(&R.topo) != 0) {
        fprintf(stderr, "REFUSED: topology discovery failed\n");
        return 1;
    }

    /* ds §3.3 rule 1 is a REFUSAL, not a warning: below this worker count the
     * per-core shard hits private-cache capacity before anything else and
     * every path -- treatment and control alike -- grows a knee. */
    const int floor_n = rswb_min_worker_count(RSWB_MAX_ALLOC_B,
                                              R.topo.l2_bytes, 0.75);
    R.nworker = o_workers > 0 ? (int)o_workers : floor_n;
    if (floor_n < 0 || R.nworker < floor_n) {
        fprintf(stderr, "REFUSED: worker_count %d is below the ds 3.3 rule-1 "
                "floor of %d for a 32 MB working set over a %zu B L2\n",
                R.nworker, floor_n, R.topo.l2_bytes);
        return 1;
    }

    /* ONE EXCLUSIVE PHYSICAL CORE PER WORKER, on each requester socket the
     * chosen paths actually use, plus at least one core left over for the
     * control thread and the reset walk. All four paths share ONE worker
     * count and one shard split (ds §3.1); only the socket differs, so the
     * pools are built per socket rather than per path. */
    for (int i = 0; i < npath; i++)
        R.sock_used[rswb_path_requester_socket(paths[i])] = 1;

    /* ds rev 2 §4.5: which worker carries the sampler by DEFAULT. Sweeps A,
     * C and B-common leave it here for the whole process. `B-relative`
     * rotates it per logical cell (2026-08-29 patch §3.3) through
     * rswb_worker_set_sample_worker(), which allocates and pre-faults that
     * worker's sample array on first use. */
    if (o_sample_wk < 0 || o_sample_wk >= R.nworker) {
        fprintf(stderr, "REFUSED: --sample-worker %lld is outside the %d-worker "
                "pool\n", (long long)o_sample_wk, R.nworker);
        return 1;
    }
    R.sample_idx = (int)o_sample_wk;
    if (o_shard_rot < 0 || o_shard_rot >= R.nworker) {
        fprintf(stderr, "REFUSED: --shard-rotate %lld is outside [0, %d)\n",
                (long long)o_shard_rot, R.nworker);
        return 1;
    }

    for (int sk = 0; sk < 2; sk++) {
        if (!R.sock_used[sk]) continue;
        if (R.nworker + 1 > R.topo.npcore[sk]) {
            fprintf(stderr, "REFUSED: %d workers + 1 control core do not fit "
                    "in socket %d's %d physical cores\n",
                    R.nworker, sk, R.topo.npcore[sk]);
            return 1;
        }
        int at = 0;
        /* pcore[sk][0] is reserved for the control thread and the reset walk. */
        for (int i = 1; i <= R.nworker; i++)
            R.wcpu[sk][i - 1] = R.topo.pcore[sk][i];
        R.sample_worker_cpu[sk] = R.wcpu[sk][R.sample_idx];
        for (int i = 0; i < R.nworker; i++)
            at += snprintf(R.worker_cpus[sk] + at,
                           sizeof R.worker_cpus[sk] - (size_t)at,
                           "%s%d", i ? "|" : "", R.wcpu[sk][i]);
    }

    snprintf(R.run_id, sizeof R.run_id, "%s_%lld", EXP_NAME, (long long)time(NULL));
    read_first_line("/proc/sys/kernel/random/boot_id", R.boot_id, sizeof R.boot_id);
    gethostname(R.host_id, sizeof R.host_id);
    { FILE *f = popen("git rev-parse --short HEAD 2>/dev/null", "r");
      if (f) { if (!fgets(R.git_sha, sizeof R.git_sha, f)) R.git_sha[0] = 0;
               R.git_sha[strcspn(R.git_sha, "\n")] = 0; pclose(f); } }

    /* Installed AFTER exp_init so this handler is the one that runs; exp_init
     * already did its own restore wiring via atexit, which still fires on the
     * normal exit path this flag steers the run onto. */
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_stop;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
    }

    hi_flush_init_ptr(&hi_flush_opt);
    plat_report_kv_bool(ctx->rep, "clflushopt", hi_flush_opt);

    plat_report_kv(ctx->rep, "label", "%s", o_label);
    plat_report_kv(ctx->rep, "run_id", "%s", R.run_id);
    plat_report_kv(ctx->rep, "boot_id", "%s", R.boot_id);
    plat_report_kv_int(ctx->rep, "schema_version", RSWB_SCHEMA_VERSION);
    plat_report_kv_int(ctx->rep, "ncpu", R.topo.ncpu);
    plat_report_kv_int(ctx->rep, "npcore_s0", R.topo.npcore[0]);
    plat_report_kv_int(ctx->rep, "npcore_s1", R.topo.npcore[1]);
    plat_report_kv_int(ctx->rep, "node_of_s0", R.topo.node_of_pkg[0]);
    plat_report_kv_int(ctx->rep, "node_of_s1", R.topo.node_of_pkg[1]);
    plat_report_kv_int(ctx->rep, "hdm_node", R.topo.hdm_node);
    plat_report_kv_int(ctx->rep, "l2_bytes", (long long)R.topo.l2_bytes);
    plat_report_kv_int(ctx->rep, "worker_floor", floor_n);
    plat_report_kv_int(ctx->rep, "worker_count", R.nworker);
    plat_report_kv_dbl(ctx->rep, "ramp_floor_ns", o_ramp_floor);
    plat_report_kv_dbl(ctx->rep, "sib_busy_frac", o_sib_busy);
    plat_report_kv_dbl(ctx->rep, "balance_max", o_balance_max);
    /* ds rev 2: the three knobs that decide what the published bandwidth
     * MEANS have to be in the manifest, not only in argv. */
    plat_report_kv_int(ctx->rep, "epoch_group", (long long)o_epoch_group);
    plat_report_kv_int(ctx->rep, "epoch_lead_max", (long long)o_lead_max);
    plat_report_kv(ctx->rep, "sampling", "%s", o_sampling);
    /* spec 2026-09-11 §7.2; 0 when this run carries no `fixed` cell */
    plat_report_kv_dbl(ctx->rep, "fixed_ops_s", o_fixed_ops);
    plat_report_kv_int(ctx->rep, "sample_worker_idx", R.sample_idx);
    plat_report_kv_int(ctx->rep, "shard_rotate", (long long)o_shard_rot);
    plat_report_kv_bool(ctx->rep, "fixed_window", o_fixed_window);
    plat_report_kv_bool(ctx->rep, "shard_rotate_per_rep", o_rot_per_rep);
    plat_report_kv_dbl(ctx->rep, "slow_frac", 0.50);
    /* 2026-08-29 patch §6: the relative ladder's own manifest block. The ten
     * fractions are written out rather than named, so a reader does not have
     * to go to the source to know what `target_fraction = 0.85` was one of. */
    plat_report_kv(ctx->rep, "queue_arm", "%s",
                   br ? RSWB_ARM_RELATIVE : (mode == RSWB_MODE_QUEUE
                                             ? RSWB_ARM_COMMON : RSWB_ARM_NA));
    if (br) {
        char frac[256]; int at = 0;
        for (int i = 0; i < RSWB_NRTARGET; i++)
            at += snprintf(frac + at, sizeof frac - (size_t)at, "%s%.2f",
                           i ? "|" : "", RSWB_REL_FRAC[i]);
        plat_report_kv(ctx->rep, "relative_target_fractions", "%s", frac);
        plat_report_kv_int(ctx->rep, "calibration_reps", (long long)o_cal_reps);
        plat_report_kv_int(ctx->rep, "calibration_min_admitted",
                           RSWB_CAL_MIN_N);
        plat_report_kv_dbl(ctx->rep, "calibration_iqr_rel_max", o_cal_iqr);
        plat_report_kv_bool(ctx->rep, "own_ceilings_supplied",
                            o_br_ceil_n == o_nqrow);
        plat_report_kv(ctx->rep, "br_ceilings_arg", "%s", o_br_ceilings);
        {   /* The row list is the sampler rotation's row index, so it has to
             * be in the manifest for the mapping to be reproducible. */
            char rows[256]; int at = 0;
            for (int i = 0; i < o_nqrow; i++)
                at += snprintf(rows + at, sizeof rows - (size_t)at, "%s%s@%d",
                               i ? "|" : "", rswb_path_id(o_qrow[i].path),
                               o_qrow[i].ws_mb);
            plat_report_kv(ctx->rep, "br_rows", "%s", rows);
            plat_report_kv_int(ctx->rep, "br_row_count", o_nqrow);
        }
    }
    for (int sk = 0; sk < 2; sk++) {
        if (!R.sock_used[sk]) continue;
        char k[64];
        snprintf(k, sizeof k, "worker_cpus_s%d", sk);
        plat_report_kv(ctx->rep, k, "%s", R.worker_cpus[sk]);
        snprintf(k, sizeof k, "sample_worker_cpu_s%d", sk);
        plat_report_kv_int(ctx->rep, k, R.sample_worker_cpu[sk]);
    }
    plat_report_kv_int(ctx->rep, "max_alloc_bytes", (long long)RSWB_MAX_ALLOC_B);
    plat_report_kv(ctx->rep, "page_policy", "2M");
    plat_report_kv(ctx->rep, "csv_header", "%s", RSWB_CSV_HEADER);
    plat_report_csv_header(ctx->rep, RSWB_CSV_HEADER);

    if (ctx->dry_run) {
        dry_run(&R, paths, npath, ws, nws, mode);
        if (br) dry_run_br(&R, npass_of(mode));
        return exp_finish(ctx);
    }

    /* ---- hardware from here on ------------------------------------------ */

    R.msr_1a4 = plat_cpu_prefetch_read(
        R.wcpu[R.sock_used[0] ? 0 : 1][0]);
    plat_report_kv_int(ctx->rep, "msr_1a4_before_run", R.msr_1a4);

    if (buffers_alloc(&R, paths, npath) != 0) { exp_finish(ctx); return 1; }

    const int rnode = (o_reset_node >= 0) ? o_reset_node : R.topo.hdm_node;
    if (!o_no_reset) {
        /* The reset walk runs from a core on the CACHING socket -- socket 0 --
         * for EVERY path, so all four start from the same background. */
        if (rsf_reset_alloc(&R.reset, o_reset_lines, rnode, PLAT_PAGE_2M,
                            R.topo.pcore[0][0], 1) != 0) {
            fprintf(stderr, "REFUSED: reset pool allocation failed\n");
            buffers_free(&R); exp_finish(ctx); return 1;
        }
        plat_report_kv_int(ctx->rep, "reset_lines", o_reset_lines);
        plat_report_kv_int(ctx->rep, "reset_node", rnode);
        plat_report_kv_int(ctx->rep, "reset_cpu", R.topo.pcore[0][0]);
    }

    R.cha = plat_cha_open(2);
    if (R.cha) {
        /* Record MSR 0x620 AS FOUND. No run in this repo had ever recorded it,
         * so when a SIGINT'd run left the uncore pinned there was nothing to
         * restore it from -- the value had to be recovered from the kernel's
         * intel_uncore_frequency initial_* files. A run that does not record
         * what it changed cannot be audited, and cannot be undone. */
        plat_report_kv_int(ctx->rep, "uncore_0x620_before_s0",
                           msr_peek(R.topo.pcore[0][0], 0x620));
        plat_report_kv_int(ctx->rep, "uncore_0x620_before_s1",
                           msr_peek(R.topo.pcore[1][0], 0x620));
        plat_cha_uncore_pin(R.cha, (uint64_t)o_uncore);
        R.uncore_hz = rswb_uncore_hz((uint64_t)o_uncore);
        plat_report_kv_int(ctx->rep, "uncore_ratio", o_uncore);
        plat_report_kv_dbl(ctx->rep, "uncore_hz", R.uncore_hz);
    } else {
        plat_report_say(ctx->rep, "# WARNING: CHA PMON did not open -- every "
                        "counter column will be EMPTY and G_PMON set\n");
    }

    if (ctx->out_dir) {
        char dir[512];
        snprintf(dir, sizeof dir, "%s/raw_datadir", ctx->out_dir);
        plat_samples_raw_arm(dir, 0);
    }

    for (int sk = 0; sk < 2; sk++) {
        if (!R.sock_used[sk]) continue;
        rswb_worker_cfg_t wc = {
            .nworker = R.nworker, .cpus = R.wcpu[sk],
            .sample_worker = R.sample_idx,
            .batch = (int)o_batch, .sample_period_ops = o_sample_per,
            .sample_cap = o_sample_cap, .pin_freq = 1, .prefetch_off = 1,
        };
        if (rswb_worker_start(&R.pool[sk], &wc) != 0) {
            fprintf(stderr, "REFUSED: socket %d's worker pool failed to "
                    "start\n", sk);
            goto done;
        }
        char k[64];
        snprintf(k, sizeof k, "ramp_worst_ns_s%d", sk);
        plat_report_kv_int(ctx->rep, k, (long long)host_tsc_to_ns(
                               rswb_worker_worst_ramp(R.pool[sk])));
    }

    R.ceiling_mops = o_ceiling;
    switch (mode) {
    case RSWB_MODE_PILOT:   mode_pilot(&R); break;
    case RSWB_MODE_QUEUE:   if (br) mode_queue_relative(&R);
                            else    mode_queue(&R);
                            break;
    default:                mode_ac(&R, paths, npath, ws, nws); break;
    }

done:
    for (int sk = 0; sk < 2; sk++)
        if (R.pool[sk]) rswb_worker_quit(R.pool[sk]);
    plat_samples_raw_disarm();
    if (R.cha) {
        plat_cha_close(R.cha);           /* restores the pin, unfreezes PMON */
        plat_report_kv_int(ctx->rep, "uncore_0x620_after_s0",
                           msr_peek(R.topo.pcore[0][0], 0x620));
        plat_report_kv_int(ctx->rep, "uncore_0x620_after_s1",
                           msr_peek(R.topo.pcore[1][0], 0x620));
    }
    rsf_reset_free(&R.reset);
    buffers_free(&R);
    if (g_stop || R.interrupted)
        plat_report_say(ctx->rep,
                        "# INTERRUPTED on a signal. Every row in result.csv is "
                        "a COMPLETE cell -- the cell that was running when the "
                        "signal arrived was DISCARDED, not written -- but the "
                        "matrix is incomplete and this run must not be "
                        "promoted or resumed.\n");
    plat_report_kv_bool(ctx->rep, "interrupted", g_stop || R.interrupted);
    plat_report_say(ctx->rep, "# %d refused cell(s)\n", R.fail);
    const int rc = exp_finish(ctx);
    /* A non-zero status is what stops the runner from reducing an incomplete
     * phase and calling it a campaign. 130 is the shell's SIGINT convention. */
    if (g_stop || R.interrupted) return 130;
    return rc || (R.fail != 0);
}
