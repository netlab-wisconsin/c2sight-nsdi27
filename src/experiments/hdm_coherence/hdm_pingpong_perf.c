/**
 * File: src/experiments/hdm_coherence/hdm_pingpong_perf.c
 * Author: Peichen Guo
 * Description:
 *   OQ4 — cross-socket HDM ping-pong BANDWIDTH and LATENCY (see
 *   doc/opened_issues/hdm_pingpong_bandwidth_latency.md). OQ3 asked *which
 *   mechanism* resolves a host-host handoff of an HDM line (answer: host
 *   broadcasts over UPI, the device sees nothing). This test asks *how fast*
 *   that path is, versus host-DRAM controls that share the same home socket.
 *
 *   Two separate benchmarks share one binary's infrastructure:
 *
 *   --mode bw  (bandwidth saturation): N symmetric thread PAIRS (one worker on
 *       socket 0, one on socket 1) free-run cacheable 8-byte stores over a
 *       shared, many-line array for a FIXED DURATION. Bandwidth is derived from
 *       CHA PMON, NOT from the store count — in a free-running race some stores
 *       hit a line the socket already owns (local) and must not be counted. We
 *       run a WORK window (both sockets hammer shared slices) and an IDLE window
 *       (each hammers a private socket-local slice, same loop shape) and take
 *       NET = WORK - IDLE per CHA counter. The numerator is SNOOP_RESP.LND
 *       (a snoop that landed on a remote owner = a real ownership transfer):
 *           coh_bandwidth = net(SNOOP_RESP.LND) * 64 / measured_seconds
 *
 *   --mode lat (latency): RANDOMIZED. Each "test" pins a random S0 core + random
 *       S1 core and a page on a random node (S0/S1 DRAM or HDM), then ping-pongs
 *       N random lines of that page (a short alternation each); only the
 *       store+mfence that ACQUIRES ownership is timed. A TOKEN_ONLY baseline
 *       exposes the sync cost. Results group by origin (hdm/dram_s0/dram_s1);
 *       total episodes = iters*tests.
 *
 *   Scenarios apply to --mode bw only: HDM.xsock (measurement), DRAM.s1home /
 *   DRAM.s0home (same-home / home-validation controls — node N homes on socket
 *   N), and HDM.samesock (cross-socket-zero floor, both workers on S1). PMON has
 *   only 4 counter slots/CHA, so events beyond the primary pass are gathered in
 *   extra passes under --full.
 *
 *   For HDM runs a separate CLST window proves whether the device sees the hot
 *   host-host ping-pong: a positive control (device caches an adjacent line, so
 *   host access MUST snoop it) validates the monitor, then the measured
 *   ping-pong is checked for device-visible H2D beats. PMON and CLST never run
 *   concurrently (BAR polling vs CHA MSR programming perturb each other).
 *
 *   Mostly host-side: HDM is ordinary NUMA memory; needs libnuma + root +
 *   /dev/cpu/N/msr (`modprobe msr`). The device BAR is used only for the CLST
 *   device-visibility control (--no-clst skips it).
 *
 *   Usage:
 *     sudo bin/hdm_pingpong_perf --mode bw  [--pairs N] [--lines-per-pair M]
 *           [--duration-ms D] [--warmup-ms W] [--reps R] [--full]
 *           [--scenarios LIST] [--cpu-a C] [--cpu-b C] [--bdf BDF] [--no-clst]
 *           [--log-dir D] [--csv PATH]
 *     sudo bin/hdm_pingpong_perf --mode lat [--tests M] [--iters N]
 *           [--handoffs-per-line H] [--cores-per-socket N] [--rand-nodes s0,s1,hdm]
 *           [--seed S] [--full] [--cpu-a C] [--cpu-b C] [--bdf BDF] [--no-clst]
 *           [--samples-dir D] [--log-dir D] [--csv PATH]
 *
 *   --mode lat is RANDOMIZED: each "test" pins a random S0 core + random S1 core,
 *   allocates one page on a random node (S0 DRAM / S1 DRAM / HDM), and ping-pongs
 *   N random lines of that page (a short alternation each, --iters = lines/test),
 *   then frees. The test's untimed replay is bracketed by the CHA diagnostic
 *   passes (SNOOP_RESP.LND, SNOOPS_SENT.ALL, DIR_UPDATE, DIR_LOOKUP, and under
 *   --full HitMe/OSB). Repeated over --tests tests; total ping-pong episodes =
 *   iters * tests. Results group by origin (hdm / dram_s0 / dram_s1).
 */

#include <errno.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "device/avmm.h"
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "platform/plat_msr.h"
#include "device/traffic_generator.h"
#include "util.h"

/* ------------------------------------------------------------------ */
/* Defaults.                                                           */
/* ------------------------------------------------------------------ */
#define DEFAULT_PAIRS        4
#define DEFAULT_LINES_PAIR   4096        /* 256 KiB working set per pair       */
#define DEFAULT_DURATION_MS  1000
#define DEFAULT_WARMUP_MS    50
#define DEFAULT_REPS         1
#define DEFAULT_ITERS        256         /* latency: random lines (episodes)/test */
#define DEFAULT_TESTS        64          /* latency: independent random tests      */
#define DEFAULT_PPL          64          /* latency: ping-pong handoffs per line    */
#define DEFAULT_CORES_PS     32          /* physical cores/socket (random pool)    */
#define DEFAULT_CPU_A        0           /* socket-0 base core (random pool start) */
#define DEFAULT_CPU_B        32          /* socket-1 base core (random pool start) */
#define DEFAULT_LOG_DIR      "log"
#define DEFAULT_BDF          "0000:bd:00.1"
#define DEFAULT_RAND_NODES   "s0,s1,hdm" /* latency: random page-placement pool    */

#define LAT_WARMUP_DISCARD   2000        /* drop cold prefix from the TOKEN baseline */
#define LAT_LINE_DISCARD     8           /* drop cold prefix per random-line ping-pong */
#define TOKEN_ITERS          8000        /* handoffs for the TOKEN_ONLY sync baseline  */
#define CLST_PINGPONG_ITERS  2000000L    /* host-host ping-pong for CLST check */
#define CLST_TRIGGER_US      300000      /* let the CLST monitor go live first */
#define CLST_SETTLE_US       200000      /* let in-flight CLST beats drain     */
#define CLST_INTER_OP_US     100000      /* between control ops                */
#define CLST_CTRL_ITERS      4           /* positive-control device-seed repeats*/
#define DEV_PATTERN          0xBBBBBBBBBBBBBBBBULL

#define NSOCK    2
#define MAXSLOT  PLAT_CHA_SLOTS      /* 4 general counters per CHA box */
#define WORDS_PER_LINE (COH_LINE_SIZE / (unsigned)sizeof(uint64_t))   /* 8 */

/* ------------------------------------------------------------------ */
/* CHA PMON event passes (umasks per uncore PMON ref #639667).         */
/* SNOOP_RESP.LND = RSPIFWD|RSPSFWD|RSPWB: a snoop that hit a remote    */
/* owner (HitM/HitE forward or writeback) = a real ownership transfer. */
/* ------------------------------------------------------------------ */
/* Slots are plat_cha_evt_t; its fourth member (umask_ext) is 0 for every event
 * used here. The event/umask table below is unchanged by the plat_pmon_cha
 * migration — including SNOOP_RESP_LAND, which must stay 0x3C. */
typedef struct { const char *name; plat_cha_evt_t ev[MAXSLOT]; int n; } pass_t;

#define SNOOP_RESP_LAND   0x3C  /* +RSPFWDWB 2026-07-24: SnpData-hits-M lands there on SPR
                                 * (snoop_resp_bin_probe); pre-fix runs undercounted M bounces */
#define DIR_UPDATE_ANY    0x03
#define OSB_BCST_UMASK    0x1F
#define HITME_LOOKUP_ANY  0x03
#define HITME_HIT_ANY     0x1F
#define DIR_LOOKUP_SNP    0x01
#define DIR_LOOKUP_NO_SNP 0x02

/* Primary pass — always run. Slot order is load-bearing (see PE_* below). */
enum { PE_SNP_RESP = 0, PE_SNOOPS_ALL = 1, PE_DIR_UPDATE = 2, PE_REQ_RD_REM = 3 };
static const pass_t g_pass_primary = { "primary", {
    { "SNOOP_RESP.LND", CHA_EV_SNOOP_RESP,  SNOOP_RESP_LAND,                  0 },
    { "SNOOPS_SENT.ALL",CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK,  0 },
    { "DIR_UPDATE",     CHA_EV_DIR_UPDATE,  DIR_UPDATE_ANY,                   0 },
    { "REQ.RD_REMOTE",  CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS_REMOTE, 0 },
}, 4 };

/* Diagnostic passes — only under --full (extra duration windows). */
static const pass_t g_pass_bcst = { "snoops_sent", {
    { "BCST_LOCAL",    CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_BCST_LOCAL_MASK,   0 },
    { "BCST_REMOTE",   CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_BCST_REMOTE_MASK,  0 },
    { "DIRECT_LOCAL",  CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_DIRECT_LOCAL_MASK, 0 },
    { "DIRECT_REMOTE", CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_DIRECT_REMOTE_MASK,0 },
}, 4 };
static const pass_t g_pass_hitme = { "directory", {
    { "HITME_LOOKUP",   CHA_EV_HITME_LOOKUP, HITME_LOOKUP_ANY, 0 },
    { "HITME_HIT",      CHA_EV_HITME_HIT,    HITME_HIT_ANY,    0 },
    { "OSB.BCST",       CHA_EV_OSB,          OSB_BCST_UMASK,   0 },
    { "DIR_LOOKUP.SNP", CHA_EV_DIR_LOOKUP,   0x01,             0 },
}, 4 };

