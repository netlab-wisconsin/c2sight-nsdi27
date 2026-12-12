/**
 * File: src/re/re_rsf_xstruct_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   DOES THE REMOTE SNOOP FILTER SHARE A STRUCTURE WITH THE LLC OR THE HitMe
 *   CACHE? — the cross-structure tests of the paper re-test plan
 *   (doc/writing/appendix/bg_spr_coherence/re_tests/PLAN.md, section 9).
 *
 *   It is already settled that the Remote SF does NOT share a visible
 *   capacity pool with the LOCAL SF (re_rsf_share_probe). Two cross-structure
 *   questions remain, both answered by capacity/eviction interference — never
 *   by claiming to see a physical array:
 *
 *   --mode rsf-vs-llc    S1 creates LLC victims (load + cldemote, so their
 *                        only copies are LLC lines); an S0 fill of HDM
 *                        applies Remote-SF pressure; then the LLC victims are
 *                        re-read on S1. If they leave the LLC latency band
 *                        ONLY under the HDM fill, the RSF shares visible
 *                        capacity with the LLC; if the DRAM controls move
 *                        them too, it is generic traffic / LLC aggregate
 *                        pressure and the run is inconclusive by design.
 *
 *   --mode rsf-vs-hitme  S1-home host-DRAM lines are warmed into the HitMe
 *                        cache with the proven warm_e_fwd build (home store M
 *                        -> S0 load via cross-socket forward [allocates] ->
 *                        S0 silent evict [entry survives]; see
 *                        hitme_warm_cold_probe). After the S0 fill, the probe
 *                        reads count HITME_HIT / HITME_LOOKUP / DIR_LOOKUP
 *                        per op on socket 1. A hit-rate collapse ONLY under
 *                        the HDM fill means the RSF shares visible capacity
 *                        with HitMe.
 *
 *   EVERY ARM CARRIES ITS CONTROLS, and the plan's verdict rule is enforced
 *   by the analyzer: a run without the DRAM same-traffic controls is
 *   INCONCLUSIVE, not "separate".
 *
 *   HOLDERS. The S1 LLC victims and the S0 HDM victims each live on a
 *   dedicated pinned+ramped SPINNING holder thread (an idle core sheds
 *   clean lines within a few ms, and the fill takes far
 *   longer; an un-ramped holder answers snoops at DRAM class).
 *
 *   PMON discipline (rsf-vs-hitme): the shutter is open ONLY over the probe
 *   reads, exactly like re_rsf_probe --step0. Construction (warm build, S0
 *   silent evict), the HDM fill AND the RSF-pressure witness re-reads all run
 *   frozen — every one of those is a remote-socket request that would
 *   otherwise land in the HITME_LOOKUP window.
 *
 *   Usage:
 *     sudo bin/re_rsf_xstruct_probe --mode rsf-vs-llc \
 *          --fill-node 2 --s1-cpu 33 --s0-vic-cpu 4 --s0-fill-cpu 5 \
 *          [--out-dir DIR]   # re-run with --fill-node <s1-dram> / <s0-dram>
 *     sudo bin/re_rsf_xstruct_probe --mode rsf-vs-hitme \
 *          --fill-node 2 --home-cpu 33 --req-cpu 4 --fill-cpu 5 \
 *          [--out-dir DIR]
 */
#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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
#include "device/hdm_discover.h"

#define LINE 64u
#define PAGE 4096u
#define MAXVIC 64

/* ------------------------------------------------------- reporting glue --- */

static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;
static char           G_CSV_DIR[1024];
static volatile uint64_t G_SINK = 0;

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

static void pt(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    say("PT %s\n", buf);
}

static FILE *csv_open(const char *name)
{
    char dir[1088], path[1248];
    snprintf(dir, sizeof dir, "%s/csv", G_CSV_DIR);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) fprintf(stderr, "[re_rsf_xstruct] csv open failed: %s\n", path);
    return f;
}

static inline void cl_demote(const volatile void *p)
{
    __asm__ __volatile__("cldemote (%0)" :: "r"(p) : "memory");
}

/* -------------------------------------------------------------- holder ---- */

/* A pinned+ramped SPINNING holder thread with a command protocol (the
 * sf_rsf_share_probe holder, with one extra command: SEED_LLC for the
 * load+cldemote victims). */
typedef enum { XC_SEED = 1, XC_SEED_LLC, XC_MEASURE, XC_REFS, XC_STOP } xcmd_t;

