/**
 * File: src/re/re_cache_geom_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   SPR local-cache / snoop-filter geometry re-tests for the paper background
 *   (doc/writing/appendix/bg_spr_coherence/re_tests/PLAN.md, sections 4-6).
 *
 *   FOUR MODES, one binary, all HOST-ONLY (no BAR, no FPGA, no HDM):
 *
 *   --mode llc-ways       re-verify the LLC slice associativity. The paper
 *                         claims 1.875 MiB x 15-way x 2048 sets per slice
 *                         (K25, another SPR SKU). This SKU is measured here
 *                         WITHOUT deriving the PA->slice/set hash: all lines
 *                         in the pool share one page offset, so their PA
 *                         set-index bits are identical by construction, and
 *                         membership in one opaque conflict group is decided
 *                         by the eviction oracle alone. Output: the minimal
 *                         candidate count that evicts an LLC-resident target
 *                         in >= 90 % of probes.
 *
 *   --mode sf-size        re-verify the local snoop filter's apparent ways.
 *                         Same opaque conflict group, extended to >= 64
 *                         members by the same oracle; the target is held in
 *                         CLEAN PRIVATE state on the holder core and the
 *                         candidates are held PRIVATE (no cldemote) on helper
 *                         cores, so they spend SF/ED tracking entries rather
 *                         than LLC ways. Sweep the candidate count and watch
 *                         where the holder's re-read drops out of L1/L2.
 *
 *   --mode sf-llc-matrix  do the local SF and the LLC tag directory share
 *                         capacity? A 2-D sweep of private-E candidates
 *                         (ED axis) against LLC-resident cldemote candidates
 *                         (TD axis), for both target kinds. Independent
 *                         budgets predict a per-axis boundary; a shared pool
 *                         predicts a diagonal one. The MODEL FIT is the
 *                         analyzer's job (python/re/analyze_cache_geom.py);
 *                         this probe only produces the matrix.
 *
 *   --mode sf-conflict-ways
 *                         the local SF / ED apparent-way probe
 *                         (doc/writing/appendix/bg_spr_coherence/re_tests/specs/
 *                         local_sf_conflict_ways_probe.md). Per target: an
 *                         empty-group control, a 5-point doubling search for
 *                         a stable evicting candidate group over
 *                         several candidate ORDERINGS of the pool, a
 *                         randomized shrink (halves -> remove-half ->
 *                         quarters -> single-remove) to a 1-minimal group,
 *                         and a strong final verification (G, random G-{x},
 *                         G+junk, empty, with CHA PMON windows). The result
 *                         is an APPARENT way count, never a hash derivation:
 *                         candidates are grouped by the eviction oracle
 *                         alone, and the tool may report candidate_construct_
 *                         ion_failed / empty_noisy / confounded instead of a
 *                         number. The suite verdict is the analyzer's job
 *                         (python/re/analyze_sf_conflict_ways.py).
 *                         With --candidate-state llc this mode is a NEGATIVE
 *                         control for the 1G SF candidate construction, not
 *                         the authoritative LLC-ways measurement. Candidates
 *                         are load + cldemote (LLC-resident), the victim is
 *                         probed LLC-resident, dirty-flush discipline removes
 *                         stale leftovers, the drop cut is
 *                         max(llc/cold midpoint, --llc-drop-min-ns), and the
 *                         victim may live inside the 1G pool. On this SKU the
 *                         1G same-offset family has only 512 lines and failed
 *                         to build a 15-way LLC conflict group; use
 *                         --mode llc-ways for the 15-16 LLC result.
 *
 *   METHOD (shared by all three modes). A "congruent" line is NEVER derived
 *   from an address hash — the plan forbids implementing or reading one.
 *   Instead:
 *     - the pool is a set of lines with IDENTICAL low PA bits (one line at
 *       the same offset in each 2 MiB page), so their set-index bits agree;
 *     - whether a candidate really maps to the TARGET's set/slice is decided
 *       by the EVICTION ORACLE: does seeding it demoted into the LLC make the
 *       target's re-read leave the LLC latency band?
 *   Every oracle probe is FLUSH-DISCIPLINED: the test flushes the target and
 *   every line it seeds before re-inserting them, so a probe sees exactly the
 *   current candidate set and not the leftovers of the previous probe (the
 *   pool is lines that all share one set index — without the flush
 *   discipline every probe would be measuring yesterday's eviction).
 *
 *   STATE LINGO. "LLC-resident" = load + cldemote (the line's only copy is
 *   the demoted LLC one). "private-E" = load only (the core's L1/L2 copy).
 *   CLDEMOTE is a hint: the run measures hot/llc/cold references first and
 *   refuses to issue verdicts when llc is not cleanly between hot and cold.
 *
 *   WHY HOLDERS ARE THREADS. Any core that holds a line while another core
 *   works must stay pinned, ramped and SPINNING: an idle core sheds its clean
 *   lines to a C6 flush within a few ms and
 *   an un-ramped one answers snoops at DRAM class. The helper pool below is
 *   the sf_cliff_probe worker pattern with one command word and per-worker
 *   acks.
 *
 *   OUTPUT. Human tables + `PT key=value` machine lines on stdout, plus —
 *   under --out-dir — csv/<mode>.csv and raw/run.log (a tee of stdout). The
 *   analyzers parse ONLY the PT lines and the CSVs.
 *
 *   Usage:
 *     sudo bin/re_cache_geom_probe --mode llc-ways     --node 1 --cpu 45 \
 *          --targets 32 --candidates 1024 --reps 7 [--out-dir DIR]
 *     sudo bin/re_cache_geom_probe --mode sf-size      --socket 1 --node 1 \
 *          --holder-cpu 45 --helper-cpus 32-44,46-63 --targets 16 --reps 7
 *     sudo bin/re_cache_geom_probe --mode sf-llc-matrix --socket 1 --node 1 \
 *          --holder-cpu 45 --helper-cpus 32-44,46-63 --reps 5
 *     sudo bin/re_cache_geom_probe --mode sf-conflict-ways --socket 1 \
 *          --node 2 --holder-cpu 45 --helper-cpus 32-44,46-63 --targets 16 \
 *          --page 1G --pool-lines 4096 --initial-max 1024 --out-dir DIR
 *
 *   Plans: doc/writing/appendix/bg_spr_coherence/re_tests/PLAN.md and
 *   doc/writing/appendix/bg_spr_coherence/re_tests/specs/local_sf_conflict_ways_probe.md
 */
#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define LINE         64u
#define PAGE_2M      (2u * 1024 * 1024)
#define MAX_TARGETS  64
#define MAX_POOL     2048
#define MAX_GROUP    64
#define MAX_WORKERS  64
#define MAX_SWEEP    64
#define MAX_TRIALS   8

/* ---- sf-conflict-ways bounds (specs/local_sf_conflict_ways_probe.md) ----- */
#define FCW_MAX_POOL   32768  /* sampled candidate lines / 2M pages         */
#define FCW_MAX_GROUP  16384  /* max live group (initial-max)                */
#define FCW_1G_LINES   (1u << 24)
#define FCW_LARGE_96M_LINES (96u * 1024u * 1024u / LINE)
#define FCW_MAX_REPS   64
#define FCW_CONFOUND_N 16     /* final_N <= 16 cannot be told from L2 (16-way)*/
#define FCW_L2_SET_CAP 12     /* per helper per suspected L2 set (spec §10)  */
#define FCW_L2_FOOT_CAP 24576 /* per helper live lines == 1.5 MiB (spec §10) */
#define FCW_MINUS1_MAX 8      /* sampled G-{x} final tests                   */
#define FCW_JUNK_N     16     /* random foreign lines appended to G          */
#define FCW_AGG_CAPACITY_N 1024 /* an aggregate-start 1-minimal group of this
                                 * many lines or more is capacity, not ways  */

/* ---------------------------------------------------------- reporting ----- */

static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;   /* raw/run.log tee, NULL without --out-dir */
static volatile uint64_t G_SINK = 0;  /* keeps load results alive for the compiler */

/* One line to stdout (and report.txt via plat_report_say, and raw/run.log). */
static void say(const char *fmt, ...)
{
    va_list ap;
    char buf[4096];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    plat_report_say(G_REP, "%s", buf);
    if (G_LOG) fputs(buf, G_LOG);
}

/* A PT machine line: `PT key=value ...` — the only format the analyzers parse. */
static void pt(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    say("PT %s\n", buf);
}

static FILE *csv_open(exp_ctx_t *ctx, const char *name)
{
    if (!ctx->out_dir) return NULL;
    char dir[1024], path[1248];
    snprintf(dir, sizeof dir, "%s/csv", ctx->out_dir);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) fprintf(stderr, "[re_cache_geom] csv open failed: %s\n", path);
    return f;
}

/* The project CFLAGS carry no -mcldemote; same inline idiom as sf_cliff_probe. */
static inline void cl_demote(const volatile void *p)
{
    __asm__ __volatile__("cldemote (%0)" :: "r"(p) : "memory");
}

/* ------------------------------------------------------------ options ----- */

static const char *g_mode       = "llc-ways";
static int         g_node       = 1;      /* NUMA node for every buffer       */
static int         g_cpu        = 45;     /* llc-ways probe cpu               */
static int         g_socket     = 1;      /* socket for the default cpu lists */
static int         g_holder_cpu = 45;     /* sf modes: core holding the target */
static const char *g_helpers    = NULL;   /* NULL -> physical cores of --socket minus holder */
static int         g_targets    = 32;
static int         g_candidates = 1024;
static int         g_pool       = 2048;   /* sf modes: candidate pool pages   */
static int         g_group      = 64;     /* sf modes: verified group size    */
static int         g_reps       = 7;
static int         g_trials     = 3;      /* llc-ways: shrink repeats per target */
static const char *g_page       = "2M";
static const char *g_label      = "run";
static const char *g_sweep      = NULL;   /* sf-size n ladder, comma list     */

/* ---- sf-conflict-ways options (spec §3, defaults per the spec) ----------- */
static int g_pool_lines    = 32768;
static int g_initial_max   = 16384;
static int g_initial_reps  = 11;
static int g_shrink_reps   = 11;
static int g_final_reps    = 31;
static int g_evict_pct     = 90;
static int g_empty_max_pct = 5;
static int g_half_attempts = 8;
static int g_large_initial_max_lines = 0;
static int g_aggregate_shrink = 0;
static const char *g_candidate_state = "sf";  /* sf = private-E, llc = cldemote */
static int g_llc_drop_min_ns = 130;  /* strict LLC replacement cut: slow hits
                                      * around 90-110 ns are not replacements */

static const plat_opt_t OPTS[] = {
    { "mode",          PLAT_OPT_STR, &g_mode,       "llc-ways | sf-size | sf-llc-matrix | sf-conflict-ways" },
    { "node",          PLAT_OPT_INT, &g_node,       "NUMA node for all buffers (pick the probe socket's node)" },
    { "socket",        PLAT_OPT_INT, &g_socket,     "socket whose cores hold lines (sf modes; default helper list)" },
    { "cpu",           PLAT_OPT_INT, &g_cpu,        "llc-ways probe cpu" },
    { "holder-cpu",    PLAT_OPT_INT, &g_holder_cpu, "sf modes: core holding the target line" },
    { "helper-cpus",   PLAT_OPT_STR, &g_helpers,    "sf modes: candidate holder list, e.g. 32-44,46-63 (default: physical cores of --socket minus the holder)" },
    { "targets",       PLAT_OPT_INT, &g_targets,    "number of target lines (one per page)" },
    { "candidates",    PLAT_OPT_INT, &g_candidates, "llc-ways: candidate pool size (>= 1024 per the plan)" },
    { "pool",          PLAT_OPT_INT, &g_pool,       "sf modes: candidate pool pages scanned for the conflict group" },
    { "group",         PLAT_OPT_INT, &g_group,      "sf modes: verified conflict-group size (>= 64 per the plan)" },
    { "reps",          PLAT_OPT_INT, &g_reps,       "probe repetitions per eviction test" },
    { "trials",        PLAT_OPT_INT, &g_trials,     "llc-ways: full greedy-shrink repeats per target" },
    { "page",          PLAT_OPT_STR, &g_page,       "4K, 2M or 1G (default 2M; sf-conflict-ways: 1G pool or 2M same-offset; a hugepage shortfall is a hard error, not a fallback)" },
    { "sweep",         PLAT_OPT_STR, &g_sweep,      "sf-size n ladder, comma list (default 0,4,...,40)" },
    { "label",         PLAT_OPT_STR, &g_label,      "free-form tag copied into every CSV row" },
    { "pool-lines",    PLAT_OPT_INT, &g_pool_lines, "sf-conflict-ways: candidate pool size, lines (default 32768)" },
    { "initial-max",   PLAT_OPT_INT, &g_initial_max,"sf-conflict-ways: largest tested prefix K, a power of 2 >= 16 (default 16384; ladder starts at 1024 when possible)" },
    { "initial-reps",  PLAT_OPT_INT, &g_initial_reps,"sf-conflict-ways: reps per initial-search test (default 11)" },
    { "shrink-reps",   PLAT_OPT_INT, &g_shrink_reps,"sf-conflict-ways: reps per shrink-decision test (default 11)" },
    { "final-reps",    PLAT_OPT_INT, &g_final_reps, "sf-conflict-ways: reps per final-verification test (default 31)" },
    { "evict-threshold-pct", PLAT_OPT_INT, &g_evict_pct, "sf-conflict-ways: evict_pct that counts as stable eviction (default 90)" },
    { "empty-max-pct", PLAT_OPT_INT, &g_empty_max_pct, "sf-conflict-ways: empty-group drop% that marks a target empty_noisy (default 5)" },
    { "half-attempts", PLAT_OPT_INT, &g_half_attempts, "sf-conflict-ways: random half/quarter partition attempts per phase (default 8)" },
    { "large-initial-max-lines", PLAT_OPT_INT, &g_large_initial_max_lines, "sf-conflict-ways: after normal 16K search fails, run uncapped aggregate initial ladder up to this many lines (96 MiB = 1572864)" },
    { "aggregate-shrink", PLAT_OPT_INT, &g_aggregate_shrink, "sf-conflict-ways: after an aggregate ladder hit, chunk+shrink the hit group toward a 1-minimal set and run the final verification (0 = stop at aggregate_pressure_hit)" },
    { "candidate-state", PLAT_OPT_STR, &g_candidate_state, "sf-conflict-ways: candidate hold state — sf (private-E, SF/ED occupancy, default) or llc (load + cldemote, LLC-resident negative-control for this 1G construction; authoritative LLC ways are --mode llc-ways)" },
    { "llc-drop-min-ns", PLAT_OPT_INT, &g_llc_drop_min_ns, "sf-conflict-ways --candidate-state llc: minimum ns that counts as a replaced LLC victim (default 130; rejects 90-110 ns slow-hit artifacts)" },
    { 0 }
};

/* mlock + /proc/self/pagemap (plat_buf_alloc) and the per-cpu prefetch MSR
 * need root. No BAR and no device anywhere in this file. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 0, .unfreeze_pmon = 1 };

/* ------------------------------------------------------- cpu-list utils --- */

/* "32-63" / "32,34,36" / "32-44,46-63". Returns the count, or -1. */
static int parse_cpu_list(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;
    while (*p) {
        char *e = NULL;
        long a = strtol(p, &e, 10), b;
        if (e == p) return -1;
        b = a;
        if (*e == '-') {
            p = e + 1;
            b = strtol(p, &e, 10);
            if (e == p) return -1;
        }
        if (a < 0 || b < a) return -1;
        for (long c = a; c <= b; c++) {
            if (n >= max) return -1;
            out[n++] = (int)c;
        }
        if (*e == ',')      p = e + 1;
        else if (*e == '\0') break;
        else                 return -1;
    }
    return n ? n : -1;
}

/* Physical cores of @pkg: keep a cpu only when it is the FIRST entry of its
 * own thread_siblings_list (drops the SMT twin, which shares one L1/L2 and
 * would add no SF footprint). */
static int physical_cores_of_pkg(int pkg, int *out, int max)
{
    int n = 0;
    for (int cpu = 0; cpu < MAX_WORKERS * 8; cpu++) {
        char path[160], buf[256];
        FILE *f;
        long first;
        char *e = NULL;
        if (plat_cpu_pkg(cpu) < 0) break;
        if (plat_cpu_pkg(cpu) != pkg) continue;
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(buf, sizeof buf, f)) { fclose(f); continue; }
        fclose(f);
        first = strtol(buf, &e, 10);
        if (e == buf || first != cpu) continue;
        if (n >= max) break;
        out[n++] = cpu;
    }
    return n;
}

/* "0,4,8" into an int ladder. Ascending, else -1. */
static int parse_int_list(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;
    while (*p) {
        char *e = NULL;
        long v = strtol(p, &e, 10);
        if (e == p || v < 0 || n >= max) return -1;
        if (n && v <= out[n - 1]) return -1;
        out[n++] = (int)v;
        if (*e == ',')       p = e + 1;
        else if (*e == '\0') break;
        else                 return -1;
    }
    return n ? n : -1;
}

/* --------------------------------------------------------------- refs ----- */

/* hot = back-to-back re-read (L1 hit); llc = load + cldemote + re-read (LLC);
 * cold = clflush + read (home fetch). Returns 0 when llc sits cleanly between
 * hot and cold — the CLDEMOTE validity gate. */
static int refs_line(volatile uint64_t *p, uint64_t *hot, uint64_t *llc, uint64_t *cold)
{
    host_op_result_t r;
    host_load_cacheable(p, &r);
    host_load_cacheable(p, &r);
    *hot = r.latency_ticks;
    host_load_cacheable(p, &r);
    cl_demote(p);
    _mm_mfence();
    host_load_cacheable(p, &r);
    *llc = r.latency_ticks;
    _mm_clflush((const void *)p);
    _mm_mfence();
    host_load_cacheable(p, &r);
    *cold = r.latency_ticks;
    uint64_t h = host_tsc_to_ns(*hot), l = host_tsc_to_ns(*llc), c = host_tsc_to_ns(*cold);
    return (l > h + 10 && l < c - 20) ? 0 : -1;
}

