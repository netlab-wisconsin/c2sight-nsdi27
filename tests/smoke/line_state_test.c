/*
 * tests/smoke/line_state_test.c — the Tier 3a gate on coherence/line_state.
 *
 * Needs ROOT (cpufreq pin, mlock, numa). Needs NO FPGA and NO BAR: only the
 * device-free builds are gated here (two_core — the default — and evict).
 * The device-assisted builds are exercised by cacheline_state_latency's own
 * corners, which have their own recorded anchors.
 *
 * WHY THIS TEST EXISTS. A wrongly-built start state does not produce an
 * obviously bad number — it produces a plausible number for a different
 * corner. A device-built "S" that was really E once cost a whole matrix
 * re-run. So each build mode is verified by a DISCRIMINATOR — something only
 * the claimed state can produce — not by trusting the code:
 *
 *   S vs E    a keeper STORE on genuine S must pay the upgrade
 *             (recorded anchor ~97 ns); on E it is a local hit (~23 ns).
 *             Gate: ratio > 3.
 *   S is held a keeper LOAD on the built S stays cached-class
 *             (recorded corner anchor 45 ns), nowhere near DRAM (117 ns).
 *   evict     the build's claim is asymmetric: the KEEPER's copy survives
 *             (load stays cached-class) while the CO-SHARER's CORE copy is
 *             displaced (its re-load leaves the 1x hot-floor class).
 *
 *             MEASURED LIMIT (2026-08-09): the co-sharer SOCKET keeps an LLC
 *             copy. A linear read-thrash of 64/128/192/256 MB all leave the
 *             disposable's reload at ~50 ns — socket-LLC class — with only a
 *             few lines truly gone (130-280 ns). Scan-resistant LLC
 *             replacement protects resident lines from a pure read stream,
 *             so the historical "evicts it from the socket LLC too" claim
 *             does not reproduce. The gate therefore checks displacement
 *             from the CORE (>= 1.8x hot floor), and prints which class the
 *             reload landed in. Corners built with `evict` leave TWO
 *             S-holding sockets as far as remote snooping is concerned —
 *             one more reason two_core is the default.
 *
 * Every latency is gated RELATIVE to the same run's measured floors, so a
 * downclocked machine fails loudly instead of passing on garbage: the ramp
 * floor must reach turbo class (<= 26 ns) or the run aborts as invalid.
 *
 * TWO CONDITIONS THIS TEST MUST CONTROL, both measured 2026-08-09 on this
 * machine (the first run of this gate failed on all three discriminators
 * until they were controlled):
 *
 *   1. HW PREFETCHERS OFF on every involved core. A SEQUENTIAL store sweep
 *      with the L2 stream prefetcher on measures the prefetcher, not the
 *      upgrade: the RFO prefetch runs ahead of the stores, so only the first
 *      ~8 lines pay the true S-upgrade cost and the median collapses to
 *      E-class. Measured: median 23 ns with prefetch on (looks exactly like
 *      E) vs 174 ns with prefetch off — same build, same lines. The
 *      historical "keeper store ~97 ns" verification implicitly depended on
 *      ambient prefetcher state; this test makes it explicit.
 *
 *   2. HOLDER CORES AWAKE. A core left idle for a few ms enters C6 and its
 *      clean lines are flushed — a clean-S copy is simply dropped. Measured:
 *      co-sharer awake -> keeper upgrade 175 ns (live invalidation);
 *      co-sharer idled 50 ms -> 149 ns (the copy is gone; what remains is a
 *      stale-SF snoop). The evict arm keeps the KEEPER awake with a helper
 *      thread during the ~15 ms thrash for the same reason.
 *
 * Run it after ANY edit to src/coherence/line_state.c, and at every
 * re-baseline. Exit code carries the verdict.
 */
#include <immintrin.h>
#include <numa.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include <pthread.h>

#include "coherence/line_state.h"
#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define KEEPER_CPU    4     /* socket 0; not cpu 0, so ambient load stays off it */
#define COSHARER_CPU  6     /* same socket as KEEPER_CPU (two_core partner)      */
#define DISP_CPU      32    /* socket 1: the evict build's disposable co-sharer  */
#define DISP_NODE     1
#define HOME_NODE     0
#define NLINES        64
#define NPAGES        3     /* per arm; medians over NPAGES*NLINES samples       */
#define LINE          64u
#define PAGE          4096u

static int g_fails = 0;
#define FAILF(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); g_fails++; } while (0)

/* Keep one core awake (out of C6) without touching any test line. */
static volatile int g_awake_stop;
static void *awake_fn(void *arg)
{
    plat_cpu_pin((int)(intptr_t)arg);
    while (!g_awake_stop) _mm_pause();
    return NULL;
}

static void *page_new(void)
{
    void *b = numa_alloc_onnode(PAGE, HOME_NODE);
    if (!b) { FAILF("numa_alloc_onnode(node %d) returned NULL", HOME_NODE); return NULL; }
    madvise(b, PAGE, MADV_NOHUGEPAGE);
    mlock(b, PAGE);
    memset(b, 0x5A, PAGE);
    for (unsigned l = 0; l < NLINES; l++) _mm_clflush((char *)b + l * LINE);
    _mm_mfence();
    return b;
}
static void page_del(void *b) { if (b) { munlock(b, PAGE); numa_free(b, PAGE); } }

