/**
 * File: src/experiments/host_directory/sf_cliff_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   IS THERE A SOCKET-WIDE SNOOP-FILTER CAPACITY CLIFF, AND WHERE IS IT?
 *
 *   The host's snoop filter (SF) is the per-CHA structure that records which
 *   lines the socket's cores hold in their PRIVATE L1/L2 caches. It is finite.
 *   If N cores together hold more private lines than the SF can track, the SF
 *   must back-invalidate: it evicts a tracking entry and, to stay correct, kills
 *   the private copy it was tracking. On this non-inclusive LLC a clean private
 *   victim is DROPPED rather than filled into L3, so the core's next read of
 *   that line goes all the way to DRAM.
 *
 *   That is the whole instrument, and it needs no counters:
 *
 *       ncores holder threads, each seeding F bytes into its own private cache
 *         -> re-read a fixed set of witness lines
 *         -> a witness at L1/L2-hit latency SURVIVED (still tracked)
 *         -> a witness at DRAM latency was DROPPED
 *       sweep F upward and watch the survival rate fall off a cliff
 *
 *   THE CONTROL IS THE ENTIRE EXPERIMENT. A private line can also disappear
 *   because the core's own 2 MiB L2 ran out of ways — same symptom, different
 *   mechanism. The two are separated by core count, not by latency:
 *
 *       32 cores drop at F, ONE core at the same F does not   -> SF capacity
 *       ONE core also drops at F                              -> L2 capacity
 *                                                                (or L2 set
 *                                                                 conflict)
 *
 *   so every socket-wide ladder must be run beside `--cpus <one cpu>` over the
 *   SAME footprint ladder, and a few-core arm (`--cpus 32-39`) checks that the
 *   knee scales with the number of holders the way a shared budget must.
 *
 *   WHY THE HOLDERS ARE THREADS AND WHY THEY NEVER SLEEP. An idle core sheds
 *   its clean lines to a C6 flush within a few ms, which would read as an
 *   eviction no matter what the answer is. Every
 *   holder is therefore pinned, P-state ramped, and SPINNING for the whole run;
 *   it seeds and re-reads on command. The command word is shared and the acks
 *   are per-worker, so the fill of every core completes before the first core
 *   measures — an unsynchronised version lets an early core measure before the
 *   socket-wide pressure it is supposed to feel even exists.
 *
 *   CLASSIFIER. Per worker, per footprint, measured in the same all-core
 *   conditions as the data:
 *       hot  = back-to-back re-read            (L1/L2 hit)
 *       cold = clflush + read                  (line not in the socket)
 *       survived  <=>  measured <= hot + (cold - hot)/2
 *   Per-worker, not global, because 32 busy cores do not all reach the same
 *   turbo bin and a downclocked core's own floor would otherwise read as an
 *   eviction.
 *
 *   BLIND SPOT WORTH STATING UP FRONT: latency cannot tell an SF
 *   back-invalidation from a plain L2 capacity eviction. Only the core-count
 *   control can. This probe measures WHERE lines stop surviving; it does not,
 *   by itself, prove WHY.
 *
 *   Plan: doc/specs/2026-08-12-sf-cliff-hmc-shift-host-plan.md (tasks 1 and 2).
 *
 *   ------------------------------------------------------------------------
 *   --mode hmc-pressure: THE SAME LADDER WITH THE DEVICE PUSHING BACK
 *   ------------------------------------------------------------------------
 *
 *   Task A1 of doc/specs/2026-08-13-sf-cliff-two-sided-pressure-experiment-plan.md.
 *   The FPGA loops over a host-attached DRAM active set in TGEN_MODE[3]
 *   pressure mode while the host ladder above runs unchanged. The question is
 *   whether the host's private-cache residency curve MOVES.
 *
 *   ONE PROCESS OWNS BOTH SIDES, and that is the whole reason this lives here
 *   rather than in a wrapper script. A background `tgen_pressure_smoke` under a
 *   separate `sf_cliff_probe` would put the device pressure over the host
 *   workers' fork, pin and P-state ramp as well as over the measurement, and
 *   the pressure API's duration ceiling (TGEN_PRESSURE_MAX_MS, 5 s) is a
 *   CONTRACT the caller must honour -- neither is expressible from outside.
 *
 *   THREE PHASES PER FOOTPRINT, ALWAYS IN THIS ORDER:
 *
 *       base    the host cell with the device idle
 *       co      the same cell with pressure running and warmed up
 *       recov   the same cell with the device idle again
 *
 *   `base` and `recov` bracket `co` in time, so slow drift (thermals, ambient,
 *   frequency) cannot masquerade as interference: a real effect shows up as
 *   co != base AND recov ~ base. A run where recov does not return is not
 *   evidence of anything and the report says so.
 *
 *   DISJOINT BY PROOF, NOT BY CONSTRUCTION. The device active set and every
 *   holder/reference buffer are separate plat_buf_alloc()s, so they cannot
 *   overlap -- but "cannot" is what the manifest has to be able to show, so
 *   every physical range is printed and checked pairwise before the first
 *   register write. An overlap is a hard refusal.
 *
 *   WHAT THIS ARM CANNOT CLAIM. Latency still cannot separate an SF
 *   back-invalidation from an L2 capacity eviction, and pressure adds a second
 *   ambiguity on top: a device stream is simultaneously request-rate pressure,
 *   host-LLC pressure (a device eviction lands in the host LLC of the device's
 *   own socket) and SF-tracking pressure. The `rd_nc` arm is the control that
 *   separates the first from the other two -- RdCurr never allocates, so it
 *   generates the traffic without ever taking an SF entry. If `rd_nc` hurts as
 *   much as `rd_shared`, the effect is traffic, not tracking capacity.
 *
 *   Usage:
 *     sudo bin/sf_cliff_probe --socket 1 --node 1 --cpus 32-63 --page 2M \
 *          --footprints 128K,256K,512K,1M,1536K,2M --victims-per-core 256 \
 *          --reps 7 [--out-dir DIR] [--label STR] [--dry-run]
 *
 *     sudo bin/sf_cliff_probe --mode hmc-pressure --socket 1 --node 1 \
 *          --cpus 32-63 --page 2M --footprints 1M,1536K,2M,2560K \
 *          --device-arms rd_shared:256K,rd_nc:4M --out-dir DIR
 */
#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "exp.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_preflight.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define SF_LINE        64u
#define SF_MAX_WORKERS 128
#define SF_MAX_FP      32
#define SF_MAX_VICTIMS 4096
/* Reference lines: a small PRIVATE region outside the measured footprint.
 * 32 is plenty for a median, one per 4 KiB so they do not collide, and the
 * whole pass is ~160 memory ops per core per rep -- light enough not to
 * disturb a footprint that is sitting exactly on its cache capacity. */
#define SF_REF_LINES   32u
#define SF_REF_STRIDE  4096u

/* ------------------------------------------------------------- options --- */

static int         g_socket     = 1;
static int         g_node       = 1;
static int         g_main_cpu   = -1;    /* -1 -> first cpu of the OTHER pkg  */
static int         g_victims    = 256;
static int         g_reps       = 7;
static int         g_keep_pf    = 0;
static int         g_share_buf  = 0;    /* all holders walk ONE buffer       */
static long long   g_slow_ns    = 0;     /* 0 -> per-worker auto midpoint     */
static long long   g_priv_ns    = 0;     /* 0 -> per-worker 2x hot            */
static const char *g_cpus       = NULL;  /* NULL -> physical cores of socket  */
static const char *g_page       = "2M";
static const char *g_mode       = "host-only";
static const char *g_label      = "run";
static const char *g_footprints =
    "128K,256K,384K,512K,768K,1M,1280K,1536K,1792K,2M,2560K,3M";

/* ---- --mode hmc-pressure only ------------------------------------------ */
static const char *g_bdf       = "0000:bd:00.1";
static int         g_dev_node  = 1;      /* HOST-attached DRAM. Never the HDM */
static const char *g_dev_arms  = "rd_shared:256K";
static long long   g_dev_stride    = 64;
static long long   g_dev_mops      = 0;  /* 0 = unpaced offered load          */
static long long   g_dev_alloc     = 32LL * 1024 * 1024;
static long long   g_warmup_ms     = 300;
static long long   g_press_ms      = 4000;   /* <= TGEN_PRESSURE_MAX_MS       */

static const plat_opt_t OPTS[] = {
    { "socket",           PLAT_OPT_INT, &g_socket,     "socket whose physical cores hold private lines" },
    { "node",             PLAT_OPT_INT, &g_node,       "host DRAM node for the holder buffers" },
    { "cpus",             PLAT_OPT_STR, &g_cpus,       "holder cpu list, e.g. 32-63 or 32,34,36 (default: physical cores of --socket)" },
    { "main-cpu",         PLAT_OPT_INT, &g_main_cpu,   "cpu for the conducting thread (default: first cpu of the other socket)" },
    { "page",             PLAT_OPT_STR, &g_page,       "4K or 2M (default 2M; 4K is a fragmentation control)" },
    { "footprints",       PLAT_OPT_STR, &g_footprints, "per-core private footprint ladder, K/M suffixes" },
    { "victims-per-core", PLAT_OPT_INT, &g_victims,    "witness lines re-read after each fill" },
    { "reps",             PLAT_OPT_INT, &g_reps,       "seed+measure repetitions per footprint" },
    { "slow-ns",          PLAT_OPT_U64, &g_slow_ns,    "fixed in-socket survival threshold, ns (0 = per-worker hot/cold midpoint)" },
    { "priv-ns",          PLAT_OPT_U64, &g_priv_ns,    "fixed private-cache threshold, ns (0 = per-worker 2x hot)" },
    { "keep-prefetch",    PLAT_OPT_FLAG,&g_keep_pf,    "do NOT disable the HW prefetchers (control arm only)" },
    { "share-buffer",     PLAT_OPT_FLAG,&g_share_buf,  "every holder walks the SAME lines: identical L2 load, ncores x fewer SF entries" },
    { "mode",             PLAT_OPT_STR, &g_mode,       "host-only | hmc-pressure (device active-set pressure during the co phase)" },
    { "label",            PLAT_OPT_STR, &g_label,      "free-form tag copied into every CSV row" },
    { "bdf",              PLAT_OPT_STR, &g_bdf,        "hmc-pressure: PCI BDF of the CXL device" },
    { "device-node",      PLAT_OPT_INT, &g_dev_node,   "hmc-pressure: NUMA node for the device active set; HOST-attached DRAM only" },
    { "device-arms",      PLAT_OPT_STR, &g_dev_arms,   "hmc-pressure: comma list of HINT:SIZE, e.g. rd_shared:256K,rd_nc:4M (rd_nc|rd_shared|rd_owned; SIZE 64 = one line)" },
    { "device-stride",    PLAT_OPT_U64, &g_dev_stride, "hmc-pressure: device walk stride in bytes, multiple of 64" },
    { "device-mops",      PLAT_OPT_U64, &g_dev_mops,   "hmc-pressure: offered-load cap in Mops/s (0 = unpaced). An UPPER BOUND, never a measurement" },
    { "device-alloc",     PLAT_OPT_U64, &g_dev_alloc,  "hmc-pressure: bytes to allocate for the device active set (2 MiB pages; the arm must fit one contiguous chunk)" },
    { "warmup-ms",        PLAT_OPT_U64, &g_warmup_ms,  "hmc-pressure: pressure run-up before the co phase is measured" },
    { "pressure-ms",      PLAT_OPT_U64, &g_press_ms,   "hmc-pressure: duration ceiling declared per pressure session, 1..5000" },
    { 0 }
};