typedef struct {
    volatile int cmd, seq, ack;
    int cpu, nvic;
    volatile uint64_t *vic[MAXVIC];
    uint64_t lat[MAXVIC];
    uint64_t hot, llc, cold;       /* ns, from XC_REFS (llc only in llc mode) */
    uint64_t floor_ticks;
    volatile uint64_t sink;
} xholder_t;

static void *xholder_main(void *arg)
{
    xholder_t *H = (xholder_t *)arg;
    host_op_result_t r;
    H->floor_ticks = plat_cpu_pin_and_ramp(H->cpu);
    int last = 0;
    for (;;) {
        while (H->seq == last)
            for (int i = 0; i < 256; i++) _mm_pause();
        last = H->seq;
        switch ((xcmd_t)H->cmd) {
        case XC_SEED:
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r); H->sink += r.value_observed;
            }
            _mm_mfence();
            break;
        case XC_SEED_LLC:              /* load + cldemote: LLC-only copies */
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r);
                cl_demote(H->vic[i]);
                H->sink += r.value_observed;
            }
            _mm_mfence();
            break;
        case XC_MEASURE:
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r);
                H->lat[i] = r.latency_ticks; H->sink += r.value_observed;
            }
            break;
        case XC_REFS: {
            uint64_t th[MAXVIC], tl[MAXVIC], tc[MAXVIC];
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r);
                host_load_cacheable(H->vic[i], &r);
                th[i] = r.latency_ticks; H->sink += r.value_observed;
            }
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r);
                cl_demote(H->vic[i]);
                _mm_mfence();
                host_load_cacheable(H->vic[i], &r);
                tl[i] = r.latency_ticks; H->sink += r.value_observed;
            }
            for (int i = 0; i < H->nvic; i++) {
                _mm_clflush((const void *)H->vic[i]); _mm_mfence();
                host_load_cacheable(H->vic[i], &r);
                tc[i] = r.latency_ticks; H->sink += r.value_observed;
            }
            plat_dist_t d;
            plat_dist_u64(th, (size_t)H->nvic, &d); H->hot  = host_tsc_to_ns((uint64_t)d.p50);
            plat_dist_u64(tl, (size_t)H->nvic, &d); H->llc  = host_tsc_to_ns((uint64_t)d.p50);
            plat_dist_u64(tc, (size_t)H->nvic, &d); H->cold = host_tsc_to_ns((uint64_t)d.p50);
            break;
        }
        case XC_STOP:
            __sync_synchronize();
            H->ack = last;
            return NULL;
        }
        __sync_synchronize();
        H->ack = last;
    }
}

static void xcmd(xholder_t *H, xcmd_t c)
{
    H->cmd = (int)c;
    __sync_synchronize();
    H->seq++;
    while (H->ack != H->seq) _mm_pause();
    __sync_synchronize();
}

/* ------------------------------------------------------------ options ----- */

static const char *g_mode       = "rsf-vs-llc";
static int         g_fill_node  = -1;    /* -1 => HDM auto                    */
static int         g_s1_cpu     = 33;    /* llc-victim holder / hitme home    */
static int         g_s0_vic_cpu = 4;     /* HDM victim holder / hitme req     */
static int         g_s0_fill_cpu= 5;
static int         g_s0_wit_cpu = 6;     /* dedicated spinning holder for the
                                            HDM victims (never the timed core) */
static int         g_s1_node    = -1;    /* -1 => node of --s1-cpu            */
static int         g_s0_node    = -1;    /* -1 => HDM auto (the rsf victims)  */
static int         g_victims    = 64;
static int         g_reps       = 3;
static long long   g_max_lines  = 786432;
static long long   g_s0_slow    = 400;   /* rsf-victim refetch threshold      */
static const char *g_page_s     = "2M";
static const char *g_label      = "run";
static const char *g_sweep_s    = NULL;