static volatile uint64_t *w_at(void *b, int l)
{ return (volatile uint64_t *)((char *)b + (size_t)l * LINE); }

/* Timed single ops on the current core. */
static uint64_t load_ns(volatile uint64_t *w)
{ host_op_result_t r; host_load_cacheable(w, &r);       return host_tsc_to_ns(r.latency_ticks); }
static uint64_t store_ns(volatile uint64_t *w, uint64_t v)
{ host_op_result_t r; host_store_cacheable(w, v, &r);   return host_tsc_to_ns(r.latency_ticks); }

/* Median over NPAGES pages x NLINES lines of `what` after `build` per page. */
typedef void (*build_fn)(void *base, const ls_cfg_t *k);
typedef uint64_t (*probe_fn)(void *base, int line);

static double arm_median(const ls_cfg_t *k, build_fn build, probe_fn probe)
{
    static uint64_t v[NPAGES * NLINES];
    int n = 0;
    for (int p = 0; p < NPAGES; p++) {
        void *b = page_new();
        if (!b) return -1.0;
        if (build) build(b, k);
        for (int l = 0; l < NLINES; l++) v[n++] = probe(b, l);
        page_del(b);
    }
    plat_dist_t d;
    plat_dist_u64(v, (size_t)n, &d);
    return d.p50;
}

/* ── the arms ────────────────────────────────────────────────────────────── */

static void build_E(void *b, const ls_cfg_t *k)
{
    (void)k;
    plat_cpu_pin(KEEPER_CPU);
    for (int l = 0; l < NLINES; l++) ls_seed_line(w_at(b, l), ST_E, 0);
    _mm_mfence();
}
static void build_S_two_core(void *b, const ls_cfg_t *k)
{
    build_E(b, k);                                   /* keeper sole-cacher E  */
    ls_build_shared(LS_S_TWO_CORE, k, b, 0, NLINES); /* + same-socket sharer  */
}
static void build_S_evict(void *b, const ls_cfg_t *k)
{
    build_E(b, k);
    ls_build_shared(LS_S_EVICT, k, b, 0, NLINES);    /* leaves us on DISP_CPU */
    plat_cpu_pin(KEEPER_CPU);                        /* op core, as CSL does  */
}

static uint64_t probe_store(void *b, int l) { return store_ns(w_at(b, l), 0xBEEF0000ull + (uint64_t)l); }
static uint64_t probe_load (void *b, int l) { return load_ns(w_at(b, l)); }

