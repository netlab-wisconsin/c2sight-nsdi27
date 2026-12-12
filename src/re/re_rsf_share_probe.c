/**
 * File: src/re/re_rsf_share_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   DO THE LOCAL SNOOP FILTER AND THE REMOTE SNOOP FILTER SHARE ONE PHYSICAL
 *   ARRAY? — MIGRATED from src/experiments/remote_sf/sf_rsf_share_probe.c for
 *   the paper re-tests (doc/writing/appendix/bg_spr_coherence/re_tests/PLAN.md,
 *   section 8). Core behaviour preserved; the migration adds the
 *   exp_init/exp_finish wrapper (--out-dir / --dry-run), the fill_kind CSV
 *   column, and csv/rsf_vs_local_sf.csv output.
 *
 *   Both filters live on socket 1. The LOCAL SF tracks which lines socket-1
 *   cores hold in their private caches. The REMOTE SF (in the home agent)
 *   tracks which device-memory lines the REMOTE socket has cached — it is
 *   what caps remote-socket HDM residency at ~18 MiB. Nothing says whether
 *   those are two structures or one array serving two roles.
 *
 *   THE TEST. Put a known set of lines in each, then pressure only ONE of them
 *   and watch BOTH:
 *
 *     1. an s1 core loads V1 victim lines of socket-1-local DRAM
 *        -> those lines sit in its L1/L2 -> one LOCAL SF entry each
 *     2. an s0 core loads V0 victim lines of HDM
 *        -> a remote host copy of device memory -> one REMOTE SF entry each
 *     3. a second s0 core writes N OTHER HDM lines            <- the pressure
 *     4. re-read BOTH victim sets and count what was invalidated
 *
 *   SHARED  => the s0 fill's Remote-SF entries evict the s1 core's LOCAL SF
 *              entries, so the s1 hit rate falls together with the s0 one.
 *   SEPARATE=> only the HDM victims die; the s1 victims stay in L1/L2.
 *
 *   Signals, both by latency, no counters:
 *     s0 victim  survives ~50-180 ns   vs  refetched over CXL.mem ~1000 ns
 *     s1 victim  survives ~22-25 ns (L1/L2) vs dropped -> node-1 DRAM ~117 ns
 *   A clean private victim is DROPPED rather than filled on this non-inclusive
 *   LLC, which is what makes the s1 separation ~5x rather than 2x.
 *
 *   THE CONTROL THAT MATTERS IS --fill-node <s1-local-DRAM>. Filling
 *   socket-1-local DRAM from socket 0 puts the SAME request load on the SAME
 *   socket-1 CHAs, but a remote copy of host DRAM is tracked by the home's
 *   in-memory directory, NOT by the Remote SF. So:
 *     s1 victims die under an HDM fill but NOT under an s1-DRAM fill
 *        => the eviction is Remote-SF-specific  => SHARED ARRAY
 *     s1 victims die under both
 *        => it is just heavy remote traffic / LLC pressure, prove nothing
 *     s1 victims die under neither  => SEPARATE
 *
 *   WHY A HOLDER THREAD AND NOT A MIGRATING ONE. An idle core sheds its clean
 *   lines to a C6 flush within a few ms, and the fill
 *   takes far longer than that. A single thread hopping between sockets would
 *   leave the s1 core idle for the whole pressure phase and its victims would
 *   "evict" no matter what the answer is. So the s1 victims are owned by a
 *   dedicated thread that is pinned, P-state ramped, and kept SPINNING for the
 *   entire run; it seeds and re-reads on command and never sleeps.
 *
 *   Usage:
 *     sudo bin/re_rsf_share_probe [--fill-node 2|1|0] [--label STR]
 *          [--s1-cpu C] [--s0-vic-cpu C] [--s0-fill-cpu C]
 *          [--s1-node N] [--s0-node N] [--victims V] [--reps R]
 *          [--max-lines N] [--page 4K|2M] [--sweep a,b,c]
 *          [--s0-slow-ns T] [--s1-slow-ns T]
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
#include <sys/stat.h>
#include <unistd.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "device/hdm_discover.h"

#define LINE 64u
#define PAGE 4096u
#define MAXVIC 64

/* ---- reporting glue (the migration's addition) ---- */
static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;
static char           G_CSV_DIR[1024];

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
    if (!f) fprintf(stderr, "[re_rsf_share] csv open failed: %s\n", path);
    return f;
}