/* Median references over @n target lines, on the currently pinned cpu. */
static void refs_median(volatile uint64_t *const *tgt, int n,
                        uint64_t *hot, uint64_t *llc, uint64_t *cold, int *ok)
{
    uint64_t th[MAX_TARGETS], tl[MAX_TARGETS], tc[MAX_TARGETS];
    int bad = 0;
    for (int i = 0; i < n; i++) {
        uint64_t h, l, c;
        if (refs_line(tgt[i], &h, &l, &c)) bad++;
        th[i] = host_tsc_to_ns(h);
        tl[i] = host_tsc_to_ns(l);
        tc[i] = host_tsc_to_ns(c);
    }
    plat_dist_t d;
    plat_dist_u64(th, (size_t)n, &d); *hot  = (uint64_t)d.p50;
    plat_dist_u64(tl, (size_t)n, &d); *llc  = (uint64_t)d.p50;
    plat_dist_u64(tc, (size_t)n, &d); *cold = (uint64_t)d.p50;
    *ok = bad == 0;
}

/* --------------------------------------------------- eviction machinery ----- */

/* One eviction probe: @reps INDEPENDENT trials, each with its own
 * flush-disciplined seeding. FLUSH-DISCIPLINED: the target and every seeded
 * candidate are clflush'd first, so the LLC set under test contains exactly
 * {target} U group (stale demoted lines from the previous trial would
 * otherwise carry the eviction and break the greedy shrink's monotonicity).
 *
 * WHY A FRESH SEEDING PER TRIAL, NOT @reps READS OF ONE SEEDING: the first
 * probe read re-fetches the target into the core's L1/L2, so reads 2..n of
 * the same seeding are private-cache hits no matter what the candidates did
 * (measured: rep0=LLC class, rep1..6=22 ns L1 hits). One seeding = one
 * trial; the flush+seed cost per trial is the price of an honest vote.
 *
 * Returns the % of trials whose single probe read left the LLC band. */
static double evict_probe(volatile uint64_t *tgt, volatile uint64_t *const *grp,
                          int n, uint64_t thr_ns, int reps)
{
    host_op_result_t r;
    int ev = 0;
    for (int i = 0; i < reps; i++) {
        _mm_clflush((const void *)tgt);
        for (int k = 0; k < n; k++) _mm_clflush((const void *)grp[k]);
        _mm_mfence();
        host_load_cacheable(tgt, &r); cl_demote(tgt);
        for (int k = 0; k < n; k++) { host_load_cacheable(grp[k], &r); cl_demote(grp[k]); }
        _mm_mfence();
        host_load_cacheable(tgt, &r);
        G_SINK += r.value_observed;
        if (host_tsc_to_ns(r.latency_ticks) > thr_ns) ev++;
    }
    return 100.0 * (double)ev / (double)reps;
}

/* Greedy shrink: start with the full pool, then remove any candidate whose
 * absence leaves the target still evicted in >= 90 % of probes. Chunked
 * while the group is large (the same oracle, several candidates at a time —
 * a chunk removal that passes the bar proves the whole chunk is expendable),
 * one-at-a-time near the knee.
 *
 * Returns the minimal cardinality; @surv (may be NULL) receives the surviving
 * pool indices (capacity MAX_POOL), @evict_out the verified evict_pct at that
 * size. */
static int greedy_shrink(volatile uint64_t *tgt, volatile uint64_t *const *pool,
                         int npool, uint64_t thr_ns, int reps,
                         int *surv, double *evict_out)
{
    int group[MAX_POOL];
    int n = npool;
    for (int i = 0; i < n; i++) group[i] = i;

    /* chunked phase */
    for (;;) {
        if (n <= 96) break;
        int chunk = n / 16 > 8 ? n / 16 : 8;
        int removed = 0;
        for (int pos = 0; pos < n; ) {
            int sz = chunk < n - pos ? chunk : n - pos;
            if (n - sz < 8) break;               /* near the knee: single phase */
            volatile uint64_t *grp[MAX_POOL];
            int m = 0;
            for (int i = 0; i < n; i++)
                if (i < pos || i >= pos + sz) grp[m++] = pool[group[i]];
            double p = evict_probe(tgt, grp, m, thr_ns, reps);
            if (p >= 90.0) {                     /* the chunk is expendable */
                memmove(&group[pos], &group[pos + sz],
                        (size_t)(n - pos - sz) * sizeof group[0]);
                n -= sz;
                removed++;
            } else {
                pos += sz;
            }
        }
        if (!removed) break;
    }
    /* one-at-a-time phase */
    for (;;) {
        int removed = 0;
        for (int i = n - 1; i >= 0; i--) {
            if (n <= 8) break;                   /* absurd; the knee is ~15 */
            volatile uint64_t *grp[MAX_POOL];
            int m = 0;
            for (int k = 0; k < n; k++)
                if (k != i) grp[m++] = pool[group[k]];
            double p = evict_probe(tgt, grp, m, thr_ns, reps);
            if (p >= 90.0) {
                memmove(&group[i], &group[i + 1],
                        (size_t)(n - i - 1) * sizeof group[0]);
                n--;
                removed++;
            }
        }
        if (!removed) break;
    }
    volatile uint64_t *grp[MAX_POOL];
    for (int k = 0; k < n; k++) grp[k] = pool[group[k]];
    *evict_out = evict_probe(tgt, grp, n, thr_ns, reps);
    if (surv) for (int k = 0; k < n; k++) surv[k] = group[k];
    return n;
}

/* --------------------------------------------------------- llc-ways ------- */

static int run_llc_ways(exp_ctx_t *ctx, plat_page_t page, int cpu, int node,
                        int targets, int candidates, int reps, int trials)
{
    if (candidates < 1024) {
        fprintf(stderr, "--candidates must be >= 1024 (the plan's minimum pool)\n");
        return 1;
    }
    if (targets > MAX_TARGETS || candidates > MAX_POOL || trials > MAX_TRIALS) {
        fprintf(stderr, "targets/candidates/trials out of range\n");
        return 1;
    }
    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return 1; }
    if (plat_cpu_pkg(cpu) >= 0 && numa_node_of_cpu(cpu) != node)
        fprintf(stderr, "[warn] cpu %d is on node %d, buffers on node %d — "
                "the cold reference will cross the fabric (refs are measured, "
                "so thresholds still hold; a matched socket is quieter)\n",
                cpu, numa_node_of_cpu(cpu), node);

    plat_buf_t bt = {0}, bp = {0};
    if (plat_buf_alloc(&bt, (size_t)targets * PAGE_2M, node, page) ||
        plat_buf_alloc(&bp, (size_t)candidates * PAGE_2M, node, page)) {
        fprintf(stderr, "alloc failed (targets %d, pool %d pages on node %d, %s)\n",
                targets, candidates, node, plat_page_name(page));
        return 1;
    }
    volatile uint64_t *tgt[MAX_TARGETS];
    volatile uint64_t *pool[MAX_POOL];
    for (int i = 0; i < targets; i++)
        tgt[i]  = (volatile uint64_t *)((char *)bt.base + (size_t)i * PAGE_2M);
    for (int j = 0; j < candidates; j++)
        pool[j] = (volatile uint64_t *)((char *)bp.base + (size_t)j * PAGE_2M);

    long long pf = plat_cpu_prefetch_disable(cpu);
    uint64_t fl = plat_cpu_pin_and_ramp(cpu);
    say("re_cache_geom_probe suite=cache_geom mode=llc_ways label=%s cpu=%d node=%d "
        "page=%s targets=%d candidates=%d reps=%d trials=%d\n",
        g_label, cpu, node, plat_page_name(page), targets, candidates, reps, trials);
    say("  bracket floor=%lu ns%s  buffers: %.0f MiB pool in %zu PA chunk(s), "
        "%.0f MiB targets\n",
        (unsigned long)host_tsc_to_ns(fl),
        host_tsc_to_ns(fl) <= PLAT_CPU_TURBO_FLOOR_NS ? "" : "  WARNING: downclocked",
        (double)bp.bytes / 1048576.0, bp.nchunks,
        (double)bt.bytes / 1048576.0);

    uint64_t hot, llc, cold; int refok;
    refs_median(tgt, targets, &hot, &llc, &cold, &refok);
    say("  refs: hot=%lu ns  llc=%lu ns  cold=%lu ns%s\n",
        (unsigned long)hot, (unsigned long)llc, (unsigned long)cold,
        refok ? "" : "  [CLDEMOTE gate FAILED: llc not between hot and cold]");
    if (!refok) {
        say("VERDICT inconclusive: the cldemote reference is not a usable LLC band\n");
        pt("suite=cache_geom mode=llc_ways target=-1 min_group=-1 evict_pct=0.0 "
           "hot_ns=%lu llc_ns=%lu cold_ns=%lu verdict=inconclusive\n",
           (unsigned long)hot, (unsigned long)llc, (unsigned long)cold);
        plat_cpu_prefetch_restore(cpu, pf);
        plat_buf_free(&bt); plat_buf_free(&bp);
        return 0;
    }
    uint64_t thr = llc + (cold > llc ? (cold - llc) / 2 : 20);
    say("  eviction threshold=%lu ns (llc/cold midpoint)\n", (unsigned long)thr);

    FILE *csv = csv_open(ctx, "llc_ways.csv");
    if (csv) fprintf(csv, "target_id,set_offset,trial,candidates_before,min_group,"
                          "evict_pct,hot_ns,llc_ns,cold_ns,verdict\n");
    say("  %8s %5s %5s %9s %9s\n", "target", "trial", "minN", "evict%", "verdict");

    for (int i = 0; i < targets; i++) {
        for (int t = 0; t < trials; t++) {
            double pct;
            int mn = greedy_shrink(tgt[i], pool, candidates, thr, reps, NULL, &pct);
            const char *v = (pct >= 90.0 && mn >= 14 && mn <= 16) ? "ok"
                          : (pct >= 90.0 && (mn == 13 || mn == 17)) ? "edge"
                          : "inconclusive";
            say("  %8d %5d %5d %8.1f%% %9s\n", i, t, mn, pct, v);
            pt("suite=cache_geom mode=llc_ways target=%d min_group=%d evict_pct=%.1f "
               "hot_ns=%lu llc_ns=%lu cold_ns=%lu verdict=%s\n",
               i, mn, pct, (unsigned long)hot, (unsigned long)llc,
               (unsigned long)cold, v);
            if (csv) fprintf(csv, "%d,0,%d,%d,%d,%.2f,%lu,%lu,%lu,%s\n",
                             i, t, candidates, mn, pct,
                             (unsigned long)hot, (unsigned long)llc,
                             (unsigned long)cold, v);
            fflush(stdout);
        }
    }
    if (csv) fclose(csv);
    plat_cpu_prefetch_restore(cpu, pf);
    plat_buf_free(&bt); plat_buf_free(&bp);
    say("(sink=%lu)\n", (unsigned long)G_SINK);
    return 0;
}

/* ---------------------------------------------------------- sf helpers ---- */

/* The helper pool: one thread per helper core, pinned, ramped, SPINNING for
 * the whole run (trap 13c). Ownership of the group slots is round-robin and
 * FIXED per worker, so no per-cell pointer rewrites — the conductor only
 * rewrites vic[] once per target, before the first command. */
typedef enum { SCMD_SEED = 1, SCMD_MATRIX, SCMD_STOP } scmd_t;

static volatile int g_cmd;
static volatile int g_seq;
static volatile int g_n_ed, g_n_td;   /* operands of SCMD_SEED / SCMD_MATRIX */

typedef struct {
    int              cpu;
    int              nown;             /* owned group slots */
    uint32_t         own[MAX_GROUP];
    volatile uint64_t *vic[MAX_GROUP]; /* the line for each owned slot */
    uint64_t         floor_ticks;
    int              pin_ok;
    char             pad0[64];         /* put ack+sink on their own line */
    volatile int     ack;
    uint64_t         sink;
    /* pad1 keeps sizeof a multiple of 64 so the aligned(64) attribute is legal
     * in an array: fields above sum to 864, 864 % 64 = 32, so 96 more. */
    char             pad1[96];
} sworker_t __attribute__((aligned(64)));

static void *sworker_main(void *arg)
{
    sworker_t *W = (sworker_t *)arg;
    host_op_result_t r;
    uint64_t sink = 0;
    int last = 0;
    W->floor_ticks = plat_cpu_pin_and_ramp(W->cpu);
    W->pin_ok = W->floor_ticks != 0;
    for (;;) {
        while (g_seq == last)
            for (int i = 0; i < 256; i++) _mm_pause();
        last = g_seq;
        __sync_synchronize();
        int n_ed = g_n_ed, n_td = g_n_td;
        switch ((scmd_t)g_cmd) {
        case SCMD_SEED:
            for (int k = 0; k < W->nown; k++)
                if ((int)W->own[k] < n_ed && W->vic[k]) {
                    host_load_cacheable(W->vic[k], &r);
                    sink += r.value_observed;
                }
            _mm_mfence();
            break;
        case SCMD_MATRIX:      /* ED slots: private load; TD slots: load + cldemote */
            for (int k = 0; k < W->nown; k++) {
                int idx = (int)W->own[k];
                if (idx >= n_ed + n_td || !W->vic[k]) continue;
                host_load_cacheable(W->vic[k], &r);
                sink += r.value_observed;
                if (idx >= n_ed) cl_demote(W->vic[k]);   /* a TD slot */
            }
            _mm_mfence();
            break;
        case SCMD_STOP:
            W->sink = sink;
            __sync_synchronize();
            W->ack = last;
            return NULL;
        }
        W->sink = sink;
        __sync_synchronize();
        W->ack = last;
    }
}

static void swork_broadcast(sworker_t *W, int nw, scmd_t c)
{
    g_cmd = (int)c;
    __sync_synchronize();
    g_seq++;
    for (int i = 0; i < nw; i++)
        while (W[i].ack != g_seq)
            for (int k = 0; k < 64; k++) _mm_pause();
    __sync_synchronize();
}

/* One shared struct for the two sf modes. */
typedef struct {
    plat_buf_t        bt, bp;           /* target + pool buffers              */
    int               nw;               /* workers spawned (ack-safe count)   */
    sworker_t         W[MAX_WORKERS];
    pthread_t         th[MAX_WORKERS];
    int               cpus[MAX_WORKERS];
    long long         pf[MAX_WORKERS];  /* prefetch originals per helper cpu  */
    long long         holder_pf;
    volatile uint64_t *pool[MAX_POOL];
    int               npool;
    volatile uint64_t *tgt[MAX_TARGETS];
    int               ntargets;
    int               group_size;       /* verified members per target        */
    volatile uint64_t *grp[MAX_TARGETS][MAX_GROUP];
    int               min_group[MAX_TARGETS];  /* shrink result per target    */
    int               grp_n[MAX_TARGETS];      /* extended member count       */
} sfctx_t;

/* Spawn the helper pool. Assignment: worker w owns group slots w, w+nw, ...
 * capped at 12 per worker (a helper holding more than 12 lines of one L2 set
 * would overflow its own 16-way L2 and manufacture drops). */
static int swork_spawn(sfctx_t *C, const char *helper_spec, int holder_cpu,
                       int socket, int group_size)
{
    int n;
    if (helper_spec) {
        n = parse_cpu_list(helper_spec, C->cpus, MAX_WORKERS);
        if (n < 0) { fprintf(stderr, "bad --helper-cpus %s\n", helper_spec); return -1; }
    } else {
        n = physical_cores_of_pkg(socket, C->cpus, MAX_WORKERS);
        int m = 0;
        for (int i = 0; i < n; i++)
            if (C->cpus[i] != holder_cpu) C->cpus[m++] = C->cpus[i];
        n = m;
    }
    if (n < 1) { fprintf(stderr, "no helper cores\n"); return -1; }
    int per = (group_size + n - 1) / n;
    if (per > 12) {
        fprintf(stderr, "group %d over %d helpers = %d lines per L2 set each — "
                "over the 12-line safety cap (helper L2 is 16-way); pass more "
                "--helper-cpus\n", group_size, n, per);
        return -1;
    }
    memset(C->W, 0, sizeof C->W);
    for (int w = 0; w < n; w++) {
        C->W[w].cpu = C->cpus[w];
        C->W[w].nown = 0;
        for (int g = w; g < group_size; g += n) {
            if (C->W[w].nown >= MAX_GROUP) break;
            C->W[w].own[C->W[w].nown++] = (uint32_t)g;
        }
        C->pf[w] = plat_cpu_prefetch_disable(C->cpus[w]);
        if (pthread_create(&C->th[w], NULL, sworker_main, &C->W[w]) != 0) {
            fprintf(stderr, "pthread_create failed for helper %d\n", w);
            return -1;
        }
        C->nw++;
    }
    return 0;
}

/* Publish the per-target group into the workers' vic[] slots. Slots beyond
 * the BUILT group size are published as NULL — a short group (the oracle
 * found fewer than --group members) must never leak the previous target's
 * pointers, and a zeroed grp[] slot is a NULL load, not a valid line. */
static void swork_set_group(sfctx_t *C, int tgt)
{
    for (int w = 0; w < C->nw; w++)
        for (int k = 0; k < C->W[w].nown; k++)
            C->W[w].vic[k] = (int)C->W[w].own[k] < C->grp_n[tgt]
                           ? C->grp[tgt][C->W[w].own[k]] : NULL;
}

static void swork_stop(sfctx_t *C)
{
    if (C->nw) swork_broadcast(C->W, C->nw, SCMD_STOP);
    for (int w = 0; w < C->nw; w++) pthread_join(C->th[w], NULL);
    for (int w = 0; w < C->nw; w++)
        plat_cpu_prefetch_restore(C->cpus[w], C->pf[w]);
    C->nw = 0;
}

/* ---- conflict-group construction (shared by both sf modes) ----
 *
 * Step 1: the llc-ways greedy shrink over the same pool gives ~15 verified
 * same-set members. Step 2: extend to --group members by the replacement
 * oracle — swap ONE anchor for the candidate, keep the candidate iff the
 * target is still evicted. The anchor set is (min_group - 1) lines, so the
 * test sits exactly on the measured knee: a congruent candidate restores the
 * full eviction pressure, a foreign one leaves the set one member short.
 * No hash is ever consulted. */