int main(void)
{
    host_timer_calibrate();

    /* Every timed core must reach turbo class, or nothing below means
     * anything: the bracket is a fixed ~89 CORE cycles (22 ns at turbo,
     * 44 ns at base, 113 ns at 0.8 GHz). */
    uint64_t f_keeper = plat_cpu_pin_and_ramp(KEEPER_CPU);
    uint64_t f_disp   = plat_cpu_pin_and_ramp(DISP_CPU);
    plat_cpu_pin_and_ramp(COSHARER_CPU);   /* it answers the keeper's snoops */
    plat_cpu_pin_and_ramp(KEEPER_CPU);
    double fk = (double)host_tsc_to_ns(f_keeper);
    double fd = (double)host_tsc_to_ns(f_disp);
    printf("floors: keeper=%.0f ns  disposable=%.0f ns  (turbo class <= 26)\n", fk, fd);
    if (fk > 26.0 || fd > 26.0) {
        FAILF("core floor above turbo class (keeper %.0f, disp %.0f) — the "
              "machine is downclocked; this run cannot discriminate states",
              fk, fd);
        printf("FAIL\n");
        plat_cpu_freq_restore_all();
        return 1;
    }
    /* (prefetchers are disabled just below this early-exit, so nothing to
     * restore on that path) */

    /* Condition 1: prefetchers OFF on every core that loads or stores a test
     * line. Restored before exit on every path below. */
    long long pf_k = plat_cpu_prefetch_disable(KEEPER_CPU);
    long long pf_c = plat_cpu_prefetch_disable(COSHARER_CPU);
    long long pf_d = plat_cpu_prefetch_disable(DISP_CPU);
    if (pf_k < 0 || pf_c < 0 || pf_d < 0)
        FAILF("cannot disable HW prefetchers (need root + msr) — without "
              "that, a sequential store sweep measures the prefetcher");

    ls_cfg_t k = {
        .keeper_cpu = KEEPER_CPU, .cosharer_cpu = COSHARER_CPU,
        .disp_cpu = DISP_CPU, .disp_node = DISP_NODE,
        .thrash_mb = 64, .tgen = NULL, .target_hdm = 0,
    };

    /* 1 ── E store: the local-hit reference (anchor ~23 ns). */
    double e_store = arm_median(&k, build_E, probe_store);

    /* 2 ── two_core S store: must pay the S upgrade (anchor ~97 ns). */
    double s_store = arm_median(&k, build_S_two_core, probe_store);

    /* 3 ── two_core S load: the keeper's copy must still be cached
     *      (corner anchor 45 ns; DRAM is 117). */
    double s_load = arm_median(&k, build_S_two_core, probe_load);

    printf("two_core: E store=%.0f ns  S store=%.0f ns (ratio %.2f, gate >3)  "
           "S load=%.0f ns (gate <70)\n",
           e_store, s_store, e_store > 0 ? s_store / e_store : 0, s_load);
    if (e_store <= 0 || s_store <= 0) FAILF("arm produced no samples");
    if (e_store > 40.0)
        FAILF("E keeper store expected local-hit class (~23 ns anchor), got "
              "%.0f ns — the E seed did not leave a sole-cacher copy", e_store);
    if (s_store <= 3.0 * e_store)
        FAILF("two_core S keeper store expected > 3x the E store (~97 vs ~23 "
              "ns anchors), got %.0f vs %.0f (%.2fx) — the built \"S\" "
              "behaves like E, the exact failure this gate exists to catch",
              s_store, e_store, e_store > 0 ? s_store / e_store : 0);
    if (s_load >= 70.0)
        FAILF("two_core S keeper load expected cached-class (45 ns anchor, "
              "DRAM 117), got %.0f ns — the keeper's copy did not survive "
              "the build", s_load);

    /* 4 ── evict build, both halves of its claim. Condition 2: the keeper
     * idles for the whole ~15 ms thrash while the build runs on the
     * disposable core, and an idle core's clean lines die in C6 — so a
     * helper keeps the keeper core awake, exactly isolating the build's
     * COHERENCE action from the C-state physics. */
    pthread_t awake;
    g_awake_stop = 0;
    pthread_create(&awake, NULL, awake_fn, (void *)(intptr_t)KEEPER_CPU);
    double ev_keeper_load = arm_median(&k, build_S_evict, probe_load);
    g_awake_stop = 1;
    pthread_join(awake, NULL);

    /* the disposable side: its own hot floor first, then its re-load of
     * lines the thrash should have dropped. */
    double disp_hot = 0, disp_reload = 0;
    g_awake_stop = 0;
    pthread_create(&awake, NULL, awake_fn, (void *)(intptr_t)KEEPER_CPU);
    {
        static uint64_t hot[NPAGES * NLINES], rel[NPAGES * NLINES];
        int nh = 0, nr = 0;
        for (int p = 0; p < NPAGES; p++) {
            void *b = page_new();
            if (!b) break;
            /* its own hot floor: touch + immediate re-load on DISP_CPU */
            plat_cpu_pin(DISP_CPU);
            for (int l = 0; l < NLINES; l++) { load_ns(w_at(b, l)); hot[nh++] = load_ns(w_at(b, l)); }
            for (int l = 0; l < NLINES; l++) _mm_clflush((void *)w_at(b, l));
            _mm_mfence();
            build_S_evict(b, &k);                 /* ends pinned on keeper */
            plat_cpu_pin(DISP_CPU);
            for (int l = 0; l < NLINES; l++) rel[nr++] = load_ns(w_at(b, l));
            page_del(b);
        }
        plat_dist_t dh, dr;
        plat_dist_u64(hot, (size_t)nh, &dh);
        plat_dist_u64(rel, (size_t)nr, &dr);
        disp_hot = dh.p50; disp_reload = dr.p50;
        plat_cpu_pin(KEEPER_CPU);
    }
    g_awake_stop = 1;
    pthread_join(awake, NULL);

    const char *cls = disp_reload < 1.8 * disp_hot ? "CORE (still in its L1/L2!)"
                    : disp_reload < 90.0            ? "LLC (socket copy remains — the measured limit)"
                                                    : "GONE (left the socket)";
    printf("evict: keeper load=%.0f ns (gate <70)  disposable hot=%.0f ns, "
           "reload=%.0f ns -> %s (gate: >= 1.8x hot)\n",
           ev_keeper_load, disp_hot, disp_reload, cls);
    if (ev_keeper_load >= 70.0)
        FAILF("evict build: the KEEPER's copy must survive (cached-class "
              "load), got %.0f ns — the thrash evicted the wrong socket",
              ev_keeper_load);
    if (disp_reload < 1.8 * disp_hot)
        FAILF("evict build: the CO-SHARER's core copy must be displaced "
              "(reload >= 1.8x its %.0f ns hot floor), got %.0f ns — the "
              "thrash did not even clear its L1/L2",
              disp_hot, disp_reload);

    if (pf_k >= 0) plat_cpu_prefetch_restore(KEEPER_CPU,   pf_k);
    if (pf_c >= 0) plat_cpu_prefetch_restore(COSHARER_CPU, pf_c);
    if (pf_d >= 0) plat_cpu_prefetch_restore(DISP_CPU,     pf_d);
    plat_cpu_freq_restore_all();
    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}