/* ---------------------------------------------------------------- holder ---
 * The s1-side owner. Commands are published as (cmd, seq) and acknowledged by
 * echoing seq; between commands the holder spins on seq so its core never
 * reaches a C6 flush. The spin polls only every ~256 pauses so it is not
 * hammering a cross-socket line for the whole fill. */
typedef enum { HC_SEED = 1, HC_MEASURE, HC_REFS, HC_STOP } hcmd_t;

typedef struct {
    volatile int cmd, seq, ack;
    int cpu, nvic;
    volatile uint64_t *vic[MAXVIC];
    uint64_t lat[MAXVIC];          /* holder writes its measured ticks here  */
    uint64_t hot, cold;            /* ns, from HC_REFS                       */
    uint64_t floor_ticks;          /* rdtscp bracket floor on the s1 core    */
    volatile uint64_t sink;
} holder_t;

static void *holder_main(void *arg)
{
    holder_t *H = (holder_t *)arg;
    host_op_result_t r;
    /* pin_and_ramp, not pin: this core answers snoops and is TIMED, and an
     * 800 MHz holder reports its own downclock as victim latency. */
    H->floor_ticks = plat_cpu_pin_and_ramp(H->cpu);
    int last = 0;
    for (;;) {
        while (H->seq == last)
            for (int i = 0; i < 256; i++) _mm_pause();
        last = H->seq;
        switch ((hcmd_t)H->cmd) {
        case HC_SEED:                       /* clean E/S copies in L1/L2 */
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r); H->sink += r.value_observed;
            }
            _mm_mfence();
            break;
        case HC_MEASURE:
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r);
                H->lat[i] = r.latency_ticks; H->sink += r.value_observed;
            }
            break;
        case HC_REFS: {                     /* hot = L1/L2 hit, cold = DRAM */
            uint64_t th[MAXVIC], tc[MAXVIC];
            for (int i = 0; i < H->nvic; i++) {
                host_load_cacheable(H->vic[i], &r);
                host_load_cacheable(H->vic[i], &r);
                th[i] = r.latency_ticks; H->sink += r.value_observed;
            }
            for (int i = 0; i < H->nvic; i++) {
                _mm_clflush((const void *)H->vic[i]); _mm_mfence();
                host_load_cacheable(H->vic[i], &r);
                tc[i] = r.latency_ticks; H->sink += r.value_observed;
            }
            plat_dist_t d;
            plat_dist_u64(th, (size_t)H->nvic, &d); H->hot  = host_tsc_to_ns((uint64_t)d.p50);
            plat_dist_u64(tc, (size_t)H->nvic, &d); H->cold = host_tsc_to_ns((uint64_t)d.p50);
            break;
        }
        case HC_STOP:
            /* ACK BEFORE LEAVING. hcmd() blocks until ack == seq for every
             * command, so a stop that returns without acknowledging hangs the
             * main thread forever holding a full set of results. */
            __sync_synchronize();
            H->ack = last;
            return NULL;
        }
        __sync_synchronize();
        H->ack = last;
    }
}

/* Publish a command and block until the holder acknowledges it. */
static void hcmd(holder_t *H, hcmd_t c)
{
    H->cmd = (int)c;
    __sync_synchronize();
    H->seq++;
    while (H->ack != H->seq) _mm_pause();
    __sync_synchronize();
}

/* ------------------------------------------------------------------ main ---*/

static volatile uint64_t g_sink;

typedef struct { uint64_t p25, p50, p75; double evicted; } arm_t;

static arm_t summarize(const uint64_t *t, long n, uint64_t thresh_ns)
{
    arm_t a; plat_dist_t d;
    plat_dist_u64(t, (size_t)n, &d);
    a.p25 = host_tsc_to_ns((uint64_t)d.p25);
    a.p50 = host_tsc_to_ns((uint64_t)d.p50);
    a.p75 = host_tsc_to_ns((uint64_t)d.p75);
    long slow = 0;
    for (long i = 0; i < n; i++) if (host_tsc_to_ns(t[i]) > thresh_ns) slow++;
    a.evicted = 100.0 * (double)slow / (double)n;
    return a;
}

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

/* ------------------------------------------------------------ options ----- */

static int         g_s1_cpu      = 32;
static int         g_s0_vic_cpu  = 4;
static int         g_s0_fill_cpu = 5;
static int         g_s1_node     = 1;
static int         g_s0_node     = -1;   /* -1 => HDM auto */
static int         g_fill_node   = -1;   /* -1 => HDM auto */
static int         g_victims     = 64;
static int         g_reps        = 6;
static long long   g_max_lines   = 800000;
static long long   g_s0_slow     = 400;
static long long   g_s1_slow     = 0;    /* s1 default from refs */
static const char *g_page_s      = "2M";
static const char *g_label       = "run";
static const char *g_sweep_s     = NULL;