/* Root for mlock + /proc/self/pagemap (plat_buf_alloc) and for the per-cpu
 * prefetch MSR. The BAR is NOT demanded here: the host-only arm is device-free
 * by construction, and demanding it would make every host-only run fail on a
 * machine whose PCIe COMMAND happens to be clear. --mode hmc-pressure runs its
 * own plat_preflight() with .need_bar set, after the mode has been parsed. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1 };

/* -------------------------------------------------------------- workers --- */

typedef enum { SCMD_REF = 1, SCMD_SEED, SCMD_MEASURE, SCMD_NOP, SCMD_STOP } sf_cmd_t;

/* One command word for ALL workers, so a command reaches every core in one
 * store instead of a 32-store ripple that would skew the fill by microseconds.
 * The ack is per worker (below) because the conductor must know that EVERY
 * core finished, not that some core did. */
static volatile int g_cmd;
static volatile int g_seq;

/* Sized and laid out so that (a) the conductor's poll of one worker's ack can
 * never sit in the same cache line as another worker's, and (b) the ack line
 * is not the line the worker spins on. Both would show up as measurement
 * noise on exactly the cores being timed. */
typedef struct {
    /* ---- set by the conductor before a command is published --------------- */
    int             cpu;
    int             nvic;
    uint8_t        *base;
    uint8_t        *refbase;     /* private reference lines, never in @base   */
    size_t          footprint;
    const uint32_t *vic;         /* victim line indices inside the footprint  */
    uint64_t       *lat;         /* nvic ticks, 64 B aligned, worker-written  */
    char            pad0[64];

    /* ---- written by the worker, read only after its ack ------------------- */
    volatile int    ack;
    int             pin_ok;
    uint64_t        hot_ticks;   /* L1/L2 hit reference at this footprint     */
    uint64_t        cold_ticks;  /* clflush + read reference                  */
    uint64_t        llc_ticks;   /* CLDEMOTE + read: this socket's L3         */
    uint64_t        seed_ticks;  /* this core's own fill, barrier excluded    */
    uint64_t        floor_ticks; /* achieved rdtscp bracket floor after ramp  */
    uint64_t        sink;
    char            pad1[64];
} sf_worker_t __attribute__((aligned(64)));