static int build_group(volatile uint64_t *tgt, volatile uint64_t *const *pool,
                       int npool, int want, uint64_t thr_ns, int reps,
                       volatile uint64_t **out, int *min_out)
{
    int surv[MAX_POOL];
    double pct;
    int n = greedy_shrink(tgt, pool, npool, thr_ns, reps, surv, &pct);
    if (pct < 90.0 || n < 2 || n > want - 1) return -1;
    *min_out = n;
    int g = 0;
    for (int i = 0; i < n; i++) out[g++] = pool[surv[i]];

    if (g >= want) return g;
    /* extension: candidates are pool lines NOT in the survivor set, tested
     * against (n-1) anchors; the rotated-out anchor spreads the rotation over
     * the survivor set instead of always dropping the same line. */
    int used[MAX_POOL];
    for (int i = 0; i < npool; i++) used[i] = 0;
    for (int i = 0; i < n; i++) used[surv[i]] = 1;
    for (int cand = 0; cand < npool && g < want; cand++) {
        if (used[cand]) continue;
        volatile uint64_t *test[MAX_GROUP];
        int m = 0, drop = (cand / 7) % n;
        for (int i = 0; i < n; i++)
            if (i != drop) test[m++] = pool[surv[i]];
        test[m++] = pool[cand];
        double p = evict_probe(tgt, test, m, thr_ns, reps);
        /* >= 80 % rather than 90 %: the anchor set is one short of the knee,
         * so this is the noisier direction of the two. A false positive only
         * adds a line that carries no pressure — the sweep curve reads it. */
        if (p >= 80.0) { out[g++] = pool[cand]; used[cand] = 1; }
    }
    return g;
}

/* ------------------------------------------------------------ sf modes ---- */

/* Shared run body: allocate, pin the holder, refs, groups, helper pool.
 * On failure returns -1; on success leaves the holder pinned, the helpers
 * spinning, and the per-target groups built. */
static int sf_begin(exp_ctx_t *ctx, sfctx_t *C, plat_page_t page, int node,
                    int socket, int holder_cpu, const char *helpers,
                    int targets, int pool_n, int group_size, int reps,
                    uint64_t *hot_out, uint64_t *llc_out, uint64_t *cold_out,
                    int *refok_out, const char *what)
{
    (void)ctx;
    memset(C, 0, sizeof *C);
    C->holder_pf = -1;
    C->ntargets = targets;
    C->npool = pool_n;
    C->group_size = group_size;
    if (pool_n > MAX_POOL || targets > MAX_TARGETS || group_size > MAX_GROUP) {
        fprintf(stderr, "targets/pool/group out of range\n");
        return -1;
    }
    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return -1; }
    if (plat_cpu_pkg(holder_cpu) >= 0 && numa_node_of_cpu(holder_cpu) != node)
        fprintf(stderr, "[warn] holder cpu %d is on node %d, buffers on node %d\n",
                holder_cpu, numa_node_of_cpu(holder_cpu), node);

    if (plat_buf_alloc(&C->bt, (size_t)targets * PAGE_2M, node, page) ||
        plat_buf_alloc(&C->bp, (size_t)pool_n * PAGE_2M, node, page)) {
        fprintf(stderr, "%s: alloc failed (targets %d, pool %d pages on node %d, %s)\n",
                what, targets, pool_n, node, plat_page_name(page));
        return -1;
    }
    for (int i = 0; i < targets; i++)
        C->tgt[i] = (volatile uint64_t *)((char *)C->bt.base + (size_t)i * PAGE_2M);
    for (int j = 0; j < pool_n; j++)
        C->pool[j] = (volatile uint64_t *)((char *)C->bp.base + (size_t)j * PAGE_2M);
    say("  layout: pool %.0f MiB in %zu PA chunk(s), targets %.0f MiB\n",
        (double)C->bp.bytes / 1048576.0, C->bp.nchunks,
        (double)C->bt.bytes / 1048576.0);

    uint64_t fl = plat_cpu_pin_and_ramp(holder_cpu);
    C->holder_pf = plat_cpu_prefetch_disable(holder_cpu);
    say("  holder cpu%d bracket floor=%lu ns%s\n",
        holder_cpu, (unsigned long)host_tsc_to_ns(fl),
        host_tsc_to_ns(fl) <= PLAT_CPU_TURBO_FLOOR_NS ? "" : "  WARNING: downclocked");

    refs_median(C->tgt, targets, hot_out, llc_out, cold_out, refok_out);
    say("  refs: hot=%lu ns  llc=%lu ns  cold=%lu ns%s\n",
        (unsigned long)*hot_out, (unsigned long)*llc_out, (unsigned long)*cold_out,
        *refok_out ? "" : "  [CLDEMOTE gate FAILED]");
    if (!*refok_out) return -1;

    /* group build needs the llc/cold threshold on the holder cpu (pinned). */
    uint64_t thr = *llc_out + (*cold_out > *llc_out ? (*cold_out - *llc_out) / 2 : 20);
    int n_built = 0;
    for (int i = 0; i < targets; i++) {
        int g = build_group(C->tgt[i], C->pool, pool_n, group_size, thr, reps,
                            C->grp[i], &C->min_group[i]);
        if (g < 0) g = 0;                  /* the oracle found no eviction at any
                                            * pool size: an EMPTY group, never
                                            * garbage pointers */
        C->grp_n[i] = g;
        if (g > 0) n_built++;
        say("  target %d: min_group=%d group=%d/%d\n", i, C->min_group[i], g, group_size);
        if (g < group_size)
            say("  [warn] target %d group short: %d of %d members — the eviction "
                "oracle found no stable conflict group (see the run README: on "
                "this SKU the PA->set/slice hash involves bits above the page "
                "offset, so same-offset lines do not reliably conflict)\n",
                i, g, group_size);
    }
    if (n_built == 0) {
        say("  [fatal] the eviction oracle could not build ONE conflict group — "
            "the sweep would measure nothing. Aborting; the honest verdict is "
            "inconclusive.\n");
        return -1;
    }
    if (swork_spawn(C, helpers, holder_cpu, socket, group_size) != 0) return -1;
    return 0;
}

static void sf_end(sfctx_t *C, int holder_cpu)
{
    swork_stop(C);
    if (C->holder_pf >= 0) plat_cpu_prefetch_restore(holder_cpu, C->holder_pf);
    plat_buf_free(&C->bt);
    plat_buf_free(&C->bp);
}

/* ---------------------------------------------------------- sf-size ------- */

static int run_sf_size(exp_ctx_t *ctx, plat_page_t page, int node, int socket,
                       int holder_cpu, const char *helpers, int targets,
                       int pool_n, int group_size, int reps, const char *sweep_spec)
{
    sfctx_t C;
    uint64_t hot, llc, cold; int refok;
    if (sf_begin(ctx, &C, page, node, socket, holder_cpu, helpers,
                 targets, pool_n, group_size, reps, &hot, &llc, &cold, &refok,
                 "sf-size") != 0) {
        say("VERDICT inconclusive: setup failed (alloc / CLDEMOTE refs / no "
            "conflict group built)\n");
        pt("suite=cache_geom mode=sf_size group=-1 target=-1 n_private_e=-1 "
           "drop_pct=0.0 p50_ns=0 p90_ns=0\n");
        return 1;
    }

    int sweep[MAX_SWEEP], nsweep;
    if (sweep_spec) {
        nsweep = parse_int_list(sweep_spec, sweep, MAX_SWEEP);
        if (nsweep < 0) { fprintf(stderr, "bad --sweep %s\n", sweep_spec); sf_end(&C, holder_cpu); return 1; }
    } else {
        static const int dflt[] = {0,4,8,12,16,20,24,28,32,36,40};
        memcpy(sweep, dflt, sizeof dflt);
        nsweep = (int)(sizeof dflt / sizeof dflt[0]);
    }
    if (sweep[nsweep - 1] > group_size) {
        fprintf(stderr, "--sweep max %d exceeds the group size %d\n",
                sweep[nsweep - 1], group_size);
        sf_end(&C, holder_cpu);
        return 1;
    }

    /* a private copy that got back-invalidated re-reads at LLC or DRAM class;
     * the private/dropped cut sits midway between an L1/L2 hit and an LLC hit */
    uint64_t thr = hot + (llc > hot ? (llc - hot) / 2 : 20);

    say("re_cache_geom_probe suite=cache_geom mode=sf_size label=%s holder_cpu=%d "
        "node=%d page=%s targets=%d group=%d helpers=%d reps=%d sweep=%s\n",
        g_label, holder_cpu, node, plat_page_name(page), targets, group_size,
        C.nw, reps, sweep_spec ? sweep_spec : "0,4,...,40");
    say("  drop threshold=%lu ns (hot/llc midpoint)\n", (unsigned long)thr);

    FILE *csv = csv_open(ctx, "sf_size.csv");
    if (csv) fprintf(csv, "group_id,target_id,n_private_e,candidate_cores,drop_pct,"
                          "p50_ns,p90_ns,hot_ns,llc_ns,cold_ns\n");
    say("  %6s %6s %5s %6s %6s %6s\n", "target", "n_priv", "drop%", "p50", "p90", "cores");
    host_op_result_t r;

    for (int i = 0; i < targets; i++) {
        if (C.grp_n[i] == 0) continue;         /* no conflict group: nothing to sweep */
        swork_set_group(&C, i);
        for (int s = 0; s < nsweep; s++) {
            int n = sweep[s];
            /* re-establish the target's private copy (a drop+refetch from the
             * previous cell is itself a private copy again, but a fresh load
             * keeps the state honest per cell) */
            host_load_cacheable(C.tgt[i], &r);
            G_SINK += r.value_observed;
            _mm_mfence();
            g_n_ed = n; g_n_td = 0;
            swork_broadcast(C.W, C.nw, SCMD_SEED);
            int nd = 0;
            uint64_t ts[MAX_SWEEP];
            for (int k = 0; k < reps; k++) {
                host_load_cacheable(C.tgt[i], &r);
                ts[k] = r.latency_ticks;
                G_SINK += r.value_observed;
                if (host_tsc_to_ns(r.latency_ticks) > thr) nd++;
            }
            static const double Q[2] = { 0.50, 0.90 };
            double q[2];
            plat_dist_q_u64(ts, (size_t)reps, Q, q, 2);
            uint64_t p50 = host_tsc_to_ns((uint64_t)q[0]);
            uint64_t p90 = host_tsc_to_ns((uint64_t)q[1]);
            double drop = 100.0 * (double)nd / (double)reps;
            say("  %6d %6d %5.1f%% %6lu %6lu %6d\n", i, n, drop,
                (unsigned long)p50, (unsigned long)p90, C.nw);
            pt("suite=cache_geom mode=sf_size group=%d target=%d n_private_e=%d "
               "drop_pct=%.1f p50_ns=%lu p90_ns=%lu\n",
               i, i, n, drop, (unsigned long)p50, (unsigned long)p90);
            if (csv) fprintf(csv, "%d,%d,%d,%d,%.2f,%lu,%lu,%lu,%lu,%lu\n",
                             i, i, n, C.nw, drop,
                             (unsigned long)p50, (unsigned long)p90,
                             (unsigned long)hot, (unsigned long)llc,
                             (unsigned long)cold);
            fflush(stdout);
        }
    }
    if (csv) fclose(csv);
    sf_end(&C, holder_cpu);
    say("(sink=%lu)\n", (unsigned long)G_SINK);
    return 0;
}

/* ------------------------------------------------------ sf-llc-matrix ----- */

static int run_sf_llc_matrix(exp_ctx_t *ctx, plat_page_t page, int node,
                             int socket, int holder_cpu, const char *helpers,
                             int targets, int pool_n, int group_size, int reps)
{
    sfctx_t C;
    uint64_t hot, llc, cold; int refok;
    if (sf_begin(ctx, &C, page, node, socket, holder_cpu, helpers,
                 targets, pool_n, group_size, reps, &hot, &llc, &cold, &refok,
                 "sf-llc-matrix") != 0) {
        say("VERDICT inconclusive: setup failed (alloc / CLDEMOTE refs / no "
            "conflict group built)\n");
        pt("suite=cache_geom mode=sf_llc_matrix target_kind=none n_ed=-1 n_td=-1 "
           "drop_pct=0.0 p50_ns=0\n");
        return 1;
    }

    /* ED = group slots [0, 32); TD = group slots [32, 56). Disjoint by
     * construction so an ED private copy never aliases a TD LLC copy. */
    const int ED_MAX = 32, TD_MAX = 24;
    if (reps > 32) { fprintf(stderr, "--reps > 32 unsupported in the matrix\n"); sf_end(&C, holder_cpu); return 1; }
    if (group_size < ED_MAX + TD_MAX) {
        fprintf(stderr, "group %d < ED_MAX+TD_MAX (%d); raise --group\n",
                group_size, ED_MAX + TD_MAX);
        sf_end(&C, holder_cpu);
        return 1;
    }
    uint64_t thr_priv = hot + (llc > hot ? (llc - hot) / 2 : 20);
    uint64_t thr_llc  = llc + (cold > llc ? (cold - llc) / 2 : 20);

    say("re_cache_geom_probe suite=cache_geom mode=sf_llc_matrix label=%s "
        "holder_cpu=%d node=%d page=%s targets=%d group=%d helpers=%d reps=%d\n",
        g_label, holder_cpu, node, plat_page_name(page), targets, group_size,
        C.nw, reps);
    say("  thresholds: private drop=%lu ns, llc drop=%lu ns\n",
        (unsigned long)thr_priv, (unsigned long)thr_llc);

    FILE *csv = csv_open(ctx, "sf_llc_matrix.csv");
    if (csv) fprintf(csv, "target_kind,n_ed,n_td,drop_pct,p50_ns,boundary_model\n");
    say("  %9s %5s %5s %7s %6s\n", "kind", "n_ed", "n_td", "drop%", "p50");

    host_op_result_t r;
    for (int n_ed = 0; n_ed <= ED_MAX; n_ed++) {
        for (int n_td = 0; n_td <= TD_MAX; n_td++) {
            for (int kind = 0; kind < 2; kind++) {     /* 0 private, 1 llc */
                uint64_t ts[MAX_TARGETS * 16];
                int nd = 0, nt = 0;
                for (int i = 0; i < targets; i++) {
                    if (C.grp_n[i] == 0) continue;     /* no conflict group */
                    swork_set_group(&C, i);
                    if (kind == 0) {
                        host_load_cacheable(C.tgt[i], &r);     /* private-E */
                    } else {
                        host_load_cacheable(C.tgt[i], &r);
                        cl_demote(C.tgt[i]);                   /* LLC-only */
                    }
                    G_SINK += r.value_observed;
                    _mm_mfence();
                    g_n_ed = n_ed; g_n_td = n_td;
                    swork_broadcast(C.W, C.nw, SCMD_MATRIX);
                    uint64_t thrc = kind == 0 ? thr_priv : thr_llc;
                    for (int k = 0; k < reps; k++) {
                        host_load_cacheable(C.tgt[i], &r);
                        ts[nt++] = r.latency_ticks;
                        G_SINK += r.value_observed;
                        if (host_tsc_to_ns(r.latency_ticks) > thrc) nd++;
                    }
                }
                plat_dist_t d;
                plat_dist_u64(ts, (size_t)nt, &d);
                uint64_t p50 = host_tsc_to_ns((uint64_t)d.p50);
                double drop = 100.0 * (double)nd / (double)nt;
                const char *kind_s = kind == 0 ? "private_e" : "llc";
                say("  %9s %5d %5d %6.1f%% %6lu\n", kind_s, n_ed, n_td, drop,
                    (unsigned long)p50);
                pt("suite=cache_geom mode=sf_llc_matrix target_kind=%s n_ed=%d "
                   "n_td=%d drop_pct=%.1f p50_ns=%lu\n",
                   kind_s, n_ed, n_td, drop, (unsigned long)p50);
                if (csv) fprintf(csv, "%s,%d,%d,%.2f,%lu,\n",
                                 kind_s, n_ed, n_td, drop, (unsigned long)p50);
                fflush(stdout);
            }
        }
    }
    if (csv) fclose(csv);
    sf_end(&C, holder_cpu);
    say("(sink=%lu)\n", (unsigned long)G_SINK);
    return 0;
}

/* ==================================================== sf-conflict-ways ====
 *
 * The per-set local-SF / ED apparent-way probe
 * (doc/writing/appendix/bg_spr_coherence/re_tests/specs/local_sf_conflict_ways_probe.md).
 *
 * WHY A NEW MODE. The sf-size per-set route (same 2 MiB page offset) came
 * back allocation-dependent on this SKU: the eviction cliff wandered with
 * the physical-page lottery, because the CHA/SF/LLC bucket choice mixes PA
 * bits ABOVE the page offset. This mode retries the per-set question with a
 * stronger construction (a 1 G-page candidate pool whose lines cover the
 * whole 1 G range, or an explicit weaker 2M fallback), many candidate
 * ORDERINGS, repeated flush-disciplined trials, a randomized shrink, and a
 * final verification. It only ever answers "can we build a stable 1-minimal
 * same-bucket conflict group, and how small" — the output is an APPARENT way
 * count or an honest failure verdict, never a hash derivation.
 *
 * THE ORACLE (spec §4). A single trial: clflush the victim and the
 * candidates, holder re-loads the victim (private clean-E), helpers load the
 * candidates (private-E, NEVER cldemote — this mode measures SF/ED
 * occupancy, not LLC/TD), holder re-reads the victim. A back-invalidated
 * victim re-reads at LLC/DRAM class; the drop cut is the per-target
 * midpoint(hot_ns, llc_ns) (recorded in the manifest). A group test = reps
 * independent trials; evict_pct = % dropped. Every group test is preceded by
 * an empty-group control of the same shape (spec §4.3); a noisy empty
 * control retires the target as empty_noisy.
 *
 * SEARCH (spec §6). Per candidate ORDER (linear, address strides, 3 random
 * perms, pa_sorted, pa_highbit_bucketed): a doubling ladder over the order's
 * prefix. Formal runs use exactly K = 1024,2048,4096,8192,16384 (bounded by
 * --initial-max). If all five fail for every order, that is a legitimate
 * verdict (candidate_construction_failed).
 *
 * SHRINK (spec §7). Random balanced halves (keep a half that still evicts
 * alone) -> random remove-half -> random quarters -> single-remove passes
 * until a full pass removes nothing. The result is 1-minimal: no single
 * member is expendable. All partitions come from a deterministic per-target
 * PRNG, so a run is replayable.
 *
 * FINAL VERIFICATION (spec §8). G (final_reps), up to 8 random G-{x}
 * (final_reps), G + 16 random foreign lines (15 reps), empty (final_reps),
 * each with a CHA PMON window (SF_EVICTION, LLC_VICTIMS, LLC_LOOKUP.SF_E/S)
 * as supporting evidence. Gates: final >= 90 %, every sampled G-{x} < 30 %
 * (else shrink_unstable), empty <= 5 % (else empty_noisy), final_N > 16
 * (else confounded — 16-way L2 is the confound floor).
 *
 * L2 SAFETY (spec §10). One live fill window per trial (no waves — waves
 * would accumulate stale SF pressure and turn this into an aggregate
 * capacity test). A helper holds at most FCW_L2_SET_CAP lines of one
 * SUSPECTED L2 set (identical PA[11:6] — the true L2 hash mixes higher bits,
 * 2026-08-14 finding, so this is a floor not a proof) and at most 1.5 MiB
 * live total. Initial-search groups that cannot be assigned are skipped as
 * invalid candidates; only a chosen/final group that cannot be assigned gets
 * helper_l2_cap_exceeded.
 */