static const plat_opt_t OPTS[] = {
    { "s1-cpu",      PLAT_OPT_INT, &g_s1_cpu,      "the socket-1 holder cpu (local-SF victims)" },
    { "s0-vic-cpu",  PLAT_OPT_INT, &g_s0_vic_cpu,  "the socket-0 HDM victim cpu (Remote-SF victims)" },
    { "s0-fill-cpu", PLAT_OPT_INT, &g_s0_fill_cpu, "the socket-0 cpu that writes the pressure fill" },
    { "s1-node",     PLAT_OPT_INT, &g_s1_node,     "host DRAM node for the s1 victims (socket-1 local)" },
    { "s0-node",     PLAT_OPT_INT, &g_s0_node,     "node for the s0 victims (-1 = HDM auto)" },
    { "fill-node",   PLAT_OPT_INT, &g_fill_node,   "node for the pressure fill (-1 = HDM auto; a host-DRAM node is the key control)" },
    { "victims",     PLAT_OPT_INT, &g_victims,     "victim lines per side (<= 64)" },
    { "reps",        PLAT_OPT_INT, &g_reps,        "seed+measure repetitions per ladder point" },
    { "max-lines",   PLAT_OPT_U64, &g_max_lines,   "largest fill N" },
    { "s0-slow-ns",  PLAT_OPT_U64, &g_s0_slow,     "s0 victim threshold, ns (default 400 = CXL.mem refetch)" },
    { "s1-slow-ns",  PLAT_OPT_U64, &g_s1_slow,     "s1 victim threshold, ns (0 = per-run hot/cold midpoint)" },
    { "label",       PLAT_OPT_STR, &g_label,       "free-form tag copied into every CSV row" },
    { "page",        PLAT_OPT_STR, &g_page_s,      "4K or 2M" },
    { "sweep",       PLAT_OPT_STR, &g_sweep_s,     "fill-N ladder, ascending comma list" },
    { 0 }
};