static void *sf_worker_main(void *arg)
{
    sf_worker_t *W = (sf_worker_t *)arg;
    host_op_result_t r;
    uint64_t sink = 0;
    int last = 0;

    /* THE SAMPLES ARE STAGED IN THIS CORE'S OWN MEMORY, NOT IN W->lat.
     * host_load_cacheable ends its bracket with an mfence, which drains the
     * store buffer -- so a store issued after sample i is paid for inside the
     * bracket of sample i+1. Writing straight into W->lat (conductor memory,
     * on the OTHER socket, and downgraded to S every rep by the conductor's
     * read-back) made every 8th sample carry a cross-socket RFO: a flat ~8 %
     * of witnesses read 163 ns at EVERY footprint, including 128 KiB where
     * nothing can possibly have been evicted. Staged here the stores hit L1
     * in M, and the publish memcpy below is outside every bracket. */
    uint64_t *tmp  = (uint64_t *)malloc(SF_MAX_VICTIMS * sizeof(uint64_t));
    uint32_t *vloc = (uint32_t *)malloc(SF_MAX_VICTIMS * sizeof(uint32_t));
    if (!tmp || !vloc) { fprintf(stderr, "worker staging alloc failed\n"); return NULL; }
    memset(tmp,  0, SF_MAX_VICTIMS * sizeof(uint64_t));  /* first-touch: local */
    memset(vloc, 0, SF_MAX_VICTIMS * sizeof(uint32_t));

    /* pin_and_ramp, not pin: this core is TIMED and it also answers snoops.
     * An un-ramped holder reports its own downclock as victim latency and
     * would manufacture a cliff out of nothing. */
    W->floor_ticks = plat_cpu_pin_and_ramp(W->cpu);
    W->pin_ok = W->floor_ticks != 0;

    for (;;) {
        while (g_seq == last)
            for (int i = 0; i < 256; i++) _mm_pause();
        last = g_seq;
        __sync_synchronize();   /* pairs with the fence before g_seq++: the
                                 * command's operands (footprint, nvic, vic[])
                                 * are only published by that store */

        /* Snapshot the operands into this core's own memory BEFORE any timed
         * loop. W and vic[] live in the conductor's allocation on the other
         * socket, and the conductor rewrites vic[] at every new footprint --
         * left in the loop, the first pass after a footprint change pays a
         * cross-socket miss on the index array inside the measurement. */
        int      nvic = W->nvic;
        uint8_t *base = W->base;
        uint8_t *refb = W->refbase;
        size_t   F    = W->footprint;
        if (nvic > SF_MAX_VICTIMS) nvic = SF_MAX_VICTIMS;
        memcpy(vloc, W->vic, (size_t)nvic * sizeof(uint32_t));
        _mm_mfence();

        switch ((sf_cmd_t)g_cmd) {
        case SCMD_SEED: {
            /* One load per 64 B line, in address order, so every line lands
             * clean-Exclusive in this core's private cache -- one SF entry
             * each, which is the pressure under test.
             *
             * Unrolled 8x into 8 accumulators, and NOT because the fill needs
             * to be quick. A one-load-per-iteration volatile loop retires a
             * line every ~8 cycles, so its rate is issue-bound at ~31 GiB/s
             * whether the lines come from L2 or from the LLC -- the fill rate
             * then reads FLAT across the L2 edge and says nothing. Unrolled,
             * the loads overlap and the rate becomes a property of the cache
             * that served them.
             *
             * Timed HERE, inside the worker, not around the broadcast: the
             * barrier round trip is microseconds and would be most of a small
             * fill's measured span. */
            uint64_t t0 = host_tsc_begin();
            uint64_t a0=0,a1=0,a2=0,a3=0,a4=0,a5=0,a6=0,a7=0;
            size_t o = 0;
            for (; o + 8 * SF_LINE <= F; o += 8 * SF_LINE) {
                a0 += *(const volatile uint64_t *)(base + o + 0 * SF_LINE);
                a1 += *(const volatile uint64_t *)(base + o + 1 * SF_LINE);
                a2 += *(const volatile uint64_t *)(base + o + 2 * SF_LINE);
                a3 += *(const volatile uint64_t *)(base + o + 3 * SF_LINE);
                a4 += *(const volatile uint64_t *)(base + o + 4 * SF_LINE);
                a5 += *(const volatile uint64_t *)(base + o + 5 * SF_LINE);
                a6 += *(const volatile uint64_t *)(base + o + 6 * SF_LINE);
                a7 += *(const volatile uint64_t *)(base + o + 7 * SF_LINE);
            }
            for (; o < F; o += SF_LINE)
                a0 += *(const volatile uint64_t *)(base + o);
            _mm_mfence();
            W->seed_ticks = host_tsc_end(t0);
            sink += a0+a1+a2+a3+a4+a5+a6+a7;
            break;
        }
        case SCMD_MEASURE:
            for (int i = 0; i < nvic; i++) {
                volatile uint64_t *v =
                    (volatile uint64_t *)(base + (size_t)vloc[i] * SF_LINE);
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            memcpy(W->lat, tmp, (size_t)nvic * sizeof(uint64_t));
            break;
        case SCMD_REF: {
            /* RUN IMMEDIATELY AFTER SCMD_MEASURE, ON PRIVATE LINES OUTSIDE THE
             * FOOTPRINT. Two separate corrections, both measured:
             *
             * (a) SAME PHASE. A reference pass taken BEFORE the fill follows
             *     idle spinning and catches the core in a high turbo bin
             *     (hot = 22 ns) while the measurement that follows the heavy
             *     fill runs at the all-core bin (an L2 hit = 35 ns). Ten of 32
             *     holders then had a private/LLC cut BELOW their own L2-hit
             *     latency and reported a fully resident 64 KiB footprint as
             *     97 % evicted.
             * (b) SEPARATE LINES. Referencing the witnesses themselves adds
             *     ~1280 memory ops and 256 CLFLUSH broadcasts per core per rep
             *     to a cache that is exactly full at the interesting
             *     footprint; in-socket survival at 2 MiB/core fell 99.95 % ->
             *     96.15 % from the instrument alone. These lines are private
             *     even under --share-buffer, which is also what keeps CLDEMOTE
             *     meaningful there: a demoted line 31 peers still hold comes
             *     back from a peer, not from the LLC. */
            plat_dist_t d;
            for (unsigned i = 0; i < SF_REF_LINES; i++) {   /* hot: L1 hit */
                volatile uint64_t *v =
                    (volatile uint64_t *)(refb + (size_t)i * SF_REF_STRIDE);
                host_load_cacheable(v, &r);
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, SF_REF_LINES, &d);
            W->hot_ticks = (uint64_t)d.p50;
            for (unsigned i = 0; i < SF_REF_LINES; i++) {   /* llc: in L3 */
                volatile uint64_t *v =
                    (volatile uint64_t *)(refb + (size_t)i * SF_REF_STRIDE);
                host_load_cacheable(v, &r);
                /* Inline asm, not _cldemote(): the project CFLAGS carry no
                 * -mcldemote. Same idiom as latency_refs.c / bw_host.c. */
                __asm__ __volatile__("cldemote (%0)" :: "r"(v) : "memory");
                _mm_mfence();
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, SF_REF_LINES, &d);
            W->llc_ticks = (uint64_t)d.p50;
            for (unsigned i = 0; i < SF_REF_LINES; i++) {   /* cold: not here */
                volatile uint64_t *v =
                    (volatile uint64_t *)(refb + (size_t)i * SF_REF_STRIDE);
                _mm_clflush((const void *)v);
                _mm_mfence();
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, SF_REF_LINES, &d);
            W->cold_ticks = (uint64_t)d.p50;
            break;
        }
        case SCMD_NOP:
            /* Nothing but the round trip: its time IS the barrier cost, which
             * has to come off the seed before the seed can be read as a rate.
             * At 64 KiB/core the fill is only a few microseconds and the
             * barrier is most of the measured span. */
            break;
        case SCMD_STOP:
            /* ACK BEFORE LEAVING: sf_broadcast() blocks until every worker's
             * ack matches, so a stop that returns without acknowledging hangs
             * the conductor forever holding a full set of results. */
            W->sink = sink;
            __sync_synchronize();
            W->ack = last;
            free(tmp); free(vloc);
            return NULL;
        }
        W->sink = sink;
        __sync_synchronize();
        W->ack = last;
    }
}

/* Publish one command to every worker and block until all of them acked it. */
static void sf_broadcast(sf_worker_t *W, int nw, sf_cmd_t c)
{
    g_cmd = (int)c;
    __sync_synchronize();
    g_seq++;
    /* Back off between polls. A tight remote read of a holder's ack line is
     * ~10 M cross-socket requests/s aimed at the very CHAs the holders are
     * being measured against. */
    for (int i = 0; i < nw; i++)
        while (W[i].ack != g_seq)
            for (int k = 0; k < 64; k++) _mm_pause();
    __sync_synchronize();
}

/* ---------------------------------------------------------- arg parsing --- */

/* "32-63" / "32,34,36" / "32-39,48-55". Returns the count, or -1. */
static int parse_cpu_list(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;

    while (*p) {
        char *e = NULL;
        long a = strtol(p, &e, 10);
        long b;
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

/* One size with an optional K/M/G suffix. @end receives the first unconsumed
 * character. Returns -1 on a malformed token. */
static long long parse_size(const char *p, char **end)
{
    char *e = NULL;
    long long v = strtoll(p, &e, 10);
    if (e == p || v < 0) return -1;
    if      (*e == 'K' || *e == 'k') { v *= 1024LL;               e++; }
    else if (*e == 'M' || *e == 'm') { v *= 1024LL * 1024;        e++; }
    else if (*e == 'G' || *e == 'g') { v *= 1024LL * 1024 * 1024; e++; }
    *end = e;
    return v;
}

static int parse_size_list(const char *s, size_t *out, int max)
{
    int n = 0;
    const char *p = s;

    while (*p) {
        char *e = NULL;
        long long v = parse_size(p, &e);
        if (v <= 0 || n >= max) return -1;
        if ((size_t)v % SF_LINE) return -1;          /* whole cache lines only */
        out[n++] = (size_t)v;
        if (*e == ',')       p = e + 1;
        else if (*e == '\0') break;
        else                 return -1;
    }
    return n ? n : -1;
}

/* Physical cores of @pkg: keep a cpu only when it is the FIRST entry of its
 * own thread_siblings_list, which drops the SMT twin of every core. V0 does
 * not use SMT siblings -- two hyperthreads share one L1/L2 and one SF
 * footprint, so they would add pressure without adding a holder. */
static int physical_cores_of_pkg(int pkg, int *out, int max)
{
    int n = 0;

    for (int cpu = 0; cpu < SF_MAX_WORKERS * 4; cpu++) {
        char path[160], buf[256];
        FILE *f;
        long first;
        char *e = NULL;

        if (plat_cpu_pkg(cpu) < 0) break;            /* end of the online cpus */
        if (plat_cpu_pkg(cpu) != pkg) continue;

        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(buf, sizeof buf, f)) { fclose(f); continue; }
        fclose(f);
        first = strtol(buf, &e, 10);
        if (e == buf || first != cpu) continue;      /* an SMT twin: skip */
        if (n >= max) break;
        out[n++] = cpu;
    }
    return n;
}

/* --------------------------------------------------------------- report --- */

typedef struct {
    double survived_pct;   /* <= thr_ns  : the line is still SOMEWHERE in the
                            * socket -- it did not have to be refetched from
                            * DRAM. This is the plan's classifier and the one
                            * an SF back-invalidation moves. */
    double private_pct;    /* <= priv_ns : the line is still in a PRIVATE
                            * L1/L2. Falls whenever the core's own cache
                            * overflows, whether or not the SF is involved,
                            * so the two columns together say WHERE a lost
                            * line went: LLC (private falls, survived holds)
                            * vs out of the socket (both fall). */
    double mean;           /* MEAN, not median, and on purpose: the witness
                            * distribution is bimodal (a hit or a refetch), so
                            * the mean IS the mixture -- it moves in proportion
                            * to the evicted fraction, while the median sits on
                            * the hit until more than half the set is gone.
                            * This is a deliberate exception to the repo's
                            * median-only rule for latency, which is about
                            * estimating a latency; this is a
                            * residency indicator that happens to be in ns. */
    double p50, p75, p95, p99, max;
    size_t n;
} sf_summary_t;

/* Summarise @n tick samples against per-sample thresholds in ns. @thr_ns and
 * @priv_ns are indexed by sample/@stride so one call can span several workers
 * with different references (samples of worker i occupy [i*stride,
 * (i+1)*stride)); @stride == 0 means "one worker, use index 0". */
static sf_summary_t sf_summarize(const uint64_t *t, size_t n,
                                 const uint64_t *thr_ns, const uint64_t *priv_ns,
                                 size_t stride)
{
    static const double Q[5] = { 0.50, 0.75, 0.95, 0.99, 1.00 };
    sf_summary_t s;
    double q[5];
    size_t slow = 0, evicted = 0;
    double sum = 0.0;

    memset(&s, 0, sizeof s);
    if (!n) return s;

    plat_dist_q_u64(t, n, Q, q, 5);
    s.p50 = (double)host_tsc_to_ns((uint64_t)q[0]);
    s.p75 = (double)host_tsc_to_ns((uint64_t)q[1]);
    s.p95 = (double)host_tsc_to_ns((uint64_t)q[2]);
    s.p99 = (double)host_tsc_to_ns((uint64_t)q[3]);
    s.max = (double)host_tsc_to_ns((uint64_t)q[4]);
    for (size_t i = 0; i < n; i++) {
        size_t w  = stride ? i / stride : 0;
        uint64_t ns = host_tsc_to_ns(t[i]);
        if (ns > thr_ns[w])  slow++;
        if (ns > priv_ns[w]) evicted++;
        sum += (double)ns;
    }
    s.mean = sum / (double)n;
    s.survived_pct = 100.0 * (double)(n - slow) / (double)n;
    s.private_pct  = 100.0 * (double)(n - evicted) / (double)n;
    s.n = n;
    return s;
}

/* ------------------------------------------------------- device pressure --- */

#define SF_MAX_ARMS 8

typedef struct {
    char     name[32];      /* "rd_shared:256K" — the CSV `arm` value        */
    char     hint[16];      /* "rd_shared"                                   */
    uint8_t  hint4;
    size_t   ws_bytes;      /* active-set span = n_addrs * stride            */
    uint32_t n_addrs;
} sf_dev_arm_t;

/* "rd_shared:256K,rd_nc:4M" -> arms. Returns the count, or -1 with a reason
 * on stderr. SIZE is the active-set SPAN in bytes (K/M suffixes); 64 is one
 * cache line, which is the plan's "max repeated request-rate" arm. */
static int parse_dev_arms(const char *s, sf_dev_arm_t *out, int max,
                          uint32_t stride)
{
    int n = 0;
    const char *p = s;

    while (*p) {
        const char *colon = strchr(p, ':');
        const char *comma = strchr(p, ',');
        char        hbuf[16];
        size_t      hlen;
        char       *e = NULL;
        long long   v;

        if (!colon || (comma && colon > comma)) {
            fprintf(stderr, "device arm %.*s: expected HINT:SIZE\n",
                    comma ? (int)(comma - p) : (int)strlen(p), p);
            return -1;
        }
        hlen = (size_t)(colon - p);
        if (hlen == 0 || hlen >= sizeof hbuf) {
            fprintf(stderr, "device arm: bad hint name\n"); return -1;
        }
        memcpy(hbuf, p, hlen); hbuf[hlen] = '\0';

        if (n >= max) { fprintf(stderr, "too many device arms (max %d)\n", max); return -1; }
        if      (!strcmp(hbuf, "rd_nc"))     out[n].hint4 = TGEN_HINT_RD_NC;
        else if (!strcmp(hbuf, "rd_shared")) out[n].hint4 = TGEN_HINT_RD_SHARED;
        else if (!strcmp(hbuf, "rd_owned"))  out[n].hint4 = TGEN_HINT_RD_OWNED;
        else {
            fprintf(stderr, "device arm hint '%s': expected rd_nc, rd_shared or "
                            "rd_owned. Pressure mode is reads only — the RTL "
                            "refuses a write direction outright.\n", hbuf);
            return -1;
        }
        v = parse_size(colon + 1, &e);
        if (v <= 0 || (v % SF_LINE) || (e != comma && *e != '\0')) {
            fprintf(stderr, "device arm '%s': bad active-set size (multiple of "
                            "64 B, K/M suffixes)\n", hbuf);
            return -1;
        }
        if ((unsigned long long)v / stride > 0xFFFFFFFFull || (size_t)v < stride) {
            fprintf(stderr, "device arm '%s': %lld B does not hold a whole "
                            "number of %u B strides\n", hbuf, v, stride);
            return -1;
        }
        snprintf(out[n].hint, sizeof out[n].hint, "%s", hbuf);
        out[n].ws_bytes = (size_t)v;
        out[n].n_addrs  = (uint32_t)((size_t)v / stride);
        snprintf(out[n].name, sizeof out[n].name, "%s:%zu%s", hbuf,
                 (size_t)v >= 1048576 ? (size_t)v / 1048576
                                      : ((size_t)v >= 1024 ? (size_t)v / 1024 : (size_t)v),
                 (size_t)v >= 1048576 ? "M" : ((size_t)v >= 1024 ? "K" : "B"));
        n++;
        if (!comma) break;
        p = comma + 1;
    }
    return n ? n : -1;
}

/* One open pressure session, plus the accumulated in-fabric witness across
 * however many sessions a cell needed.
 *
 * WHY IT CAN NEED MORE THAN ONE. A pressure run must be stopped inside the
 * duration ceiling it declared (TGEN_PRESSURE_MAX_MS is 5 s, past which the
 * engine's 32-bit task counters can wrap and a wrapped counter reads exactly
 * like a small one). A footprint cell is normally milliseconds, so one session
 * covers it — but --reps or a large footprint can push it over, and silently
 * overrunning the ceiling would make every rate on the row unpublishable. So
 * the cell calls press_tick() between reps and the session is recycled when it
 * is close to the ceiling. BSTAT is 64-bit and per-session, so the achieved
 * rate is accumulated rather than lost. */
typedef struct {
    tgen_handle_t      *h;
    tgen_pressure_cfg_t cfg;
    unsigned            warmup_ms;
    int                 active;
    struct timespec     t0;
    uint64_t            ops_done;     /* Σ BAT_OPS_DONE over sessions        */
    uint64_t            cycles;       /* Σ BAT_CYCLES  over sessions         */
    unsigned            sessions;
    int                 identity_ok;  /* every session's identities held     */
    int                 failed;       /* a start or a stop failed            */
} sf_press_t;

static void sleep_ms(unsigned ms)
{
    struct timespec t;
    t.tv_sec  = (time_t)(ms / 1000u);
    t.tv_nsec = (long)(ms % 1000u) * 1000000L;
    (void)nanosleep(&t, NULL);
}

static double elapsed_ms(const struct timespec *a)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - a->tv_sec) * 1e3
         + (double)(now.tv_nsec - a->tv_nsec) / 1e6;
}