/* Latency diagnostic passes — each is an extra UNTIMED alternation re-run whose
 * CHA deltas attribute where the per-handoff time goes. Pass A is collected
 * whenever PMON is on; pass B (HitMe / OSB / DIR_LOOKUP.NO_SNP) adds a second
 * re-run and is gated by --full. Slot order is load-bearing (LA_ / LB_ below). */
enum { LA_RESP_LND = 0, LA_SENT_ALL = 1, LA_DIR_UPDATE = 2, LA_DIR_SNP = 3 };
enum { LB_HITME_LOOKUP = 0, LB_HITME_HIT = 1, LB_OSB = 2, LB_DIR_NOSNP = 3 };
static const pass_t g_lat_pass_a = { "lat_a", {
    { "SNOOP_RESP.LND", CHA_EV_SNOOP_RESP,  SNOOP_RESP_LAND,                 0 },
    { "SNOOPS_SENT.ALL",CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "DIR_UPDATE",     CHA_EV_DIR_UPDATE,  DIR_UPDATE_ANY,                  0 },
    { "DIR_LOOKUP.SNP", CHA_EV_DIR_LOOKUP,  DIR_LOOKUP_SNP,                  0 },
}, 4 };
static const pass_t g_lat_pass_b = { "lat_b", {
    { "HITME_LOOKUP",     CHA_EV_HITME_LOOKUP, HITME_LOOKUP_ANY,  0 },
    { "HITME_HIT",        CHA_EV_HITME_HIT,    HITME_HIT_ANY,     0 },
    { "OSB.BCST",         CHA_EV_OSB,          OSB_BCST_UMASK,    0 },
    { "DIR_LOOKUP.NO_SNP",CHA_EV_DIR_LOOKUP,   DIR_LOOKUP_NO_SNP, 0 },
}, 4 };

/* Scenarios. */
enum { SC_HDM_X, SC_DRAM_S1, SC_DRAM_S0, SC_HDM_SAME, NSCEN };
static const char *g_scen_name[NSCEN] = {
    "HDM.xsock", "DRAM.s1home", "DRAM.s0home", "HDM.samesock",
};
static const char *g_scen_origin[NSCEN] = { "hdm", "host", "host", "hdm" };

/* ------------------------------------------------------------------ */
/* Small helpers (mirrors of the other src/test/ tools).               */
/* ------------------------------------------------------------------ */
typedef struct { _Alignas(64) _Atomic int v; } padded_int_t;

/* Pin AND ramp a worker core, then say so on stderr when the core did not
 * reach turbo class. Every thread this binary spawns either gets TIMED (the
 * latency alternation) or HOLDS the contended line and must answer the peer
 * socket's snoop (the bandwidth workers), so none of them may run at the
 * 0.8 GHz idle clock: the rdtscp bracket alone is 22 ns at turbo and 113 ns at
 * 0.8 GHz, and a downclocked holder also answers snoops at DRAM class, which
 * directly depresses the handoff rate this test reports as bandwidth. */
static void worker_pin(int cpu)
{
    uint64_t floor_ticks = plat_cpu_pin_and_ramp(cpu);
    if (floor_ticks == 0) {
        fprintf(stderr, "[pingpong] warn: pin cpu%d failed\n", cpu);
        return;
    }
    uint64_t floor_ns = host_tsc_to_ns(floor_ticks);
    if (floor_ns > PLAT_CPU_TURBO_FLOOR_NS)
        fprintf(stderr, "[pingpong] warn: cpu%d bracket floor %lu ns (> %llu) — "
                "core downclocked, distrust this window\n",
                cpu, (unsigned long)floor_ns,
                (unsigned long long)PLAT_CPU_TURBO_FLOOR_NS);
}

static void ensure_dir(const char *path) { mkdir(path, 0755); }

static void chown_to_sudo_user(const char *path)
{
    const char *u = getenv("SUDO_UID");
    const char *g = getenv("SUDO_GID");
    if (!u || !g) return;
    if (chown(path, (uid_t)strtoul(u, NULL, 10),
                    (gid_t)strtoul(g, NULL, 10)) != 0)
        fprintf(stderr, "[pingpong] warn: chown(%s) failed: %s\n",
                path, strerror(errno));
}

static double ts_diff_s(const struct timespec *a, const struct timespec *b)
{
    return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) / 1e9;
}

/* Deterministic (fixed-seed) permutation of 0..n-1 via xorshift Fisher-Yates,
 * so the per-pair line walk is non-sequential (breaks accidental same-socket
 * locality) yet reproducible across runs. */
static uint32_t *make_perm(size_t n)
{
    uint32_t *perm = malloc(n * sizeof(uint32_t));
    if (!perm) return NULL;
    for (size_t i = 0; i < n; i++) perm[i] = (uint32_t)i;
    uint64_t s = 0x9E3779B97F4A7C15ULL ^ (uint64_t)n;
    for (size_t i = n; i > 1; i--) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        size_t j = (size_t)(s % i);
        uint32_t t = perm[i - 1]; perm[i - 1] = perm[j]; perm[j] = t;
    }
    return perm;
}

/* ------------------------------------------------------------------ */
/* CHA PMON: plat_pmon_cha owns the register plumbing (was a hand-rolled */
/* copy of the same ~90 lines as hdm_xsocket_snoop). The behavioural      */
/* difference is that plat_cha_delta masks each read-back to 48 bits      */
/* before subtracting, so a glitched read can no longer inject ~10^16     */
/* into a per-CHA sum.                                                   */
/* ------------------------------------------------------------------ */

/* plat_cha_program() zeroes every counter, so the post-window snapshot IS the
 * window's count; routing it through plat_cha_delta() against a zeroed
 * snapshot is what applies the 48-bit mask. */
static void snap_to_delta(plat_cha_t *cha, plat_cha_delta_t *out)
{
    plat_cha_snap_t zero, now;
    memset(&zero, 0, sizeof(zero));
    plat_cha_snap(cha, &now);
    plat_cha_delta(&zero, &now, out);
}

/* ------------------------------------------------------------------ */
/* BANDWIDTH: free-running workers + fixed-duration measured window.    */
/* ------------------------------------------------------------------ */
typedef struct {
    volatile uint64_t *base;      /* first word of this worker's slice        */
    const uint32_t    *perm;      /* line-visit order, length n_lines         */
    size_t             n_lines;
    _Atomic int       *start;
    _Atomic int       *stop;
    _Atomic int       *ready;     /* workers past pin + P-state ramp           */
    _Atomic uint64_t  *pub;       /* running store count, published per sweep  */
    uint64_t           seed;      /* distinct store stream per worker          */
    int                cpu;
} bw_worker_t;

static void *bw_worker(void *arg)
{
    bw_worker_t *w = arg;
    worker_pin(w->cpu);

    const size_t step = WORDS_PER_LINE;
    uint64_t v = w->seed, cnt = 0;

    /* Announce readiness only after the ramp, so the fixed-duration measured
     * window cannot start while some workers are still ramping — that would
     * under-count handoffs and understate the bandwidth. */
    atomic_fetch_add_explicit(w->ready, 1, memory_order_release);

    while (!atomic_load_explicit(w->start, memory_order_acquire)) _mm_pause();
    while (!atomic_load_explicit(w->stop, memory_order_relaxed)) {
        for (size_t i = 0; i < w->n_lines; i++)
            w->base[(size_t)w->perm[i] * step] = v++;          /* one 8B store/line */
        cnt += w->n_lines;
        atomic_store_explicit(w->pub, cnt, memory_order_relaxed);
    }
    _mm_mfence();
    return NULL;
}

/* Per-window worker layout. Pair k: A-side worker (even idx) on A[k], B-side
 * (odd idx) on B[k]. WORK target = shared slice k (both write it). IDLE target
 * = privA/privB slice k (disjoint, socket-local). */
typedef struct {
    int                pairs;
    size_t             lines_per_pair;
    const uint32_t    *perm;
    volatile uint64_t *shared;    /* total_lines, on the scenario node        */
    volatile uint64_t *privA;     /* total_lines, on A-side socket            */
    volatile uint64_t *privB;     /* total_lines, on B-side socket            */
    const int         *A;         /* pairs cores                              */
    const int         *B;         /* pairs cores                              */
} bw_layout_t;

static uint64_t sum_pub(_Atomic uint64_t *pub, int nthr, int parity)
{
    uint64_t s = 0;
    for (int i = parity; i < nthr; i += 2)
        s += atomic_load_explicit(&pub[i], memory_order_relaxed);
    return s;
}

/* Run one measured window. do_store=1 -> WORK (shared), 0 -> IDLE (private).
 * PMON pass @p is programmed (reset+frozen), unfrozen for exactly the duration,
 * then frozen and read. Returns measured wall seconds; fills the per-socket CHA
 * counters and the per-socket store attempts observed during the window. */