/* Root for mlock and /proc/self/pagemap; the prefetch MSR is best-effort. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 0, .unfreeze_pmon = 1 };

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "re_rsf_share_probe",
                              "do the Remote SF and the local SF share one "
                              "visible capacity pool? (migrated sf_rsf_share_probe)",
                              OPTS, &PRE);
    if (!ctx) return 1;
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");
    if (ctx->out_dir) snprintf(G_CSV_DIR, sizeof G_CSV_DIR, "%s", ctx->out_dir);

    int V = g_victims;
    long maxN = (long)g_max_lines;
    if (V > MAXVIC) V = MAXVIC;

    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(ctx->rep, "victims", V);
    plat_report_kv_int(ctx->rep, "reps", g_reps);

    if (ctx->dry_run) {
        say("[dry-run] re_rsf_share_probe s1(cpu=%d,node=%d) s0_vic(cpu=%d,node=%s) "
            "s0_fill(cpu=%d,node=%s) V=%d reps=%d max_lines=%ld page=%s\n"
            "[dry-run] would run the pressure ladder: seed s1 private victims, "
            "seed s0 HDM victims, fill N from s0, re-read both sides\n",
            g_s1_cpu, g_s1_node, g_s0_vic_cpu, g_s0_node < 0 ? "HDM-auto" : "given",
            g_s0_fill_cpu, g_fill_node < 0 ? "HDM-auto" : "given",
            V, g_reps, maxN, g_page_s);
        return exp_finish(ctx) || 0;
    }

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return exp_finish(ctx) || 1; }
    int hdm_node = -1;
    if (hdm_discover(&hdm_node) != 0) { fprintf(stderr, "HDM node not found\n"); return exp_finish(ctx) || 1; }
    if (g_s0_node   < 0) g_s0_node   = hdm_node;      /* s0 victims are HDM */
    if (g_fill_node < 0) g_fill_node = hdm_node;      /* pressure is HDM    */
    if (g_sweep_s && parse_sweep(g_sweep_s)) {
        fprintf(stderr, "bad --sweep\n");
        return exp_finish(ctx) || 1;
    }
    if (!g_nsweep) {
        static const long dflt[] = {0,65536,131072,196608,262144,294912,327680,
                                    360448,393216,458752,524288,655360,786432};
        memcpy(g_sweep, dflt, sizeof dflt);
        g_nsweep = (int)(sizeof(dflt)/sizeof(dflt[0]));
    }
    plat_page_t page;
    if      (!strcmp(g_page_s, "2M") || !strcmp(g_page_s, "2m")) page = PLAT_PAGE_2M;
    else if (!strcmp(g_page_s, "4K") || !strcmp(g_page_s, "4k")) page = PLAT_PAGE_4K;
    else { fprintf(stderr, "bad --page %s\n", g_page_s); return exp_finish(ctx) || 1; }

    plat_buf_t b_s1 = {0}, b_s0 = {0}, b_fill = {0};
    if (plat_buf_alloc(&b_s1,  (size_t)V*PAGE,    g_s1_node,   page) ||
        plat_buf_alloc(&b_s0,  (size_t)V*PAGE,    g_s0_node,   page) ||
        plat_buf_alloc(&b_fill,(size_t)maxN*LINE, g_fill_node, page)) {
        fprintf(stderr, "alloc failed (s1 node %d, s0 node %d, fill node %d, %s)\n",
                g_s1_node, g_s0_node, g_fill_node, plat_page_name(page));
        return exp_finish(ctx) || 1;
    }

    /* The victims of BOTH sides sit one per 4 KiB so no prefetch stream and no
     * two victims share a set by construction; the fill walks 64 B. */
    holder_t H; memset(&H, 0, sizeof H);
    H.cpu = g_s1_cpu; H.nvic = V;
    for (int i = 0; i < V; i++)
        H.vic[i] = (volatile uint64_t *)((char *)b_s1.base + (size_t)i*PAGE);
    volatile uint64_t **s0vic = malloc((size_t)V * sizeof *s0vic);
    for (int i = 0; i < V; i++)
        s0vic[i] = (volatile uint64_t *)((char *)b_s0.base + (size_t)i*PAGE);

    long long pf0 = plat_cpu_prefetch_disable(g_s0_vic_cpu);
    long long pf1 = plat_cpu_prefetch_disable(g_s0_fill_cpu);
    long long pf2 = plat_cpu_prefetch_disable(g_s1_cpu);

    pthread_t th;
    if (pthread_create(&th, NULL, holder_main, &H) != 0) {
        fprintf(stderr, "pthread_create failed\n"); return exp_finish(ctx) || 1; }

    uint64_t f0 = plat_cpu_pin_and_ramp(g_s0_vic_cpu);
    plat_cpu_pin_and_ramp(g_s0_fill_cpu);
    hcmd(&H, HC_REFS);                        /* also proves the holder is up */

    char fill_kind_buf[32];
    snprintf(fill_kind_buf, sizeof fill_kind_buf,
             g_fill_node == hdm_node ? "fill_hdm" : "fill_dram%d", g_fill_node);

    say("re_rsf_share_probe label=%s fill_kind=%s  s1(cpu=%d,node=%d)  s0_vic(cpu=%d,node=%d)"
        "  s0_fill(cpu=%d)  fill_node=%d%s  V=%d reps=%d page=%s max_lines=%ld (%.0f MiB)\n",
        g_label, fill_kind_buf, g_s1_cpu, g_s1_node, g_s0_vic_cpu, g_s0_node, g_s0_fill_cpu,
        g_fill_node,
        g_fill_node == hdm_node ? " (HDM: Remote-SF pressure)"
                                : " (host DRAM: NO Remote-SF pressure — control)",
        V, g_reps, plat_page_name(page), maxN, (double)maxN*LINE/1048576.0);
    say("  s1 core refs: hot(L1/L2 hit)=%lu ns  cold(clflush+read)=%lu ns  "
        "bracket floor=%lu ns%s\n",
        (unsigned long)H.hot, (unsigned long)H.cold,
        (unsigned long)host_tsc_to_ns(H.floor_ticks),
        host_tsc_to_ns(H.floor_ticks) <= PLAT_CPU_TURBO_FLOOR_NS ? ""
          : "  WARNING: s1 core downclocked, distrust the s1 column");
    say("  s0 vic bracket floor=%lu ns\n", (unsigned long)host_tsc_to_ns(f0));
    /* Default the s1 threshold midway between an L1/L2 hit and a DRAM refetch.
     * An SF eviction drops the private copy; whether it lands in the LLC or in
     * DRAM, either is far above the hit, so the midpoint separates them. */
    uint64_t s0_slow = (uint64_t)g_s0_slow, s1_slow = (uint64_t)g_s1_slow;
    if (!s1_slow) s1_slow = H.hot + (H.cold > H.hot ? (H.cold - H.hot)/2 : 20);
    say("  thresholds: s0>%lu ns = refetched over CXL.mem ; "
        "s1>%lu ns = dropped from the private cache\n",
        (unsigned long)s0_slow, (unsigned long)s1_slow);
    say("  layout: fill %.1f MiB in %zu PA chunk(s)\n",
        (double)b_fill.bytes/1048576.0, b_fill.nchunks);
    say("   %10s %8s %11s %11s %11s %11s\n",
        "fill_N", "MiB", "s0_med_ns", "s0_evict%", "s1_med_ns", "s1_evict%");

    FILE *cf = csv_open("rsf_vs_local_sf.csv");
    if (cf) fprintf(cf, "fill_kind,N,s0_med_ns,s0_evict_pct,s1_med_ns,s1_evict_pct\n");

    long cap = (long)V * g_reps;
    uint64_t *t0 = malloc((size_t)cap * 8), *t1 = malloc((size_t)cap * 8);
    host_op_result_t r;

    for (int s = 0; s < g_nsweep; s++) {
        long N = g_sweep[s];
        if (N > maxN) break;
        long n0 = 0, n1 = 0;
        for (int rep = 0; rep < g_reps; rep++) {
            hcmd(&H, HC_SEED);                             /* 1. s1 fills its SF */
            plat_cpu_pin(g_s0_vic_cpu);                    /* 2. s0 HDM victims  */
            for (int i = 0; i < V; i++) { host_load_cacheable(s0vic[i], &r); g_sink += r.value_observed; }
            _mm_mfence();
            plat_cpu_pin(g_s0_fill_cpu);                   /* 3. THE PRESSURE    */
            for (long k = 0; k < N; k++) {
                host_store_cacheable((volatile uint64_t *)((char *)b_fill.base + (size_t)k*LINE),
                                     0x1234u, &r);
                g_sink += r.value_observed;
            }
            _mm_mfence();
            plat_cpu_pin(g_s0_vic_cpu);                    /* 4a. s0 verdict     */
            for (int i = 0; i < V; i++) {
                host_load_cacheable(s0vic[i], &r);
                t0[n0++] = r.latency_ticks; g_sink += r.value_observed;
            }
            hcmd(&H, HC_MEASURE);                          /* 4b. s1 verdict     */
            for (int i = 0; i < V; i++) t1[n1++] = H.lat[i];
        }
        arm_t a0 = summarize(t0, n0, s0_slow), a1 = summarize(t1, n1, s1_slow);
        say("   %10ld %8.1f %11lu %10.1f%% %11lu %10.1f%%\n",
            N, (double)N*LINE/1048576.0,
            (unsigned long)a0.p50, a0.evicted, (unsigned long)a1.p50, a1.evicted);
        pt("label=%s fill_kind=%s N=%ld s0_med=%lu s0_p25=%lu s0_p75=%lu s0_evict=%.2f"
           " s1_med=%lu s1_p25=%lu s1_p75=%lu s1_evict=%.2f\n",
           g_label, fill_kind_buf, N, (unsigned long)a0.p50, (unsigned long)a0.p25,
           (unsigned long)a0.p75, a0.evicted,
           (unsigned long)a1.p50, (unsigned long)a1.p25,
           (unsigned long)a1.p75, a1.evicted);
        if (cf) fprintf(cf, "%s,%ld,%lu,%.2f,%lu,%.2f\n",
                        fill_kind_buf, N, (unsigned long)a0.p50, a0.evicted,
                        (unsigned long)a1.p50, a1.evicted);
        fflush(stdout);
    }
    if (cf) fclose(cf);

    hcmd(&H, HC_STOP);
    pthread_join(th, NULL);
    plat_cpu_prefetch_restore(g_s0_vic_cpu, pf0);
    plat_cpu_prefetch_restore(g_s0_fill_cpu, pf1);
    plat_cpu_prefetch_restore(g_s1_cpu, pf2);
    plat_buf_free(&b_s1); plat_buf_free(&b_s0); plat_buf_free(&b_fill);
    free(t0); free(t1); free(s0vic);
    say("(sink=%lu holder_sink=%lu)\n",
        (unsigned long)g_sink, (unsigned long)H.sink);
    return exp_finish(ctx) || 0;
}
