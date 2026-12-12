/**
 * File: src/experiments/sf_evict_ack/sf_evict_ack_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md (v2, §3.2/§3.3).
 *
 *   THE QUESTION. When a host CHA evicts a snoop-filter entry for capacity it
 *   sends a back-invalidation to whoever held the line -- an H2D SnpInv when
 *   the holder is the CXL device. Does the request that CAUSED the eviction --
 *   the inserter -- wait for the answer?
 *
 *     H0 fire-and-forget  the inserter completes as if nothing was evicted.
 *     H1 waits, on the critical path   the inserter's latency carries a whole
 *                                      snoop round trip (hundreds of ns).
 *     H2 waits, off the critical path  the core sees nothing, but the CHA's
 *                                      TOR entry lives until the response lands.
 *
 *   THE SHAPE (v2). One (CHA, set) is filled to a chosen occupancy by HELPER
 *   cores that hold congruent lines and then do nothing, and ONE probe core
 *   then inserts the N+1'th line with a single timed load. That load is the
 *   inserter. X -- the line the device holds -- went into the set FIRST, so it
 *   is the oldest entry and the one an age-ordered replacement takes.
 *
 *   WHY IT IS NOT A WALK. v1 walked one core over millions of flushed lines
 *   and never evicted anything, four runs in a row. SF pressure is the LIVE
 *   private-cache footprint, not the count of lines streamed past: the entry
 *   for a line the core has already dropped is not what fills the set. And one
 *   core cannot do it either, because congruent lines share ONE 16-way L2 set
 *   and ~25 SF ways need more than 16 live lines. Hence the helper pool.
 *
 *   WHY THE ORACLE IS CLST. clst_mon filters H2D snoops to X's 64 bytes IN
 *   HARDWARE, so "X was evicted" is a per-line, per-segment observation rather
 *   than an inference from a counter that also counts everyone else's
 *   evictions. It is what lets a trial say WHICH of the fill and the insert
 *   killed X, which is the whole difference between a measurement and a story.
 *
 *   TWO DELIBERATE DEVIATIONS FROM THE SPEC, both recorded in the manifest:
 *
 *   1. --set-lo/--set-hi carry the set-index bit range as a HYPOTHESIS when
 *      the loaded map has none verified (spec §10 blind spot 9b: the range is
 *      measured on mnode2, inferred on mnode3). The ladder's own step is the
 *      check -- a pool scattered across sets cannot produce a step at all.
 *   2. The PMON snapshots are ~64 preads each, which is dead time. The
 *      midpoint pair (between the fill and the timed load) is therefore
 *      OPTIONAL, --mid-snap 0 turns it off, and the CLST oracle -- which costs
 *      one atomic load -- is what splits fill from insert in either case.
 *
 *   And one addition: gate A7. After the timed load, every helper re-reads the
 *   lines it was told to hold. A fill that did not stay resident is exactly the
 *   failure mode that produced v1's four nulls, and A7 turns it from a silent
 *   flat ladder into a per-trial number.
 */

#include <immintrin.h>
#include <inttypes.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coherence/cha_sieve.h"
#include "coherence/hold_pool.h"
#include "coherence/line_state.h"      /* ls_settle_us */
#include "device/clst_mon.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "exp.h"
#include "sfa_reduce.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define GIB          (1024ULL * 1024ULL * 1024ULL)
#define LINE         64ULL
#define MAX_LADDER   32
#define MAX_POOL     HOLD_POOL_MAX_LINES
#define MAX_HELPERS  HOLD_POOL_MAX_WORKERS
#define MASK48       ((1ULL << 48) - 1)

/* PMON slots. TOR_OCCUPANCY is counter-0 only on this part. */
enum { SLOT_TOR_OCC = 0, SLOT_TOR_INS, SLOT_SFEV, SLOT_REQ_RD, N_SLOTS };
#define UM_SF_EVICTION 0x07

enum { ROW_NONE = 0, ROW_DEV_E, ROW_DEV_M, N_ROWS };
static const char *const ROW_NAME[N_ROWS] = { "none", "dev_e", "dev_m" };

/* The project CFLAGS carry no -mcldemote. */
static inline void cl_demote(const volatile void *p)
{
    __asm__ __volatile__("cldemote (%0)" :: "r"(p) : "memory");
}