/* ------------------------------------------------ deterministic PRNG ------ */

/* 1 = llc candidate state: helpers cldemote their candidates (LLC-resident,
 * no private copy), the victim is probed LLC-resident, and the drop cut is
 * max(llc/cold midpoint, --llc-drop-min-ns). This is a negative-control
 * construction for sf-conflict-ways, not the settled LLC-way probe
 * (--mode llc-ways). 0 = the default sf state. */
static int g_fcw_llc = 0;

static uint64_t g_fcw_rng;

static void fcw_srand(uint64_t s) { g_fcw_rng = s; }

static uint64_t fcw_rand64(void)
{
    uint64_t z = (g_fcw_rng += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

static uint32_t fcw_rand_mod(uint32_t n) { return (uint32_t)(fcw_rand64() % n); }

static void fcw_shuffle(uint32_t *a, int n)
{
    for (int i = n - 1; i > 0; i--) {
        int j = (int)(fcw_rand64() % (uint64_t)(i + 1));
        uint32_t t = a[i]; a[i] = a[j]; a[j] = t;
    }
}

/* ----------------------------------------------------------- helpers ------ */

/* One helper thread per helper core, pinned, ramped and SPINNING for the
 * whole run (an idle core sheds clean lines). The
 * conductor publishes each test group into the workers' cand[] slots before
 * the command bump, so a worker that woke on the seq sees a consistent
 * group. Helpers hold their candidates PRIVATE-E for one live fill window
 * per trial; the FLUSH command clears them (and any stale lines the previous
 * test left live) at the top of the next trial — the flush discipline that
 * makes each trial independent. */
typedef enum { FCW_FLUSH = 1, FCW_SEED, FCW_STOP } fcw_cmd_t;

static volatile int g_fcw_cmd;
static volatile int g_fcw_seq;

typedef struct {
    int                cpu;
    int                ncand;
    int                cap;
    volatile uint64_t **cand;
    uint64_t           floor_ticks;
    int                pin_ok;
    uint64_t           sink;
    volatile int       ack;
} fcw_worker_t __attribute__((aligned(64)));

static void *fcw_worker_main(void *arg)
{
    fcw_worker_t *W = (fcw_worker_t *)arg;
    host_op_result_t r;
    uint64_t sink = 0;
    int last = 0;
    W->floor_ticks = plat_cpu_pin_and_ramp(W->cpu);
    W->pin_ok = W->floor_ticks != 0;
    for (;;) {
        while (g_fcw_seq == last) {
            /* the conductor may sleep between broadcasts; a pause-yielded
             * helper that drifts into C6 sheds nothing (its lines are
             * flushed every trial), but a tight spin keeps ack latency low */
            for (int i = 0; i < 256; i++) _mm_pause();
        }
        last = g_fcw_seq;
        __sync_synchronize();
        switch ((fcw_cmd_t)g_fcw_cmd) {
        case FCW_FLUSH:
            for (int k = 0; k < W->ncand; k++)
                _mm_clflush((const void *)W->cand[k]);
            _mm_mfence();
            break;
        case FCW_SEED:
            for (int k = 0; k < W->ncand; k++) {
                host_load_cacheable(W->cand[k], &r);
                sink += r.value_observed;
                if (g_fcw_llc) cl_demote(W->cand[k]);   /* LLC-resident */
            }
            _mm_mfence();   /* the copies are INSTALLED at the ack */
            break;
        case FCW_STOP:
            W->sink = sink;
            __sync_synchronize();
            W->ack = last;
            return NULL;
        }
        W->sink = sink;
        __sync_synchronize();
        W->ack = last;
    }
}

static void fcw_broadcast(fcw_worker_t *W, int nw, fcw_cmd_t c)
{
    g_fcw_cmd = (int)c;
    __sync_synchronize();
    g_fcw_seq++;
    for (int i = 0; i < nw; i++)
        while (W[i].ack != g_fcw_seq)
            for (int k = 0; k < 64; k++) _mm_pause();
    __sync_synchronize();
}

/* ----------------------------------------------- group and assignment ----- */

typedef struct {
    uint32_t v[FCW_MAX_GROUP];
    int      n;
} fcw_group_t;

/* The pool backing is shared by every target. In 1G mode a group member id is
 * the cache-line index inside the 1G page, so stride_addr(s) really means
 * base + n*s*64. In 2M fallback mode an id is the 2M-page index at offset 0. */
static plat_buf_t *g_fcw_bp;
static plat_page_t g_fcw_pool_page;
static uint32_t g_fcw_line_limit;
static uint64_t g_fcw_sample_pa[FCW_MAX_POOL];
static uint32_t g_fcw_seed_exclude_id;
static int      g_fcw_seed_exclude_valid;

static volatile uint64_t *fcw_line_ptr(uint32_t id)
{
    if (!g_fcw_bp || id >= g_fcw_line_limit) return NULL;
    if (g_fcw_pool_page == PLAT_PAGE_1G)
        return (volatile uint64_t *)((char *)g_fcw_bp->base + (uint64_t)id * LINE);
    return (volatile uint64_t *)((char *)g_fcw_bp->base + (uint64_t)id * PAGE_2M);
}

static uint64_t fcw_line_pa(uint32_t id)
{
    if (!g_fcw_bp || id >= g_fcw_line_limit) return 0;
    uint64_t voff = g_fcw_pool_page == PLAT_PAGE_1G
        ? (uint64_t)id * LINE
        : (uint64_t)id * PAGE_2M;
    for (size_t k = 0; k < g_fcw_bp->nchunks; k++) {
        uint64_t c0 = (uint64_t)((char *)g_fcw_bp->chunks[k].virt -
                                 (char *)g_fcw_bp->base);
        if (voff >= c0 && voff - c0 < g_fcw_bp->chunks[k].bytes)
            return g_fcw_bp->chunks[k].phys + (voff - c0);
    }
    return 0;
}

/* The probe latencies of the last fcw_test call, captured for diagnosis
 * (why a ladder "hit" can vanish under the clean re-test: DRAM reads vs
 * slow hits land on different sides of the drop cut). */
static uint64_t g_fcw_last_lats[FCW_MAX_REPS];
static int      g_fcw_last_nlats;

/* ---- conductor-side dirty tracking (the clean-flush discipline) ---------
 * The FLUSH broadcast only flushes the CURRENT group; the removed members
 * of rejected shrink tests would otherwise stay LLC-resident forever and
 * leak into every later decision. In llc candidate state that leak fills
 * the victim's LLC set with leftovers and fakes evictions (the 2026-08-14
 * N=1 artifact: one same-set candidate "evicted" a demoted victim whose
 * set was already packed with stale lines). Every line the helpers ever
 * seeded since the dirty window opened is remembered in a bitmap, and the
 * CONDUCTOR clflushes them all at each trial, so a probe sees exactly the
 * current group and nothing else. The window opens at the target start in
 * llc state (the search must be honest too) and before the shrink in sf
 * state (whose results are already settled). */
static uint8_t *g_fcw_dirty_bits;
static size_t   g_fcw_dirty_bytes;
static int      g_fcw_dirty_on;

static void fcw_dirty_reset_on(void)
{
    if (!g_fcw_dirty_bits) return;
    memset(g_fcw_dirty_bits, 0, g_fcw_dirty_bytes);
    g_fcw_dirty_on = 1;
}

static void fcw_dirty_mark(uint32_t id)
{
    if (!g_fcw_dirty_on || !g_fcw_dirty_bits || id >= g_fcw_line_limit)
        return;
    g_fcw_dirty_bits[id >> 3] |= (uint8_t)(1u << (id & 7));
}

static void fcw_dirty_flush(void)
{
    if (!g_fcw_dirty_on) return;
    for (size_t i = 0; i < g_fcw_dirty_bytes; i++) {
        uint8_t b = g_fcw_dirty_bits[i];
        while (b) {
            int k = __builtin_ctz(b);
            b &= (uint8_t)(b - 1);
            uint32_t id = (uint32_t)(i * 8 + k);
            volatile uint64_t *p = fcw_line_ptr(id);
            if (p) _mm_clflush((const void *)p);
        }
    }
}

/* L2-safety assignment (spec §10): greedy least-loaded; a candidate goes to
 * the helper with the fewest lines of ITS suspected L2 set (identical
 * PA[11:6]), ties broken by total lines. Publishes the resolved pointers
 * into the workers' cand[] slots. Returns -1 when no assignment respects the
 * caps (12 per set, 1.5 MiB per helper). */
static int fcw_publish(fcw_worker_t *W, int nw, const fcw_group_t *G,
                       uint8_t *assign)
{
    static int cls_cnt[64][64];
    static int tot[64];
    memset(cls_cnt, 0, sizeof cls_cnt);
    memset(tot, 0, sizeof tot);
    for (int i = 0; i < G->n; i++) {
        uint64_t pa = fcw_line_pa(G->v[i]);
        if (!pa) return -1;
        int cl = (int)((pa >> 6) & 63);
        int best = -1, best_key = 0x7FFFFFFF;
        for (int h = 0; h < nw; h++) {
            if (cls_cnt[h][cl] >= FCW_L2_SET_CAP) continue;
            if (tot[h] >= FCW_L2_FOOT_CAP) continue;
            int key = cls_cnt[h][cl] * 65536 + tot[h];
            if (key < best_key) { best_key = key; best = h; }
        }
        if (best < 0) return -1;
        cls_cnt[best][cl]++;
        tot[best]++;
        assign[i] = (uint8_t)best;
    }
    for (int h = 0; h < nw; h++) W[h].ncand = 0;
    for (int i = 0; i < G->n; i++) {
        int h = assign[i];
        if (W[h].ncand >= W[h].cap) return -1;
        volatile uint64_t *p = fcw_line_ptr(G->v[i]);
        if (!p) return -1;
        W[h].cand[W[h].ncand++] = p;
    }
    if (g_fcw_dirty_on)
        for (int i = 0; i < G->n; i++) fcw_dirty_mark(G->v[i]);
    return 0;
}

/* Aggregate large-K pressure path: no L2 cap and no per-set claim. It just
 * publishes base + j*stride*64 for K lines across helpers and asks whether
 * that total pressure can evict the target. */
static int fcw_publish_addr_stride_uncapped(fcw_worker_t *W, int nw,
                                            int stride, int K)
{
    for (int h = 0; h < nw; h++) W[h].ncand = 0;
    int added = 0;
    for (uint64_t j = 0; added < K; j++) {
        uint64_t id = (uint64_t)j * (uint64_t)stride;
        if (id >= g_fcw_line_limit) return -1;
        if (g_fcw_seed_exclude_valid && (uint32_t)id == g_fcw_seed_exclude_id)
            continue;
        int h = added % nw;
        if (W[h].ncand >= W[h].cap) return -1;
        volatile uint64_t *p = fcw_line_ptr((uint32_t)id);
        if (!p) return -1;
        W[h].cand[W[h].ncand++] = p;
        added++;
    }
    if (g_fcw_dirty_on) {
        int marked = 0;
        for (uint64_t j = 0; marked < K; j++) {
            uint64_t id = (uint64_t)j * (uint64_t)stride;
            if (id >= g_fcw_line_limit) break;
            if (g_fcw_seed_exclude_valid && (uint32_t)id == g_fcw_seed_exclude_id)
                continue;
            fcw_dirty_mark((uint32_t)id);
            marked++;
        }
    }
    return 0;
}

/* The same, from an explicit id array (the aggregate shrink's subsets). */
static int fcw_publish_uncapped(fcw_worker_t *W, int nw, const uint32_t *ids,
                                int n)
{
    for (int h = 0; h < nw; h++) W[h].ncand = 0;
    for (int j = 0; j < n; j++) {
        int h = j % nw;
        if (W[h].ncand >= W[h].cap) return -1;
        volatile uint64_t *p = fcw_line_ptr(ids[j]);
        if (!p) return -1;
        W[h].cand[W[h].ncand++] = p;
    }
    if (g_fcw_dirty_on)
        for (int j = 0; j < n; j++) fcw_dirty_mark(ids[j]);
    return 0;
}

/* ----------------------------------------------------------- the test ----- */

/* One group test: @reps flush-disciplined trials (spec §4.1-4.2). Each
 * trial: clflush victim + candidates (the candidates of the PREVIOUS trial
 * and any stale lines are flushed too — the FLUSH broadcast always runs),
 * holder re-establishes the victim as private clean-E, helpers hold @G
 * private-E in one live window, holder re-reads and the probe latency is
 * classified against @thr_ns. @pmon (non-NULL only for the final
 * verification) accumulates the WORK-window CHA deltas (fill+probe only).
 * Returns evict_pct. */
static double fcw_test(plat_cha_t *cha, fcw_worker_t *W, int nw,
                       volatile uint64_t *tgt, const fcw_group_t *G,
                       uint64_t thr_ns, int reps, int sock, int64_t *pmon)
{
    host_op_result_t r;
    int dropped = 0;
    if (pmon) memset(pmon, 0, 4 * sizeof(int64_t));
    for (int rep = 0; rep < reps; rep++) {
        _mm_clflush((const void *)tgt);
        fcw_broadcast(W, nw, FCW_FLUSH);
        if (g_fcw_dirty_on) fcw_dirty_flush();
        _mm_mfence();
        host_load_cacheable(tgt, &r);            /* victim: private clean-E  */
        if (g_fcw_llc) { cl_demote(tgt); _mm_mfence(); }  /* or LLC-resident */
        plat_cha_snap_t a, b;
        plat_cha_delta_t d;
        int opened = 0;
        if (cha) { plat_cha_snap(cha, &a); plat_cha_shutter(cha, 0); opened = 1; }
        if (G->n > 0) fcw_broadcast(W, nw, FCW_SEED);
        host_load_cacheable(tgt, &r);            /* the probe read            */
        G_SINK += r.value_observed;
        if (opened) {
            plat_cha_shutter(cha, 1);
            plat_cha_snap(cha, &b);
            plat_cha_delta(&a, &b, &d);
            for (int s = 0; s < 4; s++)
                pmon[s] += plat_cha_sum(&d, sock, s);
        }
        g_fcw_last_lats[rep] = host_tsc_to_ns(r.latency_ticks);
        if (host_tsc_to_ns(r.latency_ticks) > thr_ns) dropped++;
    }
    g_fcw_last_nlats = reps;
    return 100.0 * (double)dropped / (double)reps;
}

/* --------------------------------------------------------- per-target ----- */

typedef struct {
    exp_ctx_t          *ctx;
    plat_cha_t         *cha;         /* NULL when PMON is unavailable        */
    fcw_worker_t       *W;
    int                 nw;
    int                 sock;
    int                 npool;
    FILE               *csv_att, *csv_tgt;
    int                 tid;
    volatile uint64_t  *tgt;
    uint32_t            target_id;   /* valid when target_in_pool is true     */
    int                 target_in_pool;
    int                 uncapped;     /* aggregate path: skip the L2-capped
                                       * assignment, publish round-robin     */
    /* latency ruler (per target, spec §4.4) */
    uint64_t            hot, llc, cold, thr;
    /* search bookkeeping */
    int                 cap_exceeded;
    /* final results */
    fcw_group_t         G;           /* the 1-minimal group                  */
    double              final_pct, minus1_pct, junk_pct, empty_pct;
    int64_t             pmon_final[4], pmon_minus1[4], pmon_junk[4],
                        pmon_empty[4];
    double              last_empty_pct;   /* most recent empty control       */
    /* best search attempt (== the G0 attempt on a hit), for the targets CSV */
    char                best_order[32];
    int                 best_stride, best_K;
    double              best_pct;
    /* the target's own verdict, filled by fcw_run_target on every exit path */
    const char         *verdict;
} fcw_tgt_t;

static void fcw_att(fcw_tgt_t *T, const char *phase, const char *order_kind,
                    int stride, int K, int group_size, int reps,
                    double evict_pct, const char *verdict)
{
    if (!T->csv_att) return;
    char sbuf[16];
    snprintf(sbuf, sizeof sbuf, "%d", stride);
    fprintf(T->csv_att, "%d,%s,%s,%s,%d,%d,%d,%.1f,%.1f,%lu,%lu,%lu,%s\n",
            T->tid, phase, order_kind, stride ? sbuf : "", K, group_size, reps,
            evict_pct, T->last_empty_pct,
            (unsigned long)host_tsc_to_ns(T->hot),
            (unsigned long)host_tsc_to_ns(T->llc),
            (unsigned long)host_tsc_to_ns(T->cold), verdict);
    fflush(T->csv_att);
}

/* publish + test; -1.0 when the caps cannot hold the group live. The
 * aggregate path (T->uncapped) skips the L2-capped assignment and
 * round-robins the members — by design the caps do not apply there. */
static double fcw_group_test(fcw_tgt_t *T, const fcw_group_t *G, int reps)
{
    if (T->uncapped) {
        if (fcw_publish_uncapped(T->W, T->nw, G->v, G->n) != 0) return -1.0;
    } else {
        uint8_t assign[FCW_MAX_GROUP];
        if (fcw_publish(T->W, T->nw, G, assign) != 0) return -1.0;
    }
    return fcw_test(NULL, T->W, T->nw, T->tgt, G, T->thr, reps, 0, NULL);
}

/* The final verification's publish, with the same aggregate dispatch. */
static int fcw_final_publish(fcw_tgt_t *T, const fcw_group_t *G)
{
    if (T->uncapped)
        return fcw_publish_uncapped(T->W, T->nw, G->v, G->n);
    uint8_t assign[FCW_MAX_GROUP];
    return fcw_publish(T->W, T->nw, G, assign);
}

static double fcw_empty_test(fcw_tgt_t *T, int reps)
{
    fcw_group_t E;
    E.n = 0;
    return fcw_test(NULL, T->W, T->nw, T->tgt, &E, T->thr, reps, 0, NULL);
}

/* ------------------------------------------------- candidate orders -------- */

typedef struct {
    const char *kind;
    int         stride;              /* 0 unless stride_addr               */
    int         nperm;
    uint32_t    perm[FCW_MAX_POOL];
} fcw_order_t;

/* The per-pool qsort key (PA or a derived bucket), plus the comparator. */
static const uint64_t *g_fcw_key;
static int fcw_cmp_idx(const void *a, const void *b)
{
    uint64_t ka = g_fcw_key[*(const uint32_t *)a];
    uint64_t kb = g_fcw_key[*(const uint32_t *)b];
    if (ka != kb) return ka < kb ? -1 : 1;
    return (int)(*(const uint32_t *)a) - (int)(*(const uint32_t *)b);
}

/* Build the candidate ORDERINGS over the pool (spec §5.3): linear, address
 * strides, three seeded random perms, pa_sorted, and pa_highbit_bucketed
 * (sorted by PA bits [28:21], then line id). stride_addr(s) is literal:
 * member j is base + j*s*64. Returns the order count. */
static int fcw_build_orders(const uint64_t *pa, int npool, int initial_max,
                            fcw_order_t *orders, int max_orders,
                            uint32_t exclude_id, int exclude_valid)
{
    static const int STRIDES[] = {
        1,2,3,5,7,11,13,17,31,63,127,255,511,1023,2047,4095,8191,16383
    };
    static const uint64_t RAND_SEEDS[] = {
        UINT64_C(0x243F6A8885A308D3),
        UINT64_C(0x13198A2E03707344),
        UINT64_C(0xA4093822299F31D0),
    };
    int n = 0;
    fcw_order_t *o;

    if (g_fcw_llc && g_fcw_pool_page == PLAT_PAGE_1G && n < max_orders) {
        uint32_t off = exclude_valid ? (exclude_id & (PAGE_2M / LINE - 1)) : 0;
        o = &orders[n++];
        o->kind = "same_2m_offset"; o->stride = (int)(PAGE_2M / LINE); o->nperm = 0;
        for (uint32_t page = 0; page < 512 && o->nperm < FCW_MAX_POOL; page++) {
            uint32_t id = off + page * (PAGE_2M / LINE);
            if (id >= g_fcw_line_limit) break;
            if (exclude_valid && id == exclude_id) continue;
            o->perm[o->nperm++] = id;
        }
    }

    o = &orders[n++];
    o->kind = "linear"; o->stride = 0; o->nperm = 0;
    for (int i = 0; i < npool; i++)
        if (!exclude_valid || (uint32_t)i != exclude_id)
            o->perm[o->nperm++] = (uint32_t)i;

    for (size_t si = 0; si < sizeof STRIDES / sizeof STRIDES[0] && n < max_orders; si++) {
        int s = STRIDES[si];
        uint32_t max_fit = (uint32_t)(((uint64_t)g_fcw_line_limit - 1) /
                                      (uint64_t)s) + 1;
        int want = max_fit < (uint32_t)initial_max ? (int)max_fit : initial_max;
        int nfit = 0;
        for (uint32_t j = 0; j < max_fit && nfit < want; j++) {
            uint32_t id = (uint32_t)((uint64_t)j * (uint64_t)s);
            if (exclude_valid && id == exclude_id) continue;
            orders[n].perm[nfit++] = id;
        }
        if (nfit < (g_fcw_llc ? 16 : 1024))
            continue;
        o = &orders[n++];
        o->kind = "stride_addr"; o->stride = s; o->nperm = nfit;
    }

    for (size_t ri = 0; ri < sizeof RAND_SEEDS / sizeof RAND_SEEDS[0] && n < max_orders; ri++) {
        o = &orders[n++];
        o->kind = "random_perm"; o->stride = 0; o->nperm = 0;
        for (int i = 0; i < npool; i++)
            if (!exclude_valid || (uint32_t)i != exclude_id)
                o->perm[o->nperm++] = (uint32_t)i;
        fcw_srand(RAND_SEEDS[ri]);
        fcw_shuffle(o->perm, o->nperm);
    }

    if (n < max_orders) {
        o = &orders[n++];
        o->kind = "pa_sorted"; o->stride = 0; o->nperm = 0;
        for (int i = 0; i < npool; i++)
            if (!exclude_valid || (uint32_t)i != exclude_id)
                o->perm[o->nperm++] = (uint32_t)i;
        g_fcw_key = pa;
        qsort(o->perm, (size_t)o->nperm, sizeof o->perm[0], fcw_cmp_idx);
    }

    if (n < max_orders) {
        /* bucket by the 2 MiB-page number (bits [28:21]) — the "high" PA
         * bits in both the 1G line-id and the 2M same-offset pools */
        static uint64_t bucket_key[FCW_MAX_POOL];
        o = &orders[n++];
        o->kind = "pa_highbit_bucketed"; o->stride = 0; o->nperm = 0;
        for (int i = 0; i < npool; i++) {
            bucket_key[i] = (pa[i] >> 21) & 0xFF;
            if (!exclude_valid || (uint32_t)i != exclude_id)
                o->perm[o->nperm++] = (uint32_t)i;
        }
        g_fcw_key = bucket_key;
        qsort(o->perm, (size_t)o->nperm, sizeof o->perm[0], fcw_cmp_idx);
    }
    return n;
}

/* The first @K line ids of an order. Returns the effective group size, or -1
 * when this order cannot represent K legal addresses inside the backing pool. */
static int fcw_prefix(const fcw_order_t *o, int K, uint32_t *out)
{
    if (K > o->nperm) return -1;
    memcpy(out, o->perm, (size_t)K * sizeof out[0]);
    return K;
}

static int fcw_ladder_ks(int initial_max, int *ks)
{
    int n = 0;
    int start = g_fcw_llc ? 16 : (initial_max >= 1024 ? 1024 : 16);
    for (int k = start; k <= initial_max; k *= 2) ks[n++] = k;
    return n;
}

static int fcw_large_ladder_ks(int max_lines, int *ks, int max_ks)
{
    int n = 0;
    for (int k = FCW_MAX_GROUP; k < max_lines && n < max_ks; k *= 2)
        ks[n++] = k;
    if (n < max_ks && (n == 0 || ks[n - 1] != max_lines))
        ks[n++] = max_lines;
    return n;
}

/* ----------------------------------------------------- group geometry ------ */

static void fcw_random_split(const fcw_group_t *G, fcw_group_t *A,
                             fcw_group_t *B)
{
    uint32_t idx[FCW_MAX_GROUP];
    memcpy(idx, G->v, (size_t)G->n * sizeof idx[0]);
    fcw_shuffle(idx, G->n);
    A->n = G->n / 2;
    B->n = G->n - A->n;
    memcpy(A->v, idx, (size_t)A->n * sizeof idx[0]);
    memcpy(B->v, idx + A->n, (size_t)B->n * sizeof idx[0]);
}

/* R = the members NOT in a random half of G. */
static void fcw_remove_random_half(const fcw_group_t *G, fcw_group_t *R)
{
    uint32_t idx[FCW_MAX_GROUP];
    memcpy(idx, G->v, (size_t)G->n * sizeof idx[0]);
    fcw_shuffle(idx, G->n);
    int keep = G->n - G->n / 2;
    R->n = keep;
    memcpy(R->v, idx + (G->n - keep), (size_t)keep * sizeof idx[0]);
}

/* ------------------------------------------------------------- search ----- */

/* Doubling ladder over every order (§6). Fills T->G; returns 1 on a hit. */
static int fcw_search(fcw_tgt_t *T, fcw_order_t *orders, int norders,
                      int initial_max)
{
    int ks[16];
    int nks = fcw_ladder_ks(initial_max, ks);
    fcw_group_t G;

    for (int oi = 0; oi < norders; oi++) {
        const fcw_order_t *o = &orders[oi];
        int try_ks[32], ntry = 0;
        for (int ki = 0; ki < nks && ntry < 32; ki++)
            if (ks[ki] <= o->nperm)
                try_ks[ntry++] = ks[ki];
        if (o->nperm > 0 && o->nperm <= initial_max &&
            (ntry == 0 || try_ks[ntry - 1] != o->nperm) && ntry < 32)
            try_ks[ntry++] = o->nperm;
        for (int ki = 0; ki < ntry; ki++) {
            int K = try_ks[ki];
            G.n = fcw_prefix(o, K, G.v);
            if (G.n < 0) continue;
            double p = fcw_group_test(T, &G, g_initial_reps);
            if (p < 0.0) {
                /* The caps cannot hold this prefix live — every larger K of
                 * this order will fail the same way (spec §10). This order is
                 * invalid at this K; keep trying other orders. */
                fcw_att(T, "initial", o->kind, o->stride, K, G.n,
                        g_initial_reps, 0.0, "fail");
                say("  target %d search: order %s stride=%d K=%d exceeds the "
                    "helper L2 caps — ladder stopped\n",
                    T->tid, o->kind, o->stride, K);
                break;
            }
            int pass = p >= (double)g_evict_pct;
            fcw_att(T, "initial", o->kind, o->stride, K, G.n,
                    g_initial_reps, p, pass ? "pass" : "fail");
            pt("suite=cache_geom mode=sf_conflict_ways phase=initial target=%d "
               "order=%s stride=%d K=%d evict_pct=%.1f verdict=%s\n",
               T->tid, o->kind, o->stride, K, p, pass ? "pass" : "fail");
            if (p > T->best_pct) {
                T->best_pct = p;
                snprintf(T->best_order, sizeof T->best_order, "%s", o->kind);
                T->best_stride = o->stride;
                T->best_K = K;
            }
            if (pass) {
                T->G = G;
                return 1;
            }
        }
    }

    return 0;
}

static int fcw_large_initial_search(fcw_tgt_t *T, int max_lines)
{
    static const int STRIDES[] = {
        1,2,3,5,7,11,13,17,31,63,127,255,511,1023,2047,4095,8191,16383
    };
    int ks[32];
    int nks = fcw_large_ladder_ks(max_lines, ks, 32);
    fcw_group_t dummy;

    say("  target %d: normal 16K construction failed; trying aggregate large "
        "initial ladder up to %d lines (%.1f MiB)\n",
        T->tid, max_lines, (double)max_lines * LINE / (1024.0 * 1024.0));

    int hit = 0;
    for (int ki = 0; ki < nks; ki++) {
        int K = ks[ki];
        for (size_t si = 0; si < sizeof STRIDES / sizeof STRIDES[0]; si++) {
            int s = STRIDES[si];
            if ((uint64_t)(K - 1) * (uint64_t)s >= g_fcw_line_limit)
                continue;
            if (fcw_publish_addr_stride_uncapped(T->W, T->nw, s, K) != 0)
                continue;
            dummy.n = K;
            double p = fcw_test(NULL, T->W, T->nw, T->tgt, &dummy, T->thr,
                                g_initial_reps, 0, NULL);
            fcw_att(T, "initial_large", "stride_addr_aggregate", s, K, K,
                    g_initial_reps, p, p >= (double)g_evict_pct ? "pass" : "fail");
            pt("suite=cache_geom mode=sf_conflict_ways phase=initial_large "
               "target=%d order=stride_addr_aggregate stride=%d K=%d "
               "bytes=%llu evict_pct=%.1f verdict=%s\n",
               T->tid, s, K, (unsigned long long)K * LINE, p,
               p >= (double)g_evict_pct ? "pass" : "fail");
            if (p > T->best_pct) {
                T->best_pct = p;
                snprintf(T->best_order, sizeof T->best_order,
                         "%s", "stride_addr_aggregate");
                T->best_stride = s;
                T->best_K = K;
            }
            if (p >= (double)g_evict_pct) {
                hit = 1;
                say("  [diag] ladder hit K=%d stride=%d rep_lats:", K, s);
                for (int i = 0; i < g_fcw_last_nlats; i++)
                    say(" %lu", (unsigned long)g_fcw_last_lats[i]);
                say("\n");
            }
        }
    }
    return hit;
}

/* -------------------------------------------------------------- shrink ---- */

/* Chunked removal for the aggregate path (--aggregate-shrink): the hit
 * group can be far bigger than the fixed group bound, so remove n/16-sized
 * chunks while the REST still evicts — the greedy_shrink chunked phase,
 * with the uncapped round-robin publish. Chunking stops once the group
 * fits the fixed bound (the standard shrink takes over from there).
 *
 * @ids is the materialized member array, *np its size in/out. Returns 1
 * when the result fits FCW_MAX_GROUP (a small core may exist), 0 when the
 * removals stalled above it (the eviction is capacity-driven: every chunk
 * is load-bearing — no small core, no way count). */
static int fcw_chunk_shrink(fcw_tgt_t *T, uint32_t *ids, int *np)
{
    int n = *np;
    uint32_t *tmp = malloc((size_t)n * sizeof *tmp);
    if (!tmp) {
        say("  [fatal] target %d: scratch alloc for the chunked shrink "
            "failed\n", T->tid);
        return 0;
    }
    /* A full pass that removes nothing at one chunk size says nothing
     * about smaller chunks: on a stall, halve the chunk (down to 8) and
     * try again, so the reported stall is not a chunk-granularity
     * artifact. */
    int chunk_div = 16;
    for (;;) {
        int chunk = n / chunk_div > 8 ? n / chunk_div : 8;
        if (n <= FCW_MAX_GROUP) break;
        int removed = 0;
        for (int pos = 0; pos < n; ) {
            int sz = chunk < n - pos ? chunk : n - pos;
            if (n - sz < 8) break;               /* near the knee */
            int m = 0;
            for (int i = 0; i < n; i++)
                if (i < pos || i >= pos + sz) tmp[m++] = ids[i];
            double p;
            if (fcw_publish_uncapped(T->W, T->nw, tmp, m) != 0) {
                p = -1.0;
            } else {
                fcw_group_t G;
                memset(&G, 0, sizeof G);
                G.n = m;               /* fcw_test only reads G->n */
                p = fcw_test(NULL, T->W, T->nw, T->tgt, &G, T->thr,
                             g_shrink_reps, 0, NULL);
            }
            int pass = p >= (double)g_evict_pct;
            fcw_att(T, "shrink", "chunk_uncapped", 0, m, n, g_shrink_reps, p,
                    pass ? "kept" : "rejected");
            pt("suite=cache_geom mode=sf_conflict_ways phase=shrink "
               "target=%d action=chunk before_N=%d after_N=%d "
               "evict_pct=%.1f verdict=%s\n",
               T->tid, n, m, p, pass ? "kept" : "rejected");
            if (pass) {
                memmove(&ids[pos], &ids[pos + sz],
                        (size_t)(n - pos - sz) * sizeof ids[0]);
                n -= sz;
                removed++;
            } else {
                pos += sz;
            }
        }
        if (removed) {
            chunk_div = 16;                      /* progress: reset the size */
            continue;
        }
        if (chunk_div >= 256) break;             /* chunk of 8: true stall  */
        chunk_div *= 2;
    }
    free(tmp);
    *np = n;
    return n <= FCW_MAX_GROUP;
}

/* -------------------------------------------------------------- shrink ---- */

/* Random halves -> remove-half -> quarters -> single-remove (§7). Every
 * decision emits an attempt row + a PT line. An empty-group control runs
 * before the first phase and after every accepted shrink; a noisy one sets
 * the target up for empty_noisy. */
static void fcw_shrink(fcw_tgt_t *T)
{
    fcw_group_t G = T->G;
    fcw_group_t C;    /* candidate */
    int noisy = 0;

    fcw_srand(UINT64_C(0x5F000000) | (uint64_t)T->tid);
    T->last_empty_pct = fcw_empty_test(T, g_shrink_reps);
    fcw_att(T, "empty", "control", 0, 0, 0, g_shrink_reps,
            T->last_empty_pct, T->last_empty_pct <= (double)g_empty_max_pct
            ? "ok" : "noisy");
    if (T->last_empty_pct > (double)g_empty_max_pct) noisy = 1;

    for (;;) {
        int reduced = 0;
        if (G.n >= 8) {
            /* Phase A: random balanced halves — keep one if it evicts alone */
            for (int a = 0; a < g_half_attempts; a++) {
                fcw_group_t A, B;
                fcw_random_split(&G, &A, &B);
                double p = fcw_group_test(T, &A, g_shrink_reps);
                fcw_att(T, "shrink", "half", 0, A.n, G.n, g_shrink_reps, p,
                        p >= (double)g_evict_pct ? "kept" : "rejected");
                pt("suite=cache_geom mode=sf_conflict_ways phase=shrink "
                   "target=%d action=half before_N=%d after_N=%d "
                   "evict_pct=%.1f verdict=%s\n",
                   T->tid, G.n, A.n, p,
                   p >= (double)g_evict_pct ? "kept" : "rejected");
                if (p >= (double)g_evict_pct) { G = A; reduced = 1; break; }
                p = fcw_group_test(T, &B, g_shrink_reps);
                fcw_att(T, "shrink", "half", 0, B.n, G.n, g_shrink_reps, p,
                        p >= (double)g_evict_pct ? "kept" : "rejected");
                pt("suite=cache_geom mode=sf_conflict_ways phase=shrink "
                   "target=%d action=half before_N=%d after_N=%d "
                   "evict_pct=%.1f verdict=%s\n",
                   T->tid, G.n, B.n, p,
                   p >= (double)g_evict_pct ? "kept" : "rejected");
                if (p >= (double)g_evict_pct) { G = B; reduced = 1; break; }
            }
            if (reduced) goto fcw_shrink_accepted;

            /* Phase B: try dropping a random half */
            for (int a = 0; a < g_half_attempts; a++) {
                fcw_remove_random_half(&G, &C);
                double p = fcw_group_test(T, &C, g_shrink_reps);
                fcw_att(T, "shrink", "remove_half", 0, C.n, G.n, g_shrink_reps,
                        p, p >= (double)g_evict_pct ? "kept" : "rejected");
                pt("suite=cache_geom mode=sf_conflict_ways phase=shrink "
                   "target=%d action=remove_half before_N=%d after_N=%d "
                   "evict_pct=%.1f verdict=%s\n",
                   T->tid, G.n, C.n, p,
                   p >= (double)g_evict_pct ? "kept" : "rejected");
                if (p >= (double)g_evict_pct) { G = C; reduced = 1; break; }
            }
            if (reduced) goto fcw_shrink_accepted;

            /* Phase C: try dropping a random quarter */
            for (int q = 0; q < g_half_attempts; q++) {
                uint32_t idx[FCW_MAX_GROUP];
                memcpy(idx, G.v, (size_t)G.n * sizeof idx[0]);
                fcw_shuffle(idx, G.n);
                int c = G.n / 4;
                if (c < 1) c = 1;
                int lo[4] = { 0, c, 2 * c, 3 * c };
                int hi[4] = { c, 2 * c, 3 * c, G.n };
                int kept = 0;
                for (int qi = 0; qi < 4; qi++) {
                    if (hi[qi] <= lo[qi]) continue;
                    C.n = 0;
                    for (int i = 0; i < G.n; i++)
                        if (i < lo[qi] || i >= hi[qi]) C.v[C.n++] = idx[i];
                    double p = fcw_group_test(T, &C, g_shrink_reps);
                    fcw_att(T, "shrink", "quarter", 0, C.n, G.n, g_shrink_reps,
                            p, p >= (double)g_evict_pct ? "kept" : "rejected");
                    pt("suite=cache_geom mode=sf_conflict_ways phase=shrink "
                       "target=%d action=quarter before_N=%d after_N=%d "
                       "evict_pct=%.1f verdict=%s\n",
                       T->tid, G.n, C.n, p,
                       p >= (double)g_evict_pct ? "kept" : "rejected");
                    if (p >= (double)g_evict_pct) { G = C; kept = 1; break; }
                }
                if (kept) { reduced = 1; break; }
            }
            if (reduced) goto fcw_shrink_accepted;
        }
        break;   /* -> Phase D */

fcw_shrink_accepted:
        {
            double ep = fcw_empty_test(T, g_shrink_reps);
            T->last_empty_pct = ep;
            fcw_att(T, "empty", "control", 0, 0, 0, g_shrink_reps, ep,
                    ep <= (double)g_empty_max_pct ? "ok" : "noisy");
            if (ep > (double)g_empty_max_pct) noisy = 1;
        }
    }

    /* Phase D: single-remove passes until a full pass removes nothing */
    for (;;) {
        uint32_t idx[FCW_MAX_GROUP];
        uint8_t dead[FCW_MAX_GROUP];
        memcpy(idx, G.v, (size_t)G.n * sizeof idx[0]);
        fcw_shuffle(idx, G.n);
        memset(dead, 0, (size_t)G.n);
        int removed = 0;
        for (int i = 0; i < G.n; i++) {
            if (G.n - removed <= 1) break;
            C.n = 0;
            for (int k = 0; k < G.n; k++)
                if (!dead[k] && G.v[k] != idx[i]) C.v[C.n++] = G.v[k];
            double p = fcw_group_test(T, &C, g_shrink_reps);
            int pass = p >= (double)g_evict_pct;
            fcw_att(T, "shrink", "single", 0, C.n, G.n - removed,
                    g_shrink_reps, p, pass ? "kept" : "rejected");
            pt("suite=cache_geom mode=sf_conflict_ways phase=shrink "
               "target=%d action=single before_N=%d after_N=%d "
               "evict_pct=%.1f verdict=%s\n",
               T->tid, G.n - removed, C.n, p, pass ? "kept" : "rejected");
            if (pass) {
                for (int k = 0; k < G.n; k++)
                    if (G.v[k] == idx[i]) dead[k] = 1;
                removed++;
            }
        }
        if (!removed) break;
        int m = 0;
        for (int k = 0; k < G.n; k++)
            if (!dead[k]) G.v[m++] = G.v[k];
        G.n = m;
        double ep = fcw_empty_test(T, g_shrink_reps);
        T->last_empty_pct = ep;
        fcw_att(T, "empty", "control", 0, 0, 0, g_shrink_reps, ep,
                ep <= (double)g_empty_max_pct ? "ok" : "noisy");
        if (ep > (double)g_empty_max_pct) noisy = 1;
    }

    T->G = G;
    if (noisy)
        say("  [warn] target %d: an empty-group control went noisy during the "
            "shrink — the final verdict will be empty_noisy\n", T->tid);
}

/* --------------------------------------------------------------- final ---- */

/* Strong verification of the 1-minimal group (§8): G itself, up to 8 random
 * G-{x}, G + 16 random foreign lines, and empty — each at its own reps, each
 * under a PMON window (§11). */
static void fcw_final(fcw_tgt_t *T)
{
    fcw_group_t C;
    double p;

    /* every fcw_test seeds whatever cand[] the LAST publish left — publish
     * G before the G test or the helpers would re-seed a stale shrink group */
    if (fcw_final_publish(T, &T->G) != 0) {
        say("  [note] target %d: the final group cannot be held live under "
            "the L2 caps — final verification aborted\n", T->tid);
        T->final_pct = -1.0;
        return;
    }
    p = fcw_test(T->cha, T->W, T->nw, T->tgt, &T->G, T->thr, g_final_reps,
                 T->sock, T->pmon_final);
    T->final_pct = p;
    fcw_att(T, "final", "final", 0, T->G.n, T->G.n, g_final_reps, p,
            p >= (double)g_evict_pct ? "pass" : "fail");

    /* random G-{x}: if any sampled removal still evicts often, the shrink
     * did not reach a useful minimum (shrink_unstable) */
    T->minus1_pct = 0.0;
    fcw_srand(UINT64_C(0x6E000000) | (uint64_t)T->tid);
    int ns = T->G.n < FCW_MINUS1_MAX ? T->G.n : FCW_MINUS1_MAX;
    for (int s = 0; s < ns; s++) {
        uint32_t x = T->G.v[fcw_rand_mod((uint32_t)T->G.n)];
        C.n = 0;
        for (int k = 0; k < T->G.n; k++)
            if (T->G.v[k] != x) C.v[C.n++] = T->G.v[k];
        if (fcw_final_publish(T, &C) != 0)
            break;   /* a subset of G can only fail if G itself failed */
        int64_t *pm = (s == 0) ? T->pmon_minus1 : NULL;
        p = fcw_test(s == 0 ? T->cha : NULL, T->W, T->nw, T->tgt, &C, T->thr,
                     g_final_reps, T->sock, pm);
        if (p > T->minus1_pct) T->minus1_pct = p;
        fcw_att(T, "final", "minus1", 0, C.n, T->G.n, g_final_reps, p,
                p >= (double)g_evict_pct ? "pass" : "fail");
    }

    /* G + random junk: foreign lines must not break the eviction (sanity,
     * no gate) */
    T->junk_pct = -1.0;
    if (T->G.n + FCW_JUNK_N <= FCW_MAX_GROUP) {
        C = T->G;
        int guard = 0;
        while (C.n < T->G.n + FCW_JUNK_N && guard++ < 100000) {
            uint32_t x = fcw_rand_mod((uint32_t)T->npool);
            if (T->target_in_pool && x == T->target_id) continue;
            int used = 0;
            for (int k = 0; k < C.n; k++) {
                if (C.v[k] == x) { used = 1; break; }
            }
            if (used) continue;
            C.v[C.n++] = x;
        }
        if (C.n >= T->G.n + FCW_JUNK_N &&
            fcw_final_publish(T, &C) == 0) {
            p = fcw_test(T->cha, T->W, T->nw, T->tgt, &C, T->thr, 15,
                         T->sock, T->pmon_junk);
            T->junk_pct = p;
            fcw_att(T, "final", "junk", 0, C.n, T->G.n, 15, p,
                    p >= (double)g_evict_pct ? "pass" : "fail");
        } else {
            say("  [note] target %d: the junk superset could not be held live "
                "under the L2 caps — junk test skipped\n", T->tid);
        }
    } else {
        say("  [note] target %d: the junk superset exceeds the fixed group "
            "bound (N=%d) — junk test skipped\n", T->tid, T->G.n);
    }

    {
        fcw_group_t E;
        E.n = 0;
        T->empty_pct = fcw_test(T->cha, T->W, T->nw, T->tgt, &E, T->thr,
                                g_final_reps, T->sock, T->pmon_empty);
    }
    T->last_empty_pct = T->empty_pct;
    fcw_att(T, "final", "empty", 0, 0, 0, g_final_reps, T->empty_pct,
            T->empty_pct <= (double)g_empty_max_pct ? "pass" : "fail");
}

/* -------------------------------------------------------- one target ------ */

/* The latency ruler (spec §4.4) with a median over 5 samples per class — the
 * spec's own caveat is that a single latency sample is not reliable (an
 * interrupt between the two hot loads reads as a fake cold sample and fails
 * the cldemote gate). Returns 0 when the median llc sits cleanly between hot
 * and cold. */
static int fcw_refs_line(volatile uint64_t *p, uint64_t *hot, uint64_t *llc,
                         uint64_t *cold)
{
    uint64_t h[5], l[5], c[5];
    for (int i = 0; i < 5; i++)
        refs_line(p, &h[i], &l[i], &c[i]);
    plat_dist_t d;
    plat_dist_u64(h, 5, &d); *hot  = (uint64_t)d.p50;
    plat_dist_u64(l, 5, &d); *llc  = (uint64_t)d.p50;
    plat_dist_u64(c, 5, &d); *cold = (uint64_t)d.p50;
    uint64_t hn = host_tsc_to_ns(*hot), ln = host_tsc_to_ns(*llc),
             cn = host_tsc_to_ns(*cold);
    return (ln > hn + 10 && ln < cn - 20) ? 0 : -1;
}

static void fcw_run_target(fcw_tgt_t *T)
{
    uint64_t h, l, c;
    g_fcw_seed_exclude_id = T->target_id;
    g_fcw_seed_exclude_valid = T->target_in_pool;
    if (fcw_refs_line(T->tgt, &h, &l, &c)) {
        T->verdict = "confounded";
        say("  target %d: [ruler FAILED] the cldemote reference is not a "
            "usable LLC band — target is confounded\n", T->tid);
        T->hot = h; T->llc = l; T->cold = c; T->thr = 0;
        fcw_att(T, "final", "ruler_failed", 0, 0, 0, 0, 0.0, "confounded");
        if (T->csv_tgt) {
            fprintf(T->csv_tgt, "%d,%s,%s,%d,,0,0,0.0,0,0.0,0.0,0.0,%lu,%lu,%lu,0,confounded\n",
                    T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool,
                    (unsigned long)host_tsc_to_ns(h),
                    (unsigned long)host_tsc_to_ns(l),
                    (unsigned long)host_tsc_to_ns(c));
            fflush(T->csv_tgt);
        }
        pt("suite=cache_geom mode=sf_conflict_ways target=%d final_N=0 "
           "final_evict_pct=0.0 minus1_evict_pct=0.0 empty_evict_pct=0.0 "
           "order=ruler_failed stride=0 verdict=confounded\n", T->tid);
        return;
    }
    T->hot = h; T->llc = l; T->cold = c;
    /* drop cut (spec §4.4), recorded in the manifest. Stored in NS: the
     * classifier compares the probe latency (ns) against it. sf state:
     * midpoint(hot, llc) — a private hit vs anything slower. llc state:
     * midpoint(llc, cold) — an LLC hit vs the replaced read. */
    uint64_t hns = host_tsc_to_ns(h), lns = host_tsc_to_ns(l),
             cns = host_tsc_to_ns(c);
    T->thr = g_fcw_llc
        ? lns + (cns > lns ? (cns - lns) / 2 : 20)
        : hns + (lns > hns ? (lns - hns) / 2 : 20);
    if (g_fcw_llc && T->thr < (uint64_t)g_llc_drop_min_ns)
        T->thr = (uint64_t)g_llc_drop_min_ns;
    say("  target %d: hot=%lu ns  llc=%lu ns  cold=%lu ns  drop_threshold=%lu ns"
        " (%s)\n",
        T->tid, (unsigned long)hns, (unsigned long)lns,
        (unsigned long)cns, (unsigned long)T->thr,
        g_fcw_llc ? "max(llc/cold midpoint, llc-drop-min-ns)"
                  : "hot/llc midpoint");

    /* llc state: open the clean-flush window NOW — the per-set search runs
     * with leftovers accumulating otherwise, and a demoted victim whose set
     * is packed with stale lines drops on any same-set fill (the 2026-08-14
     * N=1 artifact). */
    if (g_fcw_llc) fcw_dirty_reset_on();

    /* empty-group pre-check (spec §4.3) */
    T->last_empty_pct = fcw_empty_test(T, g_initial_reps);
    fcw_att(T, "empty", "control", 0, 0, 0, g_initial_reps,
            T->last_empty_pct,
            T->last_empty_pct <= (double)g_empty_max_pct ? "ok" : "noisy");
    say("  target %d: empty-group control %.1f%% dropped (limit %d%%)\n",
        T->tid, T->last_empty_pct, g_empty_max_pct);
    if (T->last_empty_pct > (double)g_empty_max_pct) {
        T->verdict = "empty_noisy";
        say("  target %d verdict: empty_noisy — an EMPTY group already drops "
            "the victim\n", T->tid);
        pt("suite=cache_geom mode=sf_conflict_ways target=%d final_N=0 "
           "final_evict_pct=0.0 minus1_evict_pct=0.0 empty_evict_pct=%.1f "
           "order=empty_control stride=0 verdict=empty_noisy\n",
           T->tid, T->last_empty_pct);
        if (T->csv_tgt) {
            fprintf(T->csv_tgt, "%d,%s,%s,%d,,0,0,0.0,0,0.0,0.0,%.1f,%lu,%lu,%lu,%lu,empty_noisy\n",
                    T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool, T->last_empty_pct,
                    (unsigned long)host_tsc_to_ns(T->hot),
                    (unsigned long)host_tsc_to_ns(T->llc),
                    (unsigned long)host_tsc_to_ns(T->cold),
                    (unsigned long)T->thr);
            fflush(T->csv_tgt);
        }
        return;
    }

    /* initial evicting-set search (§6) — static: 24 orders x 32 KiB of
     * permutation each would blow the default thread stack */
    static fcw_order_t orders[32];
    int norders = fcw_build_orders(g_fcw_sample_pa, T->npool,
                                   g_initial_max, orders, 32,
                                   T->target_id, T->target_in_pool);
    if (!fcw_search(T, orders, norders, g_initial_max)) {
        int agg_hit = g_large_initial_max_lines > 0 &&
                      fcw_large_initial_search(T, g_large_initial_max_lines);
        if (agg_hit && !g_aggregate_shrink) {
            T->verdict = "aggregate_pressure_hit";
            say("  target %d verdict: aggregate_pressure_hit — K=%d "
                "(%.1f MiB) stride=%d evicted at %.1f%%; not a per-set "
                "1-minimal construction, shrink skipped (--aggregate-shrink "
                "to reduce it)\n",
                T->tid, T->best_K,
                (double)T->best_K * LINE / (1024.0 * 1024.0),
                T->best_stride, T->best_pct);
            pt("suite=cache_geom mode=sf_conflict_ways target=%d final_N=0 "
               "final_evict_pct=0.0 minus1_evict_pct=0.0 empty_evict_pct=%.1f "
               "order=%s stride=%d initial_K=%d initial_evict_pct=%.1f "
               "verdict=aggregate_pressure_hit\n",
               T->tid, T->last_empty_pct, T->best_order, T->best_stride,
               T->best_K, T->best_pct);
            if (T->csv_tgt) {
                fprintf(T->csv_tgt, "%d,%s,%s,%d,%s,%d,%d,%.1f,0,0.0,0.0,%.1f,%lu,%lu,%lu,%lu,aggregate_pressure_hit\n",
                        T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool, T->best_order,
                        T->best_stride, T->best_K, T->best_pct,
                        T->last_empty_pct,
                        (unsigned long)host_tsc_to_ns(T->hot),
                        (unsigned long)host_tsc_to_ns(T->llc),
                        (unsigned long)host_tsc_to_ns(T->cold),
                        (unsigned long)T->thr);
                fflush(T->csv_tgt);
            }
            return;
        }
        if (agg_hit) {
            /* --aggregate-shrink: reduce the hit group toward a 1-minimal
             * set. The group is (stride, K): member j = base + j*stride*64.
             * Uncap the helper assignment (the caps are for the per-set
             * construction; the shrink subsets inherit the aggregate path). */
            T->uncapped = 1;
            if (!g_fcw_llc) fcw_dirty_reset_on();
            uint32_t *ids = malloc((size_t)T->best_K * sizeof *ids);
            if (!ids) {
                T->verdict = "aggregate_pressure_hit";
                say("  [fatal] target %d: aggregate group alloc failed — "
                    "reporting aggregate_pressure_hit\n", T->tid);
                pt("suite=cache_geom mode=sf_conflict_ways target=%d final_N=0 "
                   "final_evict_pct=0.0 minus1_evict_pct=0.0 "
                   "empty_evict_pct=%.1f order=%s stride=%d initial_K=%d "
                   "initial_evict_pct=%.1f verdict=aggregate_pressure_hit\n",
                   T->tid, T->last_empty_pct, T->best_order, T->best_stride,
                   T->best_K, T->best_pct);
                if (T->csv_tgt) {
                    fprintf(T->csv_tgt, "%d,%s,%s,%d,%s,%d,%d,%.1f,0,0.0,0.0,%.1f,%lu,%lu,%lu,%lu,aggregate_pressure_hit\n",
                            T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool, T->best_order,
                            T->best_stride, T->best_K, T->best_pct,
                            T->last_empty_pct,
                            (unsigned long)host_tsc_to_ns(T->hot),
                            (unsigned long)host_tsc_to_ns(T->llc),
                            (unsigned long)host_tsc_to_ns(T->cold),
                            (unsigned long)T->thr);
                    fflush(T->csv_tgt);
                }
                return;
            }
            int n = 0;
            for (uint64_t j = 0; n < T->best_K; j++) {
                uint32_t id = (uint32_t)(j * (uint64_t)T->best_stride);
                if (id >= g_fcw_line_limit) break;
                if (T->target_in_pool && id == T->target_id) continue;
                ids[n++] = id;
            }
            if (n < T->best_K) {
                T->verdict = "aggregate_pressure_hit";
                say("  [fatal] target %d: aggregate group materialized only "
                    "%d/%d legal lines — reporting aggregate_pressure_hit\n",
                    T->tid, n, T->best_K);
                free(ids);
                return;
            }
            say("  target %d: aggregate hit at K=%d (%.1f MiB) stride=%d "
                "evict=%.1f%% — chunked shrink from N=%d\n",
                T->tid, T->best_K,
                (double)T->best_K * LINE / (1024.0 * 1024.0),
                T->best_stride, T->best_pct, n);
            /* re-test the FULL group under the clean flush discipline: the
             * ladder's own decisions run with leftovers accumulating */
            {
                fcw_group_t G0;
                memset(&G0, 0, sizeof G0);
                G0.n = n;
                double pf = -1.0;
                if (fcw_publish_uncapped(T->W, T->nw, ids, n) == 0)
                    pf = fcw_test(NULL, T->W, T->nw, T->tgt, &G0, T->thr,
                                  g_final_reps, 0, NULL);
                say("  target %d: clean-discipline re-test of the hit group: "
                    "%.1f%%\n", T->tid, pf < 0.0 ? -1.0 : pf);
                say("  [diag] re-test rep_lats:");
                for (int i = 0; i < g_fcw_last_nlats; i++)
                    say(" %lu", (unsigned long)g_fcw_last_lats[i]);
                say("\n");
                if (pf < (double)g_evict_pct) {
                    T->verdict = "aggregate_pressure_hit";
                    say("  target %d verdict: aggregate_pressure_hit — the "
                        "ladder hit does not reproduce under the clean flush "
                        "discipline (%.1f%%); nothing to shrink\n",
                        T->tid, pf < 0.0 ? 0.0 : pf);
                    pt("suite=cache_geom mode=sf_conflict_ways target=%d "
                       "final_N=0 final_evict_pct=0.0 minus1_evict_pct=0.0 "
                       "empty_evict_pct=%.1f order=%s stride=%d initial_K=%d "
                       "initial_evict_pct=%.1f verdict=aggregate_pressure_hit\n",
                       T->tid, T->last_empty_pct, T->best_order,
                       T->best_stride, T->best_K, T->best_pct);
                    if (T->csv_tgt) {
                        fprintf(T->csv_tgt, "%d,%s,%s,%d,%s,%d,%d,%.1f,0,0.0,0.0,%.1f,%lu,%lu,%lu,%lu,aggregate_pressure_hit\n",
                                T->tid, g_page, g_fcw_llc ? "llc" : "sf",
                                T->npool, T->best_order, T->best_stride,
                                T->best_K, T->best_pct, T->last_empty_pct,
                                (unsigned long)host_tsc_to_ns(T->hot),
                                (unsigned long)host_tsc_to_ns(T->llc),
                                (unsigned long)host_tsc_to_ns(T->cold),
                                (unsigned long)T->thr);
                        fflush(T->csv_tgt);
                    }
                    free(ids);
                    return;
                }
            }
            if (!fcw_chunk_shrink(T, ids, &n)) {
                T->verdict = "aggregate_capacity";
                say("  target %d verdict: aggregate_capacity — the chunked "
                    "shrink stalled at N=%d (%.1f MiB): the eviction is "
                    "capacity-driven, no small core exists\n",
                    T->tid, n, (double)n * LINE / (1024.0 * 1024.0));
                pt("suite=cache_geom mode=sf_conflict_ways target=%d "
                   "final_N=%d final_evict_pct=0.0 minus1_evict_pct=0.0 "
                   "empty_evict_pct=%.1f order=%s stride=%d initial_K=%d "
                   "initial_evict_pct=%.1f verdict=aggregate_capacity\n",
                   T->tid, n, T->last_empty_pct, T->best_order,
                   T->best_stride, T->best_K, T->best_pct);
                if (T->csv_tgt) {
                    fprintf(T->csv_tgt, "%d,%s,%s,%d,%s,%d,%d,%.1f,%d,0.0,0.0,%.1f,%lu,%lu,%lu,%lu,aggregate_capacity\n",
                            T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool, T->best_order,
                            T->best_stride, T->best_K, T->best_pct, n,
                            T->last_empty_pct,
                            (unsigned long)host_tsc_to_ns(T->hot),
                            (unsigned long)host_tsc_to_ns(T->llc),
                            (unsigned long)host_tsc_to_ns(T->cold),
                            (unsigned long)T->thr);
                    fflush(T->csv_tgt);
                }
                free(ids);
                return;
            }
            memcpy(T->G.v, ids, (size_t)n * sizeof ids[0]);
            T->G.n = n;
            free(ids);
            say("  target %d: chunked shrink to N=%d — standard shrink + "
                "final verification (uncapped publish)\n", T->tid, n);
        } else {
            const char *v = T->cap_exceeded ? "helper_l2_cap_exceeded"
                                            : "candidate_construction_failed";
        T->verdict = v;
        say("  target %d verdict: %s — no order/stride to initial-max %d built "
            "a stable evicting group (best %.1f%% at %s stride=%d K=%d)\n",
            T->tid, v, g_initial_max, T->best_pct, T->best_order,
            T->best_stride, T->best_K);
        pt("suite=cache_geom mode=sf_conflict_ways target=%d final_N=0 "
           "final_evict_pct=0.0 minus1_evict_pct=0.0 empty_evict_pct=%.1f "
           "order=%s stride=%d verdict=%s\n",
           T->tid, T->last_empty_pct, T->best_order, T->best_stride, v);
        if (T->csv_tgt) {
            fprintf(T->csv_tgt, "%d,%s,%s,%d,%s,%d,%d,%.1f,0,0.0,0.0,%.1f,%lu,%lu,%lu,%lu,%s\n",
                    T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool, T->best_order, T->best_stride,
                    T->best_K, T->best_pct, T->last_empty_pct,
                    (unsigned long)host_tsc_to_ns(T->hot),
                    (unsigned long)host_tsc_to_ns(T->llc),
                    (unsigned long)host_tsc_to_ns(T->cold),
                    (unsigned long)T->thr, v);
            fflush(T->csv_tgt);
        }
        return;
        }
    }
    say("  target %d: found a stable evicting group, N=%d (order %s stride=%d) "
        "— shrinking\n", T->tid, T->G.n,
        T->best_order, T->best_stride);

    /* sf state opens the clean-flush window here (its settled campaigns ran
     * without it); re-test the group under the clean discipline before the
     * expensive shrink */
    if (!g_fcw_llc) fcw_dirty_reset_on();
    double p0 = fcw_group_test(T, &T->G, g_initial_reps);
    say("  target %d: group re-test under the clean flush discipline: %.1f%%\n",
        T->tid, p0 < 0.0 ? -1.0 : p0);
    if (p0 < (double)g_evict_pct) {
        T->verdict = "final_unstable";
        say("  target %d verdict: final_unstable — the found group does not "
            "evict under the clean flush discipline (%.1f%%)\n",
            T->tid, p0 < 0.0 ? 0.0 : p0);
        pt("suite=cache_geom mode=sf_conflict_ways target=%d final_N=%d "
           "final_evict_pct=%.1f minus1_evict_pct=0.0 empty_evict_pct=%.1f "
           "order=%s stride=%d verdict=final_unstable\n",
           T->tid, T->G.n, p0 < 0.0 ? 0.0 : p0, T->last_empty_pct,
           T->best_order, T->best_stride);
        if (T->csv_tgt) {
            fprintf(T->csv_tgt, "%d,%s,%s,%d,%s,%d,%d,%.1f,%d,0.0,0.0,%.1f,%lu,%lu,%lu,%lu,final_unstable\n",
                    T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool,
                    T->best_order, T->best_stride, T->best_K, T->best_pct,
                    T->G.n, T->last_empty_pct,
                    (unsigned long)host_tsc_to_ns(T->hot),
                    (unsigned long)host_tsc_to_ns(T->llc),
                    (unsigned long)host_tsc_to_ns(T->cold),
                    (unsigned long)T->thr);
            fflush(T->csv_tgt);
        }
        return;
    }

    fcw_shrink(T);
    fcw_final(T);

    const char *v;
    if (T->empty_pct > (double)g_empty_max_pct)
        v = "empty_noisy";
    else if (T->final_pct < (double)g_evict_pct)
        v = "final_unstable";
    else if (T->minus1_pct >= 30.0)
        v = "shrink_unstable";
    else if (T->G.n <= FCW_CONFOUND_N && !g_fcw_llc)
        v = "confounded";   /* 16-way L2 confound; in llc state the victim
                             * has no private copy, so N<=16 IS the answer */
    else if (T->uncapped && T->G.n >= FCW_AGG_CAPACITY_N)
        v = "aggregate_capacity";   /* reduced, but not to a way-scale core */
    else
        v = "ok";
    T->verdict = v;

    say("  target %d verdict: %s  final_N=%d  final=%.1f%%  minus1(max)=%.1f%%  "
        "junk=%.1f%%  empty=%.1f%%\n",
        T->tid, v, T->G.n, T->final_pct, T->minus1_pct,
        T->junk_pct < 0.0 ? -1.0 : T->junk_pct, T->empty_pct);
    pt("suite=cache_geom mode=sf_conflict_ways target=%d final_N=%d "
       "final_evict_pct=%.1f minus1_evict_pct=%.1f empty_evict_pct=%.1f "
       "junk_evict_pct=%.1f order=%s stride=%d verdict=%s hot_ns=%lu "
       "llc_ns=%lu cold_ns=%lu drop_threshold_ns=%lu pmon_sf_eviction=%lld "
       "pmon_llc_victims=%lld pmon_sf_e=%lld pmon_sf_s=%lld\n",
       T->tid, T->G.n, T->final_pct, T->minus1_pct, T->empty_pct,
       T->junk_pct, T->best_order, T->best_stride, v,
       (unsigned long)host_tsc_to_ns(T->hot),
       (unsigned long)host_tsc_to_ns(T->llc),
       (unsigned long)host_tsc_to_ns(T->cold),
       (unsigned long)T->thr,
       (long long)T->pmon_final[0], (long long)T->pmon_final[1],
       (long long)T->pmon_final[2], (long long)T->pmon_final[3]);

    if (T->csv_tgt) {
        fprintf(T->csv_tgt, "%d,%s,%s,%d,%s,%d,%d,%.1f,%d,%.1f,%.1f,%.1f,%lu,%lu,%lu,%lu,%s\n",
                T->tid, g_page, g_fcw_llc ? "llc" : "sf", T->npool, T->best_order, T->best_stride,
                T->best_K, T->best_pct, T->G.n, T->final_pct, T->minus1_pct,
                T->empty_pct,
                (unsigned long)host_tsc_to_ns(T->hot),
                (unsigned long)host_tsc_to_ns(T->llc),
                (unsigned long)host_tsc_to_ns(T->cold),
                (unsigned long)T->thr, v);
        fflush(T->csv_tgt);
    }
}

/* ------------------------------------------------------------ the mode ---- */

/* CHA PMON slot order (supporting evidence only, spec §11); the analyzer
 * reads the sums off the final PT line. Same event set as the aggregate
 * capacity probe's e-only arm. */
static const plat_cha_evt_t EV_FCW[4] = {
    { "SF_EVICTION",     CHA_EV_SF_EVICTION, 0x07, 0 },
    { "LLC_VICTIMS",     CHA_EV_LLC_VICTIMS, 0x0F, 0 },
    { "LLC_LOOKUP.SF_E", CHA_EV_LLC_LOOKUP,  0x04, (0x1FE0ULL << 32) },
    { "LLC_LOOKUP.SF_S", CHA_EV_LLC_LOOKUP,  0x02, (0x1FE0ULL << 32) },
};

static int run_sf_conflict_ways(exp_ctx_t *ctx, plat_page_t page, int node,
                                int socket, int holder_cpu, const char *helpers,
                                int targets, int pool_lines, int initial_max)
{
    if (page != PLAT_PAGE_1G && page != PLAT_PAGE_2M) {
        fprintf(stderr, "sf-conflict-ways needs --page 1G or 2M (4K is not a "
                "valid pool construction here)\n");
        return 1;
    }
    if (strcmp(g_candidate_state, "sf") && strcmp(g_candidate_state, "llc")) {
        fprintf(stderr, "--candidate-state must be sf or llc\n");
        return 1;
    }
    g_fcw_llc = !strcmp(g_candidate_state, "llc");
    if (pool_lines < initial_max + FCW_JUNK_N || pool_lines > FCW_MAX_POOL ||
        initial_max < 16 || initial_max > FCW_MAX_GROUP ||
        (initial_max & (initial_max - 1)) != 0) {
        fprintf(stderr, "--pool-lines/--initial-max out of range: pool-lines "
                ">= initial-max + %d (<= %d), initial-max a power of 2 in "
                "[16, %d]\n", FCW_JUNK_N, FCW_MAX_POOL, FCW_MAX_GROUP);
        return 1;
    }
    if (targets < 1 || targets > MAX_TARGETS ||
        g_initial_reps < 1 || g_shrink_reps < 1 || g_final_reps < 1 ||
        g_initial_reps > FCW_MAX_REPS || g_shrink_reps > FCW_MAX_REPS ||
        g_final_reps > FCW_MAX_REPS ||
        g_evict_pct < 0 || g_evict_pct > 100 ||
        g_empty_max_pct < 0 || g_empty_max_pct > 100 ||
        g_half_attempts < 1 ||
        g_large_initial_max_lines < 0 ||
        g_large_initial_max_lines > (int)FCW_1G_LINES ||
        (g_aggregate_shrink != 0 && g_aggregate_shrink != 1)) {
        fprintf(stderr, "bad --targets/--initial-reps/--shrink-reps/"
                "--final-reps/--evict-threshold-pct/--empty-max-pct/"
                "--half-attempts/--large-initial-max-lines (0 disables; "
                "the whole-SF value is 96 MiB = %u lines, hard cap %u)\n",
                FCW_LARGE_96M_LINES, FCW_1G_LINES);
        return 1;
    }
    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return 1; }
    if (plat_cpu_pkg(holder_cpu) >= 0 && numa_node_of_cpu(holder_cpu) != node)
        fprintf(stderr, "[warn] holder cpu %d is on node %d, buffers on node "
                "%d\n", holder_cpu, numa_node_of_cpu(holder_cpu), node);

    /* ---- buffers: the candidate pool + one victim line per target -------- */
    plat_buf_t bp = {0}, bt = {0};
    size_t pool_bytes = page == PLAT_PAGE_1G ? (size_t)1 << 30
                                             : (size_t)pool_lines * PAGE_2M;
    if (plat_buf_alloc(&bp, pool_bytes, node, page) != 0 ||
        plat_buf_alloc(&bt, (size_t)targets * PAGE_2M, node, PLAT_PAGE_2M) != 0) {
        fprintf(stderr, "alloc failed: pool %zu bytes (%s) + %d victim pages "
                "(2M) on node %d\n", pool_bytes, plat_page_name(page),
                targets, node);
        plat_buf_free(&bp);
        plat_buf_free(&bt);
        return 1;
    }

    g_fcw_bp = &bp;
    g_fcw_pool_page = page;
    g_fcw_line_limit = page == PLAT_PAGE_1G ? FCW_1G_LINES
                                            : (uint32_t)pool_lines;
    g_fcw_dirty_bytes = ((size_t)g_fcw_line_limit + 7) / 8;
    g_fcw_dirty_bits = calloc(1, g_fcw_dirty_bytes);
    g_fcw_dirty_on = 0;
    if (!g_fcw_dirty_bits) {
        fprintf(stderr, "dirty-bitmap alloc failed\n");
        plat_buf_free(&bp);
        plat_buf_free(&bt);
        return 1;
    }

    /* pool construction (spec §5). 1G mode: a candidate id is the line id
     * inside ONE 1G page, so stride_addr(s) materializes addresses
     * base + (n-1)*s*64. 2M mode remains the explicit weaker same-offset
     * fallback: id i is offset 0 of 2 MiB page i. */
    for (int i = 0; i < pool_lines; i++) {
        g_fcw_sample_pa[i] = fcw_line_pa((uint32_t)i);
        if (!g_fcw_sample_pa[i]) {
            fprintf(stderr, "PA lookup failed for pool line %d\n", i);
            plat_buf_free(&bp);
            plat_buf_free(&bt);
            return 1;
        }
    }
    /* victim layout. SF mode keeps an independent 2M victim page. LLC mode
     * puts the victim inside the 1G pool, then excludes that exact line from
     * every candidate order; the first LLC order is same_2m_offset, which is
     * the old llc-ways same-offset oracle search inside the shared pool. */
    volatile uint64_t *tgt[MAX_TARGETS];
    uint32_t target_id[MAX_TARGETS];
    int target_in_pool[MAX_TARGETS];
    for (int i = 0; i < targets; i++) {
        if (g_fcw_llc && page == PLAT_PAGE_1G) {
            target_id[i] = (uint32_t)(i & 63);
            target_in_pool[i] = 1;
            tgt[i] = fcw_line_ptr(target_id[i]);
        } else {
            target_id[i] = 0;
            target_in_pool[i] = 0;
            tgt[i] = (volatile uint64_t *)((char *)bt.base + (size_t)i * PAGE_2M
                                           + (size_t)(i & 63) * LINE);
        }
    }

    /* ---- helper pool ------------------------------------------------------ */
    fcw_worker_t *W = calloc(MAX_WORKERS, sizeof(fcw_worker_t));
    if (!W) { fprintf(stderr, "worker alloc failed\n"); plat_buf_free(&bp); plat_buf_free(&bt); return 1; }
    int cpus[MAX_WORKERS], nw;
    if (helpers) {
        nw = parse_cpu_list(helpers, cpus, MAX_WORKERS);
        if (nw < 0) { fprintf(stderr, "bad --helper-cpus %s\n", helpers); free(W); plat_buf_free(&bp); plat_buf_free(&bt); return 1; }
    } else {
        nw = physical_cores_of_pkg(socket, cpus, MAX_WORKERS);
        int m = 0;
        for (int i = 0; i < nw; i++)
            if (cpus[i] != holder_cpu) cpus[m++] = cpus[i];
        nw = m;
    }
    if (nw < 1) { fprintf(stderr, "no helper cores\n"); free(W); plat_buf_free(&bp); plat_buf_free(&bt); return 1; }
    int cand_cap = FCW_MAX_GROUP;
    if (g_large_initial_max_lines > 0) {
        int per = (g_large_initial_max_lines + nw - 1) / nw + 8;
        if (per > cand_cap) cand_cap = per;
    }
    for (int w = 0; w < nw; w++) {
        W[w].cap = cand_cap;
        W[w].cand = calloc((size_t)cand_cap, sizeof W[w].cand[0]);
        if (!W[w].cand) {
            fprintf(stderr, "worker candidate array alloc failed\n");
            for (int k = 0; k < w; k++) free(W[k].cand);
            free(W); plat_buf_free(&bp); plat_buf_free(&bt);
            return 1;
        }
    }

    long long holder_pf;
    long long helper_pf[MAX_WORKERS];
    pthread_t th[MAX_WORKERS];
    uint64_t fl = plat_cpu_pin_and_ramp(holder_cpu);
    holder_pf = plat_cpu_prefetch_disable(holder_cpu);
    say("  holder cpu%d bracket floor=%lu ns%s\n",
        holder_cpu, (unsigned long)host_tsc_to_ns(fl),
        host_tsc_to_ns(fl) <= PLAT_CPU_TURBO_FLOOR_NS ? "" : "  WARNING: downclocked");
    for (int w = 0; w < nw; w++) {
        W[w].cpu = cpus[w];
        helper_pf[w] = plat_cpu_prefetch_disable(cpus[w]);
        if (pthread_create(&th[w], NULL, fcw_worker_main, &W[w]) != 0) {
            fprintf(stderr, "pthread_create failed for helper %d\n", w);
            if (w > 0) fcw_broadcast(W, w, FCW_STOP);   /* never join spinners */
            for (int k = 0; k < w; k++) {
                pthread_join(th[k], NULL);
                plat_cpu_prefetch_restore(cpus[k], helper_pf[k]);
            }
            plat_cpu_prefetch_restore(holder_cpu, holder_pf);
            for (int k = 0; k < nw; k++) free(W[k].cand);
            free(W); plat_buf_free(&bp); plat_buf_free(&bt);
            return 1;
        }
    }

    /* ---- PMON (supporting evidence; degrade gracefully, spec §11) -------- */
    plat_cha_t *cha = NULL;
    {
        cha = plat_cha_open(2);
        if (!cha) {
            say("  [warn] CHA PMON unavailable (root? `sudo modprobe msr`?) — "
                "continuing without PMON evidence\n");
        } else {
            int nact = plat_cha_program(cha, EV_FCW, 4);
            plat_report_kv_int(ctx->rep, "n_active_cha_total", nact);
            plat_report_kv_int(ctx->rep, "n_active_cha_s0", plat_cha_nactive(cha, 0));
            plat_report_kv_int(ctx->rep, "n_active_cha_s1", plat_cha_nactive(cha, 1));
        }
    }

    /* ---- the campaign ------------------------------------------------------ */
    say("re_cache_geom_probe suite=cache_geom mode=sf_conflict_ways label=%s "
        "candidate_state=%s holder_cpu=%d node=%d page=%s targets=%d "
        "pool-lines=%d initial-max=%d helpers=%d\n",
        g_label, g_candidate_state, holder_cpu, node, plat_page_name(page),
        targets, pool_lines, initial_max, nw);
    say("  reps: initial=%d shrink=%d final=%d  evict bar=%d%%  empty limit="
        "%d%%  half-attempts=%d\n",
        g_initial_reps, g_shrink_reps, g_final_reps, g_evict_pct,
        g_empty_max_pct, g_half_attempts);
    say("  drop classifier: %s, per target (in the manifest)\n",
        g_fcw_llc ? "max(midpoint(llc_ns, cold_ns), llc-drop-min-ns)"
                  : "midpoint(hot_ns, llc_ns)");

    plat_report_kv(ctx->rep, "candidate_state", "%s", g_candidate_state);
    plat_report_kv(ctx->rep, "drop_threshold_formula", "%s",
                   g_fcw_llc ? "max(midpoint(llc_ns, cold_ns), llc_drop_min_ns) per target"
                             : "midpoint(hot_ns, llc_ns) per target");
    plat_report_kv_int(ctx->rep, "llc_drop_min_ns", g_llc_drop_min_ns);
    plat_report_kv(ctx->rep, "l2_suspect_set", "%s",
                   "identical PA[11:6]; cap 12 per helper per set, 1.5 MiB per helper");
    plat_report_kv_int(ctx->rep, "confound_N", FCW_CONFOUND_N);
    plat_report_kv(ctx->rep, "pool_construction", "%s",
                   page == PLAT_PAGE_1G
                   ? (g_fcw_llc
                      ? "1G page, LLC victim is a pool line; first candidate order is same_2m_offset excluding the victim"
                      : "1G page, candidate id is line id; stride_addr(s) = base + n*s*64")
                   : "2M pages, line i at offset 0 of page i (weaker same-offset)");
    {
        char order_desc[512];
        snprintf(order_desc, sizeof order_desc, "%slinear, stride_addr(1,2,3,5,7,11,13,17,31,63,127,255,"
                 "511,1023,2047,4095,8191,16383), random_perm x3, pa_sorted, "
                 "pa_highbit_bucketed",
                 g_fcw_llc && page == PLAT_PAGE_1G ? "same_2m_offset, " : "");
        plat_report_kv(ctx->rep, "candidate_orders", "%s", order_desc);
    }

    FILE *csv_att = csv_open(ctx, "sf_conflict_attempts.csv");
    if (csv_att) fprintf(csv_att, "target_id,phase,order_kind,stride,K,"
                         "group_size,reps,evict_pct,empty_evict_pct,hot_ns,"
                         "llc_ns,cold_ns,verdict\n");
    FILE *csv_tgt = csv_open(ctx, "sf_conflict_targets.csv");
    if (csv_tgt) fprintf(csv_tgt, "target_id,page_mode,candidate_state,"
                         "pool_size,initial_order,initial_stride,initial_K,"
                         "initial_evict_pct,final_N,final_evict_pct,"
                         "minus1_evict_pct,empty_evict_pct,"
                         "hot_ns,llc_ns,cold_ns,drop_threshold_ns,verdict\n");

    int final_n[MAX_TARGETS];
    int agg_k[MAX_TARGETS];         /* first-K eviction, aggregate targets only */
    const char *tverdict[MAX_TARGETS];
    for (int i = 0; i < targets; i++) {
        fcw_tgt_t T;
        memset(&T, 0, sizeof T);
        T.ctx = ctx; T.cha = cha; T.W = W; T.nw = nw;
        T.sock = socket; T.npool = pool_lines;
        T.csv_att = csv_att; T.csv_tgt = csv_tgt;
        T.tid = i; T.tgt = tgt[i];
        T.target_id = target_id[i];
        T.target_in_pool = target_in_pool[i];
        T.uncapped = g_fcw_llc;   /* llc state: no private copies, so the
                                   * helper L2 caps never apply */
        T.junk_pct = -1.0;
        T.best_pct = -1.0;   /* so the first search attempt always records */
        fcw_run_target(&T);
        final_n[i] = T.G.n;
        agg_k[i] = T.best_K;
        tverdict[i] = T.verdict;
    }

    /* ---- suite summary (the analyzer is authoritative; these are the same
     * rules as analyze_sf_conflict_ways.py, spec §9) ------------------------ */
    {
        int counts[9] = {0};
        for (int i = 0; i < targets; i++) {
            const char *v = tverdict[i];
            if (!strcmp(v, "ok")) counts[0]++;
            else if (!strcmp(v, "empty_noisy")) counts[1]++;
            else if (!strcmp(v, "candidate_construction_failed")) counts[2]++;
            else if (!strcmp(v, "shrink_unstable")) counts[3]++;
            else if (!strcmp(v, "final_unstable")) counts[4]++;
            else if (!strcmp(v, "helper_l2_cap_exceeded")) counts[5]++;
            else if (!strcmp(v, "aggregate_pressure_hit")) counts[7]++;
            else if (!strcmp(v, "aggregate_capacity")) counts[8]++;
            else counts[6]++;   /* confounded */
        }
        /* usable = a final measurement exists and minimality held:
         * verdict ok or confounded (spec §9 "usable targets") */
        int ok_n[MAX_TARGETS], nok = 0, usable = 0, within = 0;
        int nmin = 0, nmax = 0;
        for (int i = 0; i < targets; i++) {
            int u = final_n[i] > 0 &&
                    (!strcmp(tverdict[i], "ok") ||
                     !strcmp(tverdict[i], "confounded"));
            if (!u) continue;
            usable++;
            if (nmin == 0 || final_n[i] < nmin) nmin = final_n[i];
            if (final_n[i] > nmax) nmax = final_n[i];
            if (!strcmp(tverdict[i], "ok")) ok_n[nok++] = final_n[i];
        }
        int modal = -1;
        if (nok > 0) {
            int best_n = -1, best_cnt = 0;
            for (int i = 0; i < nok; i++) {
                int c = 0;
                for (int k = 0; k < nok; k++)
                    if (ok_n[k] == ok_n[i]) c++;
                if (c > best_cnt ||
                    (c == best_cnt && (best_n < 0 || ok_n[i] < best_n))) {
                    best_cnt = c; best_n = ok_n[i];
                }
            }
            modal = best_n;
        }
        for (int i = 0; i < targets; i++) {
            int u = final_n[i] > 0 &&
                    (!strcmp(tverdict[i], "ok") ||
                     !strcmp(tverdict[i], "confounded"));
            if (u && modal >= 0 &&
                final_n[i] >= modal - 1 && final_n[i] <= modal + 1)
                within++;
        }
        /* aggregate-pressure knee (first-K eviction) stats over the
         * aggregate_pressure_hit targets — the same modal rule as final_N. */
        int agg_modal = -1, agg_min = 0, agg_max = 0;
        if (counts[7] > 0) {
            int best_n = -1, best_cnt = 0;
            for (int i = 0; i < targets; i++) {
                if (strcmp(tverdict[i], "aggregate_pressure_hit")) continue;
                if (agg_min == 0 || agg_k[i] < agg_min) agg_min = agg_k[i];
                if (agg_k[i] > agg_max) agg_max = agg_k[i];
                int c = 0;
                for (int k = 0; k < targets; k++)
                    if (!strcmp(tverdict[k], "aggregate_pressure_hit") &&
                        agg_k[k] == agg_k[i]) c++;
                if (c > best_cnt ||
                    (c == best_cnt && (best_n < 0 || agg_k[i] < best_n))) {
                    best_cnt = c; best_n = agg_k[i];
                }
            }
            agg_modal = best_n;
        }
        const char *sv;
        if (counts[0] >= 8 && usable > 0 &&
            modal > (g_fcw_llc ? 0 : FCW_CONFOUND_N) && counts[5] == 0 &&
            100.0 * (double)within / (double)usable >= 70.0)
            sv = "ok";
        else if (counts[7] > 0 && counts[0] == 0)
            sv = "aggregate_pressure";
        else if (counts[8] > 0 && counts[0] == 0)
            sv = "aggregate_capacity";
        else if ((modal > 0 && modal <= FCW_CONFOUND_N && !g_fcw_llc) ||
                 counts[5] > 0)
            sv = "confounded";
        else if (counts[2] + counts[5] > targets / 2)
            sv = "candidate_construction_failed";
        else
            sv = "inconclusive";
        if (!strcmp(sv, "aggregate_pressure"))
            say("VERDICT %s: agg_knee_K modal=%d min=%d max=%d (%.1f/%.1f/%.1f "
                "MiB) aggregate_targets=%d total_targets=%d\n",
                sv, agg_modal, agg_min, agg_max,
                (double)agg_modal * LINE / (1024.0 * 1024.0),
                (double)agg_min * LINE / (1024.0 * 1024.0),
                (double)agg_max * LINE / (1024.0 * 1024.0),
                counts[7], targets);
        else if (!strcmp(sv, "aggregate_capacity"))
            say("VERDICT %s: capacity_targets=%d total_targets=%d\n",
                sv, counts[8], targets);
        else
            say("VERDICT %s: modal_N=%d ok_targets=%d total_targets=%d\n",
                sv, modal, counts[0], targets);
        pt("suite=cache_geom mode=sf_conflict_ways modal_N=%d ok_targets=%d "
           "total_targets=%d candidate_failed_targets=%d empty_noisy_targets=%d "
           "shrink_unstable_targets=%d final_unstable_targets=%d "
           "helper_l2_cap_targets=%d confounded_targets=%d "
           "aggregate_pressure_targets=%d aggregate_capacity_targets=%d "
           "agg_knee_K_modal=%d agg_knee_K_min=%d agg_knee_K_max=%d "
           "verdict=%s\n",
           modal, counts[0], targets, counts[2], counts[1], counts[3],
           counts[4], counts[5], counts[6], counts[7], counts[8], agg_modal,
           agg_min, agg_max, sv);
        FILE *csv_sum = csv_open(ctx, "sf_conflict_ways.csv");
        if (csv_sum) {
            fprintf(csv_sum, "modal_N,N_min,N_max,ok_targets,total_targets,"
                    "candidate_failed_targets,empty_noisy_targets,"
                    "shrink_unstable_targets,final_unstable_targets,verdict\n");
            fprintf(csv_sum, "%d,%d,%d,%d,%d,%d,%d,%d,%d,%s\n",
                    modal, nmin, nmax, counts[0], targets, counts[2],
                    counts[1], counts[3], counts[4], sv);
            fclose(csv_sum);
        }
    }

    if (csv_att) fclose(csv_att);
    if (csv_tgt) fclose(csv_tgt);

    /* ---- teardown ---------------------------------------------------------- */
    fcw_broadcast(W, nw, FCW_STOP);
    for (int w = 0; w < nw; w++) {
        pthread_join(th[w], NULL);
        G_SINK += W[w].sink;
        plat_cpu_prefetch_restore(cpus[w], helper_pf[w]);
        free(W[w].cand);
    }
    if (cha) plat_cha_close(cha);   /* restores the uncore AND unfreezes PMON */
    plat_cpu_prefetch_restore(holder_cpu, holder_pf);
    free(W);
    free(g_fcw_dirty_bits);
    g_fcw_dirty_bits = NULL;
    g_fcw_dirty_on = 0;
    plat_buf_free(&bp);
    plat_buf_free(&bt);
    say("(sink=%lu)\n", (unsigned long)G_SINK);
    return 0;
}

/* --------------------------------------------------------------- main ----- */

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "re_cache_geom_probe",
                              "SPR local cache/SF geometry re-tests: LLC ways, "
                              "local-SF apparent size, SF-vs-LLC shared capacity "
                              "(eviction-oracle conflict groups, no hash derivation)",
                              OPTS, &PRE);
    if (!ctx) return 1;
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");

    plat_page_t page;
    if      (!strcmp(g_page, "2M") || !strcmp(g_page, "2m")) page = PLAT_PAGE_2M;
    else if (!strcmp(g_page, "4K") || !strcmp(g_page, "4k")) page = PLAT_PAGE_4K;
    else if (!strcmp(g_page, "1G") || !strcmp(g_page, "1g")) page = PLAT_PAGE_1G;
    else { fprintf(stderr, "bad --page %s (4K, 2M or 1G)\n", g_page); return exp_finish(ctx) || 1; }

    int mode;
    if      (!strcmp(g_mode, "llc-ways"))         mode = 0;
    else if (!strcmp(g_mode, "sf-size"))          mode = 1;
    else if (!strcmp(g_mode, "sf-llc-matrix"))    mode = 2;
    else if (!strcmp(g_mode, "sf-conflict-ways")) mode = 3;
    else {
        fprintf(stderr, "bad --mode %s (llc-ways | sf-size | sf-llc-matrix | "
                "sf-conflict-ways)\n", g_mode);
        return exp_finish(ctx) || 1;
    }
    if (g_targets < 1 || g_targets > MAX_TARGETS || g_reps < 1 ||
        g_trials < 1 || g_trials > MAX_TRIALS) {
        fprintf(stderr, "bad --targets/--reps/--trials\n");
        return exp_finish(ctx) || 1;
    }

    plat_report_kv(ctx->rep, "mode", "%s", g_mode);
    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(ctx->rep, "node", g_node);
    plat_report_kv_int(ctx->rep, "targets", g_targets);
    plat_report_kv_int(ctx->rep, "reps", g_reps);

    if (ctx->dry_run) {
        say("[dry-run] re_cache_geom_probe suite=cache_geom mode=%s node=%d page=%s "
            "targets=%d reps=%d\n",
            g_mode, g_node, g_page, g_targets, g_reps);
        if (mode == 0)
            say("[dry-run] llc-ways: %d same-offset pool pages + %d target pages "
                "on node %d, probe cpu %d, greedy shrink x%d trials; would verify "
                "refs (hot/llc/cold), then shrink to the minimal eviction group\n",
                g_candidates, g_targets, g_node, g_cpu, g_trials);
        else if (mode == 3)
            say("[dry-run] sf-conflict-ways: page %s, %d pool lines, %d targets, "
                "candidate state %s, holder cpu %d, helpers %s\n"
                "[dry-run]   candidate orders: %slinear, "
                "stride_addr(1,2,3,5,7,11,13,17,31,63,127,255,511,1023,"
                "2047,4095,8191,16383), random_perm x3, "
                "pa_sorted, pa_highbit_bucketed\n"
                "[dry-run]   search: doubling ladder %d..%d per order\n"
                "%s"
                "[dry-run]   shrink: random halves -> remove-half -> quarters "
                "-> single-remove (1-minimal)\n"
                "[dry-run]   reps: initial=%d shrink=%d final=%d; thresholds: "
                "evict>=%d%% empty<=%d%%; out-dir=%s\n",
                g_page, g_pool_lines, g_targets, g_candidate_state, g_holder_cpu,
                g_helpers ? g_helpers : "(physical cores of --socket minus holder)",
                !strcmp(g_candidate_state, "llc") ? "same_2m_offset, " : "",
                !strcmp(g_candidate_state, "llc") ? 16
                    : (g_initial_max >= 1024 ? 1024 : 16),
                g_initial_max,
                g_large_initial_max_lines > 0
                ? g_aggregate_shrink
                  ? "[dry-run]   aggregate fallback after a failed 16K "
                    "search: uncapped stride ladder 16384..--large-initial-"
                    "max-lines, then chunk+shrink the hit group toward a "
                    "1-minimal set (verdict ok/confounded/aggregate_capacity)\n"
                  : "[dry-run]   aggregate fallback after a failed 16K search: "
                    "uncapped stride ladder 16384..--large-initial-max-lines "
                    "(no shrink, verdict aggregate_pressure_hit)\n"
                : "",
                g_initial_reps, g_shrink_reps, g_final_reps,
                g_evict_pct, g_empty_max_pct,
                ctx->out_dir ? ctx->out_dir : "(none)");
        else
            say("[dry-run] sf mode: %d pool pages, %d targets, conflict groups "
                "of %d members, holder cpu %d, helpers %s\n",
                g_pool, g_targets, g_group, g_holder_cpu,
                g_helpers ? g_helpers : "(physical cores of --socket minus holder)");
        return exp_finish(ctx) || 0;
    }

    int rc;
    if (mode == 0)
        rc = run_llc_ways(ctx, page, g_cpu, g_node, g_targets, g_candidates, g_reps, g_trials);
    else if (mode == 1)
        rc = run_sf_size(ctx, page, g_node, g_socket, g_holder_cpu, g_helpers,
                         g_targets, g_pool, g_group, g_reps, g_sweep);
    else if (mode == 2)
        rc = run_sf_llc_matrix(ctx, page, g_node, g_socket, g_holder_cpu, g_helpers,
                               g_targets, g_pool, g_group, g_reps);
    else
        rc = run_sf_conflict_ways(ctx, page, g_node, g_socket, g_holder_cpu,
                                  g_helpers, g_targets, g_pool_lines,
                                  g_initial_max);
    return exp_finish(ctx) || rc;
}