static double bw_run_window(plat_cha_t *cha, const pass_t *p, int do_store,
                            const bw_layout_t *L, int duration_ms, int warmup_ms,
                            plat_cha_delta_t *ctr,
                            uint64_t *store_s0, uint64_t *store_s1)
{
    const int N = L->pairs, nthr = 2 * N;
    const size_t step = WORDS_PER_LINE;
    const size_t slice_words = L->lines_per_pair * step;

    pthread_t        *th  = calloc((size_t)nthr, sizeof(pthread_t));
    bw_worker_t      *w   = calloc((size_t)nthr, sizeof(bw_worker_t));
    _Atomic uint64_t *pub = calloc((size_t)nthr, sizeof(_Atomic uint64_t));
    padded_int_t start, stop, ready;
    atomic_init(&start.v, 0);
    atomic_init(&stop.v, 0);
    atomic_init(&ready.v, 0);

    for (int k = 0; k < N; k++) {
        volatile uint64_t *abase = do_store ? L->shared + (size_t)k * slice_words
                                            : L->privA  + (size_t)k * slice_words;
        volatile uint64_t *bbase = do_store ? L->shared + (size_t)k * slice_words
                                            : L->privB  + (size_t)k * slice_words;
        w[2 * k] = (bw_worker_t){ abase, L->perm, L->lines_per_pair, &start.v, &stop.v,
                                  &ready.v,
                                  &pub[2 * k],     0x1111111100000000ULL ^ (uint64_t)k, L->A[k] };
        w[2 * k + 1] = (bw_worker_t){ bbase, L->perm, L->lines_per_pair, &start.v, &stop.v,
                                  &ready.v,
                                  &pub[2 * k + 1], 0x2222222200000000ULL ^ (uint64_t)k, L->B[k] };
    }
    for (int i = 0; i < nthr; i++) pthread_create(&th[i], NULL, bw_worker, &w[i]);

    /* Wait for every worker to finish pinning + ramping before opening the
     * gate. Bounded (~10 s) so one stuck thread costs a window, not the run;
     * plat_cpu_ramp itself gives up after ~6 s. */
    for (int spin = 0; spin < 10000; spin++) {
        if (atomic_load_explicit(&ready.v, memory_order_acquire) >= nthr) break;
        usleep(1000);
    }
    usleep(5000);                                   /* let all workers reach the gate */
    atomic_store_explicit(&start.v, 1, memory_order_release);
    usleep((useconds_t)warmup_ms * 1000);           /* reach steady state             */

    plat_cha_program(cha, p->ev, p->n);             /* reset + frozen */
    plat_cha_shutter(cha, 0);                       /* count starts   */

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t a0 = sum_pub(pub, nthr, 0), b0 = sum_pub(pub, nthr, 1);
    usleep((useconds_t)duration_ms * 1000);
    uint64_t a1 = sum_pub(pub, nthr, 0), b1 = sum_pub(pub, nthr, 1);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    plat_cha_shutter(cha, 1);
    atomic_store_explicit(&stop.v, 1, memory_order_relaxed);
    for (int i = 0; i < nthr; i++) pthread_join(th[i], NULL);

    snap_to_delta(cha, ctr);

    *store_s0 = a1 - a0;
    *store_s1 = b1 - b0;
    free(th); free(w); free((void *)pub);
    return ts_diff_s(&t0, &t1);
}

/* Fold one (pass,slot) across CHAs into per-socket work/idle/net + top CHA. */
typedef struct {
    uint64_t work[NSOCK], idle[NSOCK], net[NSOCK];
    int      topcha[NSOCK];
    uint64_t topnet[NSOCK];
} slotagg_t;

static void fold_slot(int e, const plat_cha_delta_t *cw,
                      const plat_cha_delta_t *ci, slotagg_t *a)
{
    memset(a, 0, sizeof(*a));
    for (int s = 0; s < NSOCK; s++) {
        a->topcha[s] = -1;
        for (int i = 0; i < PLAT_CHA_MAX; i++) {
            int64_t W = plat_cha_at(cw, s, i, e), D = plat_cha_at(ci, s, i, e);
            uint64_t nt = (W > D) ? (uint64_t)(W - D) : 0;
            a->work[s] += (uint64_t)W; a->idle[s] += (uint64_t)D; a->net[s] += nt;
            if (nt > a->topnet[s]) { a->topnet[s] = nt; a->topcha[s] = i; }
        }
    }
}

/* Fold one (pass,slot) across CHAs for a single counter array (no WORK-IDLE
 * subtraction). The latency alternation IS the work and has no private-line
 * idle baseline, so we report raw per-CHA counts; net==work here. topcha[s] is
 * the CHA with the largest count on socket s (used to name the home CHA). */