static int press_open(sf_press_t *P)
{
    if (P->active) return 0;
    if (tgen_pressure_start(P->h, &P->cfg) != 0) {
        fprintf(stderr, "[sf_cliff] tgen_pressure_start failed — see the "
                        "driver's REFUSED message above; a refusal is a config "
                        "error and needs no reset\n");
        P->failed = 1;
        return -1;
    }
    clock_gettime(CLOCK_MONOTONIC, &P->t0);
    P->active = 1;
    P->sessions++;
    /* The run-up is NOT optional. An allocating arm has to fill the DCOH host
     * cache (and, through it, the host's tracking of the device) before the
     * host cell is measured, or the co phase measures the fill rather than the
     * steady state. */
    sleep_ms(P->warmup_ms);
    return 0;
}

static int press_close(sf_press_t *P)
{
    tgen_bstat_t snap;
    char         why[192];
    int          rc;

    if (!P->active) return 0;
    memset(&snap, 0, sizeof snap);
    rc = tgen_pressure_stop(P->h, &snap);
    P->active = 0;
    if (rc != 0) {
        fprintf(stderr, "[sf_cliff] tgen_pressure_stop failed (session %u)\n",
                P->sessions);
        P->failed = 1;
    }
    P->ops_done += snap.c[TGEN_BSTAT_BAT_OPS_DONE];
    P->cycles   += snap.c[TGEN_BSTAT_BAT_CYCLES];
    why[0] = '\0';
    if (tgen_bstat_check_identities(&snap, why, sizeof why) != 0) {
        fprintf(stderr, "[sf_cliff] BSTAT identity FAILED: %s\n", why);
        P->identity_ok = 0;
    }
    if (snap.c[TGEN_BSTAT_BAT_OPS_DONE] == 0) {
        fprintf(stderr, "[sf_cliff] pressure session %u completed ZERO ops — "
                        "the engine was armed but issued nothing\n", P->sessions);
        P->identity_ok = 0;
    }
    return rc;
}

/* Recycle the session before it can reach its declared ceiling. Called between
 * reps, where a stop/start is harmless: the host cell re-seeds anyway. */
static void press_tick(sf_press_t *P)
{
    if (!P->active) return;
    if (elapsed_ms(&P->t0) < (double)P->cfg.max_ms - 800.0) return;
    (void)press_close(P);
    (void)press_open(P);
}

static double press_mops(const sf_press_t *P)
{
    return P->cycles ? (double)P->ops_done * (TGEN_PLD_CLK_HZ / 1e6)
                       / (double)P->cycles
                     : 0.0;
}

/* ------------------------------------------------------------- one cell --- */

/* Everything one footprint cell needs that does not change from cell to cell.
 * A struct rather than 20 parameters: the alternative is a signature nobody
 * can read and a call site nobody can check. */
typedef struct {
    exp_ctx_t   *ctx;
    sf_worker_t *W;
    int          nw;
    const int   *cpus;
    uint32_t    *vic;
    uint64_t    *ws, *rw, *href, *lref, *cref, *thr_ns, *priv_ns;
    plat_page_t  page;
    /* labels written into every row of this cell */
    const char  *arm;        /* "none" or "rd_shared:256K"                   */
    const char  *phase;      /* host_only | base | co | recov                */
    const char  *dev_hint;   /* "-" outside the co phase                     */
    size_t       dev_ws;     /* 0 outside the co phase                       */
} sf_cell_ctx_t;

/* CSV tail shared by every row: the arm/phase labels and the device witness.
 * @P is NULL for a device-idle phase, and then the device columns are written
 * as "-" / 0 rather than left blank, so a reader can tell "this phase had no
 * device" from "the witness was not collected". */
static void cell_tail(char *buf, size_t n, const sf_cell_ctx_t *C,
                      const sf_press_t *P)
{
    /* Explicit precisions, not because any caller is near them but because the
     * three labels are `const char *`s the compiler cannot bound -- without
     * them -Wformat-truncation assumes 575 bytes and warns on a buffer that is
     * in fact three times the real worst case. */
    snprintf(buf, n, "%.31s,%.15s,%.15s,%zu,%.2f,%llu,%d",
             C->arm, C->phase, C->dev_hint, C->dev_ws,
             P ? press_mops(P) : 0.0,
             P ? (unsigned long long)P->ops_done : 0ull,
             P ? (P->identity_ok && !P->failed) : -1);
}

/* Run @g_reps seed/measure/reference rounds at footprint @F and emit the
 * socket_rep, worker and socket rows. @P, when non-NULL, is a LIVE pressure
 * session: it is ticked between reps so it never reaches its ceiling.
 *
 * Returns the socket-aggregate survival; @out_p95 gets the aggregate p95. */