static const plat_opt_t OPTS[] = {
    { "mode",         PLAT_OPT_STR, &g_mode,        "rsf-vs-llc | rsf-vs-hitme" },
    { "fill-node",    PLAT_OPT_INT, &g_fill_node,   "node of the pressure fill (-1 = HDM auto; host-DRAM nodes are the controls)" },
    { "s1-cpu",       PLAT_OPT_INT, &g_s1_cpu,      "socket-1 holder cpu (llc victims) / home cpu (hitme warm build)" },
    { "s0-vic-cpu",   PLAT_OPT_INT, &g_s0_vic_cpu,  "socket-0 HDM victim cpu / hitme requester cpu" },
    { "s0-fill-cpu",  PLAT_OPT_INT, &g_s0_fill_cpu, "socket-0 cpu that writes the pressure fill" },
    { "s0-wit-cpu",   PLAT_OPT_INT, &g_s0_wit_cpu,  "socket-0 spinning holder for the HDM victims (must differ from the timed/req cpu)" },
    { "s1-node",      PLAT_OPT_INT, &g_s1_node,     "node for the s1 victims / hitme lines (-1 = node of --s1-cpu)" },
    { "s0-node",      PLAT_OPT_INT, &g_s0_node,     "node for the s0 HDM victims (-1 = HDM auto)" },
    { "victims",      PLAT_OPT_INT, &g_victims,     "victim lines per side (<= 64)" },
    { "reps",         PLAT_OPT_INT, &g_reps,        "seed+fill+measure repetitions per ladder point" },
    { "max-lines",    PLAT_OPT_U64, &g_max_lines,   "largest fill N" },
    { "s0-slow-ns",   PLAT_OPT_U64, &g_s0_slow,     "rsf-victim refetch threshold, ns (default 400)" },
    { "page",         PLAT_OPT_STR, &g_page_s,      "4K or 2M (the fill's physical layout)" },
    { "label",        PLAT_OPT_STR, &g_label,       "free-form tag copied into every CSV row" },
    { "sweep",        PLAT_OPT_STR, &g_sweep_s,     "fill-N ladder, ascending comma list" },
    { 0 }
};

static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 0, .unfreeze_pmon = 1 };

#define SWEEP_MAX 64
static long g_sweep[SWEEP_MAX];
static int  g_nsweep;

static int parse_sweep(const char *s)
{
    g_nsweep = 0;
    for (const char *p = s; *p; ) {
        char *e = NULL; long v = strtol(p, &e, 0);
        if (e == p || v < 0 || g_nsweep >= SWEEP_MAX) return -1;
        if (g_nsweep && v <= g_sweep[g_nsweep - 1]) return -1;
        g_sweep[g_nsweep++] = v;
        p = (*e == ',') ? e + 1 : e;
    }
    return g_nsweep ? 0 : -1;
}

static uint64_t med_ns(const uint64_t *t, long n){
    plat_dist_t d; plat_dist_u64(t,(size_t)n,&d);
    return host_tsc_to_ns((uint64_t)d.p50);
}

/* --------------------------------------------------- rsf-vs-llc ----------- */