static void fold_lat(int e, const plat_cha_delta_t *c, slotagg_t *a)
{
    memset(a, 0, sizeof(*a));
    for (int s = 0; s < NSOCK; s++) {
        a->topcha[s] = -1;
        for (int i = 0; i < PLAT_CHA_MAX; i++) {
            uint64_t W = (uint64_t)plat_cha_at(c, s, i, e);
            a->work[s] += W; a->net[s] += W;
            if (W > a->topnet[s]) { a->topnet[s] = W; a->topcha[s] = i; }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Device WR_OWNED seed + CLST device-visibility capture (HDM only).    */
/* ------------------------------------------------------------------ */
static int dev_wr_owned(tgen_handle_t *h, uint64_t pa, tgen_status_t *st)
{
    tgen_config_t cfg = {
        .address = pa, .pattern = DEV_PATTERN, .pattern_delta = 0,
        .times = 1, .stride = 64,
        .cache_hint = TGEN_HINT_WR_OWNED, .read_hint = TGEN_HINT_RD_NC,
        .is_write = 1, .do_followup_rd = 1, .skip_reset = 0, .target_hdm = 1,
    };
    return tgen_run(h, &cfg, st);
}

/* Fixed-iteration 2-thread ping-pong on a single line (for the CLST window). */
typedef struct { volatile uint64_t *line; long iters; int cpu; _Atomic int *start; } cp_arg_t;
static void *cp_worker(void *a)
{
    cp_arg_t *w = a;
    worker_pin(w->cpu);
    uint64_t v = 1;
    while (!atomic_load_explicit(w->start, memory_order_acquire)) _mm_pause();
    for (long i = 0; i < w->iters; i++) *w->line = v++;
    _mm_mfence();
    return NULL;
}
static void clst_pingpong(volatile uint64_t *line, long iters, int cpu_a, int cpu_b)
{
    padded_int_t start; atomic_init(&start.v, 0);
    cp_arg_t a = { line, iters, cpu_a, &start.v };
    cp_arg_t b = { line, iters, cpu_b, &start.v };
    pthread_t ta, tb;
    pthread_create(&ta, NULL, cp_worker, &a);
    pthread_create(&tb, NULL, cp_worker, &b);
    usleep(2000);
    atomic_store_explicit(&start.v, 1, memory_order_release);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
}

/* One CLST session on a 1-page HDM buffer: a positive control on the adjacent
 * line (device caches it -> host access MUST snoop a real device copy) proves
 * the monitor is live; then the host-host ping-pong on line 0 is checked for
 * device-visible H2D beats. */
static int clst_capture(tgen_handle_t *h, const char *bdf, uint64_t pa, uint64_t size,
                        volatile uint64_t *line, long iters, int cpu_a, int cpu_b,
                        const char *clst_log, uint64_t *out_ctrl, uint64_t *out_h2d)
{
    FILE *cfp = clst_log ? fopen(clst_log, "w") : NULL;
    clst_mon_cfg_t mcfg = {
        .bdf = bdf, .filter_addr = pa, .filter_size = size,
        .filter_noise = 1, .beat_log = cfp,
    };
    clst_mon_t *mon = clst_mon_start(&mcfg);
    if (!mon) {
        fprintf(stderr, "[pingpong] clst_mon_start failed (BAR enabled? root?)\n");
        if (cfp) fclose(cfp);
        return -1;
    }
    usleep(CLST_TRIGGER_US);

    uint64_t before = clst_mon_snoops(mon);
    uint64_t pa_c = pa + COH_LINE_SIZE;
    volatile uint64_t *va_c = (volatile uint64_t *)((char *)line + COH_LINE_SIZE);
    tgen_status_t st;
    host_op_result_t r;
    for (int i = 0; i < CLST_CTRL_ITERS; i++) {
        dev_wr_owned(h, pa_c, &st);                 /* device caches it M     */
        usleep(CLST_INTER_OP_US);
        host_load_cacheable(va_c, &r);              /* host load -> M->I beat */
        usleep(CLST_INTER_OP_US);
        _mm_clflush((void *)va_c); _mm_mfence();    /* -> S->I beat           */
        usleep(CLST_INTER_OP_US);
    }
    usleep(CLST_SETTLE_US);
    *out_ctrl = clst_mon_snoops(mon) - before;

    uint64_t before_x = clst_mon_snoops(mon);
    clst_pingpong(line, iters, cpu_a, cpu_b);
    usleep(CLST_SETTLE_US);
    *out_h2d = clst_mon_snoops(mon) - before_x;

    clst_mon_stop(mon);
    if (cfp) { fclose(cfp); chown_to_sudo_user(clst_log); }
    return 0;
}

/* ------------------------------------------------------------------ */
/* LATENCY: one line, strict alternation, time only the acquiring store.*/
/* ------------------------------------------------------------------ */
typedef struct {
    volatile uint64_t *P;
    _Atomic int       *turn;     /* whose turn (0 or 1)                      */
    _Atomic int       *start;
    int                my_id, other_id, iters, do_store, cpu;
    uint64_t          *cycles;   /* out: per-handoff TSC ticks, length iters */
} lat_worker_t;

static void *lat_worker(void *arg)
{
    lat_worker_t *w = arg;
    /* This thread's rdtsc bracket IS the measurement, so it must be ramped,
     * not merely pinned. plat_cpu_ramp returns as soon as the bracket floor is
     * turbo-class, which on the hot cores of a running alternation is a few
     * microseconds — the full ~2.5 s PCU ramp is paid only on a cold core. */
    worker_pin(w->cpu);
    uint64_t v = ((uint64_t)w->my_id << 48) | 1;
    unsigned aux;

    while (!atomic_load_explicit(w->start, memory_order_acquire)) _mm_pause();
    for (int k = 0; k < w->iters; k++) {
        while (atomic_load_explicit(w->turn, memory_order_acquire) != w->my_id)
            _mm_pause();                                    /* token wait — NOT timed */
        _mm_lfence();
        uint64_t t0 = __rdtsc();
        if (w->do_store) { *w->P = v++; _mm_mfence(); }
        uint64_t t1 = __rdtscp(&aux);
        _mm_lfence();
        w->cycles[k] = t1 - t0;
        atomic_store_explicit(w->turn, w->other_id, memory_order_release);
    }
    return NULL;
}

/* Ascending double comparator. plat_stats owns every percentile DEFINITION in
 * this file; this exists only because plat_pctile_sorted_dbl() takes an
 * already-sorted array and p95/p99 are outside plat_dist_t's fixed tuple. */
static int cmp_dbl_asc(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

typedef struct { uint64_t median, p95, p99; } lat_stat_t;

/* Percentiles come from plat_stats (nearest rank). The median is bit-identical
 * to the old `sorted[n/2]` for every n. p95/p99 move from a truncated rank to
 * the nearest rank, which can select the adjacent sample when q*(n-1) has a
 * fractional part >= 0.5; at this call site's only n (TOKEN_ITERS - discard =
 * 6000) both ranks agree exactly, and only .median is consumed anyway.
 * plat_dist_t carries p25/p50/p75, so p95/p99 use the sorted-array accessor. */
static lat_stat_t lat_stats(const uint64_t *cyc, int iters, int discard)
{
    lat_stat_t s = {0, 0, 0};
    int n = iters - discard;
    if (n <= 0) return s;

    double *v = malloc((size_t)n * sizeof(double));
    if (!v) return s;
    for (int i = 0; i < n; i++) v[i] = (double)cyc[discard + i];

    plat_dist_t d;
    plat_dist_dbl(v, (size_t)n, &d);       /* sorts a copy; v is untouched   */
    s.median = (uint64_t)d.p50;

    /* plat_pctile_sorted_dbl needs an ascending array, so sort v in place —
     * it is our own scratch copy, not the caller's samples. */
    qsort(v, (size_t)n, sizeof(double), cmp_dbl_asc);
    s.p95 = (uint64_t)plat_pctile_sorted_dbl(v, (size_t)n, 0.95);
    s.p99 = (uint64_t)plat_pctile_sorted_dbl(v, (size_t)n, 0.99);
    free(v);
    return s;
}

/* Run one strict-alternation latency measurement on line P (already faulted).
 * do_store=0 is the TOKEN_ONLY baseline. cyc0/cyc1 receive per-handoff ticks
 * for the A-side (acquires from B) and B-side (acquires from A) respectively. */
static void lat_run(volatile uint64_t *P, int iters, int do_store,
                    int cpu_a, int cpu_b, uint64_t *cyc0, uint64_t *cyc1)
{
    padded_int_t start, turn;
    atomic_init(&start.v, 0);
    atomic_init(&turn.v, 0);                              /* A goes first */
    lat_worker_t a = { P, &turn.v, &start.v, 0, 1, iters, do_store, cpu_a, cyc0 };
    lat_worker_t b = { P, &turn.v, &start.v, 1, 0, iters, do_store, cpu_b, cyc1 };
    pthread_t ta, tb;
    pthread_create(&ta, NULL, lat_worker, &a);
    pthread_create(&tb, NULL, lat_worker, &b);
    usleep(2000);
    atomic_store_explicit(&start.v, 1, memory_order_release);
    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
}

/* ------------------------------------------------------------------ */
/* Scenario geometry.                                                  */
/* ------------------------------------------------------------------ */
static int scen_node(int scen, int hdm_node)
{
    switch (scen) {
        case SC_HDM_X:    return hdm_node;
        case SC_DRAM_S1:  return 1;
        case SC_DRAM_S0:  return 0;
        case SC_HDM_SAME: return hdm_node;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Bandwidth scenario: WORK + IDLE primary window, optional --full.     */
/* ------------------------------------------------------------------ */
static void run_bw_scenario(int scen, plat_cha_t *cha, int hdm_node,
                            const int *cores_s0, const int *cores_s1,
                            const int *cores_ssA, const int *cores_ssB,
                            int pairs, size_t lpp, int dur_ms, int warm_ms, int full,
                            uint64_t clst_h2d, uint64_t clst_ctrl, int clst_valid,
                            FILE *csv, FILE *rpt, int rep)
{
    size_t total_lines = (size_t)pairs * lpp;
    size_t bytes = total_lines * COH_LINE_SIZE;
    int node = scen_node(scen, hdm_node);
    const int *A = (scen == SC_HDM_SAME) ? cores_ssA : cores_s0;
    const int *B = (scen == SC_HDM_SAME) ? cores_ssB : cores_s1;
    int nodeA = plat_cpu_pkg(A[0]); if (nodeA < 0) nodeA = 0;
    int nodeB = plat_cpu_pkg(B[0]); if (nodeB < 0) nodeB = 1;

    void *shared = hdm_alloc(bytes, node);
    void *privA  = hdm_alloc(bytes, nodeA);
    void *privB  = hdm_alloc(bytes, nodeB);
    uint32_t *perm = make_perm(lpp);
    if (!shared || !privA || !privB || !perm) {
        fprintf(stderr, "[pingpong] %s: alloc failed (%zu B x3) — skipping\n",
                g_scen_name[scen], bytes);
        goto done;
    }
    if (hdm_verify_page(shared, node) != 0)
        fprintf(stderr, "[pingpong] WARNING: %s shared buffer not on node %d (spilled?)\n",
                g_scen_name[scen], node);

    bw_layout_t L = { pairs, lpp, perm,
                      (volatile uint64_t *)shared, (volatile uint64_t *)privA,
                      (volatile uint64_t *)privB, A, B };

    static plat_cha_delta_t cw, ci;      /* 4 KiB each; keep them off the stack */
    uint64_t s0w = 0, s1w = 0, s0i = 0, s1i = 0;
    double sec = bw_run_window(cha, &g_pass_primary, 1, &L, dur_ms, warm_ms, &cw, &s0w, &s1w);
    (void)bw_run_window(cha, &g_pass_primary, 0, &L, dur_ms, warm_ms, &ci, &s0i, &s1i);

    slotagg_t resp, sent, dupd, rdrem;
    fold_slot(PE_SNP_RESP,   &cw, &ci, &resp);
    fold_slot(PE_SNOOPS_ALL, &cw, &ci, &sent);
    fold_slot(PE_DIR_UPDATE, &cw, &ci, &dupd);
    fold_slot(PE_REQ_RD_REM, &cw, &ci, &rdrem);

    uint64_t net_lnd  = resp.net[0] + resp.net[1];
    uint64_t work_lnd = resp.work[0] + resp.work[1];
    uint64_t idle_lnd = resp.idle[0] + resp.idle[1];
    uint64_t net_sent = sent.net[0] + sent.net[1];
    uint64_t work_sent = sent.work[0] + sent.work[1];
    uint64_t idle_sent = sent.idle[0] + sent.idle[1];
    int home = (sent.topnet[1] > sent.topnet[0]) ? 1 : 0;
    int top_cha = sent.topcha[home];

    double handoff_rate = sec > 0 ? (double)net_lnd / sec : 0.0;
    double bps = sec > 0 ? (double)net_lnd * 64.0 / sec : 0.0;
    double gibs = bps / (1024.0 * 1024.0 * 1024.0);

    int is_hdm_x = (scen == SC_HDM_X);
    uint64_t row_clst = (is_hdm_x && clst_valid) ? clst_h2d : 0;
    uint64_t row_ctrl = (is_hdm_x && clst_valid) ? clst_ctrl : 0;

    if (csv) {
        fprintf(csv,
            "%s,%s,%d,%zu,%zu,%zu,%.4f,%d,"
            "%lu,%lu,%lu,"
            "%lu,%lu,%lu,"
            "%lu,%lu,%lu,"
            "%.1f,%.1f,%.4f,"
            "%lu,%lu,%d,%d,%s\n",
            g_scen_origin[scen], g_scen_name[scen], pairs, lpp, total_lines, bytes, sec, rep,
            (unsigned long)(s0w), (unsigned long)(s1w), (unsigned long)(s0w + s1w),
            (unsigned long)work_lnd, (unsigned long)idle_lnd, (unsigned long)net_lnd,
            (unsigned long)work_sent, (unsigned long)idle_sent, (unsigned long)net_sent,
            handoff_rate, bps, gibs,
            (unsigned long)row_clst, (unsigned long)row_ctrl, home, top_cha,
            is_hdm_x ? "measurement" : (g_scen_origin[scen][0] == 'h' ? "floor" : "control"));
        fflush(csv);
    }
    if (rpt) {
        fprintf(rpt,
            "  %-13s pairs=%-3d lpp=%-7zu ws=%-9zu sec=%.3f  net_LND=%-10lu "
            "%.3f GiB/s  home=S%d(CHA%d)  store/s=%.2e",
            g_scen_name[scen], pairs, lpp, bytes, sec, (unsigned long)net_lnd,
            gibs, home, top_cha, sec > 0 ? (double)(s0w + s1w) / sec : 0.0);
        if (is_hdm_x && clst_valid)
            fprintf(rpt, "  CLST h2d=%lu ctrl=%lu[%s]",
                    (unsigned long)clst_h2d, (unsigned long)clst_ctrl,
                    clst_ctrl > 0 ? "PASS" : "FAIL");
        fprintf(rpt, "\n");
        if (full) {
            static plat_cha_delta_t bw, bi;
            uint64_t junk0, junk1;
            (void)bw_run_window(cha, &g_pass_bcst, 1, &L, dur_ms, warm_ms, &bw, &junk0, &junk1);
            (void)bw_run_window(cha, &g_pass_bcst, 0, &L, dur_ms, warm_ms, &bi, &junk0, &junk1);
            slotagg_t bl, br, dl, dr;
            fold_slot(0, &bw, &bi, &bl); fold_slot(1, &bw, &bi, &br);
            fold_slot(2, &bw, &bi, &dl); fold_slot(3, &bw, &bi, &dr);
            fprintf(rpt, "      [full] BCST L/R=%lu/%lu  DIRECT L/R=%lu/%lu\n",
                    (unsigned long)(bl.net[0] + bl.net[1]), (unsigned long)(br.net[0] + br.net[1]),
                    (unsigned long)(dl.net[0] + dl.net[1]), (unsigned long)(dr.net[0] + dr.net[1]));
            static plat_cha_delta_t hw, hi;
            (void)bw_run_window(cha, &g_pass_hitme, 1, &L, dur_ms, warm_ms, &hw, &junk0, &junk1);
            (void)bw_run_window(cha, &g_pass_hitme, 0, &L, dur_ms, warm_ms, &hi, &junk0, &junk1);
            slotagg_t hl, hh, osb, dls;
            fold_slot(0, &hw, &hi, &hl); fold_slot(1, &hw, &hi, &hh);
            fold_slot(2, &hw, &hi, &osb); fold_slot(3, &hw, &hi, &dls);
            fprintf(rpt, "      [full] HITME_LOOKUP=%lu HIT=%lu  OSB.BCST=%lu  DIR_LOOKUP.SNP=%lu  DIR_UPDATE=%lu\n",
                    (unsigned long)(hl.net[0] + hl.net[1]), (unsigned long)(hh.net[0] + hh.net[1]),
                    (unsigned long)(osb.net[0] + osb.net[1]), (unsigned long)(dls.net[0] + dls.net[1]),
                    (unsigned long)(dupd.net[0] + dupd.net[1]));
        }
        fflush(rpt);
    }

done:
    if (shared) hdm_free(shared, bytes);
    if (privA)  hdm_free(privA, bytes);
    if (privB)  hdm_free(privB, bytes);
    free(perm);
}

/* ------------------------------------------------------------------ */
/* RANDOMIZED LATENCY: each "test" pins a random S0 core + random S1 core,      */
/* allocates one page on a random node (S0 DRAM / S1 DRAM / HDM), and ping-pongs*/
/* `iters` random lines of that page (a short alternation each), then frees.    */
/* The whole test's untimed replay is bracketed by the CHA diagnostic passes.   */
/* Repeated over `tests` tests; total ping-pong episodes = iters * tests.       */
/* ------------------------------------------------------------------ */

/* Origin classes for the random page-placement pool. */
static const char *g_origin_name[3] = { "hdm", "dram_s0", "dram_s1" };
enum { OR_HDM = 0, OR_DRAM_S0 = 1, OR_DRAM_S1 = 2 };

/* Parse "s0,s1,hdm" into a pool of (numa node, origin class). HDM is dropped if
 * no HDM node was discovered. Returns the pool size. */
static int parse_rand_nodes(const char *list, int hdm_node,
                            int pool_node[3], int pool_origin[3])
{
    int n = 0;
    char *copy = strdup(list ? list : DEFAULT_RAND_NODES), *tok, *save = NULL;
    for (tok = strtok_r(copy, ",", &save); tok && n < 3; tok = strtok_r(NULL, ",", &save)) {
        if (!strcmp(tok, "s0"))       { pool_node[n] = 0; pool_origin[n] = OR_DRAM_S0; n++; }
        else if (!strcmp(tok, "s1"))  { pool_node[n] = 1; pool_origin[n] = OR_DRAM_S1; n++; }
        else if (!strcmp(tok, "hdm")) {
            if (hdm_node >= 0) { pool_node[n] = hdm_node; pool_origin[n] = OR_HDM; n++; }
            else fprintf(stderr, "[pingpong] warn: 'hdm' in --rand-nodes but no HDM node; skipped\n");
        } else fprintf(stderr, "[pingpong] warn: unknown --rand-nodes token '%s' (want s0|s1|hdm)\n", tok);
    }
    free(copy);
    return n;
}

/* xorshift64 PRNG (seed must be nonzero). */
static inline uint64_t xrand(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    *s = x;
    return x;
}

/* Dump a per-origin/direction ns sample vector (one per line) for the Python
 * distribution/histogram. One file per (origin, direction). */
static void dump_ns_samples(const char *dir, const char *origin, const char *dirtag,
                            const uint64_t *v, int n)
{
    char path[700];
    snprintf(path, sizeof(path), "%s/lat_samples_%s_%s.txt", dir, origin, dirtag);
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "[pingpong] warn: cannot open %s: %s\n", path, strerror(errno)); return; }
    fprintf(f, "# per-episode median latency_ns (%d episodes); origin=%s dir=%s\n", n, origin, dirtag);
    for (int i = 0; i < n; i++) fprintf(f, "%lu\n", (unsigned long)v[i]);
    fclose(f);
    chown_to_sudo_user(path);
}

/* Per-test counter snapshot, summed over both sockets, plus the observed busiest
 * (home) socket/CHA (the CHA that dominates SNOOPS_SENT.ALL across the test).
 * Counter index order matches the CSV *_ph columns. */
enum { CE_RESP_LND, CE_SENT_ALL, CE_DIR_UPDATE, CE_DIR_SNP,
       CE_HITME_LOOKUP, CE_HITME_HIT, CE_OSB, CE_DIR_NOSNP, CE_N };
typedef struct {
    uint64_t net[CE_N];   /* per-event total across both sockets (raw work)   */
    int      home_socket; /* socket whose top CHA dominates SNOOPS_SENT.ALL   */
    int      home_cha;    /* that CHA index; -1 if no cross-socket activity   */
} lat_ctr_t;

/* Median of v[discard..n) (TSC cycles). 0 if empty. plat_dist_u64 copies before
 * sorting, so the caller's per-handoff array survives — it is reused for the
 * next episode. The nearest-rank p50 is the same element as the old
 * `sorted[m/2]` for every m. */
static uint64_t med_cyc(const uint64_t *v, int n, int discard)
{
    int m = n - discard;
    if (m <= 0) return 0;
    plat_dist_t d;
    plat_dist_u64(v + discard, (size_t)m, &d);
    return (uint64_t)d.p50;
}

/* median / p95 / p99 / min over a ns sample array. median and min are
 * bit-identical to the old truncated-rank version; p95/p99 are nearest rank
 * now, which agrees with the old truncated rank at the default --iters 256 and
 * can differ by one sample position at other n. */
static void agg4(const uint64_t *v, int n, uint64_t *median, uint64_t *p95,
                 uint64_t *p99, uint64_t *minv)
{
    *median = *p95 = *p99 = *minv = 0;
    if (n <= 0) return;

    double *t = malloc((size_t)n * sizeof(double));
    if (!t) return;
    for (int i = 0; i < n; i++) t[i] = (double)v[i];
    qsort(t, (size_t)n, sizeof(double), cmp_dbl_asc);

    *minv   = (uint64_t)t[0];
    *median = (uint64_t)plat_pctile_sorted_dbl(t, (size_t)n, 0.50);
    *p95    = (uint64_t)plat_pctile_sorted_dbl(t, (size_t)n, 0.95);
    *p99    = (uint64_t)plat_pctile_sorted_dbl(t, (size_t)n, 0.99);
    free(t);
}

/* Replay one test's random-line ping-pong sequence (same @line_seed as the timed
 * phase) UNTIMED under the CHA diagnostic passes, and fold the per-CHA deltas
 * into per-event nets + the observed busiest (home) socket/CHA. pass A always,
 * pass B only under @full. */
static lat_ctr_t collect_test_ctrs(plat_cha_t *cha, volatile uint64_t *page,
                                   int npage_lines, int iters, int ppl,
                                   int ca, int cb, uint64_t line_seed, int full,
                                   uint64_t *c0, uint64_t *c1)
{
    lat_ctr_t r;
    memset(&r, 0, sizeof r);
    r.home_socket = -1; r.home_cha = -1;
    plat_cha_delta_t ctr;
    slotagg_t a;

    plat_cha_program(cha, g_lat_pass_a.ev, g_lat_pass_a.n);
    plat_cha_shutter(cha, 0);
    {   uint64_t ls = line_seed;
        for (int i = 0; i < iters; i++) {
            int line = (int)(xrand(&ls) % (uint64_t)npage_lines);
            lat_run(page + (size_t)line * WORDS_PER_LINE, ppl, 1, ca, cb, c0, c1);
        } }
    plat_cha_shutter(cha, 1);
    snap_to_delta(cha, &ctr);
    fold_lat(LA_RESP_LND,   &ctr, &a); r.net[CE_RESP_LND]   = a.net[0] + a.net[1];
    fold_lat(LA_SENT_ALL,   &ctr, &a); r.net[CE_SENT_ALL]   = a.net[0] + a.net[1];
    {   int h = (a.topnet[1] > a.topnet[0]) ? 1 : 0;     /* home = busiest snooper */
        if (a.topnet[h] > 0) { r.home_socket = h; r.home_cha = a.topcha[h]; } }
    fold_lat(LA_DIR_UPDATE, &ctr, &a); r.net[CE_DIR_UPDATE] = a.net[0] + a.net[1];
    fold_lat(LA_DIR_SNP,    &ctr, &a); r.net[CE_DIR_SNP]    = a.net[0] + a.net[1];

    if (full) {
        plat_cha_program(cha, g_lat_pass_b.ev, g_lat_pass_b.n);
        plat_cha_shutter(cha, 0);
        {   uint64_t ls = line_seed;
            for (int i = 0; i < iters; i++) {
                int line = (int)(xrand(&ls) % (uint64_t)npage_lines);
                lat_run(page + (size_t)line * WORDS_PER_LINE, ppl, 1, ca, cb, c0, c1);
            } }
        plat_cha_shutter(cha, 1);
        snap_to_delta(cha, &ctr);
        fold_lat(LB_HITME_LOOKUP, &ctr, &a); r.net[CE_HITME_LOOKUP] = a.net[0] + a.net[1];
        fold_lat(LB_HITME_HIT,    &ctr, &a); r.net[CE_HITME_HIT]    = a.net[0] + a.net[1];
        fold_lat(LB_OSB,          &ctr, &a); r.net[CE_OSB]          = a.net[0] + a.net[1];
        fold_lat(LB_DIR_NOSNP,    &ctr, &a); r.net[CE_DIR_NOSNP]    = a.net[0] + a.net[1];
    }
    return r;
}

/* One CSV row (one test, one direction) for the randomized latency test. */
static void emit_latrand_row(FILE *csv, const char *origin, int node, int test_idx,
        int ca, int cb, uint64_t page_phys, int home_socket, int home_cha,
        const char *dir, int tests, int iters, int ppl,
        uint64_t median_ns, uint64_t p95_ns, uint64_t p99_ns, uint64_t min_ns,
        uint64_t tok_cyc, uint64_t clst_h2d, uint64_t clst_ctrl, uint64_t cha_lnd_net,
        const double *ph, uint64_t seed, const char *notes)
{
    uint64_t tokns = host_tsc_to_ns(tok_cyc);
    uint64_t adj = median_ns > tokns ? median_ns - tokns : 0;
    fprintf(csv,
        "%s,%d,%d,%d,%d,0x%lx,%d,%d,%s,%d,%d,%d,"
        "%lu,%lu,%lu,%lu,%lu,%lu,"
        "%lu,%lu,%lu,"
        "%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,0x%lx,%s\n",
        origin, node, test_idx, ca, cb, (unsigned long)page_phys, home_socket, home_cha, dir,
        tests, iters, ppl,
        (unsigned long)median_ns, (unsigned long)p95_ns, (unsigned long)p99_ns, (unsigned long)min_ns,
        (unsigned long)tokns, (unsigned long)adj,
        (unsigned long)clst_h2d, (unsigned long)clst_ctrl, (unsigned long)cha_lnd_net,
        ph[CE_RESP_LND], ph[CE_SENT_ALL], ph[CE_DIR_UPDATE], ph[CE_DIR_SNP],
        ph[CE_HITME_LOOKUP], ph[CE_HITME_HIT], ph[CE_OSB], ph[CE_DIR_NOSNP],
        (unsigned long)seed, notes);
}

/* The randomized latency experiment: `tests` independent tests, each with a
 * random S0+S1 core pair and a random-node page, ping-ponging `iters` random
 * lines (a short alternation of `ppl` handoffs each). Per-test stats + per-
 * handoff CHA counters land in the CSV; the per-episode median latencies are
 * accumulated per origin (hdm/dram_s0/dram_s1) into the sample files. */
static void run_lat_random(plat_cha_t *cha, const int *pool_node, const int *pool_origin,
                           int npool, int cpu_a, int cpu_b, int cores_per_socket,
                           int tests, int iters, int ppl, int no_pmon, int full,
                           uint64_t tok0_med, uint64_t tok1_med,
                           uint64_t clst_h2d, uint64_t clst_ctrl, int clst_valid,
                           const char *samples_dir, uint64_t seed, FILE *csv, FILE *rpt)
{
    const int npage_lines = (int)(COH_PAGE_SIZE / COH_LINE_SIZE);
    uint64_t rng = seed ? seed : 0x9E3779B97F4A7C15ULL;

    uint64_t *c0   = malloc((size_t)ppl   * sizeof(uint64_t));
    uint64_t *c1   = malloc((size_t)ppl   * sizeof(uint64_t));
    uint64_t *med0 = malloc((size_t)iters * sizeof(uint64_t));
    uint64_t *med1 = malloc((size_t)iters * sizeof(uint64_t));
    if (!c0 || !c1 || !med0 || !med1) {
        fprintf(stderr, "[pingpong] lat: scratch alloc failed\n");
        free(c0); free(c1); free(med0); free(med1); return;
    }

    /* Per-origin/direction sample accumulators (capacity = iters*tests). */
    size_t cap = (size_t)iters * (size_t)tests;
    uint64_t *samp[3][2];
    int nsamp[3][2];
    for (int o = 0; o < 3; o++)
        for (int d = 0; d < 2; d++) { samp[o][d] = malloc(cap * sizeof(uint64_t)); nsamp[o][d] = 0; }

    for (int t = 0; t < tests; t++) {
        int ca   = cpu_a + (int)(xrand(&rng) % (uint64_t)cores_per_socket);
        int cb   = cpu_b + (int)(xrand(&rng) % (uint64_t)cores_per_socket);
        int pi   = (int)(xrand(&rng) % (uint64_t)npool);
        int node = pool_node[pi], origin = pool_origin[pi];
        uint64_t line_seed = xrand(&rng) | 1ULL;          /* nonzero per-test line stream */

        void *page = hdm_alloc(COH_PAGE_SIZE, node);
        if (!page) { fprintf(stderr, "[pingpong] test %d: alloc on node %d failed; skipped\n", t, node); continue; }
        if (hdm_verify_page(page, node) != 0)
            fprintf(stderr, "[pingpong] WARNING: test %d page not on node %d\n", t, node);
        uint64_t page_phys = virt_to_phys(page);
        volatile uint64_t *pg = (volatile uint64_t *)page;

        /* Timed phase: each iteration picks a random line and ping-pongs it. */
        {   uint64_t ls = line_seed;
            for (int i = 0; i < iters; i++) {
                int line = (int)(xrand(&ls) % (uint64_t)npage_lines);
                lat_run(pg + (size_t)line * WORDS_PER_LINE, ppl, 1, ca, cb, c0, c1);
                med0[i] = host_tsc_to_ns(med_cyc(c0, ppl, LAT_LINE_DISCARD));
                med1[i] = host_tsc_to_ns(med_cyc(c1, ppl, LAT_LINE_DISCARD));
            } }

        /* Counter phase: replay the same sequence untimed under the CHA passes. */
        lat_ctr_t cc;
        memset(&cc, 0, sizeof cc); cc.home_socket = -1; cc.home_cha = -1;
        if (!no_pmon)
            cc = collect_test_ctrs(cha, pg, npage_lines, iters, ppl, ca, cb, line_seed, full, c0, c1);

        double H = 2.0 * (double)ppl * (double)iters;     /* cross-socket handoffs / test */
        double ph[CE_N];
        for (int e = 0; e < CE_N; e++) ph[e] = H > 0 ? (double)cc.net[e] / H : 0.0;

        uint64_t m0, p95_0, p99_0, min0, m1, p95_1, p99_1, min1;
        agg4(med0, iters, &m0, &p95_0, &p99_0, &min0);
        agg4(med1, iters, &m1, &p95_1, &p99_1, &min1);

        memcpy(samp[origin][0] + nsamp[origin][0], med0, (size_t)iters * sizeof(uint64_t));
        nsamp[origin][0] += iters;
        memcpy(samp[origin][1] + nsamp[origin][1], med1, (size_t)iters * sizeof(uint64_t));
        nsamp[origin][1] += iters;

        uint64_t row_clst = (origin == OR_HDM && clst_valid) ? clst_h2d : 0;
        uint64_t row_ctrl = (origin == OR_HDM && clst_valid) ? clst_ctrl : 0;
        const char *onm = g_origin_name[origin];
        if (csv) {
            emit_latrand_row(csv, onm, node, t, ca, cb, page_phys, cc.home_socket, cc.home_cha,
                             "toS0(B->A)", tests, iters, ppl, m0, p95_0, p99_0, min0,
                             tok0_med, row_clst, row_ctrl, cc.net[CE_RESP_LND], ph, seed, "random");
            emit_latrand_row(csv, onm, node, t, ca, cb, page_phys, cc.home_socket, cc.home_cha,
                             "toS1(A->B)", tests, iters, ppl, m1, p95_1, p99_1, min1,
                             tok1_med, row_clst, row_ctrl, cc.net[CE_RESP_LND], ph, seed, "random");
            fflush(csv);
        }
        if (rpt)
            fprintf(rpt,
                "  test %-3d %-7s node%d cores(%d,%d) home=S%d(CHA%d)  toS0=%lu toS1=%lu ns  "
                "resp/h=%.2f dirUpd/h=%.2f hitL/h=%.2f hitH/h=%.2f osb/h=%.2f\n",
                t, onm, node, ca, cb, cc.home_socket, cc.home_cha,
                (unsigned long)m0, (unsigned long)m1,
                ph[CE_RESP_LND], ph[CE_DIR_UPDATE], ph[CE_HITME_LOOKUP], ph[CE_HITME_HIT], ph[CE_OSB]);

        hdm_free(page, COH_PAGE_SIZE);
    }

    if (samples_dir)
        for (int o = 0; o < 3; o++)
            for (int d = 0; d < 2; d++)
                if (nsamp[o][d] > 0)
                    dump_ns_samples(samples_dir, g_origin_name[o], d == 0 ? "toS0" : "toS1",
                                    samp[o][d], nsamp[o][d]);
    if (rpt) fflush(rpt);

    for (int o = 0; o < 3; o++) for (int d = 0; d < 2; d++) free(samp[o][d]);
    free(c0); free(c1); free(med0); free(med1);
}

/* ------------------------------------------------------------------ */
static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: sudo %s --mode bw|lat [options]\n"
        "  --mode bw|lat        bandwidth saturation or latency (default bw)\n"
        "  bandwidth options:\n"
        "    --pairs N          symmetric S0+S1 thread pairs        (default %d)\n"
        "    --lines-per-pair M lines each pair contends over       (default %d)\n"
        "    --duration-ms D    measured steady-state window        (default %d)\n"
        "    --warmup-ms W      un-measured warmup                  (default %d)\n"
        "    --full             also run BCST/DIRECT/HitMe passes\n"
        "  latency options (randomized: each test = random S0+S1 cores + random page):\n"
        "    --tests M          independent random tests             (default %d)\n"
        "    --iters N          random lines (episodes) per test      (default %d)\n"
        "    --handoffs-per-line H  ping-pong handoffs per random line (default %d)\n"
        "    --cores-per-socket N   physical cores/socket (random pool) (default %d)\n"
        "    --rand-nodes LIST  random page pool: s0,s1,hdm           (default %s)\n"
        "    --seed S           PRNG seed (0 = time-based)            (default 0)\n"
        "    --full             also collect HitMe/OSB/DIR_LOOKUP.NO_SNP pass\n"
        "    --no-pmon          skip the CHA diagnostic-counter brackets\n"
        "    --samples-dir DIR  dump per-episode median ns samples (for distribution)\n"
        "  common:\n"
        "    --reps R           repeat the whole set                (default %d)\n"
        "    --scenarios LIST   comma list of {HDM.xsock,DRAM.s1home,DRAM.s0home,HDM.samesock}\n"
        "    --cpu-a C          socket-0 base core / MSR core       (default %d)\n"
        "    --cpu-b C          socket-1 base core / MSR core       (default %d)\n"
        "    --bdf BDF          FPGA PF1 BDF for the CLST monitor    (default %s)\n"
        "    --no-clst          skip the HDM device-visibility (CLST) capture\n"
        "    --log-dir D        base log dir                        (default %s)\n"
        "    --csv PATH         explicit CSV path (default: under run dir)\n",
        prog, DEFAULT_PAIRS, DEFAULT_LINES_PAIR, DEFAULT_DURATION_MS, DEFAULT_WARMUP_MS,
        DEFAULT_TESTS, DEFAULT_ITERS, DEFAULT_PPL, DEFAULT_CORES_PS, DEFAULT_RAND_NODES,
        DEFAULT_REPS, DEFAULT_CPU_A, DEFAULT_CPU_B, DEFAULT_BDF, DEFAULT_LOG_DIR);
}

static int parse_scenarios(const char *list, int sel[NSCEN])
{
    for (int i = 0; i < NSCEN; i++) sel[i] = 0;
    if (!list) { for (int i = 0; i < NSCEN; i++) sel[i] = 1; return NSCEN; }
    int n = 0;
    char *copy = strdup(list), *tok, *save = NULL;
    for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int hit = 0;
        for (int i = 0; i < NSCEN; i++)
            if (!strcmp(tok, g_scen_name[i])) { sel[i] = 1; n++; hit = 1; break; }
        if (!hit) fprintf(stderr, "[pingpong] warn: unknown scenario '%s'\n", tok);
    }
    free(copy);
    return n;
}

int main(int argc, char **argv)
{
    const char *mode = "bw";
    int pairs = DEFAULT_PAIRS, dur_ms = DEFAULT_DURATION_MS, warm_ms = DEFAULT_WARMUP_MS;
    size_t lpp = DEFAULT_LINES_PAIR;
    int iters = DEFAULT_ITERS, reps = DEFAULT_REPS, full = 0, no_pmon = 0, do_clst = 1;
    int cpu_a = DEFAULT_CPU_A, cpu_b = DEFAULT_CPU_B;
    const char *bdf = DEFAULT_BDF, *log_dir = DEFAULT_LOG_DIR, *csv_path = NULL, *scen_list = NULL;
    const char *samples_dir = NULL;
    int tests = DEFAULT_TESTS, ppl = DEFAULT_PPL, cores_per_socket = DEFAULT_CORES_PS;
    uint64_t seed = 0;
    const char *rand_nodes = DEFAULT_RAND_NODES;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc)             mode = argv[++i];
        else if (!strcmp(argv[i], "--pairs") && i + 1 < argc)       pairs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lines-per-pair") && i + 1 < argc) lpp = (size_t)strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--duration-ms") && i + 1 < argc) dur_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--warmup-ms") && i + 1 < argc)   warm_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--iters") && i + 1 < argc)       iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reps") && i + 1 < argc)        reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--full"))                        full = 1;
        else if (!strcmp(argv[i], "--no-pmon"))                     no_pmon = 1;
        else if (!strcmp(argv[i], "--samples-dir") && i + 1 < argc) samples_dir = argv[++i];
        else if (!strcmp(argv[i], "--tests") && i + 1 < argc)       tests = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--handoffs-per-line") && i + 1 < argc) ppl = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cores-per-socket") && i + 1 < argc)  cores_per_socket = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rand-nodes") && i + 1 < argc)  rand_nodes = argv[++i];
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)        seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--no-clst"))                     do_clst = 0;
        else if (!strcmp(argv[i], "--scenarios") && i + 1 < argc)   scen_list = argv[++i];
        else if (!strcmp(argv[i], "--cpu-a") && i + 1 < argc)       cpu_a = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-b") && i + 1 < argc)       cpu_b = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bdf") && i + 1 < argc)         bdf = argv[++i];
        else if (!strcmp(argv[i], "--log-dir") && i + 1 < argc)     log_dir = argv[++i];
        else if (!strcmp(argv[i], "--csv") && i + 1 < argc)         csv_path = argv[++i];
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "[pingpong] unknown arg: %s\n", argv[i]); usage(argv[0]); return 2; }
    }

    int is_bw = !strcmp(mode, "bw");
    if (!is_bw && strcmp(mode, "lat")) { fprintf(stderr, "[pingpong] --mode must be bw|lat\n"); return 2; }
    if (is_bw && (pairs < 1 || lpp < 1)) { fprintf(stderr, "[pingpong] bad --pairs/--lines-per-pair\n"); return 2; }
    if (!is_bw && (iters < 1 || tests < 1 || ppl < LAT_LINE_DISCARD + 4 || cores_per_socket < 1)) {
        fprintf(stderr, "[pingpong] lat: need --iters>=1 --tests>=1 --handoffs-per-line>=%d --cores-per-socket>=1\n",
                LAT_LINE_DISCARD + 4);
        return 2;
    }
    if (reps < 1) reps = 1;

    int sel[NSCEN];
    int nscen = parse_scenarios(scen_list, sel);
    if (nscen == 0) { fprintf(stderr, "[pingpong] no valid scenarios\n"); return 2; }

    int sock_a = plat_cpu_pkg(cpu_a), sock_b = plat_cpu_pkg(cpu_b);
    printf("[pingpong] mode=%s cpu-a=%d(S%d) cpu-b=%d(S%d)\n", mode, cpu_a, sock_a, cpu_b, sock_b);
    if (sock_a == sock_b)
        fprintf(stderr, "[pingpong] WARNING: cpu-a/cpu-b on same socket — cross-socket scenarios "
                "will not transfer across sockets. Pick cores on different packages.\n");

    int hdm_node = -1;
    int need_hdm = is_bw ? (sel[SC_HDM_X] || sel[SC_HDM_SAME])
                         : (strstr(rand_nodes, "hdm") != NULL);
    if (need_hdm && hdm_discover(&hdm_node) != 0) {
        fprintf(stderr, "[pingpong] hdm_discover failed — no CXL HDM NUMA node found\n");
        return 1;
    }
    if (need_hdm) printf("[pingpong] HDM NUMA node = %d\n", hdm_node);

    /* Latency: build the random page-placement pool and resolve the PRNG seed. */
    int pool_node[3], pool_origin[3], npool = 0, lat_uses_hdm = 0;
    if (!is_bw) {
        npool = parse_rand_nodes(rand_nodes, hdm_node, pool_node, pool_origin);
        if (npool == 0) { fprintf(stderr, "[pingpong] lat: empty --rand-nodes pool\n"); return 2; }
        for (int i = 0; i < npool; i++) if (pool_origin[i] == OR_HDM) lat_uses_hdm = 1;
        if (seed == 0)
            seed = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 16) ^ 0x9E3779B97F4A7C15ULL;
        printf("[pingpong] lat: %d tests x %d lines/test, %d handoffs/line, cores/socket=%d, "
               "rand_nodes=%s, seed=0x%lx\n",
               tests, iters, ppl, cores_per_socket, rand_nodes, (unsigned long)seed);
    }

    host_timer_calibrate();

    /* Core lists. S0: cpu_a..cpu_a+pairs-1; S1: cpu_b..cpu_b+pairs-1. samesock
     * needs 2*pairs cores on S1: cpu_b..+pairs-1 and cpu_b+pairs..+2*pairs-1. */
    int ncore = pairs > 0 ? pairs : 1;
    int *cores_s0 = malloc(sizeof(int) * (size_t)ncore);
    int *cores_s1 = malloc(sizeof(int) * (size_t)ncore);
    int *cores_ssA = malloc(sizeof(int) * (size_t)ncore);
    int *cores_ssB = malloc(sizeof(int) * (size_t)ncore);
    for (int k = 0; k < ncore; k++) {
        cores_s0[k]  = cpu_a + k;
        cores_s1[k]  = cpu_b + k;
        cores_ssA[k] = cpu_b + k;
        cores_ssB[k] = cpu_b + ncore + k;
        if (is_bw) {
            if (plat_cpu_pkg(cores_s0[k]) != sock_a)
                fprintf(stderr, "[pingpong] warn: core %d not on socket %d (S0 list)\n", cores_s0[k], sock_a);
            if (plat_cpu_pkg(cores_s1[k]) != sock_b)
                fprintf(stderr, "[pingpong] warn: core %d not on socket %d (S1 list)\n", cores_s1[k], sock_b);
        }
    }

    /* plat_cha_open binds each socket's MSR fd to the first cpu of that
     * package. The CHA MSR window is package-scoped, so this addresses the
     * same boxes the old open_msr_fd(cpu_a)/open_msr_fd(cpu_b) pair did for
     * any cpu-a on package 0 and cpu-b on package 1. */
    plat_cha_t *cha = plat_cha_open(NSOCK);
    if (!cha) {
        fprintf(stderr, "[pingpong] open_msr_fd failed (need root + `modprobe msr`)\n");
        free(cores_s0); free(cores_s1); free(cores_ssA); free(cores_ssB);
        return 1;
    }

    /* CLST device-visibility (HDM only): coh_alloc gives us the PA for the
     * filter; positive control validates the monitor; one host-host ping-pong
     * is checked for device-visible beats. Done once and stamped onto HDM rows.*/
    uint64_t clst_h2d = 0, clst_ctrl = 0;
    int clst_valid = 0;
    tgen_handle_t h;
    int tgen_ok = 0;
    coh_buf_t *clst_buf = NULL;
    char run_dir[512], csv_buf[700], rpt_path[700], clst_path[700];

    ensure_dir(log_dir);
    {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        char stamp[32];
        strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
        snprintf(run_dir, sizeof(run_dir), "%s/pingpong_%s_%s", log_dir, mode, stamp);
    }
    ensure_dir(run_dir);
    snprintf(rpt_path, sizeof(rpt_path), "%s/pingpong_%s.rpt", run_dir, mode);
    snprintf(clst_path, sizeof(clst_path), "%s/pingpong_%s.clst", run_dir, mode);
    if (!csv_path) {
        snprintf(csv_buf, sizeof(csv_buf), "%s/pingpong_%s.csv", run_dir, mode);
        csv_path = csv_buf;
    }

    if (do_clst && (is_bw ? sel[SC_HDM_X] : lat_uses_hdm)) {
        if (tgen_open(&h, bdf) == 0) {
            tgen_ok = 1;
            (void)tgen_check_ready(&h);
            clst_buf = coh_alloc(COH_ORIGIN_HDM, hdm_node, COH_PAGE_SIZE, -1, &h);
            if (clst_buf) {
                uint64_t pa = (uint64_t)coh_buf_phys(clst_buf);
                volatile uint64_t *line = (volatile uint64_t *)coh_buf_virt(clst_buf);
                printf("[pingpong] CLST device-visibility capture (PA 0x%lx) ...\n", (unsigned long)pa);
                clst_valid = (clst_capture(&h, bdf, pa, COH_PAGE_SIZE, line,
                                           CLST_PINGPONG_ITERS, cpu_a, cpu_b, clst_path,
                                           &clst_ctrl, &clst_h2d) == 0);
            } else {
                fprintf(stderr, "[pingpong] warn: coh_alloc(HDM) failed; CLST disabled\n");
            }
        } else {
            fprintf(stderr, "[pingpong] warn: tgen_open(%s) failed; CLST disabled. "
                    "Enable the BAR: setpci -s %s COMMAND=0x006\n", bdf, bdf);
        }
    }

    FILE *csv = fopen(csv_path, "w");
    FILE *rpt = fopen(rpt_path, "w");
    if (csv) {
        if (is_bw)
            fprintf(csv, "origin,scenario,pairs,lines_per_pair,total_lines,working_set_bytes,"
                         "duration_s,rep,store_attempts_s0,store_attempts_s1,store_attempts_total,"
                         "work_snoop_resp_lnd,idle_snoop_resp_lnd,net_snoop_resp_lnd,"
                         "work_snoops_sent,idle_snoops_sent,net_snoops_sent,"
                         "handoff_rate,coh_bandwidth_Bps,coh_bandwidth_GiBs,"
                         "clst_h2d,clst_positive_control,home_socket,top_cha,notes\n");
        else
            fprintf(csv, "origin,node,test_idx,cpu_a,cpu_b,page_phys,home_socket,home_cha,"
                         "direction,tests,iters,handoffs_per_line,"
                         "median_ns,p95_ns,p99_ns,min_ns,token_median_ns,adjusted_median_ns,"
                         "clst_h2d,clst_positive_control,cha_snoop_resp_lnd,"
                         "snoop_resp_lnd_ph,snoops_sent_all_ph,dir_update_ph,dir_lookup_snp_ph,"
                         "hitme_lookup_ph,hitme_hit_ph,osb_bcst_ph,dir_lookup_nosnp_ph,seed,notes\n");
    }
    if (rpt) {
        fprintf(rpt, "========== OQ4 HDM ping-pong %s ==========\n",
                is_bw ? "BANDWIDTH" : "LATENCY");
        fprintf(rpt, "mode=%s reps=%d cpu-a=%d(S%d) cpu-b=%d(S%d) hdm_node=%d\n",
                mode, reps, cpu_a, sock_a, cpu_b, sock_b, hdm_node);
        if (is_bw)
            fprintf(rpt, "pairs=%d lines_per_pair=%zu duration_ms=%d warmup_ms=%d full=%d\n\n",
                    pairs, lpp, dur_ms, warm_ms, full);
        else
            fprintf(rpt, "RANDOM tests=%d iters(lines/test)=%d handoffs/line=%d cores/socket=%d "
                         "rand_nodes=%s seed=0x%lx no_pmon=%d full=%d\n\n",
                    tests, iters, ppl, cores_per_socket, rand_nodes,
                    (unsigned long)seed, no_pmon, full);
    }

    /* Latency: one TOKEN_ONLY baseline (alternation sync cost, base cores). */
    uint64_t tok0_med = 0, tok1_med = 0;
    if (!is_bw) {
        uint64_t *t0 = malloc((size_t)TOKEN_ITERS * sizeof(uint64_t));
        uint64_t *t1 = malloc((size_t)TOKEN_ITERS * sizeof(uint64_t));
        if (t0 && t1) {
            lat_run(NULL /*unused for token*/, TOKEN_ITERS, 0, cpu_a, cpu_b, t0, t1);
            tok0_med = lat_stats(t0, TOKEN_ITERS, LAT_WARMUP_DISCARD).median;
            tok1_med = lat_stats(t1, TOKEN_ITERS, LAT_WARMUP_DISCARD).median;
            if (csv) {
                uint64_t n0 = host_tsc_to_ns(tok0_med), n1 = host_tsc_to_ns(tok1_med);
                const char *tfmt =
                    "n/a,-1,-1,%d,%d,0x0,-1,-1,%s,%d,%d,%d,"
                    "%lu,0,0,0,%lu,0,0,0,0,"
                    "0.0000,0.0000,0.0000,0.0000,0.0000,0.0000,0.0000,0.0000,0x%lx,baseline\n";
                fprintf(csv, tfmt, cpu_a, cpu_b, "toS0(B->A)", tests, iters, ppl,
                        (unsigned long)n0, (unsigned long)n0, (unsigned long)seed);
                fprintf(csv, tfmt, cpu_a, cpu_b, "toS1(A->B)", tests, iters, ppl,
                        (unsigned long)n1, (unsigned long)n1, (unsigned long)seed);
            }
            if (rpt)
                fprintf(rpt, "  TOKEN_ONLY    toS0=%lu ns  toS1=%lu ns  (subtracted as sync cost)\n\n",
                        (unsigned long)host_tsc_to_ns(tok0_med),
                        (unsigned long)host_tsc_to_ns(tok1_med));
        }
        free(t0); free(t1);
    }

    if (is_bw) {
        for (int rep = 0; rep < reps; rep++) {
            if (reps > 1) printf("[pingpong] rep %d/%d\n", rep + 1, reps);
            if (rpt && reps > 1) fprintf(rpt, "-- rep %d --\n", rep + 1);
            for (int sc = 0; sc < NSCEN; sc++) {
                if (!sel[sc]) continue;
                run_bw_scenario(sc, cha, hdm_node, cores_s0, cores_s1, cores_ssA, cores_ssB,
                                pairs, lpp, dur_ms, warm_ms, full,
                                clst_h2d, clst_ctrl, clst_valid, csv, rpt, rep);
            }
        }
    } else {
        run_lat_random(cha, pool_node, pool_origin, npool, cpu_a, cpu_b, cores_per_socket,
                       tests, iters, ppl, no_pmon, full, tok0_med, tok1_med,
                       clst_h2d, clst_ctrl, clst_valid, samples_dir, seed, csv, rpt);
    }

    if (rpt) {
        if (is_bw)
            fprintf(rpt,
                "\nBandwidth = net(SNOOP_RESP.LND)*64/sec (WORK-IDLE). Compare HDM.xsock to\n"
                "the DRAM control sharing its home socket (OI-2: HDM homes on S1 -> DRAM.s1home).\n"
                "A zero clst_h2d is only meaningful when clst_positive_control PASSes.\n");
        else
            fprintf(rpt,
                "\nRandomized latency: each test = random S0+S1 cores + random page on a random\n"
                "node (S0/S1 DRAM or HDM), ping-ponging random lines (short alternation each).\n"
                "median_ns is over the test's per-episode medians; adjusted = median - TOKEN_ONLY.\n"
                "Compare origin=hdm vs origin=dram_s0 / dram_s1.\n");
    }

    printf("[pingpong] CSV : %s\n[pingpong] RPT : %s\n", csv_path, rpt_path);
    if (csv) { fclose(csv); chown_to_sudo_user(csv_path); }
    if (rpt) { fclose(rpt); chown_to_sudo_user(rpt_path); }
    chown_to_sudo_user(run_dir);

    /* plat_cha_close REOPENS the freeze shutter. The old exit path left the
     * global PMON freeze bit set on both sockets, which silently zeroes every
     * programmable uncore counter for every later tool. */
    plat_cha_close(cha);
    if (clst_buf) coh_free(clst_buf);
    if (tgen_ok) tgen_close(&h);
    free(cores_s0); free(cores_s1); free(cores_ssA); free(cores_ssB);
    return 0;
}