static double sf_measure_cell(sf_cell_ctx_t *C, size_t F, sf_press_t *P,
                              double *out_p95, double *out_priv)
{
    sf_worker_t *W   = C->W;
    const int   *cpus = C->cpus;
    int          nw  = C->nw;
    size_t lines = F / SF_LINE;
    int    nvic  = (int)(lines < (size_t)g_victims ? lines : (size_t)g_victims);
    char   tail[160];

    /* Witnesses spread evenly over the ACTIVE footprint, so the sample
     * covers lines seeded early (LRU-old) and late alike -- PLUS a one-line
     * skew per witness inside its own slot. Without the skew the witness
     * stride is a power of two and the witnesses collide with EACH OTHER
     * in the L2: at a 4 MiB footprint a 512-line stride puts all 128 of
     * them in 4 of the 2048 L2 sets, 32 deep in a 16-way cache, so half
     * would "not survive" a footprint that fits. The skew keeps every
     * witness inside its own slot (so the spread is unchanged) while
     * walking the set index one step at a time. */
    size_t slot = lines / (size_t)nvic;
    for (int k = 0; k < nvic; k++)
        C->vic[k] = (uint32_t)((size_t)k * slot + (size_t)k % slot);

    for (int i = 0; i < nw; i++) { W[i].footprint = F; W[i].nvic = nvic; }

    int cldemote_failed = 0;
    size_t per_worker = (size_t)g_reps * (size_t)nvic;
    uint64_t seed_rep[SF_MAX_FP > 64 ? SF_MAX_FP : 64];
    uint64_t seed_nrep = 0;
    for (int rep = 0; rep < g_reps; rep++) {
        if (P) press_tick(P);
        /* Wall time of the fill, as a witness that the walk is real: it
         * must scale with F. A seed that silently did nothing would leave
         * every survival column at 100 % and look exactly like "no cliff". */
        sf_broadcast(W, nw, SCMD_SEED);
        {   /* Median across holders (one slow core must not set the rate)
             * and, below, median across reps -- NOT the mean. Rep 0 fills
             * from wherever plat_buf_alloc's prefault left the pages, which
             * is the CONDUCTOR's socket, so it is a cross-socket pull that
             * belongs to no cache level and swings the mean 3x. */
            uint64_t sv[SF_MAX_WORKERS];
            plat_dist_t sd;
            for (int i = 0; i < nw; i++) sv[i] = W[i].seed_ticks;
            plat_dist_u64(sv, (size_t)nw, &sd);
            if (seed_nrep < sizeof seed_rep / sizeof seed_rep[0])
                seed_rep[seed_nrep++] = (uint64_t)sd.p50;
        }
        sf_broadcast(W, nw, SCMD_MEASURE);
        sf_broadcast(W, nw, SCMD_REF);       /* same phase as the data */
        for (int i = 0; i < nw; i++) {
            C->href[(size_t)i * (size_t)g_reps + (size_t)rep] = W[i].hot_ticks;
            C->lref[(size_t)i * (size_t)g_reps + (size_t)rep] = W[i].llc_ticks;
            C->cref[(size_t)i * (size_t)g_reps + (size_t)rep] = W[i].cold_ticks;
        }
        for (int i = 0; i < nw; i++)
            memcpy(&C->ws[(size_t)i * per_worker + (size_t)rep * (size_t)nvic],
                   W[i].lat, (size_t)nvic * sizeof(uint64_t));
    }

    /* THE SHUTTER CLOSES HERE, not in the caller. Every row below carries the
     * in-fabric witness for the pressure that produced it, so a row can never
     * say "co" while quoting a rate from some other cell's session. */
    if (P) (void)press_close(P);

    for (int i = 0; i < nw; i++) {
        plat_dist_t dhr, dlr, dcr;
        plat_dist_u64(&C->href[(size_t)i * (size_t)g_reps], (size_t)g_reps, &dhr);
        plat_dist_u64(&C->lref[(size_t)i * (size_t)g_reps], (size_t)g_reps, &dlr);
        plat_dist_u64(&C->cref[(size_t)i * (size_t)g_reps], (size_t)g_reps, &dcr);
        W[i].hot_ticks = (uint64_t)dhr.p50;
        W[i].llc_ticks = (uint64_t)dlr.p50;
        W[i].cold_ticks = (uint64_t)dcr.p50;
        uint64_t hot  = host_tsc_to_ns(W[i].hot_ticks);
        uint64_t cold = host_tsc_to_ns(W[i].cold_ticks);
        C->thr_ns[i] = g_slow_ns ? (uint64_t)g_slow_ns
                                 : (cold > hot ? hot + (cold - hot) / 2 : hot + 20);
        /* THE PRIVATE/LLC CUT IS MEASURED, NOT A MULTIPLE OF hot. hot
         * tracks the CORE clock (22 ns at single-core turbo, 32 ns with
         * all 32 cores busy) while an LLC hit is mostly uncore and barely
         * moves, so any fixed multiple of hot means something different in
         * a 1-core arm than in a 32-core arm -- and the whole experiment
         * compares exactly those two. CLDEMOTE is a HINT the core may
         * drop; when it lands the reference is well above hot, and when it
         * does not we fall back and say so. */
        uint64_t llc = host_tsc_to_ns(W[i].llc_ticks);
        uint64_t fallback = hot + hot / 2;          /* 1.5x hot */
        if (g_priv_ns) {
            C->priv_ns[i] = (uint64_t)g_priv_ns;
        } else if (llc >= fallback) {
            C->priv_ns[i] = hot + (llc - hot) / 2;
        } else {
            /* A REFERENCE THAT IS NOT CLEARLY ABOVE hot IS NOT A REFERENCE.
             * Two ways CLDEMOTE stops producing one: the core drops the
             * hint, or -- with --share-buffer -- 31 peers still hold the
             * line, so the demoted core gets it back from a peer instead
             * of from the LLC. Taking the midpoint of a marginal llc puts
             * the cut UNDERNEATH the L2-hit latency and reports a full,
             * resident footprint as 77 % evicted. 1.5x hot sits between an
             * L2 hit (~1.15x) and an LLC hit (~1.8-2.1x) at every clock
             * this run reaches. */
            C->priv_ns[i] = fallback;
            cldemote_failed++;
        }
        /* Same trap from the other side: never let a measured cut land on
         * the L2 hit either. */
        if (C->priv_ns[i] < hot + hot / 4) C->priv_ns[i] = hot + hot / 4;
    }

    /* The barrier's own cost, measured right here rather than assumed:
     * seed spans of a few microseconds are mostly round trip. */
    uint64_t bar_ticks = 0;
    for (int k = 0; k < 8; k++) {
        uint64_t tb = host_tsc_begin();
        sf_broadcast(W, nw, SCMD_NOP);
        bar_ticks += host_tsc_end(tb);
    }
    double barrier_ns = (double)host_tsc_to_ns(bar_ticks) / 8.0;

    /* Each holder's own fill, median over holders and mean over reps.
     * The barrier is NOT in this span -- it is reported beside it so a
     * reader can see how much of the wall clock it was. */
    plat_dist_t dsr;
    plat_dist_u64(seed_rep, (size_t)seed_nrep, &dsr);
    double seed_ns = (double)host_tsc_to_ns((uint64_t)dsr.p50);
    double seed_gibs = seed_ns > 0.0
        ? (double)F / 1073741824.0 / (seed_ns / 1e9) : -1.0;

    cell_tail(tail, sizeof tail, C, P);

    /* One socket row per rep. Drift across reps inside one cell is the
     * tell for ambient interference: a cell whose survival walks in one
     * direction rep after rep is measuring the machine warming up, not
     * the footprint. */
    for (int rep = 0; rep < g_reps; rep++) {
        for (int i = 0; i < nw; i++)
            memcpy(&C->rw[(size_t)i * (size_t)nvic],
                   &C->ws[(size_t)i * per_worker + (size_t)rep * (size_t)nvic],
                   (size_t)nvic * sizeof(uint64_t));
        sf_summary_t sr = sf_summarize(C->rw, (size_t)nw * (size_t)nvic,
                                       C->thr_ns, C->priv_ns, (size_t)nvic);
        plat_report_csv_row(C->ctx->rep,
            "%s,%s,%d,%d,%s,%d,%zu,%zu,socket_rep,-1,%d,%zu,-1,-1,-1,-1,-1,-1,"
            "%.3f,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f,%.2f,-1,-1,-1,%d,%s",
            g_mode, g_label, g_socket, g_node, plat_page_name(C->page), nw,
            F, F * (size_t)nw, rep, sr.n,
            sr.survived_pct, sr.private_pct,
            sr.p50, sr.p75, sr.p95, sr.p99, sr.max, sr.mean, g_share_buf, tail);
    }

    /* per-worker rows, and the worst core (the guard against one bad core
     * or one IRQ source carrying the whole aggregate) */
    double   worst = 200.0;
    int      worst_cpu = -1;
    uint64_t hv[SF_MAX_WORKERS], cv[SF_MAX_WORKERS], tv[SF_MAX_WORKERS];
    uint64_t pv[SF_MAX_WORKERS], lv[SF_MAX_WORKERS];
    for (int i = 0; i < nw; i++) {
        sf_summary_t sw = sf_summarize(&C->ws[(size_t)i * per_worker], per_worker,
                                       &C->thr_ns[i], &C->priv_ns[i], 0);
        hv[i] = host_tsc_to_ns(W[i].hot_ticks);
        cv[i] = host_tsc_to_ns(W[i].cold_ticks);
        tv[i] = C->thr_ns[i];
        pv[i] = C->priv_ns[i];
        lv[i] = host_tsc_to_ns(W[i].llc_ticks);
        if (sw.survived_pct < worst) { worst = sw.survived_pct; worst_cpu = cpus[i]; }
        plat_report_csv_row(C->ctx->rep,
            "%s,%s,%d,%d,%s,%d,%zu,%zu,worker,%d,-1,%zu,%llu,%llu,%llu,%llu,"
            "%llu,%llu,%.3f,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f,%.2f,%.4f,%.2f,%.2f,%d,%s",
            g_mode, g_label, g_socket, g_node, plat_page_name(C->page), nw,
            F, F * (size_t)nw, cpus[i], sw.n,
            (unsigned long long)host_tsc_to_ns(W[i].floor_ticks),
            (unsigned long long)host_tsc_to_ns(W[i].hot_ticks),
            (unsigned long long)host_tsc_to_ns(W[i].llc_ticks),
            (unsigned long long)host_tsc_to_ns(W[i].cold_ticks),
            (unsigned long long)C->thr_ns[i], (unsigned long long)C->priv_ns[i],
            sw.survived_pct, sw.private_pct,
            sw.p50, sw.p75, sw.p95, sw.p99, sw.max,
            sw.mean, seed_ns / 1e6, seed_gibs, barrier_ns / 1e3, g_share_buf, tail);
    }

    sf_summary_t sa = sf_summarize(C->ws, (size_t)nw * per_worker,
                                   C->thr_ns, C->priv_ns, per_worker);

    /* The table's hot/cold/thr are the MEDIAN across holders. The classifier
     * itself never uses them -- every sample is judged against its own
     * core's threshold -- but a reader needs one number per row. */
    plat_dist_t dh, dc, dt, dp, dl;
    plat_dist_u64(lv, (size_t)nw, &dl);
    plat_dist_u64(hv, (size_t)nw, &dh);
    plat_dist_u64(cv, (size_t)nw, &dc);
    plat_dist_u64(tv, (size_t)nw, &dt);
    plat_dist_u64(pv, (size_t)nw, &dp);
    plat_report_say(C->ctx->rep,
        "  %-14s %6zu KiB %5llu %5llu %5llu | %7.2f%% %6.2f%% | "
        "%6.1f %5.0f %5.0f | %8.1f | %6.2f%% cpu%d%s\n",
        C->phase, F / 1024,
        (unsigned long long)(uint64_t)dh.p50, (unsigned long long)(uint64_t)dl.p50,
        (unsigned long long)(uint64_t)dc.p50,
        sa.survived_pct, sa.private_pct,
        sa.mean, sa.p50, sa.p95, seed_gibs, worst, worst_cpu,
        cldemote_failed ? "  [CLDEMOTE dropped: priv cut fell back to 1.5x hot]"
                        : "");
    fflush(stdout);

    plat_report_csv_row(C->ctx->rep,
        "%s,%s,%d,%d,%s,%d,%zu,%zu,socket,-1,-1,%zu,-1,%llu,%llu,%llu,%llu,"
        "%llu,%.3f,%.3f,%.1f,%.1f,%.1f,%.1f,%.1f,%.2f,%.4f,%.2f,%.2f,%d,%s",
        g_mode, g_label, g_socket, g_node, plat_page_name(C->page), nw,
        F, F * (size_t)nw, sa.n,
        (unsigned long long)(uint64_t)dh.p50, (unsigned long long)(uint64_t)dl.p50,
        (unsigned long long)(uint64_t)dc.p50,
        (unsigned long long)(uint64_t)dt.p50, (unsigned long long)(uint64_t)dp.p50,
        sa.survived_pct, sa.private_pct,
        sa.p50, sa.p75, sa.p95, sa.p99, sa.max,
        sa.mean, seed_ns / 1e6, seed_gibs, barrier_ns / 1e3, g_share_buf, tail);

    if (out_p95)  *out_p95  = sa.p95;
    if (out_priv) *out_priv = sa.private_pct;
    return sa.survived_pct;
}