/* ------------------------------------------------------------ PRNG ------- */
static uint64_t g_rng;
static void     rng_seed(uint64_t s) { g_rng = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void)
{
    uint64_t z = (g_rng += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/* ---------------------------------------------------------- helpers ------ */

static int parse_int_list(const char *s, int *out, int max)
{
    char buf[256];
    int n = 0;
    if (!s) return 0;
    snprintf(buf, sizeof buf, "%s", s);
    for (char *t = strtok(buf, ","); t && n < max; t = strtok(NULL, ",")) {
        char *dash = strchr(t, '-');
        if (dash) {                       /* "33-40" */
            *dash = 0;
            int a = atoi(t), b = atoi(dash + 1);
            for (int v = a; v <= b && n < max; v++) out[n++] = v;
        } else {
            out[n++] = atoi(t);
        }
    }
    return n;
}

/* One line's latency bands on the CURRENTLY PINNED core: a back-to-back
 * re-read (hot), a load + CLDEMOTE + re-read (llc), and a CLFLUSH + read
 * (cold). The cut between hot and llc is what "the holder still has it"
 * means -- a back-invalidation can leave the line in EITHER the LLC or DRAM,
 * so the question is "did it leave the private caches", not "is it in DRAM". */
typedef struct { uint64_t hot, llc, cold, cut; int ok; } ruler_t;

static void ruler_measure(volatile uint64_t *p, ruler_t *R, int reps)
{
    uint64_t h[64], l[64], c[64];
    host_op_result_t r;
    volatile uint64_t sink = 0;
    if (reps > 64) reps = 64;
    for (int i = 0; i < reps; i++) {
        host_load_cacheable(p, &r); sink += r.value_observed;
        host_load_cacheable(p, &r); sink += r.value_observed;
        h[i] = host_tsc_to_ns(r.latency_ticks);
        host_load_cacheable(p, &r); sink += r.value_observed;
        cl_demote(p); _mm_mfence();
        host_load_cacheable(p, &r); sink += r.value_observed;
        l[i] = host_tsc_to_ns(r.latency_ticks);
        _mm_clflush((const void *)p); _mm_mfence();
        host_load_cacheable(p, &r); sink += r.value_observed;
        c[i] = host_tsc_to_ns(r.latency_ticks);
    }
    plat_dist_t d;
    plat_dist_u64(h, (size_t)reps, &d); R->hot  = (uint64_t)d.p50;
    plat_dist_u64(l, (size_t)reps, &d); R->llc  = (uint64_t)d.p50;
    plat_dist_u64(c, (size_t)reps, &d); R->cold = (uint64_t)d.p50;
    R->cut = (R->hot + R->llc) / 2;
    R->ok  = (R->llc > R->hot + 10 && R->llc < R->cold - 20);
    (void)sink;
}

/* ------------------------------------------------------------ main ------- */

typedef struct {
    const char *bdf;
    int         node;
    const char *map_in;
    int         set_lo, set_hi;
    long long   victim_index;
    int         pool_n;
    int         probe_cpu;
    int         holder_cpu;
    const char *helper_cpus;
    int         helper_n;
    int         l2_set_cap;
    const char *fill_ladder;
    const char *rows_s;
    int         trials;
    int         reps;
    int         settle_us;
    int         oracle_wait_us;
    int         idle_check_every;
    int         hammer_k;
    int         mid_snap;
    int         uncore_ratio;
    int         a7_cut_ns;
    long long   seed;
} cfg_t;

int main(int argc, char **argv)
{
    cfg_t cfg = {
        .bdf = PLAT_DEFAULT_BDF, .node = 1,
        .map_in = "log/addr_map/nail_mnode3_20260822_024042/addr_map.txt",
        .set_lo = 6, .set_hi = 16, .victim_index = 1024, .pool_n = 32,
        .probe_cpu = 36, .holder_cpu = 40, .helper_cpus = NULL, .helper_n = 6,
        .l2_set_cap = HOLD_POOL_L2_SET_CAP,
        .fill_ladder = "0,20,22,23,24,25,26,28",
        .rows_s = "none,dev_e,dev_m", .trials = 200, .reps = 3,
        .settle_us = 20, .oracle_wait_us = 200, .idle_check_every = 20,
        .hammer_k = 512, .mid_snap = 1, .uncore_ratio = 0x17, .a7_cut_ns = 0, .seed = 0x5FACC0DE,
    };
    const plat_opt_t opts[] = {
        { "bdf",              PLAT_OPT_STR, &cfg.bdf,              "device BDF" },
        { "node",             PLAT_OPT_INT, &cfg.node,             "NUMA node of the 1 GiB window (host DRAM, never the HDM node)" },
        { "map-in",           PLAT_OPT_STR, &cfg.map_in,           "addr_map.txt supplying the measured PA->CHA delta table" },
        { "set-lo",           PLAT_OPT_INT, &cfg.set_lo,           "set-index low bit (hypothesis when the map has none verified)" },
        { "set-hi",           PLAT_OPT_INT, &cfg.set_hi,           "set-index high bit" },
        { "victim-index",     PLAT_OPT_U64, &cfg.victim_index,     "X = line #N of the 1 GiB page" },
        { "pool-n",           PLAT_OPT_INT, &cfg.pool_n,           "congruent lines verified and kept (P + the H's)" },
        { "probe-cpu",        PLAT_OPT_INT, &cfg.probe_cpu,        "the inserter core -- this is what we time" },
        { "holder-cpu",       PLAT_OPT_INT, &cfg.holder_cpu,       "reserved for the core_* rows (round 1 does not use it)" },
        { "helper-cpus",      PLAT_OPT_STR, &cfg.helper_cpus,      "comma/range list of helper cpus (default: auto, --helper-n of them)" },
        { "helper-n",         PLAT_OPT_INT, &cfg.helper_n,         "how many helpers to auto-pick when --helper-cpus is absent" },
        { "l2-set-cap",       PLAT_OPT_INT, &cfg.l2_set_cap,       "max congruent lines one helper may hold (L2 is 16-way)" },
        { "fill-ladder",      PLAT_OPT_STR, &cfg.fill_ladder,      "comma list of fill sizes N" },
        { "rows",             PLAT_OPT_STR, &cfg.rows_s,           "comma list of none,dev_e,dev_m" },
        { "trials",           PLAT_OPT_INT, &cfg.trials,           "trials per row per N per rep" },
        { "reps",             PLAT_OPT_INT, &cfg.reps,             "repetitions of the whole matrix" },
        { "settle-us",        PLAT_OPT_INT, &cfg.settle_us,        "drain spin after the reset and after arming the holder, us" },
        { "oracle-wait-us",   PLAT_OPT_INT, &cfg.oracle_wait_us,   "CLST transport budget per segment, us (MEASURED: 20 leaks, >=100 does not)" },
        { "idle-check-every", PLAT_OPT_INT, &cfg.idle_check_every, "A3 idle check every N trials (0 = off)" },
        { "hammer-k",         PLAT_OPT_INT, &cfg.hammer_k,         "load+CLFLUSH iterations per PA->CHA measurement" },
        { "mid-snap",         PLAT_OPT_INT, &cfg.mid_snap,         "1 = also snapshot the CHA counters between fill and insert" },
        { "uncore-ratio",     PLAT_OPT_INT, &cfg.uncore_ratio,     "pin the uncore to this ratio x 100 MHz (0 = leave it alone); TOR occupancy is counted in UNCORE cycles, so an unpinned uncore makes it unconvertible to ns" },
        { "a7-cut-ns",        PLAT_OPT_INT, &cfg.a7_cut_ns,        "A7: a helper re-read at or above this counts the line lost (0 = the ruler cut)" },
        { "seed",             PLAT_OPT_U64, &cfg.seed,             "PRNG seed for the row order" },
        { NULL, 0, NULL, NULL }
    };

    const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1, .need_bar = 1,
                                 .bdf = NULL, .unfreeze_pmon = 1 };
    exp_ctx_t *ctx = exp_init(argc, argv, "sf_evict_ack_probe",
                              "is the SF back-invalidation on the inserter's "
                              "critical path (H0/H1/H2)",
                              opts, &PRE);
    if (!ctx) return 1;

    int rc_exit = 1;

    /* ---- validate ------------------------------------------------------- */
    int want[N_ROWS] = { 0, 0, 0 }, nrows = 0;
    {
        char buf[128]; snprintf(buf, sizeof buf, "%s", cfg.rows_s);
        for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
            if (!strcmp(t, "core_e") || !strcmp(t, "core_m")) {
                fprintf(stderr, "REFUSED: row '%s' is deferred (spec §3.5). Round 1 is "
                        "none + dev_e + dev_m, because only the device rows have a "
                        "per-trial oracle.\n", t);
                return exp_finish(ctx) ? 1 : 2;
            }
            int hit = -1;
            for (int r = 0; r < N_ROWS; r++) if (!strcmp(t, ROW_NAME[r])) hit = r;
            if (hit < 0) {
                fprintf(stderr, "REFUSED: unknown row '%s' (none|dev_e|dev_m)\n", t);
                return exp_finish(ctx) ? 1 : 2;
            }
            if (!want[hit]) { want[hit] = 1; nrows++; }
        }
    }
    if (!nrows) { fprintf(stderr, "REFUSED: --rows is empty\n"); return exp_finish(ctx) ? 1 : 2; }

    int ladder[MAX_LADDER];
    int nlad = parse_int_list(cfg.fill_ladder, ladder, MAX_LADDER);
    int max_fill = 0;
    for (int i = 0; i < nlad; i++) {
        if (ladder[i] < 0 || ladder[i] > MAX_POOL) {
            fprintf(stderr, "REFUSED: fill %d out of range 0..%d\n", ladder[i], MAX_POOL);
            return exp_finish(ctx) ? 1 : 2;
        }
        if (ladder[i] > max_fill) max_fill = ladder[i];
    }
    if (nlad < 1) { fprintf(stderr, "REFUSED: --fill-ladder is empty\n"); return exp_finish(ctx) ? 1 : 2; }
    if (cfg.pool_n < max_fill + 1 || cfg.pool_n > MAX_POOL) {
        fprintf(stderr, "REFUSED: --pool-n must be in [max(fill)+1, %d] = [%d, %d]; "
                "the pool is P plus the H's.\n", MAX_POOL, max_fill + 1, MAX_POOL);
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.trials < 1 || cfg.trials > 100000 || cfg.reps < 1 || cfg.reps > 64) {
        fprintf(stderr, "REFUSED: --trials 1..100000, --reps 1..64\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.set_lo < 6 || cfg.set_hi <= cfg.set_lo || cfg.set_hi > 29) {
        fprintf(stderr, "REFUSED: --set-lo/--set-hi must satisfy 6 <= lo < hi <= 29\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.l2_set_cap < 1 || cfg.l2_set_cap > HOLD_POOL_L2_SET_CAP) {
        fprintf(stderr, "REFUSED: --l2-set-cap must be 1..%d -- above that a helper "
                "evicts its own fill out of its 16-way L2.\n", HOLD_POOL_L2_SET_CAP);
        return exp_finish(ctx) ? 1 : 2;
    }

    const int sock = plat_cpu_pkg(cfg.probe_cpu);

    /* helper cpus: explicit, or the physical cores of the probe's package
     * minus the probe, the holder, the package's first cpu (which owns the
     * PMON MSR fds, so every snapshot IPI lands there) and its last (which
     * runs the CLST poll thread). */
    int hcpu[MAX_HELPERS], nhelp = 0;
    if (cfg.helper_cpus) {
        nhelp = parse_int_list(cfg.helper_cpus, hcpu, MAX_HELPERS);
    } else {
        int excl[4] = { cfg.probe_cpu, cfg.holder_cpu, plat_cpu_first_of_pkg(sock), -1 };
        int all[MAX_HELPERS];
        int nall = hold_pool_phys_cores(sock, excl, 3, all, MAX_HELPERS);
        if (nall > 1) nall--;                  /* keep the last for CLST     */
        for (int i = 0; i < nall && nhelp < cfg.helper_n; i++) hcpu[nhelp++] = all[i];
    }
    if (nhelp < 1) { fprintf(stderr, "REFUSED: no helper cpus\n"); return exp_finish(ctx) ? 1 : 2; }
    const int m3 = (nhelp * cfg.l2_set_cap >= max_fill);
    if (!m3) {
        fprintf(stderr, "REFUSED (M3): %d helpers x %d lines = %d < max fill %d. "
                "Pass more --helper-cpus or shorten --fill-ladder.\n",
                nhelp, cfg.l2_set_cap, nhelp * cfg.l2_set_cap, max_fill);
        return exp_finish(ctx) ? 1 : 2;
    }
    for (int i = 0; i < nhelp; i++) {
        if (hcpu[i] == cfg.probe_cpu) {
            fprintf(stderr, "REFUSED: helper cpu %d is the probe cpu\n", hcpu[i]);
            return exp_finish(ctx) ? 1 : 2;
        }
        if (plat_cpu_pkg(hcpu[i]) != sock) {
            fprintf(stderr, "REFUSED: helper cpu %d is not on socket %d\n", hcpu[i], sock);
            return exp_finish(ctx) ? 1 : 2;
        }
    }

    {
        char b[256]; int o = 0;
        for (int i = 0; i < nhelp; i++)
            o += snprintf(b + o, sizeof b - (size_t)o, "%s%d", i ? "," : "", hcpu[i]);
        plat_report_kv(ctx->rep, "helper_cpus_resolved", "%s", b);
    }
    plat_report_kv_int(ctx->rep, "helpers", nhelp);
    plat_report_kv_int(ctx->rep, "max_fill", max_fill);
    plat_report_kv(ctx->rep, "csv_schema", "%s",
                   "rep,row,fill_n,trial,evicted_by,clst_h2d_fill,clst_h2d_ins,"
                   "n_evict_fill,n_evict_ins,lat_ins_ns,fill_cold,fill_worst_ns,"
                   "tor_ins_ia,tor_occ_ia,gate_flags");
    plat_report_kv(ctx->rep, "set_index_rule", "PA[%d:%d] (hypothesis; the "
                   "ladder's own step is the check)", cfg.set_hi, cfg.set_lo);
    plat_report_say(ctx->rep,
        "sf_evict_ack v2: node %d, rows %s, ladder %s, %d trial(s) x %d rep(s), "
        "probe cpu %d, %d helpers, pool %d\n",
        cfg.node, cfg.rows_s, cfg.fill_ladder, cfg.trials, cfg.reps,
        cfg.probe_cpu, nhelp, cfg.pool_n);

    if (ctx->dry_run) {
        plat_report_say(ctx->rep, "dry run: no allocation, no device, no fill.\n");
        return exp_finish(ctx) ? 1 : 0;
    }

    /* ---- hygiene -------------------------------------------------------- */
    int hdm_node = -1;
    if (hdm_discover(&hdm_node) == 0 && hdm_node == cfg.node) {
        fprintf(stderr, "REFUSED: --node %d is the HDM node; every line here is "
                "host DRAM and this probe never sets target_hdm.\n", cfg.node);
        return exp_finish(ctx) ? 1 : 2;
    }
    plat_report_kv_int(ctx->rep, "msr_1a4_before_run",
                       plat_cpu_prefetch_read(cfg.probe_cpu));
    plat_cpu_prefetch_off(cfg.probe_cpu);
    plat_cpu_pin_and_ramp(cfg.probe_cpu);
    rng_seed((uint64_t)cfg.seed);

    /* ---- the 1 GiB window ---------------------------------------------- */
    plat_buf_t buf;
    if (plat_buf_alloc(&buf, GIB, cfg.node, PLAT_PAGE_1G) != 0) {
        fprintf(stderr, "REFUSED: no 1 GiB hugetlb page on node %d.\n", cfg.node);
        return exp_finish(ctx) ? 1 : 2;
    }
    char *base = (char *)buf.base;
    const uint64_t pa0 = buf.chunks[0].phys;

    /* ---- the address map ------------------------------------------------ */
    plat_addr_map_t M;
    plat_addr_map_init(&M);
    if (plat_addr_map_load(&M, cfg.map_in) != 0) {
        fprintf(stderr, "REFUSED: --map-in %s could not be read.\n", cfg.map_in);
        goto out_buf;
    }
    /* The delta table is a machine constant; base_cha is per 1 GiB page. Move
     * the map onto THIS window and re-measure its base. */
    M.base_pa  = pa0;
    M.base_cha = -1;
    M.set_lo   = cfg.set_lo;
    M.set_hi   = cfg.set_hi;

    plat_cha_t *cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!cha) { fprintf(stderr, "plat_cha_open failed\n"); goto out_buf; }
    const plat_cha_evt_t EVTS[N_SLOTS] = {
        { "tor_occ_ia", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_IA,
          (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
        { "tor_ins_ia", CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
          (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
        { "sf_evict",   CHA_EV_SF_EVICTION,   UM_SF_EVICTION, 0 },
        { "req_rd",     CHA_EV_REQUESTS,      REQUESTS_PMON_UMASK_READS, 0 },
    };
    if (plat_cha_program(cha, EVTS, N_SLOTS) < 0) {
        fprintf(stderr, "plat_cha_program failed\n"); goto out_cha;
    }
    /* TOR_OCCUPANCY is counted in UNCORE cycles. Leaving the uncore free to
     * drift makes the H2 witness -- "the CHA's TOR entry lives longer" -- a
     * number with no unit, so pin it and record the ratio.
     * plat_cha_close() restores it. */
    if (cfg.uncore_ratio > 0) plat_cha_uncore_pin(cha, (uint64_t)cfg.uncore_ratio);
    plat_report_kv_int(ctx->rep, "uncore_ratio_pinned", cfg.uncore_ratio);
    plat_report_kv_dbl(ctx->rep, "uncore_ghz",
                       cfg.uncore_ratio > 0 ? cfg.uncore_ratio * 0.1 : 0.0);

    /* Touch the window so it is present, then LET IT DRAIN. One store per
     * 2 MiB is enough for any page size the allocator can hand back, and it
     * is deliberately not one store per line: dirtying 16 M lines leaves the
     * LLC writing back for milliseconds afterwards, and a hammer that runs
     * inside that drain reads two slices at 574 vs 522 instead of 513 vs 1.
     * That is a real refusal this probe hit on 2026-08-22. */
    for (uint64_t off = 0; off < GIB; off += 2ULL * 1024 * 1024)
        *(volatile uint64_t *)(base + off) = off;
    _mm_mfence();
    ls_settle_us(5000);

    /* M1: base_cha, then X, both by hammer -------------------------------- */
    uint64_t hb = 0, hs = 0;
    int base_cha = -1;
    /* Three attempts, because the clarity gate is a RATIO and ambient uncore
     * traffic can spoil one window without the address being ambiguous. */
    for (int a = 0; a < 3 && base_cha < 0; a++) {
        base_cha = cha_sieve_hammer(cha, sock, SLOT_REQ_RD, cfg.probe_cpu,
                                    (volatile uint64_t *)base, cfg.hammer_k, &hb, &hs);
        if (base_cha < 0) ls_settle_us(5000);
    }
    if (base_cha < 0) {
        fprintf(stderr, "REFUSED (M1): the hammer could not localize line 0 of the "
                "window (best %llu, second %llu). Prefetchers on, or the machine "
                "is busy.\n", (unsigned long long)hb, (unsigned long long)hs);
        goto out_cha;
    }
    M.base_cha = base_cha;

    const uint64_t vid  = (uint64_t)cfg.victim_index;
    const uint64_t pa_x = pa0 + vid * LINE;
    volatile uint64_t *X = (volatile uint64_t *)(base + (size_t)vid * LINE);
    uint64_t xb = 0, xs = 0;
    int cha_x = -1;
    for (int a = 0; a < 3 && cha_x < 0; a++) {
        cha_x = cha_sieve_hammer(cha, sock, SLOT_REQ_RD, -1, X, cfg.hammer_k, &xb, &xs);
        if (cha_x < 0) ls_settle_us(5000);
    }
    const int cha_pred = plat_addr_cha_of(&M, pa_x);
    const uint32_t set_x = plat_addr_set_of(&M, pa_x);
    const int m1 = (cha_x >= 0 && cha_x == cha_pred);

    plat_report_kv(ctx->rep, "base_pa", "0x%llx", (unsigned long long)pa0);
    plat_report_kv_int(ctx->rep, "base_cha", base_cha);
    plat_report_kv(ctx->rep, "pa_X", "0x%llx", (unsigned long long)pa_x);
    plat_report_kv_int(ctx->rep, "cha_X", cha_x);
    plat_report_kv_int(ctx->rep, "set_X", (long long)set_x);
    plat_report_say(ctx->rep,
        "window pa 0x%llx base_cha %d ; X id %llu pa 0x%llx -> CHA S%dC%d "
        "(model said %d, best %llu second %llu) set %u\n",
        (unsigned long long)pa0, base_cha, (unsigned long long)vid,
        (unsigned long long)pa_x, sock, cha_x, cha_pred,
        (unsigned long long)xb, (unsigned long long)xs, set_x);
    if (!m1) {
        fprintf(stderr, "REFUSED (M1): hammer says cha %d, the map says %d. The "
                "delta table in %s does not describe this machine or this SNC "
                "setting.\n", cha_x, cha_pred, cfg.map_in);
        goto out_cha;
    }

    /* ---- pool: enumerate, then re-measure every line (M2) --------------- */
    volatile uint64_t *pool[MAX_POOL];
    uint64_t pool_id[MAX_POOL];
    int npool = cha_sieve_enumerate(&M, base, GIB, set_x, cha_x,
                                    cfg.set_lo, cfg.set_hi, vid,
                                    pool, pool_id, cfg.pool_n);
    if (npool < cfg.pool_n) {
        fprintf(stderr, "REFUSED: only %d congruent lines in the window, need %d\n",
                npool, cfg.pool_n);
        goto out_cha;
    }
    FILE *pv = plat_report_raw(ctx->rep, "pool_verify.csv");
    if (pv) fprintf(pv, "id,pa,cha_pred,cha_meas,best,second\n");
    int nok = cha_sieve_verify(cha, sock, SLOT_REQ_RD, -1, pool, pool_id,
                               npool, cfg.hammer_k, cha_x, pa0, &M, pv);
    const int m2 = (nok == npool);
    plat_report_kv_int(ctx->rep, "pool_n", npool);
    plat_report_kv_int(ctx->rep, "pool_verify_ok", nok);
    plat_report_kv_bool(ctx->rep, "m2_pool_verified", m2);
    plat_report_say(ctx->rep, "pool: %d congruent lines, %d/%d re-measured to cha %d\n",
                    npool, nok, npool, cha_x);
    if (!m2) {
        fprintf(stderr, "REFUSED (M2): %d of %d pool lines did not hammer to cha %d. "
                "The model may enumerate, it may not conclude.\n", npool - nok, npool, cha_x);
        goto out_cha;
    }
    {
        char p[512];
        snprintf(p, sizeof p, "%s/raw/addr_map.txt", ctx->out_dir ? ctx->out_dir : ".");
        if (ctx->out_dir) plat_addr_map_save(&M, p);
    }

    /* P is the probe line, the H's are the fill. */
    volatile uint64_t *P = pool[0];
    volatile uint64_t *const *H = &pool[1];
    const int nH = npool - 1;

    /* ---- the latency ruler on the probe core ---------------------------- */
    ruler_t R;
    ruler_measure(P, &R, 21);
    plat_report_kv_int(ctx->rep, "ruler_hot_ns",  (long long)R.hot);
    plat_report_kv_int(ctx->rep, "ruler_llc_ns",  (long long)R.llc);
    plat_report_kv_int(ctx->rep, "ruler_cold_ns", (long long)R.cold);
    plat_report_kv_int(ctx->rep, "ruler_cut_ns",  (long long)R.cut);
    plat_report_say(ctx->rep, "ruler on P: hot %llu llc %llu cold %llu -> cut %llu ns (%s)\n",
                    (unsigned long long)R.hot, (unsigned long long)R.llc,
                    (unsigned long long)R.cold, (unsigned long long)R.cut,
                    R.ok ? "bands ordered" : "BANDS NOT ORDERED");
    const uint64_t cold_cut = cfg.a7_cut_ns > 0 ? (uint64_t)cfg.a7_cut_ns
                            : (R.ok ? R.cut : 40);

    /* ---- CLST first, so its poll thread inherits a harmless affinity ---- */
    tgen_handle_t tg; memset(&tg, 0, sizeof tg);
    int have_tg = 0;
    clst_mon_t *mon = NULL;
    FILE *beats = plat_report_raw(ctx->rep, "clst_beats.log");
    {
        int hk = plat_cpu_first_of_pkg(sock);
        int all[MAX_HELPERS];
        int nall = hold_pool_phys_cores(sock, NULL, 0, all, MAX_HELPERS);
        if (nall > 0) hk = all[nall - 1];          /* the core kept idle above */
        plat_cpu_pin(hk);
        plat_report_kv_int(ctx->rep, "clst_poll_cpu", hk);
        if (tgen_open(&tg, cfg.bdf) != 0) {
            fprintf(stderr, "tgen_open failed -- is the BAR armed "
                    "(setpci -s %s COMMAND=0x006)?\n", cfg.bdf);
            plat_cpu_pin(cfg.probe_cpu);
            goto out_cha;
        }
        have_tg = 1;
        clst_mon_cfg_t mc = { .bdf = cfg.bdf, .filter_addr = pa_x,
                              .filter_size = LINE, .filter_noise = 1,
                              .beat_log = beats };
        mon = clst_mon_start(&mc);
        plat_cpu_pin(cfg.probe_cpu);
        if (!mon) { fprintf(stderr, "clst_mon_start failed\n"); goto out_tg; }
    }

    /* ---- the helper pool ------------------------------------------------ */
    if (hold_pool_spawn(hcpu, nhelp, max_fill, 1) != 0) goto out_mon;
    hold_pool_publish(H, nH);
    for (int w = 0; w < hold_pool_nworkers(); w++)
        if (!hold_pool_pin_ok(w))
            plat_report_say(ctx->rep, "[warn] helper cpu %d did not pin/ramp\n",
                            hold_pool_cpu_at(w));
    plat_report_kv_int(ctx->rep, "gate_flags_startup", sfa_startup_flags(m1, m2, m3));

    /* ---- the reference miss, for gate A1 -------------------------------- */
    plat_cpu_pin(cfg.probe_cpu);
    uint64_t ref[64];
    for (int i = 0; i < 64; i++) {
        host_op_result_t r;
        _mm_clflush((const void *)P); _mm_mfence();
        ls_settle_us(2);
        host_load_cacheable(P, &r);
        ref[i] = host_tsc_to_ns(r.latency_ticks);
    }
    plat_dist_t rd;
    plat_dist_u64(ref, 64, &rd);
    const double lat_miss_ref = rd.p50;
    const double a1_floor = 0.8 * lat_miss_ref;
    plat_report_kv_dbl(ctx->rep, "lat_miss_ref_ns", lat_miss_ref);
    plat_report_say(ctx->rep, "reference cold miss on P: median %.0f ns "
                    "(A1 floor %.0f ns)\n", lat_miss_ref, a1_floor);

    plat_report_csv_header(ctx->rep,
        "rep,row,fill_n,trial,evicted_by,clst_h2d_fill,clst_h2d_ins,"
        "n_evict_fill,n_evict_ins,lat_ins_ns,fill_cold,fill_worst_ns,"
        "tor_ins_ia,tor_occ_ia,gate_flags");

    /* ---- the matrix ----------------------------------------------------- */
    long n_done = 0, n_dropped = 0, n_bad = 0, n_a7 = 0, n_a3 = 0;
    int no_rows = nrows;
    uint64_t sfev_a[PLAT_CHA_MAX], sfev_m[PLAT_CHA_MAX], sfev_b[PLAT_CHA_MAX];
    uint64_t tori_a[PLAT_CHA_MAX], tori_b[PLAT_CHA_MAX];
    uint64_t toro_a[PLAT_CHA_MAX], toro_b[PLAT_CHA_MAX];

    /* ROWS INTERLEAVE AT THE TRIAL LEVEL, not at the row level.
     *
     * d_ack is a difference of medians between two populations, and the box
     * drifts: a smoke run with the rows in blocks put `none` 19 ns below
     * `dev_e` at every N >= 25 AND at no N below it, which reads exactly like
     * a mechanism and was in fact the two blocks sitting at different points
     * of the machine's own drift. Interleaving makes the two populations
     * contemporaneous, so any drift is common-mode and cancels in the
     * difference. */
    for (int rep = 0; rep < cfg.reps; rep++) {
        for (int li = 0; li < nlad; li++) {
            const int N = ladder[li];
            for (int t = 0; t < cfg.trials; t++) {
                int ord[N_ROWS], no = 0;
                for (int r = 0; r < N_ROWS; r++) if (want[r]) ord[no++] = r;
                for (int i = no - 1; i > 0; i--) {
                    int j = (int)(rng_next() % (uint64_t)(i + 1));
                    int tmp = ord[i]; ord[i] = ord[j]; ord[j] = tmp;
                }
                for (int oi = 0; oi < no; oi++) {
                    const int r = ord[oi];
                    {
                    host_op_result_t res;
                    tgen_status_t st;

                    /* 1. reset -- every line of the set starts invalid */
                    _mm_clflush((const void *)X);
                    for (int k = 0; k < npool; k++) _mm_clflush((const void *)pool[k]);
                    _mm_mfence();
                    ls_settle_us((unsigned)cfg.settle_us);

                    /* A3: with nothing armed and nothing held, the oracle must
                     * be still. A moving oracle here means another tenant.
                     *
                     * The baseline is taken one FULL transport window after the
                     * reset, not immediately: the reset's own CLFLUSH of X
                     * invalidates the device's copy and therefore generates the
                     * H2D snoop this gate would otherwise report as a tenant. */
                    int a3 = 1;
                    if (cfg.idle_check_every > 0 && (t % cfg.idle_check_every) == 0) {
                        ls_settle_us((unsigned)cfg.oracle_wait_us * 4);
                        uint64_t q0 = clst_mon_snoops(mon);
                        ls_settle_us(1000);
                        a3 = (clst_mon_snoops(mon) == q0);
                        if (!a3) { n_a3++;
                            plat_report_say(ctx->rep, "[warn A3] oracle moved while idle "
                                            "(rep %d %s N=%d trial %d)\n", rep, ROW_NAME[r], N, t); }
                    }

                    /* 2. arm the holder -- X goes into the set FIRST, so it is
                     *    the oldest entry the replacement can pick. */
                    if (r == ROW_DEV_E &&
                        tgen_run_read(&tg, pa_x, 1, (uint32_t)LINE,
                                      TGEN_HINT_RD_OWNED, 0, &st) != 0) {
                        fprintf(stderr, "tgen RD_OWNED failed\n"); goto done;
                    }
                    if (r == ROW_DEV_M &&
                        tgen_run_write(&tg, pa_x, 0xD1D1D1D1D1D1D1D1ULL, 0, 1,
                                       (uint32_t)LINE, TGEN_HINT_WR_OWNED, 0, &st) != 0) {
                        fprintf(stderr, "tgen WR_OWNED failed\n"); goto done;
                    }
                    if (r != ROW_NONE) tgen_check_ready(&tg);
                    ls_settle_us((unsigned)cfg.settle_us);

                    /* 3. open the window */
                    plat_cha_shutter(cha, 0);
                    plat_cha_snap_slot(cha, sock, SLOT_SFEV,    sfev_a);
                    plat_cha_snap_slot(cha, sock, SLOT_TOR_INS, tori_a);
                    plat_cha_snap_slot(cha, sock, SLOT_TOR_OCC, toro_a);
                    const uint64_t o0 = clst_mon_snoops(mon);

                    /* 4. fill: the helpers take N congruent lines and stop.
                     *    The self-witness is checked, not assumed: a pool that
                     *    holds nothing produces a flat ladder that reads like a
                     *    real negative result. */
                    hold_pool_hold(N);
                    const int issued = hold_pool_loads_issued();
                    if (issued != N) {
                        fprintf(stderr, "REFUSED: helpers issued %d loads for a "
                                "fill of %d. The pool is not holding what it was "
                                "told to; every number after this line would be "
                                "meaningless.\n", issued, N);
                        goto done;
                    }

                    /* 5. midpoint */
                    ls_settle_us((unsigned)cfg.oracle_wait_us);
                    const uint64_t o1 = clst_mon_snoops(mon);
                    if (cfg.mid_snap) plat_cha_snap_slot(cha, sock, SLOT_SFEV, sfev_m);

                    /* 6. THE MEASUREMENT: one load of P by the probe core.
                     *    P is the (N+1)'th line of the set, so this load is
                     *    the inserter that forces the eviction. */
                    plat_cpu_pin(cfg.probe_cpu);
                    _mm_lfence();
                    host_load_cacheable(P, &res);
                    _mm_lfence();
                    const double lat = (double)host_tsc_to_ns(res.latency_ticks);

                    /* 7. close the window */
                    ls_settle_us((unsigned)cfg.oracle_wait_us);
                    const uint64_t o2 = clst_mon_snoops(mon);
                    plat_cha_snap_slot(cha, sock, SLOT_SFEV,    sfev_b);
                    plat_cha_snap_slot(cha, sock, SLOT_TOR_INS, tori_b);
                    plat_cha_snap_slot(cha, sock, SLOT_TOR_OCC, toro_b);
                    plat_cha_shutter(cha, 1);

                    /* 8. A7: was the fill still there? Re-reading refreshes the
                     *    helpers' lines, so this can only run AFTER the load it
                     *    is vouching for. */
                    uint64_t worst = 0;
                    const int fill_cold = hold_pool_check(N, cold_cut, &worst);

                    /* 9. reduce */
                    const long cf = (long)(o1 - o0), ci = (long)(o2 - o1);
                    sfa_ev_t ev = (r == ROW_NONE) ? SFA_EV_NA : sfa_classify(cf, ci);
                    const long ne_fill = cfg.mid_snap
                        ? (long)(((sfev_m[cha_x] & MASK48) - (sfev_a[cha_x] & MASK48)) & MASK48) : -1;
                    const long ne_ins = cfg.mid_snap
                        ? (long)(((sfev_b[cha_x] & MASK48) - (sfev_m[cha_x] & MASK48)) & MASK48)
                        : (long)(((sfev_b[cha_x] & MASK48) - (sfev_a[cha_x] & MASK48)) & MASK48);
                    const long tor_ins = (long)(((tori_b[cha_x] & MASK48) - (tori_a[cha_x] & MASK48)) & MASK48);
                    const long tor_occ = (long)(((toro_b[cha_x] & MASK48) - (toro_a[cha_x] & MASK48)) & MASK48);

                    const int a1 = (lat >= a1_floor);
                    const int a2 = (r == ROW_NONE) ? (cf == 0 && ci == 0)
                                                   : (ev != SFA_EV_BAD);
                    const int a6 = (lat < 2000.0);
                    const int a7 = (fill_cold == 0);
                    if (!a6) n_dropped++;
                    if (!a2) n_bad++;
                    if (!a7) n_a7++;
                    const int gates = sfa_gate_flags(a1, a2, a3, a6, a7);

                    plat_report_csv_row(ctx->rep,
                        "%d,%s,%d,%d,%s,%ld,%ld,%ld,%ld,%.1f,%d,%llu,%ld,%ld,%d",
                        rep, ROW_NAME[r], N, t, sfa_ev_name(ev), cf, ci,
                        ne_fill, ne_ins, lat, fill_cold,
                        (unsigned long long)worst, tor_ins, tor_occ, gates);
                    n_done++;
                    }
                }
            }
            plat_report_say(ctx->rep, "rep %d N=%-3d done (%d trials x %d rows)\n",
                            rep, N, cfg.trials, no_rows);
        }
    }

done:
    plat_report_say(ctx->rep,
        "trials %ld ; A6 outliers %ld ; A2 bad-oracle %ld ; A7 fill-not-resident %ld ; "
        "A3 noisy %ld\n", n_done, n_dropped, n_bad, n_a7, n_a3);
    plat_report_kv_int(ctx->rep, "trials_done",   n_done);
    plat_report_kv_int(ctx->rep, "n_dropped_a6",  n_dropped);
    plat_report_kv_int(ctx->rep, "n_bad_a2",      n_bad);
    plat_report_kv_int(ctx->rep, "n_fill_cold_a7", n_a7);
    plat_report_kv_int(ctx->rep, "n_noisy_a3",    n_a3);
    rc_exit = 0;
    hold_pool_stop();
out_mon:
    if (mon) clst_mon_stop(mon);
out_tg:
    if (have_tg) tgen_close(&tg);
out_cha:
    plat_cha_shutter(cha, 1);
    plat_cha_close(cha);
out_buf:
    plat_buf_free(&buf);
    return exp_finish(ctx) ? 1 : (rc_exit ? 2 : 0);
}