static int run_rsf_vs_llc(exp_ctx_t *ctx, int fill_node, int hdm_node,
                          int s1_cpu, int s0_vic_cpu, int s0_wit_cpu,
                          int s0_fill_cpu, int s1_node, int s0_node, int V,
                          int reps, long maxN, uint64_t s0_slow, plat_page_t page)
{
    (void)ctx; (void)s0_vic_cpu;
    /* Buffers: s1 LLC victims on socket-1 DRAM; s0 HDM victims; the fill. */
    plat_buf_t b_s1 = {0}, b_s0 = {0}, b_fill = {0};
    if (plat_buf_alloc(&b_s1,  (size_t)V*PAGE,    s1_node,   PLAT_PAGE_2M) ||
        plat_buf_alloc(&b_s0,  (size_t)V*PAGE,    s0_node,   PLAT_PAGE_2M) ||
        plat_buf_alloc(&b_fill,(size_t)maxN*LINE, fill_node, page)) {
        fprintf(stderr, "alloc failed (s1 node %d, s0 node %d, fill node %d)\n",
                s1_node, s0_node, fill_node);
        return 1;
    }

    /* TWO spinning holders: the s1 LLC victims and the s0 HDM victims. Both
     * must stay awake through the whole fill (trap 13c). */
    xholder_t H; memset(&H, 0, sizeof H);
    H.cpu = s1_cpu; H.nvic = V;
    for (int i = 0; i < V; i++)
        H.vic[i] = (volatile uint64_t *)((char *)b_s1.base + (size_t)i*PAGE);
    xholder_t W0; memset(&W0, 0, sizeof W0);
    W0.cpu = s0_wit_cpu; W0.nvic = V;
    for (int i = 0; i < V; i++)
        W0.vic[i] = (volatile uint64_t *)((char *)b_s0.base + (size_t)i*PAGE);

    long long pf0 = plat_cpu_prefetch_disable(s0_wit_cpu);
    long long pf1 = plat_cpu_prefetch_disable(s0_fill_cpu);
    long long pf2 = plat_cpu_prefetch_disable(s1_cpu);

    pthread_t th, tw;
    if (pthread_create(&th, NULL, xholder_main, &H) != 0 ||
        pthread_create(&tw, NULL, xholder_main, &W0) != 0) {
        fprintf(stderr, "pthread_create failed\n"); return 1; }
    plat_cpu_pin_and_ramp(s0_fill_cpu);
    xcmd(&H, XC_REFS);
    xcmd(&W0, XC_SEED);               /* prove the witness holder is up */

    char fill_kind_buf[32];
    snprintf(fill_kind_buf, sizeof fill_kind_buf,
             fill_node == hdm_node ? "fill_hdm" : "fill_dram%d", fill_node);

    say("re_rsf_xstruct_probe suite=rsf_xstruct mode=rsf-vs-llc label=%s fill_kind=%s "
        "s1(cpu=%d,node=%d) s0_wit(cpu=%d,node=%d) s0_fill(cpu=%d) fill_node=%d "
        "V=%d reps=%d page=%s max_lines=%ld (%.0f MiB)\n",
        g_label, fill_kind_buf, s1_cpu, s1_node, s0_wit_cpu, s0_node, s0_fill_cpu,
        fill_node, V, reps, plat_page_name(page), maxN, (double)maxN*LINE/1048576.0);
    say("  s1 refs: hot=%lu ns llc=%lu ns cold=%lu ns  floor=%lu ns%s\n",
        (unsigned long)H.hot, (unsigned long)H.llc, (unsigned long)H.cold,
        (unsigned long)host_tsc_to_ns(H.floor_ticks),
        (H.llc > H.hot + 10 && H.llc < H.cold - 20) ? "" :
        "  [CLDEMOTE gate FAILED: llc not between hot and cold — LLC victims unusable]");
    say("  s0 witness floor=%lu ns\n", (unsigned long)host_tsc_to_ns(W0.floor_ticks));
    uint64_t thr_llc = H.llc + (H.cold > H.llc ? (H.cold - H.llc) / 2 : 20);
    say("  thresholds: s0>%lu ns = refetched over CXL.mem ; s1<=%lu ns = still LLC\n",
        (unsigned long)s0_slow, (unsigned long)thr_llc);
    say("  layout: fill %.1f MiB in %zu PA chunk(s)\n",
        (double)b_fill.bytes/1048576.0, b_fill.nchunks);
    say("   %10s %8s %12s %12s %11s\n",
        "fill_N", "MiB", "rsf_evict%", "llc_surv%", "llc_med_ns");

    FILE *cf = csv_open("rsf_vs_llc.csv");
    if (cf) fprintf(cf, "fill_kind,N,rsf_victim_evict_pct,llc_victim_survive_pct,llc_victim_med_ns\n");

    long cap = (long)V * reps;
    uint64_t *t0 = malloc((size_t)cap * 8), *t1 = malloc((size_t)cap * 8);
    host_op_result_t r;

    for (int s = 0; s < g_nsweep; s++) {
        long N = g_sweep[s];
        if (N > maxN) break;
        long n0 = 0, n1 = 0, e0 = 0, s1surv = 0;
        for (int rep = 0; rep < reps; rep++) {
            xcmd(&H, XC_SEED_LLC);                         /* 1. s1 LLC victims */
            xcmd(&W0, XC_SEED);                            /* 2. s0 HDM victims */
            plat_cpu_pin(s0_fill_cpu);                     /* 3. THE PRESSURE   */
            for (long k = 0; k < N; k++) {
                host_store_cacheable((volatile uint64_t *)((char *)b_fill.base + (size_t)k*LINE),
                                     0x1234u, &r);
                G_SINK += r.value_observed;
            }
            _mm_mfence();
            xcmd(&W0, XC_MEASURE);                         /* 4a. rsf witness   */
            for (int i = 0; i < V; i++) {
                t0[n0++] = W0.lat[i];
                if (host_tsc_to_ns(W0.lat[i]) > s0_slow) e0++;
            }
            xcmd(&H, XC_MEASURE);                          /* 4b. llc verdict   */
            for (int i = 0; i < V; i++) {
                t1[n1++] = H.lat[i];
                if (host_tsc_to_ns(H.lat[i]) <= thr_llc) s1surv++;
            }
        }
        uint64_t m1 = med_ns(t1, n1);
        double rsf_ev = 100.0 * (double)e0 / (double)n0;
        double llc_sv = 100.0 * (double)s1surv / (double)n1;
        say("   %10ld %8.1f %11.1f%% %11.1f%% %11lu\n",
            N, (double)N*LINE/1048576.0, rsf_ev, llc_sv, (unsigned long)m1);
        pt("suite=rsf_xstruct mode=rsf-vs-llc fill_kind=%s N=%ld "
           "rsf_victim_evict_pct=%.2f llc_victim_survive_pct=%.2f llc_victim_med_ns=%lu\n",
           fill_kind_buf, N, rsf_ev, llc_sv, (unsigned long)m1);
        if (cf) fprintf(cf, "%s,%ld,%.2f,%.2f,%lu\n",
                        fill_kind_buf, N, rsf_ev, llc_sv, (unsigned long)m1);
        fflush(stdout);
    }
    if (cf) fclose(cf);

    xcmd(&H, XC_STOP);
    xcmd(&W0, XC_STOP);
    pthread_join(th, NULL);
    pthread_join(tw, NULL);
    plat_cpu_prefetch_restore(s0_wit_cpu, pf0);
    plat_cpu_prefetch_restore(s0_fill_cpu, pf1);
    plat_cpu_prefetch_restore(s1_cpu, pf2);
    plat_buf_free(&b_s1); plat_buf_free(&b_s0); plat_buf_free(&b_fill);
    free(t0); free(t1);
    return 0;
}