/* ------------------------------------------------------------------ main --- */

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "sf_cliff_probe",
                              "socket-wide snoop-filter capacity cliff: how much "
                              "private-cache residency survives N holders x F bytes",
                              OPTS, &PRE);
    if (!ctx) return 1;

    int      cpus[SF_MAX_WORKERS];
    size_t   fps[SF_MAX_FP];
    sf_dev_arm_t arms[SF_MAX_ARMS];
    int      nw = 0, nfp = 0, ncreated = 0, narms = 0;
    int      pressure_mode = 0;
    plat_page_t page;
    plat_buf_t devbuf = {0};
    tgen_handle_t tg = {0};
    int      tg_open = 0;
    const plat_chunk_t *devchunk = NULL;
    int rc = 1;

    if (!strcmp(g_page, "2M") || !strcmp(g_page, "2m"))      page = PLAT_PAGE_2M;
    else if (!strcmp(g_page, "4K") || !strcmp(g_page, "4k")) page = PLAT_PAGE_4K;
    else { fprintf(stderr, "bad --page %s (4K or 2M)\n", g_page); goto out_ctx; }

    if (!strcmp(g_mode, "host-only")) {
        pressure_mode = 0;
    } else if (!strcmp(g_mode, "hmc-pressure")) {
        pressure_mode = 1;
    } else {
        fprintf(stderr,
                "--mode %s is not implemented. host-only and hmc-pressure exist;\n"
                "the hmc-resident arm is task 3 of\n"
                "doc/specs/2026-08-12-sf-cliff-hmc-shift-host-plan.md.\n", g_mode);
        goto out_ctx;
    }
    if (pressure_mode) {
        if (g_dev_stride < 64 || (g_dev_stride % 64)) {
            fprintf(stderr, "--device-stride %lld must be a nonzero multiple of "
                            "64 (pressure walks cache lines)\n", g_dev_stride);
            goto out_ctx;
        }
        if (g_press_ms < 1 || g_press_ms > (long long)TGEN_PRESSURE_MAX_MS) {
            fprintf(stderr, "--pressure-ms %lld must be 1..%u — past that the "
                            "engine's 32-bit task counters can wrap, and a "
                            "wrapped counter reads exactly like a small one\n",
                    g_press_ms, TGEN_PRESSURE_MAX_MS);
            goto out_ctx;
        }
        if (g_warmup_ms < 0 || g_warmup_ms >= g_press_ms) {
            fprintf(stderr, "--warmup-ms %lld must be >= 0 and below "
                            "--pressure-ms %lld\n", g_warmup_ms, g_press_ms);
            goto out_ctx;
        }
        narms = parse_dev_arms(g_dev_arms, arms, SF_MAX_ARMS,
                               (uint32_t)g_dev_stride);
        if (narms < 0) goto out_ctx;
    }
    if (g_victims < 1 || g_victims > SF_MAX_VICTIMS || g_reps < 1) {
        fprintf(stderr, "--victims-per-core must be 1..%d and --reps >= 1\n",
                SF_MAX_VICTIMS);
        goto out_ctx;
    }

    nfp = parse_size_list(g_footprints, fps, SF_MAX_FP);
    if (nfp < 0) {
        fprintf(stderr, "bad --footprints %s (comma list, K/M suffixes, "
                        "multiples of 64 B)\n", g_footprints);
        goto out_ctx;
    }
    if (g_cpus) {
        nw = parse_cpu_list(g_cpus, cpus, SF_MAX_WORKERS);
        if (nw < 0) { fprintf(stderr, "bad --cpus %s\n", g_cpus); goto out_ctx; }
    } else {
        nw = physical_cores_of_pkg(g_socket, cpus, SF_MAX_WORKERS);
        if (nw < 1) {
            fprintf(stderr, "no physical cores found on socket %d\n", g_socket);
            goto out_ctx;
        }
    }
    if (g_main_cpu < 0)
        g_main_cpu = plat_cpu_first_of_pkg(g_socket == 0 ? 1 : 0);

    size_t maxfp = 0;
    for (int i = 0; i < nfp; i++) if (fps[i] > maxfp) maxfp = fps[i];

    plat_report_kv(ctx->rep, "mode", "%s", g_mode);
    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(ctx->rep, "ncores", nw);
    plat_report_kv_int(ctx->rep, "main_cpu", g_main_cpu);
    plat_report_kv_int(ctx->rep, "max_footprint_bytes", (long long)maxfp);
    plat_report_kv_int(ctx->rep, "total_max_footprint_bytes",
                       (long long)maxfp * nw);
    plat_report_kv_bool(ctx->rep, "prefetch_disabled", !g_keep_pf);
    plat_report_kv_bool(ctx->rep, "share_buffer", g_share_buf);

    if (ctx->dry_run) {
        plat_report_say(ctx->rep,
            "[dry-run] sf_cliff_probe mode=%s socket=%d node=%d page=%s cores=%d "
            "(cpu%d..cpu%d) main_cpu=%d\n"
            "[dry-run] %d footprints up to %zu B/core => %zu B/socket max, "
            "victims/core=%d reps=%d\n"
            "[dry-run] would allocate %zu B per core on node %d, pin+ramp every "
            "holder, then seed/measure each footprint.\n",
            g_mode, g_socket, g_node, g_page, nw, cpus[0], cpus[nw - 1],
            g_main_cpu, nfp, maxfp, maxfp * (size_t)nw, g_victims, g_reps,
            maxfp, g_node);
        for (int a = 0; a < narms; a++)
            plat_report_say(ctx->rep,
                "[dry-run] device arm %-16s hint=0x%x n_addrs=%u stride=%lld "
                "(%zu B active set) on node %d, %lld ms warm-up inside a "
                "%lld ms ceiling\n",
                arms[a].name, arms[a].hint4, arms[a].n_addrs, g_dev_stride,
                arms[a].ws_bytes, g_dev_node, g_warmup_ms, g_press_ms);
        if (pressure_mode)
            plat_report_say(ctx->rep,
                "[dry-run] each footprint would run base -> co -> recov; "
                "%d arm(s) x %d footprints x 3 phases = %d cells.\n",
                narms, nfp, narms * nfp * 3);
        rc = 0;
        goto out_ctx;
    }

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); goto out_ctx; }
    for (int i = 0; i < nw; i++) {
        int pkg = plat_cpu_pkg(cpus[i]);
        if (pkg != g_socket)
            fprintf(stderr, "[warn] cpu %d is on package %d, not --socket %d\n",
                    cpus[i], pkg, g_socket);
    }

    /* ---- memory -------------------------------------------------------- *
     * One buffer per holder, sized to the LARGEST footprint and then walked
     * only as a prefix. Sizing the allocation per footprint instead would
     * change the page layout underneath the ladder, which is the mechanism
     * that produced this project's retracted 128 KiB DCOH capacity --
     * a conflict knee read as a capacity knee. */
    plat_buf_t *bufs = calloc((size_t)nw, sizeof *bufs);
    plat_buf_t *refs = calloc((size_t)nw, sizeof *refs);
    sf_worker_t *W = aligned_alloc(64, sizeof(sf_worker_t) * (size_t)nw);
    uint32_t *vic = calloc((size_t)g_victims, sizeof *vic);
    uint64_t *ws  = calloc((size_t)nw * (size_t)g_reps * (size_t)g_victims,
                           sizeof *ws);
    uint64_t *rw  = calloc((size_t)nw * (size_t)g_victims, sizeof *rw);
    /* per-(worker, rep) references, so each cell's thresholds come from the
     * same phase and the same clock as the samples they judge */
    uint64_t *href = calloc((size_t)nw * (size_t)g_reps, sizeof *href);
    uint64_t *lref = calloc((size_t)nw * (size_t)g_reps, sizeof *lref);
    uint64_t *cref = calloc((size_t)nw * (size_t)g_reps, sizeof *cref);
    uint64_t *thr_ns = calloc((size_t)nw, sizeof *thr_ns);
    uint64_t *priv_ns = calloc((size_t)nw, sizeof *priv_ns);
    pthread_t *th = calloc((size_t)nw, sizeof *th);
    long long *pf = calloc((size_t)nw, sizeof *pf);
    if (!bufs || !refs || !W || !vic || !ws || !rw || !href || !lref || !cref ||
        !thr_ns || !priv_ns || !th || !pf) {
        fprintf(stderr, "host alloc failed\n"); goto out_free;
    }
    memset(W, 0, sizeof(sf_worker_t) * (size_t)nw);

    for (int i = 0; i < nw; i++) {
        /* --share-buffer: ONE allocation, every holder walking the same lines.
         * The point of the arm is that it changes only ONE of the two loads --
         * each core's L2 still holds F bytes, but the socket's snoop filter
         * needs F/64 entries instead of ncores*F/64, because one SF entry
         * carries a sharer bitmask rather than one entry per (line, core). */
        if (i && g_share_buf) {
            bufs[i] = bufs[0];          /* alias; freed once, see out_free */
        } else if (plat_buf_alloc(&bufs[i], maxfp, g_node, page) != 0) {
            fprintf(stderr, "buffer alloc failed for holder %d (%zu B on node %d, %s)\n",
                    i, maxfp, g_node, plat_page_name(page));
            goto out_free;
        }
        /* Per-worker, 64 B aligned: two workers sharing one latency line
         * would RFO-ping-pong inside the measurement loop. */
        size_t lb = ((size_t)g_victims * sizeof(uint64_t) + 63) & ~(size_t)63;
        W[i].lat = aligned_alloc(64, lb);
        if (!W[i].lat) { fprintf(stderr, "lat alloc failed\n"); goto out_free; }
        memset(W[i].lat, 0, lb);
        if (plat_buf_alloc(&refs[i], SF_REF_LINES * SF_REF_STRIDE, g_node, page) != 0) {
            fprintf(stderr, "reference buffer alloc failed for holder %d\n", i);
            goto out_free;
        }
        W[i].cpu     = cpus[i];
        W[i].base    = (uint8_t *)bufs[i].base;
        W[i].refbase = (uint8_t *)refs[i].base;
        W[i].vic  = vic;
    }

    /* ---- the device side, only under --mode hmc-pressure ---------------- */
    if (pressure_mode) {
        int      hdm_node = -1;
        size_t   want = 0;
        uint64_t dlo, dhi;

        for (int a = 0; a < narms; a++)
            if (arms[a].ws_bytes > want) want = arms[a].ws_bytes;

        /* The PCIe COMMAND register losing Memory-Space/Bus-Master is a known
         * trap, and it will fire again after every reprogram or PCIe reset.
         * Checked here rather than in PRE because the host-only arm
         * is device-free and must not be made to depend on the BAR. */
        {
            plat_pre_cfg_t pre = { .need_bar = 1, .bdf = g_bdf };
            if (plat_preflight(&pre, ctx->rep) != 0) {
                fprintf(stderr, "PCIe COMMAND on %s has Memory-Space/Bus-Master "
                                "clear — sudo setpci -s %s COMMAND=0x006\n",
                        g_bdf, g_bdf);
                goto out_free;
            }
        }

        /* THE HDM GUARD, before one byte is allocated. Pressure mode refuses
         * target_hdm in the RTL, so this tool never sets it — which is exactly
         * what makes an HDM --device-node dangerous rather than merely wrong:
         * an HDM PA driven with target_hdm=0 misdrives a{r,w}user[5] and wedges
         * the DCOH MSHR past every reset. A failed
         * discovery is a refusal, never "no constraint". */
        if (hdm_discover(&hdm_node) != 0) {
            fprintf(stderr, "cannot determine the HDM NUMA node, so "
                            "--device-node %d cannot be shown to be "
                            "host-attached. Refusing.\n", g_dev_node);
            goto out_free;
        }
        if (g_dev_node == hdm_node) {
            fprintf(stderr, "--device-node %d is the HDM node. Active-set "
                            "pressure is host-attached memory only.\n", g_dev_node);
            goto out_free;
        }

        if ((size_t)g_dev_alloc < want) g_dev_alloc = (long long)want;
        if (plat_buf_alloc(&devbuf, (size_t)g_dev_alloc, g_dev_node,
                           PLAT_PAGE_2M) != 0) {
            fprintf(stderr, "device active-set alloc failed (%lld B on node %d, "
                            "2 MiB pages). Reserve hugepages first:\n"
                            "  echo N | sudo tee /sys/devices/system/node/node%d/"
                            "hugepages/hugepages-2048kB/nr_hugepages\n",
                    g_dev_alloc, g_dev_node, g_dev_node);
            goto out_free;
        }
        /* The engine walks base + i*stride in PHYSICAL space and knows nothing
         * about page boundaries, so the whole active set must sit inside ONE
         * physically-contiguous chunk. Pick the largest the allocator produced
         * rather than assuming chunks[0] is it. */
        for (size_t k = 0; k < devbuf.nchunks; k++)
            if (!devchunk || devbuf.chunks[k].bytes > devchunk->bytes)
                devchunk = &devbuf.chunks[k];
        if (!devchunk || devchunk->bytes < want) {
            fprintf(stderr, "largest contiguous device chunk is %zu B but the "
                            "biggest arm needs %zu B. Raise --device-alloc or "
                            "reserve more 2 MiB hugepages on node %d.\n",
                    devchunk ? devchunk->bytes : (size_t)0, want, g_dev_node);
            goto out_free;
        }

        /* DISJOINTNESS IS PROVED, NOT ASSUMED. Separate allocations cannot
         * overlap, but the manifest has to be able to SHOW that, and a future
         * edit that shares a buffer would otherwise be silent. */
        dlo = devchunk->phys;
        dhi = devchunk->phys + (uint64_t)want;
        for (int i = 0; i < nw; i++) {
            const plat_buf_t *pair[2] = { &bufs[i], &refs[i] };
            for (int q = 0; q < 2; q++)
                for (size_t k = 0; k < pair[q]->nchunks; k++) {
                    uint64_t lo = pair[q]->chunks[k].phys;
                    uint64_t hi = lo + (uint64_t)pair[q]->chunks[k].bytes;
                    if (lo < dhi && dlo < hi) {
                        fprintf(stderr, "REFUSED: the device active set "
                                "[0x%llx,0x%llx) overlaps holder %d's %s buffer "
                                "[0x%llx,0x%llx). The two sides must be "
                                "physically disjoint or the 'interference' is "
                                "just the same lines.\n",
                                (unsigned long long)dlo, (unsigned long long)dhi,
                                i, q ? "reference" : "footprint",
                                (unsigned long long)lo, (unsigned long long)hi);
                        goto out_free;
                    }
                }
        }
        plat_report_kv(ctx->rep, "device_active_set_pa", "0x%llx-0x%llx",
                       (unsigned long long)dlo, (unsigned long long)dhi);
        plat_report_kv_int(ctx->rep, "device_active_set_max_bytes", (long long)want);
        plat_report_kv_int(ctx->rep, "device_node", g_dev_node);
        plat_report_kv(ctx->rep, "device_bdf", "%s", g_bdf);

        /* Drop the host's copies of the pressure lines: plat_buf_alloc wrote
         * every page, so they are sitting in the CONDUCTOR's cache on the other
         * socket. Not a criterion — pressure runs either way — but a device
         * stream served out of one remote core's L2 for its first lap is not
         * the steady state we warm up for. */
        for (size_t off = 0; off < want; off += SF_LINE)
            _mm_clflush((const char *)devchunk->virt + off);
        _mm_mfence();

        if (tgen_open(&tg, g_bdf) != 0) {
            fprintf(stderr, "tgen_open(%s) failed — BAR2 did not map\n", g_bdf);
            goto out_free;
        }
        tg_open = 1;
        if (tgen_check_ready(&tg) != 0) {
            fprintf(stderr, "TGEN_DEVICE_READY is 0 before the first cell — the "
                            "FSM is not idle. Check for another process on the "
                            "BAR, then "
                            "sudo python3 scripts/dev_ready.py %s\n", g_bdf);
            goto out_free;
        }
    }

    /* ---- cores --------------------------------------------------------- */
    plat_cpu_freq_pin(g_main_cpu);
    for (int i = 0; i < nw; i++) plat_cpu_freq_pin(cpus[i]);
    if (plat_cpu_pin(g_main_cpu) != 0)
        fprintf(stderr, "[warn] could not pin the conductor to cpu %d\n", g_main_cpu);
    if (!g_keep_pf)
        for (int i = 0; i < nw; i++) {
            pf[i] = plat_cpu_prefetch_disable(cpus[i]);
            if (pf[i] < 0)
                fprintf(stderr, "[warn] prefetch disable failed on cpu %d\n", cpus[i]);
        }

    /* ncreated, not nw: sf_broadcast() waits for an ack from every worker it is
     * told about, so telling it about a thread that was never created is a
     * hang, not an error message. */
    for (int i = 0; i < nw; i++) {
        if (pthread_create(&th[i], NULL, sf_worker_main, &W[i]) != 0) {
            fprintf(stderr, "pthread_create failed for holder %d\n", i);
            goto out_join;
        }
        ncreated++;
    }

    /* ---- header -------------------------------------------------------- */
    plat_report_say(ctx->rep,
        "sf_cliff_probe mode=%s label=%s socket=%d node=%d page=%s cores=%d "
        "main_cpu=%d\n  cpus=%s victims/core=%d reps=%d prefetch=%s "
        "alloc/core=%zu B (%zu PA chunk(s))\n",
        g_mode, g_label, g_socket, g_node, plat_page_name(page), nw, g_main_cpu,
        g_cpus ? g_cpus : "(physical cores of --socket)", g_victims, g_reps,
        g_keep_pf ? "ON (control)" : "OFF", bufs[0].bytes, bufs[0].nchunks);

    plat_report_csv_header(ctx->rep,
        "mode,label,socket,node,page,ncores,footprint_bytes,total_bytes,scope,"
        "worker_cpu,rep,samples,floor_ns,hot_ns,llc_ns,cold_ns,thresh_ns,priv_ns,"
        "survived_pct,private_pct,p50_ns,p75_ns,p95_ns,p99_ns,max_ns,"
        "mean_ns,seed_ms,seed_gibs_per_core,barrier_us,share_buffer,"
        "arm,phase,dev_hint,dev_ws_bytes,dev_mops,dev_ops_done,dev_bstat_ok");

    plat_report_say(ctx->rep,
        "  %-10s %9s %5s %5s %5s | %8s %7s | %6s %5s %5s | %8s | %s\n",
        "phase", "per-core", "hot", "llc", "cold",
        "in-sock%", "priv%", "mean", "p50", "p95", "GiB/s/c",
        "worst core (in-sock%)");

    sf_cell_ctx_t C;
    memset(&C, 0, sizeof C);
    C.ctx = ctx;  C.W = W;  C.nw = nw;  C.cpus = cpus;  C.vic = vic;
    C.ws = ws;    C.rw = rw;  C.href = href;  C.lref = lref;  C.cref = cref;
    C.thr_ns = thr_ns;  C.priv_ns = priv_ns;  C.page = page;
    C.arm = "none";  C.phase = "host_only";  C.dev_hint = "-";  C.dev_ws = 0;

    /* THE PHASE ORDER IS THE CONTROL. base and recov bracket co in time, so a
     * co-vs-base difference that is really slow drift shows up as recov failing
     * to return -- which is why recov is reported beside the delta rather than
     * averaged into the baseline behind the reader's back. */
    static const char *const PHASES[3] = { "base", "co", "recov" };
    const int nph = pressure_mode ? 3 : 1;
    const int na  = pressure_mode ? narms : 1;

    static double agg_surv[SF_MAX_ARMS][3][SF_MAX_FP];
    static double agg_p95 [SF_MAX_ARMS][3][SF_MAX_FP];
    static double agg_priv[SF_MAX_ARMS][3][SF_MAX_FP];
    static double arm_mops[SF_MAX_ARMS];
    static int    arm_ok  [SF_MAX_ARMS];

    for (int a = 0; a < na; a++) {
        sf_press_t P;
        memset(&P, 0, sizeof P);
        arm_ok[a] = 1;

        if (pressure_mode) {
            char why[192];

            P.h           = &tg;
            P.warmup_ms   = (unsigned)g_warmup_ms;
            P.identity_ok = 1;
            P.cfg.base    = devchunk->phys;
            P.cfg.n_addrs = arms[a].n_addrs;
            P.cfg.stride  = (uint32_t)g_dev_stride;
            P.cfg.hint4   = arms[a].hint4;
            P.cfg.mops    = (double)g_dev_mops;
            P.cfg.max_ms  = (uint32_t)g_press_ms;

            why[0] = '\0';
            if (tgen_pressure_validate(&P.cfg, TGEN_MODE_PRESSURE,
                                       why, sizeof why) != 0) {
                fprintf(stderr, "device arm %s is not a legal pressure config: "
                                "%s\n", arms[a].name, why);
                goto out_join;
            }
            plat_report_say(ctx->rep,
                "\n=== device arm %s: %u lines x %u B stride from PA 0x%llx "
                "(%zu B active set), %s offered load, %lld ms warm-up ===\n",
                arms[a].name, arms[a].n_addrs, (unsigned)g_dev_stride,
                (unsigned long long)devchunk->phys, arms[a].ws_bytes,
                g_dev_mops ? "capped" : "unpaced", g_warmup_ms);
        }

        for (int s = 0; s < nfp; s++) {
            plat_report_say(ctx->rep, "  --- %zu KiB/core (%.1f MiB over %d cores)\n",
                            fps[s] / 1024,
                            (double)(fps[s] * (size_t)nw) / 1048576.0, nw);

            for (int ph = 0; ph < nph; ph++) {
                int is_co = pressure_mode && ph == 1;

                C.arm   = pressure_mode ? arms[a].name : "none";
                C.phase = pressure_mode ? PHASES[ph] : "host_only";

                if (is_co) {
                    tgen_status_t fst = TGEN_STATUS_INVALID;
                    /* Start every co phase from the same device state: whatever
                     * the previous cell left resident in the DCOH host-memory
                     * cache is not part of this cell's pressure. */
                    if (tgen_ext_flush_host(&tg, &fst) != 0)
                        fprintf(stderr, "[warn] pre-cell EXT_FLUSH_HOST failed "
                                        "(status %s)\n", tgen_status_str(fst));
                    P.ops_done = 0; P.cycles = 0; P.sessions = 0;
                    P.identity_ok = 1; P.failed = 0;
                    if (press_open(&P) != 0) goto out_join;
                    C.dev_hint = arms[a].hint;
                    C.dev_ws   = arms[a].ws_bytes;
                } else {
                    C.dev_hint = "-";
                    C.dev_ws   = 0;
                }

                agg_surv[a][ph][s] =
                    sf_measure_cell(&C, fps[s], is_co ? &P : NULL,
                                    &agg_p95[a][ph][s], &agg_priv[a][ph][s]);

                if (is_co) {
                    tgen_status_t fst = TGEN_STATUS_INVALID;
                    /* sf_measure_cell already shuttered and stopped the run;
                     * this only leaves the DCOH clean for the recov phase, so
                     * recov is a genuine device-idle arm and not "idle with the
                     * device's working set still installed". */
                    if (tgen_ext_flush_host(&tg, &fst) != 0)
                        fprintf(stderr, "[warn] post-cell EXT_FLUSH_HOST failed "
                                        "(status %s)\n", tgen_status_str(fst));
                    arm_mops[a] = press_mops(&P);
                    if (!P.identity_ok || P.failed) arm_ok[a] = 0;
                }
            }

            if (pressure_mode) {
                /* The matched baseline is the MEDIAN of the two device-idle
                 * phases -- here, with two, the mean. Using base alone would
                 * charge every bit of drift between base and co to the device. */
                double b  = 0.5 * (agg_surv[a][0][s] + agg_surv[a][2][s]);
                double bp = 0.5 * (agg_priv[a][0][s] + agg_priv[a][2][s]);
                double dr = agg_surv[a][2][s] - agg_surv[a][0][s];
                plat_report_say(ctx->rep,
                    "  %-10s in-sock %+6.2f pp   priv %+6.2f pp   "
                    "(recov-base %+.2f pp)   device %.1f Mops/s%s\n",
                    "DELTA co", agg_surv[a][1][s] - b, agg_priv[a][1][s] - bp,
                    dr, arm_mops[a],
                    arm_ok[a] ? "" : "   [BSTAT WITNESS FAILED — not a measurement]");
            }
        }
    }

    /* ---- verdict ------------------------------------------------------- */
    {
        plat_dist_t fd;
        uint64_t *fl = calloc((size_t)nw, sizeof *fl);
        int downclocked = 0;
        if (fl) {
            for (int i = 0; i < nw; i++) {
                fl[i] = host_tsc_to_ns(W[i].floor_ticks);
                if (fl[i] > PLAT_CPU_TURBO_FLOOR_NS) downclocked++;
            }
            plat_dist_u64(fl, (size_t)nw, &fd);
            plat_report_say(ctx->rep,
                "\n  holder bracket floors: min %.0f  p50 %.0f  max %.0f ns "
                "(%d/%d above the %llu ns turbo-class line)\n",
                fd.min, fd.p50, fd.max, downclocked, nw,
                (unsigned long long)PLAT_CPU_TURBO_FLOOR_NS);
            plat_report_kv_int(ctx->rep, "floor_ns_p50", (long long)fd.p50);
            plat_report_kv_int(ctx->rep, "floor_ns_max", (long long)fd.max);
            free(fl);
        }

        for (int a = 0; a < na; a++) {
            for (int ph = 0; ph < nph; ph++) {
                int knee = -1;
                for (int s = 0; s < nfp; s++)
                    if (agg_surv[a][ph][s] < 95.0) { knee = s; break; }
                if (knee < 0)
                    plat_report_say(ctx->rep,
                        "  KNEE %-16s %-9s none — survival stayed >= 95%% to "
                        "%zu KiB/core (%.1f MiB/socket). Extend --footprints.\n",
                        pressure_mode ? arms[a].name : "none",
                        pressure_mode ? PHASES[ph] : "host_only",
                        fps[nfp - 1] / 1024,
                        (double)(fps[nfp - 1] * (size_t)nw) / 1048576.0);
                else
                    plat_report_say(ctx->rep,
                        "  KNEE %-16s %-9s first drop below 95%% at %zu KiB/core "
                        "= %.1f MiB over %d cores (survival %.2f%%, p95 %.0f ns)\n",
                        pressure_mode ? arms[a].name : "none",
                        pressure_mode ? PHASES[ph] : "host_only",
                        fps[knee] / 1024,
                        (double)(fps[knee] * (size_t)nw) / 1048576.0,
                        nw, agg_surv[a][ph][knee], agg_p95[a][ph][knee]);
                if (a == 0 && ph == 0) {
                    plat_report_kv_int(ctx->rep, "knee_footprint_bytes",
                                       knee < 0 ? -1 : (long long)fps[knee]);
                    plat_report_kv_int(ctx->rep, "knee_total_bytes",
                                       knee < 0 ? -1 : (long long)fps[knee] * nw);
                }
            }
            if (pressure_mode) {
                plat_report_kv(ctx->rep, "device_arm", "%s", arms[a].name);
                plat_report_kv(ctx->rep, "device_achieved_mops", "%.2f", arm_mops[a]);
                plat_report_kv_bool(ctx->rep, "device_bstat_ok", arm_ok[a]);
            }
        }

        plat_report_say(ctx->rep,
            "  This ladder alone does NOT separate SF back-invalidation from L2\n"
            "  capacity. Re-run with --cpus <ONE cpu> over the same footprints:\n"
            "  a knee that survives the single-core control is snoop-filter\n"
            "  capacity; one that moves with it is the core's own L2.\n");
        if (pressure_mode)
            plat_report_say(ctx->rep,
                "  And a co-vs-base shift is only a DEVICE effect if recov\n"
                "  returned to base, and only a TRACKING effect if rd_nc (which\n"
                "  never allocates, so it takes no SF entry) moves LESS than\n"
                "  rd_shared / rd_owned at the same active-set size.\n");
    }
    rc = 0;

out_join:
    /* THE DEVICE FIRST, AND UNCONDITIONALLY. tgen_pressure_stop() is safe with
     * no session open and is the documented recovery lever for a leaked run, so
     * calling it on every exit path costs one MMIO round trip and removes the
     * failure mode this API's own header calls out: a device left issuing
     * forever with TGEN_MODE[3] sticky, which the next process inherits and no
     * soft reset clears. */
    if (tg_open) {
        if (tgen_pressure_stop(&tg, NULL) != 0)
            fprintf(stderr, "[warn] final tgen_pressure_stop reported a "
                            "failure; check sudo python3 scripts/dev_ready.py %s "
                            "and the three sticky registers before the next run\n",
                    g_bdf);
        (void)tgen_pressure_disarm(&tg);
    }
    sf_broadcast(W, ncreated, SCMD_STOP);
    for (int i = 0; i < ncreated; i++) pthread_join(th[i], NULL);
    if (!g_keep_pf)
        for (int i = 0; i < nw; i++) plat_cpu_prefetch_restore(cpus[i], pf[i]);
out_free:
    if (tg_open) tgen_close(&tg);
    plat_buf_free(&devbuf);
    if (W)    for (int i = 0; i < nw; i++) free(W[i].lat);
    if (refs) for (int i = 0; i < nw; i++) plat_buf_free(&refs[i]);
    if (bufs) for (int i = 0; i < nw; i++) {
        if (i && g_share_buf) { memset(&bufs[i], 0, sizeof bufs[i]); continue; }
        plat_buf_free(&bufs[i]);
    }
    free(bufs); free(refs); free(W); free(vic); free(ws); free(rw);
    free(href); free(lref); free(cref);
    free(thr_ns); free(priv_ns);
    free(th); free(pf);
out_ctx:
    return exp_finish(ctx) || rc;
}