/* ------------------------------------------------- rsf-vs-hitme ------------- */

/* PMON slots: HITME_LOOKUP.ANY / HITME_HIT.ANY / DIR_LOOKUP.ANY / CLOCKTICKS.
 * MISS (0x60) and UPDATE (0x61) read 0 on this SPR — miss is DERIVED
 * (lookup - hit), exactly as hitme_warm_cold_probe does. */
#define XS_NSLOT 4
static const plat_cha_evt_t XS_SLOT[XS_NSLOT] = {
    { "HITME_LOOKUP.ANY", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "HITME_HIT.ANY",    CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
    { "DIR_LOOKUP.ANY",   CHA_EV_DIR_LOOKUP,   0x03, 0 },
    { "CLOCKTICKS",       CHA_EV_CLOCKTICKS,   0x00, 0 },
};

typedef struct {
    uint64_t look, hit, dir, clk;
    uint64_t *lat; long nl;
} xsacc_t;

static int run_rsf_vs_hitme(exp_ctx_t *ctx, int fill_node, int hdm_node,
                            int s1_cpu, int s0_vic_cpu, int s0_wit_cpu,
                            int s0_fill_cpu, int s1_node, int s0_node, int V,
                            int reps, long maxN, uint64_t s0_slow, plat_page_t page)
{
    (void)ctx;
    long P = (long)g_nsweep * reps * V;      /* fresh batch per (N, rep) */
    size_t pool_b = (size_t)P * PAGE, tb = 96ul * 1024 * 1024;
    int s0_host_node = numa_node_of_cpu(s0_vic_cpu);

    plat_buf_t b_pool = {0}, b_s0 = {0}, b_fill = {0};
    if (plat_buf_alloc(&b_pool, pool_b,            s1_node,   PLAT_PAGE_4K) ||
        plat_buf_alloc(&b_s0,   (size_t)V*PAGE,    s0_node,   PLAT_PAGE_2M) ||
        plat_buf_alloc(&b_fill, (size_t)maxN*LINE, fill_node, page)) {
        fprintf(stderr, "hitme: alloc failed (pool node %d, s0 node %d, fill node %d)\n",
                s1_node, s0_node, fill_node);
        return 1;
    }
    char *thrash = numa_alloc_onnode(tb, s0_host_node < 0 ? 0 : s0_host_node);
    if (!thrash) { fprintf(stderr, "hitme: thrash alloc failed\n"); return 1; }
    memset(thrash, 0x44, tb);

    volatile uint64_t **s0vic = malloc((size_t)V * sizeof *s0vic);
    for (int i = 0; i < V; i++)
        s0vic[i] = (volatile uint64_t *)((char *)b_s0.base + (size_t)i*PAGE);

    /* The RSF-pressure witness (HDM victims) must survive the fill: it lives
     * on a dedicated SPINNING holder thread, NOT on the timed requester cpu. */
    xholder_t W; memset(&W, 0, sizeof W);
    W.cpu = s0_wit_cpu; W.nvic = V;
    for (int i = 0; i < V; i++) W.vic[i] = s0vic[i];

    long long pf0 = plat_cpu_prefetch_disable(s0_wit_cpu);
    long long pf1 = plat_cpu_prefetch_disable(s0_fill_cpu);
    long long pf2 = plat_cpu_prefetch_disable(s1_cpu);
    long long pfv = plat_cpu_prefetch_disable(s0_vic_cpu);   /* the timed req core */

    pthread_t th;
    if (pthread_create(&th, NULL, xholder_main, &W) != 0) {
        fprintf(stderr, "pthread_create failed\n"); return 1; }

    plat_cha_t *cha = plat_cha_open(2);
    if (!cha) {
        fprintf(stderr, "[hitme] open /dev/cpu/N/msr failed (root? modprobe msr?)\n");
        return 1;
    }
    plat_cha_uncore_pin(cha, 0x17);   /* 2.3 GHz, like every other PMON sweep */
    plat_cha_program(cha, XS_SLOT, XS_NSLOT);
    plat_cha_shutter(cha, 1);         /* frozen: counter write, then closed */

    char fill_kind_buf[32];
    snprintf(fill_kind_buf, sizeof fill_kind_buf,
             fill_node == hdm_node ? "fill_hdm" : "fill_dram%d", fill_node);

    say("re_rsf_xstruct_probe suite=rsf_xstruct mode=rsf-vs-hitme label=%s fill_kind=%s "
        "home(s1_cpu=%d,node=%d) req(s0_cpu=%d) wit(s0_cpu=%d) fill(cpu=%d,node=%d) "
        "V=%d reps=%d page=%s max_lines=%ld (%.0f MiB)\n",
        g_label, fill_kind_buf, s1_cpu, s1_node, s0_vic_cpu, s0_wit_cpu,
        s0_fill_cpu, fill_node, V, reps, plat_page_name(page), maxN,
        (double)maxN*LINE/1048576.0);
    say("  build: home store M -> S0 load (fwd ALLOC) -> S0 silent evict; probe = S0 re-read\n");
    say("  counters (socket 1, over the probe reads only): HITME_LOOKUP / HITME_HIT / DIR_LOOKUP / CLOCKTICKS\n");
    say("   %10s %8s %9s %9s %9s %9s %11s\n",
        "fill_N", "MiB", "hit/op", "lkup/op", "dir/op", "lat_med", "warm_surv%");

    FILE *cf = csv_open("rsf_vs_hitme.csv");
    if (cf) fprintf(cf, "fill_kind,N,hitme_hit_per_op,hitme_lookup_per_op,"
                        "dir_lookup_per_op,lat_med_ns,warm_survive_pct,"
                        "rsf_victim_evict_pct\n");

    double reads = (double)reps * (double)V;
    double base_hit = 0.0;
    host_op_result_t r;

    for (int s = 0; s < g_nsweep; s++) {
        long N = g_sweep[s];
        if (N > maxN) break;
        xsacc_t acc;
        acc.look = acc.hit = acc.dir = acc.clk = 0;
        acc.lat = malloc((size_t)reps * V * sizeof(uint64_t));
        acc.nl = 0;
        long n_rsf = 0, e_rsf = 0;
        for (int rep = 0; rep < reps; rep++) {
            volatile uint64_t *batch[MAXVIC];
            long base = ((long)s * reps + rep) * V;
            for (int i = 0; i < V; i++)
                batch[i] = (volatile uint64_t *)((char *)b_pool.base + (size_t)(base + i) * PAGE);

            /* ---- construction + pressure, all FROZEN ---- */
            plat_cpu_pin(s1_cpu);                            /* home store M */
            for (int i = 0; i < V; i++) {
                host_store_cacheable(batch[i], 0xABCDu, &r);
                G_SINK += r.value_observed;
            }
            _mm_mfence();
            plat_cpu_pin(s0_vic_cpu);                        /* req load: fwd ALLOC */
            for (int i = 0; i < V; i++) { host_load_cacheable(batch[i], &r); G_SINK += r.value_observed; }
            _mm_mfence();
            host_evict_self(thrash, tb, &r);                 /* S0 silent drop */
            G_SINK += r.value_observed;

            xcmd(&W, XC_SEED);                               /* rsf victims, held */
            plat_cpu_pin(s0_fill_cpu);                       /* the pressure    */
            for (long k = 0; k < N; k++) {
                host_store_cacheable((volatile uint64_t *)((char *)b_fill.base + (size_t)k*LINE),
                                     0x1234u, &r);
                G_SINK += r.value_observed;
            }
            _mm_mfence();
            xcmd(&W, XC_MEASURE);                            /* rsf witness, frozen */
            for (int i = 0; i < V; i++) {
                n_rsf++;
                if (host_tsc_to_ns(W.lat[i]) > s0_slow) e_rsf++;
            }

            /* ---- probe reads, shutter OPEN ---- */
            plat_cpu_pin(s0_vic_cpu);
            for (volatile long z = 0; z < 200000; z++) _mm_pause();
            static uint64_t pa[2][XS_NSLOT], pb[2][XS_NSLOT];
            {
                plat_cha_snap_t zero, now; plat_cha_delta_t d;
                memset(&zero, 0, sizeof zero);
                plat_cha_snap(cha, &now);
                plat_cha_delta(&zero, &now, &d);
                for (int k = 0; k < XS_NSLOT; k++)
                    pa[1][k] = (uint64_t)plat_cha_sum(&d, 1, k);
            }
            plat_cha_shutter(cha, 0);
            for (int i = 0; i < V; i++) {
                host_load_cacheable(batch[i], &r);
                acc.lat[acc.nl++] = r.latency_ticks;
                G_SINK += r.value_observed;
            }
            _mm_mfence();
            plat_cha_shutter(cha, 1);
            {
                plat_cha_snap_t zero, now; plat_cha_delta_t d;
                memset(&zero, 0, sizeof zero);
                plat_cha_snap(cha, &now);
                plat_cha_delta(&zero, &now, &d);
                for (int k = 0; k < XS_NSLOT; k++)
                    pb[1][k] = (uint64_t)plat_cha_sum(&d, 1, k);
            }
            for (int k = 0; k < XS_NSLOT; k++) {
                uint64_t dv = pb[1][k] >= pa[1][k] ? pb[1][k] - pa[1][k] : 0;
                switch (k) {
                case 0: acc.look += dv; break;
                case 1: acc.hit  += dv; break;
                case 2: acc.dir  += dv; break;
                case 3: acc.clk  += dv; break;
                }
            }
        }
        double hit_op = (double)acc.hit / reads;
        double lk_op  = (double)acc.look / reads;
        double dir_op = (double)acc.dir / reads;
        uint64_t m = med_ns(acc.lat, acc.nl);
        free(acc.lat);
        if (s == 0) base_hit = hit_op;
        double surv = base_hit > 1e-9 ? 100.0 * hit_op / base_hit : 0.0;
        double rsf_ev = n_rsf ? 100.0 * (double)e_rsf / (double)n_rsf : 0.0;
        say("   %10ld %8.1f %9.3f %9.3f %9.3f %9lu %10.1f%%  (rsf_evict=%.1f%%, clk=%lu)\n",
            N, (double)N*LINE/1048576.0, hit_op, lk_op, dir_op,
            (unsigned long)m, surv, rsf_ev, (unsigned long)acc.clk);
        pt("suite=rsf_xstruct mode=rsf-vs-hitme fill_kind=%s N=%ld "
           "hitme_hit_per_op=%.4f hitme_lookup_per_op=%.4f dir_lookup_per_op=%.4f "
           "lat_med_ns=%lu warm_survive_pct=%.1f rsf_victim_evict_pct=%.1f\n",
           fill_kind_buf, N, hit_op, lk_op, dir_op, (unsigned long)m, surv, rsf_ev);
        if (cf) fprintf(cf, "%s,%ld,%.4f,%.4f,%.4f,%lu,%.2f,%.2f\n",
                        fill_kind_buf, N, hit_op, lk_op, dir_op,
                        (unsigned long)m, surv, rsf_ev);
        fflush(stdout);
    }
    if (cf) fclose(cf);

    plat_cha_close(cha);                 /* restores uncore + unfreezes */
    xcmd(&W, XC_STOP);
    pthread_join(th, NULL);
    plat_cpu_prefetch_restore(s0_wit_cpu, pf0);
    plat_cpu_prefetch_restore(s0_fill_cpu, pf1);
    plat_cpu_prefetch_restore(s1_cpu, pf2);
    plat_cpu_prefetch_restore(s0_vic_cpu, pfv);
    plat_buf_free(&b_pool); plat_buf_free(&b_s0); plat_buf_free(&b_fill);
    numa_free(thrash, tb);
    free(s0vic);
    return 0;
}

/* --------------------------------------------------------------- main ----- */

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "re_rsf_xstruct_probe",
                              "does the Remote SF share a visible capacity pool "
                              "with the LLC (cldemote victims) or the HitMe cache "
                              "(warm_e_fwd entries)?",
                              OPTS, &PRE);
    if (!ctx) return 1;
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");
    if (ctx->out_dir) snprintf(G_CSV_DIR, sizeof G_CSV_DIR, "%s", ctx->out_dir);

    int is_hitme;
    if      (!strcmp(g_mode, "rsf-vs-llc"))   is_hitme = 0;
    else if (!strcmp(g_mode, "rsf-vs-hitme")) is_hitme = 1;
    else {
        fprintf(stderr, "bad --mode %s (rsf-vs-llc | rsf-vs-hitme)\n", g_mode);
        return exp_finish(ctx) || 1;
    }
    int V = g_victims;
    if (V > MAXVIC) V = MAXVIC;

    plat_report_kv(ctx->rep, "mode", "%s", g_mode);
    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(ctx->rep, "victims", V);
    plat_report_kv_int(ctx->rep, "reps", g_reps);

    if (ctx->dry_run) {
        say("[dry-run] re_rsf_xstruct_probe suite=rsf_xstruct mode=%s fill_node=%s "
            "s1_cpu=%d s0_vic_cpu=%d s0_fill_cpu=%d V=%d reps=%d max_lines=%ld page=%s\n"
            "[dry-run] would run the pressure ladder with the RSF witness: %s\n",
            g_mode, g_fill_node < 0 ? "HDM-auto" : "given", g_s1_cpu, g_s0_vic_cpu,
            g_s0_fill_cpu, V, g_reps, (long)g_max_lines, g_page_s,
            is_hitme ? "warm_e_fwd build + HITME/DIR counters over the probe reads"
                     : "cldemote LLC victims re-read on the s1 holder");
        return exp_finish(ctx) || 0;
    }

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return exp_finish(ctx) || 1; }
    int hdm_node = -1;
    if (hdm_discover(&hdm_node) != 0) { fprintf(stderr, "HDM node not found\n"); return exp_finish(ctx) || 1; }
    if (g_fill_node < 0) g_fill_node = hdm_node;
    if (g_s1_node  < 0) g_s1_node  = numa_node_of_cpu(g_s1_cpu);
    if (g_s0_node  < 0) g_s0_node  = hdm_node;
    if (g_sweep_s && parse_sweep(g_sweep_s)) {
        fprintf(stderr, "bad --sweep\n");
        return exp_finish(ctx) || 1;
    }
    if (!g_nsweep) {
        static const long dflt[] = {0,65536,131072,196608,262144,327680,393216,
                                    524288,655360,786432};
        memcpy(g_sweep, dflt, sizeof dflt);
        g_nsweep = (int)(sizeof(dflt)/sizeof(dflt[0]));
    }
    plat_page_t page;
    if      (!strcmp(g_page_s, "2M") || !strcmp(g_page_s, "2m")) page = PLAT_PAGE_2M;
    else if (!strcmp(g_page_s, "4K") || !strcmp(g_page_s, "4k")) page = PLAT_PAGE_4K;
    else { fprintf(stderr, "bad --page %s (4K or 2M)\n", g_page_s); return exp_finish(ctx) || 1; }

    int rc = is_hitme
        ? run_rsf_vs_hitme(ctx, g_fill_node, hdm_node, g_s1_cpu, g_s0_vic_cpu,
                           g_s0_wit_cpu, g_s0_fill_cpu, g_s1_node, g_s0_node,
                           V, g_reps, (long)g_max_lines, (uint64_t)g_s0_slow, page)
        : run_rsf_vs_llc(ctx, g_fill_node, hdm_node, g_s1_cpu, g_s0_vic_cpu,
                         g_s0_wit_cpu, g_s0_fill_cpu, g_s1_node, g_s0_node,
                         V, g_reps, (long)g_max_lines, (uint64_t)g_s0_slow, page);
    say("(sink=%lu)\n", (unsigned long)G_SINK);
    return exp_finish(ctx) || rc;
}
