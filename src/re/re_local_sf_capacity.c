/**
 * File: src/re/re_local_sf_capacity.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   SOCKET-WIDE AGGREGATE local-SF capacity and SF/LLC shared-pool test.
 *
 *   Plan: doc/writing/appendix/bg_spr_coherence/re_tests/SF_SIZE_SHARED_POOL_PLAN.md
 *   (the replacement for the per-set conflict-group approach of PLAN.md §5-6,
 *   which the 2026-08-13 run found allocation-dependent and inconclusive).
 *
 *   The question, twice:
 *     (a) what is the APPARENT capacity of the socket-local snoop filter
 *         (SF / "ED") as seen by private clean-E lines;
 *     (b) do the SF and the LLC tag directory ("TD") use independent,
 *         shared, or partially-shared visible capacity?
 *
 *   The instrument, in one line: seed a holder core with victim lines,
 *   have N helper cores hold aggregate pressure of the same kind, then ask
 *   whether the victims are still where they were put. A private clean-E
 *   victim that lost its SF entry is back-invalidated (its clean copy is
 *   DROPPED by this non-inclusive LLC), so its re-read shifts from L1/L2
 *   class to LLC/DRAM class. An LLC-resident clean victim (load -> cldemote)
 *   that lost its LLC line re-reads at DRAM class. The pressure needed to
 *   make that happen IS the apparent capacity, in lines/MiB. Ways are never
 *   inferred by this tool (the analyzer may, and must label it [inference]).
 *
 *   THREE MODES:
 *     e-only        N_E private-E pressure ladder against private-E victims.
 *                   Witnesses: SF_EVICTION, LLC_VICTIMS, LLC_LOOKUP.SF_E/S.
 *     llc-only      N_LLC LLC-resident (cldemote) pressure against
 *                   LLC-resident victims. Witnesses: LLC_VICTIMS,
 *                   SF_EVICTION, LLC_LOOKUP.LLC_E/S.
 *     mixed-matrix  (N_E x N_LLC) grid, BOTH victim kinds seeded per cell,
 *                   so the two drop curves come from ONE pressure state.
 *     cha-dist      the e-only ladder with PER-CHA deltas saved, not just
 *                   the socket sums — which CHAs does node-local private-E
 *                   pressure land on, and does SNC split the SF by cluster?
 *                   (specs/local_sf_cha_distribution.md). One invocation
 *                   covers ONE (--node, --ctrl) pair; the analyzer merges
 *                   the four arms. Events: SF_EVICTION (primary),
 *                   LLC_LOOKUP.SF_E/S, LLC_VICTIMS, socket 1 only.
 *
 *   CONTROLS (plan §6) run as arms of the same invocation:
 *     clflush       helpers load then clflush their pressure instead of
 *                   holding it: no persistent SF/LLC pressure. If this arm
 *                   reproduces the main signal, the signal is bandwidth or
 *                   noise, not capacity.
 *     remote        the same E pressure driven from the other socket's
 *                   helpers and memory. A socket-local SF knee must NOT
 *                   move socket-1 victims from socket 0.
 *     half-helper   the per-helper L2 budget halved (more waves). The knee
 *                   must stay at the same AGGREGATE N; if it moves with the
 *                   per-helper size, the confound is helper L2 overflow.
 *   main/clflush/half-helper are interleaved per cell (drift control);
 *   remote runs as its own sequential sweep with its own helper pool.
 *
 *   RESEED PER REP (plan §6.4) — the bug that killed the previous probe:
 *   the probe read pulls an evicted victim back into L1, so rep 2..N of a
 *   warm cell read as fake private hits. Every rep therefore CLFLUSHes the
 *   victims AND the pressure region (helpers' re-load must be a genuine
 *   allocation storm — a warm fill is all L2 hits and installs no SF
 *   entries), then re-seeds, fills and probes. The clflush arm skips the
 *   pressure flush because its fill leaves the lines invalid anyway.
 *
 *   L2 SAFETY (plan §3): a helper never holds more than --per-helper-cap
 *   (default 1.5 MiB < 2 MiB L2) at once; larger cells split into waves.
 *   Wave-2 loads silently drop wave-1 lines from L2, but their SF entries
 *   persist (stale), so aggregate SF pressure still accumulates — which is
 *   exactly what the aggregate-capacity question needs.
 *
 *   ^^^ THAT LAST SENTENCE IS CONTRADICTED BY MEASUREMENT (2026-08-17). It was
 *   a design assumption, never a result. On host-3 (SNC off, so a
 *   node's addresses land on 32 CHAs instead of 16) this tool touches 160 MiB
 *   = 5 MiB/CHA and produces 99 SF_EVICTION counts: the socket's RESIDENT
 *   private-E footprint is pinned at 31 x 2 MiB = 62 MiB by the L2s, which is
 *   1.94 MiB/CHA, and the tool behaves exactly like 1.94 rather than like 5.
 *   So SF occupancy follows RESIDENT lines and stale entries do not accumulate
 *   over a fill window. The `half-helper` arm cannot see this either way — at
 *   the cliff the slice is 1.5 MiB, which fits one L2, so halving the cap
 *   changes the wave granularity and not the residency. Full argument and the
 *   run: doc/opened_issues/local_sf_capacity_cross_rig.md s3-s4.
 *
 *   PMON: one WORK window per rep bracketing fill+probe (the freeze
 *   shutter), 4 slots per mode. Sums are per PRESSURE socket.
 *   Seeding and flushing stay outside the window. Counters are counts, so
 *   the uncore clock is not pinned; core frequency IS (pin+ramp everywhere,
 *   prefetch off, prefetch restored and PMON unfrozen on exit).
 *
 *   BLIND SPOTS, stated up front:
 *     - latency alone cannot separate an SF back-invalidation from an L2
 *       capacity eviction of a PRIVATE victim — that is what the helper
 *       budget, the half-helper arm and SF_EVICTION are for;
 *     - the helper fills themselves allocate LLC lines, so LLC_VICTIMS
 *       rises in the e-only arm too (its knee is the LLC capacity, and it
 *       sits BELOW the SF knee — the analyzer checks the two knees are
 *       distinct);
 *     - "independent vs shared" is about VISIBLE capacity only: separate
 *       arrays and one hard-partitioned array are indistinguishable (plan
 *       §2);
 *     - with SNC enabled the sweep is CLUSTER-scoped: all buffers live on
 *       one NUMA node, so the capacity seen is that node's CHA slice, not
 *       the whole socket. The scope is recorded in every row and in the
 *       manifest;
 *     - SF_EVICTION counts the LOCAL per-CHA SF, and the
 *       LLC_LOOKUP state counts need the ext request filter or they read 0.
 *
 *   Usage:
 *     sudo bin/re_local_sf_capacity --mode e-only --socket 1 --holder-cpu 45 \
 *          --helper-cpus 32-44,46-63 --victims 256 --reps 7 --out-dir DIR
 *     sudo bin/re_local_sf_capacity --mode llc-only --llc-steps 0,4M,...,100M \
 *          --out-dir DIR
 *     sudo bin/re_local_sf_capacity --mode mixed-matrix \
 *          --matrix-e-steps 0,8M,...,64M --matrix-llc-steps 0,8M,...,64M \
 *          --out-dir DIR
 */
#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <numaif.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define LF_LINE        64u
#define LF_MAX_WORKERS 128
#define LF_MAX_STEPS   48
#define LF_MAX_VICTIMS 4096
/* Reference lines: 32 per worker, one per 4 KiB, outside every measured
 * buffer. Same layout argument as sf_cliff_probe: referencing the victims
 * themselves would add traffic to exactly the cache under test. */
#define LF_REF_LINES   32u
#define LF_REF_STRIDE  4096u

/* ---- CHA events (authoritative encodings: as measured + uncore guide) --- */
/* SF_EVICTION 0x3D: M|E|S capacity evictions of the LOCAL per-CHA SF. */
#define LF_UM_SF_EVICTION    0x07
/* LLC_VICTIMS 0x37: all states (E|M|S|F bits 0-3). */
#define LF_UM_LLC_VICTIMS    0x0F
/* LLC_LOOKUP 0x34 state bits (low->high order): SF_S 0x02, SF_E 0x04,
 * LLC_S 0x10, LLC_E 0x20. The ext request filter is MANDATORY. */
#define LF_UM_SF_S           0x02
#define LF_UM_SF_E           0x04
#define LF_UM_LLC_S          0x10
#define LF_UM_LLC_E          0x20
#define LF_LOOKUP_EXT        (0x1FE0ULL << 32)  /* any request, all sources */

/* ------------------------------------------------------------- options --- */

static int         g_socket      = 1;    /* socket whose capacity is tested */
static int         g_node        = -1;   /* -1 -> the holder cpu's NUMA node */
static int         g_holder_cpu  = 45;
static const char *g_helper_cpus = NULL; /* NULL -> physical cores of socket */
static const char *g_remote_cpus = NULL; /* NULL -> physical cores of pkg 0, minus the first */
static int         g_remote_node = -1;   /* -1 -> first remote helper's node */
static int         g_victims     = 256;
static int         g_reps        = 7;
static long long   g_cap         = 1536LL * 1024;   /* per-helper L2 budget */
static const char *g_mode_s      = "e-only";
static const char *g_ctrl        = "all";           /* all|main|clflush|remote|half-helper */
static const char *g_page        = "2M";
static const char *g_victim_alloc = "plat";         /* plat | holder-thp */
static int         g_victim_spread  = 1;              /* victim set-spread (fixed = the pre-fix layout) */
static const char *g_label       = "run";
static int         g_keep_pf     = 0;
static const char *g_e_steps     = "0,4M,8M,12M,16M,20M,24M,28M,32M,36M,40M,"
                                   "44M,48M,52M,56M,60M,64M,68M,72M,76M,80M";
static const char *g_llc_steps   = "0,4M,8M,12M,16M,20M,24M,28M,32M,36M,40M,"
                                   "44M,48M,52M,56M,60M,64M,68M,72M,76M,80M,"
                                   "84M,88M,92M,96M,100M";
static const char *g_matrix_e_steps   = "0,8M,16M,24M,32M,40M,48M,56M,64M";
static const char *g_matrix_llc_steps = "0,8M,16M,24M,32M,40M,48M,56M,64M";
/* cha-dist ladder (spec §4): 0 plus the region around and above the ~48 MiB
 * cliff, where SF_EVICTION is strong enough for a per-CHA distribution. */
static const char *g_cha_steps       = "0,40M,44M,48M,52M,56M,64M";

static const plat_opt_t OPTS[] = {
    { "mode",              PLAT_OPT_STR, &g_mode_s,      "e-only | llc-only | mixed-matrix | cha-dist" },
    { "socket",            PLAT_OPT_INT, &g_socket,      "socket whose capacity is tested (1)" },
    { "node",              PLAT_OPT_INT, &g_node,        "NUMA node for ALL buffers (default: the holder cpu's node)" },
    { "holder-cpu",        PLAT_OPT_INT, &g_holder_cpu,  "cpu that seeds and probes the victims" },
    { "helper-cpus",       PLAT_OPT_STR, &g_helper_cpus, "helper cpu list (default: physical cores of --socket)" },
    { "remote-cpus",       PLAT_OPT_STR, &g_remote_cpus, "remote-control helpers (default: physical cores of the other pkg minus the conductor)" },
    { "remote-node",       PLAT_OPT_INT, &g_remote_node, "NUMA node for the remote-control buffers (default: first remote helper's node)" },
    { "victims",           PLAT_OPT_INT, &g_victims,     "victim lines per kind, one per 4 KiB" },
    { "reps",              PLAT_OPT_INT, &g_reps,        "seed+measure repetitions per cell" },
    { "per-helper-cap",    PLAT_OPT_U64, &g_cap,         "per-helper held-pressure budget, bytes (default 1536K; half-helper arm halves it)" },
    { "e-steps",           PLAT_OPT_STR, &g_e_steps,     "e-only N_E ladder, comma list with K/M/G suffixes" },
    { "llc-steps",         PLAT_OPT_STR, &g_llc_steps,   "llc-only N_LLC ladder" },
    { "matrix-e-steps",    PLAT_OPT_STR, &g_matrix_e_steps,   "mixed-matrix N_E axis" },
    { "matrix-llc-steps",  PLAT_OPT_STR, &g_matrix_llc_steps, "mixed-matrix N_LLC axis" },
    { "cha-steps",         PLAT_OPT_STR, &g_cha_steps,        "cha-dist N_E ladder (default 0,40M,44M,48M,52M,56M,64M)" },
    { "ctrl",              PLAT_OPT_STR, &g_ctrl,        "which arms to run: all | main | clflush | remote | half-helper" },
    { "page",              PLAT_OPT_STR, &g_page,        "4K or 2M (default 2M)" },
    { "victim-alloc",      PLAT_OPT_STR, &g_victim_alloc, "victim buffer allocator: plat | holder-thp (default plat; holder-thp = the HOLDER's victim buffers only)" },
    { "victim-layout",     PLAT_OPT_INT, &g_victim_spread, "1 = spread victims across 64 set patterns (default); 0 = the pre-fix fixed offset" },
    { "keep-prefetch",     PLAT_OPT_FLAG,&g_keep_pf,     "do NOT disable the HW prefetchers (control arm only)" },
    { "label",             PLAT_OPT_STR, &g_label,       "free-form tag copied into every CSV row" },
    { 0 }
};

/* Host-only by construction: no BAR, no FPGA. root is for MSRs, pagemap,
 * mlock and the PMON; the msr module must be loaded. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1 };

/* -------------------------------------------------------------- workers --- */

typedef enum { LF_ROLE_HOLDER = 0, LF_ROLE_HELPER = 1 } lf_role_t;

typedef enum {
    LF_CMD_FLUSH = 1,   /* drop this rep's victims + pressure everywhere     */
    LF_CMD_SEED,        /* holder: re-install the victims (load / demote)    */
    LF_CMD_FILL,        /* helpers: install the pressure (kind in operands)  */
    LF_CMD_PROBE,       /* holder: timed re-read of the victims              */
    LF_CMD_REF,         /* every worker: hot / llc / cold references         */
    LF_CMD_NOP,
    LF_CMD_STOP,
} lf_cmd_t;

typedef enum {
    LF_FILL_PRIVATE = 0,  /* plain loads, keep private E          */
    LF_FILL_DEMOTE,       /* load -> cldemote (LLC-resident)      */
    LF_FILL_FLUSHCTRL,    /* load -> clflush (the 6.1 control)    */
} lf_fill_t;

/* One command word + one seq word per pool, so a command reaches every core
 * in one store instead of a 32-store ripple. The ack is per worker. The
 * holder has its OWN seq word because it participates in both pools. */
static volatile int g_cmd;
static volatile int g_seq_holder;
static volatile int g_seq_main;
static volatile int g_seq_remote;

/* Command operands, set by the conductor BEFORE the seq bump. Workers
 * snapshot them into their own memory before acting (the struct lives on the
 * other socket; a rewrite mid-loop would be a cross-socket miss inside a
 * measurement). */
typedef struct {
    int      fill_kind;       /* LF_FILL_* for LF_CMD_FILL                    */
    int      fill_which;      /* 0 = E region, 1 = LLC region                 */
    uint64_t fill_off;        /* byte offset inside the selected region       */
    uint64_t fill_bytes;      /* bytes to walk this wave                      */
    uint64_t fill_slice;      /* this helper's own slice size (clips the walk) */
    int      probe_priv;      /* LF_CMD_PROBE: measure private victims        */
    int      probe_llc;       /* LF_CMD_PROBE: measure LLC victims            */
    uint64_t flush_e_bytes;   /* LF_CMD_FLUSH: helpers flush [0, n) of bufE   */
    uint64_t flush_l_bytes;   /* LF_CMD_FLUSH: helpers flush [0, n) of bufL   */
    int      flush_priv_vics; /* LF_CMD_FLUSH: holder flushes private victims */
    int      flush_llc_vics;  /* LF_CMD_FLUSH: holder flushes LLC victims     */
    int      flush_skip;      /* LF_CMD_FLUSH: helpers skip (clflush arm)     */
} lf_operands_t;

static lf_operands_t g_operands;

typedef struct {
    /* ---- set by the conductor before a command is published ------------- */
    int          cpu;
    lf_role_t    role;
    volatile int *seq;        /* which pool's seq word this worker follows    */
    uint8_t     *bufE;        /* private-E pressure region (holder: victims) */
    uint8_t     *bufL;        /* LLC pressure region (holder: LLC victims)   */
    uint8_t     *refbase;     /* private reference lines                     */
    size_t       nvic;        /* victim line count (holder only)             */
    uint64_t    *lat_priv;    /* nvic ticks, 64 B aligned, worker-written    */
    uint64_t    *lat_llc;     /* ditto for the LLC victims                   */
    char         pad0[64];

    /* ---- written by the worker, read only after its ack ------------------ */
    volatile int ack;
    int          pin_ok;
    uint64_t     floor_ticks;
    uint64_t     hot_ticks;   /* L1/L2 reference, this cell's conditions     */
    uint64_t     llc_ticks;   /* CLDEMOTE + read: this socket's L3           */
    uint64_t     cold_ticks;  /* clflush + read: DRAM class                  */
    uint64_t     sink;
    char         pad1[64];
} lf_worker_t __attribute__((aligned(64)));

/* Victim address: one line per 4 KiB page. With LF_VICTIM_SPREAD (the
 * default) each victim additionally uses line (i & 63) of its page, which
 * spreads the lines across 64 L1/L2 set patterns. A FIXED offset puts every
 * victim in one set: 256 lines in a 12-way L1 = a self-evicting seed->probe
 * stream (measured 2026-08-14 — victim re-reads went LLC-class while the
 * identical stride on other physical pages stayed clean, the page-PA hash
 * lottery), AND it makes the victims share the SF-set pattern of the
 * pressure fills, so SF-capacity pressure displaces them early. The fixed
 * layout is kept behind --victim-layout for exactly that comparison. */
static inline uint8_t *lf_victim_addr(uint8_t *e, size_t i)
{
    return e + i * LF_REF_STRIDE + (g_victim_spread ? (i & 63) * LF_LINE : 0);
}

/* Load-8-unrolled walk: the fill rate then becomes a property of the cache
 * that served it instead of the issue rate (same argument as sf_cliff). */
static inline uint64_t lf_load_walk(const uint8_t *base, size_t bytes)
{
    uint64_t a0=0,a1=0,a2=0,a3=0,a4=0,a5=0,a6=0,a7=0;
    size_t o = 0;
    for (; o + 8 * LF_LINE <= bytes; o += 8 * LF_LINE) {
        a0 += *(const volatile uint64_t *)(base + o + 0 * LF_LINE);
        a1 += *(const volatile uint64_t *)(base + o + 1 * LF_LINE);
        a2 += *(const volatile uint64_t *)(base + o + 2 * LF_LINE);
        a3 += *(const volatile uint64_t *)(base + o + 3 * LF_LINE);
        a4 += *(const volatile uint64_t *)(base + o + 4 * LF_LINE);
        a5 += *(const volatile uint64_t *)(base + o + 5 * LF_LINE);
        a6 += *(const volatile uint64_t *)(base + o + 6 * LF_LINE);
        a7 += *(const volatile uint64_t *)(base + o + 7 * LF_LINE);
    }
    for (; o < bytes; o += LF_LINE)
        a0 += *(const volatile uint64_t *)(base + o);
    return a0+a1+a2+a3+a4+a5+a6+a7;
}

/* Block-wise load -> cldemote. The demote must happen while this core still
 * holds the lines (a whole-window load-then-demote places
 * NOTHING on this non-inclusive LLC), so the window is one 64 KiB block. */
static uint64_t lf_demote_walk(const uint8_t *base, size_t bytes)
{
    const size_t BLK = 64 * 1024;
    uint64_t sink = 0;
    size_t o = 0;
    for (; o + BLK <= bytes; o += BLK) {
        sink += lf_load_walk(base + o, BLK);
        _mm_mfence();
        for (size_t b = 0; b < BLK; b += LF_LINE)
            __asm__ __volatile__("cldemote (%0)" :: "r"(base + o + b) : "memory");
        _mm_mfence();
    }
    if (o < bytes) {
        sink += lf_load_walk(base + o, bytes - o);
        _mm_mfence();
        for (size_t b = 0; b < bytes - o; b += LF_LINE)
            __asm__ __volatile__("cldemote (%0)" :: "r"(base + o + b) : "memory");
        _mm_mfence();
    }
    return sink;
}

/* Block-wise load -> clflush (control 6.1: traffic without persistence). */
static uint64_t lf_flushctrl_walk(const uint8_t *base, size_t bytes)
{
    const size_t BLK = 64 * 1024;
    uint64_t sink = 0;
    size_t o = 0;
    for (; o + BLK <= bytes; o += BLK) {
        sink += lf_load_walk(base + o, BLK);
        _mm_mfence();
        for (size_t b = 0; b < BLK; b += LF_LINE)
            _mm_clflush((const char *)(base + o + b));
        _mm_mfence();
    }
    if (o < bytes) {
        sink += lf_load_walk(base + o, bytes - o);
        _mm_mfence();
        for (size_t b = 0; b < bytes - o; b += LF_LINE)
            _mm_clflush((const char *)(base + o + b));
        _mm_mfence();
    }
    return sink;
}

static void lf_clflush_range(const uint8_t *base, size_t bytes)
{
    for (size_t o = 0; o < bytes; o += LF_LINE)
        _mm_clflush((const char *)(base + o));
    _mm_mfence();
}

/* C0-keeping busy wait for the worker command spins. NOT _mm_pause:
 * pause-spins are C-state-friendly, and a core that only pause-spins is
 * demoted into C1E/C6. A sleeping HOLDER sheds its clean victim lines
 * mid-cell (trap 13c — measured 2026-08-14: every node-3 holder arm
 * degraded to ~99 % drop at N_E=0 as the machine got busy), and sleeping
 * HELPERS let the package reach PC6, which gates the uncore
 * mid-measurement. A dependent ALU chain keeps the core genuinely busy
 * (C0) while throttling the seq poll to ~1 per ~3 k cycles, so a pool of
 * workers still does not turn the shared (remote-homed) seq line into a
 * cross-socket request storm (the ack-spin warning). */
static inline void lf_busy_wait(void)
{
    uint64_t x = UINT64_C(0x9e3779b97f4a7c15);
    for (int i = 0; i < 1024; i++)
        x = x * UINT64_C(6364136223846793005) + 1;
    __asm__ __volatile__("" : "+r"(x) : : "memory");
}

static void *lf_worker_main(void *arg)
{
    lf_worker_t *W = (lf_worker_t *)arg;
    host_op_result_t r;
    uint64_t sink = 0;
    int last = 0;
    volatile int *seq = W->seq;

    /* Staged per-core memory: writing samples straight into W->lat (other
     * socket, downgraded to S every rep by the conductor's read-back) put a
     * cross-socket RFO into every 8th bracket (sf_cliff's finding). */
    uint64_t *tmp  = (uint64_t *)malloc(LF_MAX_VICTIMS * sizeof(uint64_t));
    if (!tmp) { fprintf(stderr, "worker staging alloc failed\n"); return NULL; }
    memset(tmp, 0, LF_MAX_VICTIMS * sizeof(uint64_t));

    /* pin_and_ramp, not pin: this core is TIMED and it answers snoops. */
    W->floor_ticks = plat_cpu_pin_and_ramp(W->cpu);
    W->pin_ok = W->floor_ticks != 0;

    for (;;) {
        while (*seq == last)
            lf_busy_wait();
        last = *seq;
        __sync_synchronize();

        /* Snapshot the operands into local memory before any timed loop. */
        lf_operands_t op = g_operands;
        uint8_t *e  = W->bufE;
        uint8_t *l  = W->bufL;
        uint8_t *rf = W->refbase;
        size_t  nv  = W->nvic;

        switch ((lf_cmd_t)g_cmd) {
        case LF_CMD_FLUSH:
            if (W->role == LF_ROLE_HOLDER) {
                if (op.flush_priv_vics) lf_clflush_range(e, nv * LF_REF_STRIDE);
                if (op.flush_llc_vics)  lf_clflush_range(l, nv * LF_REF_STRIDE);
            } else if (!op.flush_skip) {
                if (op.flush_e_bytes) lf_clflush_range(e, op.flush_e_bytes);
                if (op.flush_l_bytes) lf_clflush_range(l, op.flush_l_bytes);
            }
            break;
        case LF_CMD_SEED:
            if (W->role == LF_ROLE_HOLDER) {
                /* Private victims: one plain load each -> clean E, fresh SF
                 * entry each. LLC victims: load -> cldemote per line while
                 * the core still holds it (a whole-window demote places
                 * NOTHING on this non-inclusive LLC). The trailing mfence
                 * publishes the installs BEFORE the fill starts — an
                 * in-flight seed would let a victim land AFTER the pressure
                 * and read as survived-by-newness. */
                if (op.probe_priv)
                    for (size_t i = 0; i < nv; i++)
                        sink += lf_load_walk(lf_victim_addr(e, i), LF_LINE);
                if (op.probe_llc)
                    for (size_t i = 0; i < nv; i++) {
                        sink += lf_load_walk(l + i * LF_REF_STRIDE, LF_LINE);
                        __asm__ __volatile__("cldemote (%0)"
                                             :: "r"(l + i * LF_REF_STRIDE)
                                             : "memory");
                    }
                _mm_mfence();
            }
            break;
        case LF_CMD_FILL:
            if (W->role == LF_ROLE_HELPER) {
                /* Clip this wave to the helper's own slice: with equal
                 * slices every helper walks the same offsets, and the last
                 * wave of a smaller slice simply does nothing. */
                size_t len = op.fill_bytes;
                if (op.fill_off >= op.fill_slice) len = 0;
                else if (op.fill_off + len > op.fill_slice)
                    len = op.fill_slice - op.fill_off;
                const uint8_t *base =
                    (op.fill_which ? l : e) + op.fill_off;
                switch ((lf_fill_t)op.fill_kind) {
                case LF_FILL_PRIVATE:
                    sink += lf_load_walk(base, len);
                    _mm_mfence();   /* pressure INSTALLED before the ack     */
                    break;
                case LF_FILL_DEMOTE:    sink += lf_demote_walk(base, len); break;
                case LF_FILL_FLUSHCTRL: sink += lf_flushctrl_walk(base, len); break;
                }
            }
            break;
        case LF_CMD_PROBE:
            if (W->role == LF_ROLE_HOLDER) {
                if (op.probe_priv)
                    for (size_t i = 0; i < nv; i++) {
                        host_load_cacheable((volatile uint64_t *)lf_victim_addr(e, i), &r);
                        tmp[i] = r.latency_ticks;
                        sink += r.value_observed;
                    }
                if (op.probe_priv)
                    memcpy(W->lat_priv, tmp, nv * sizeof(uint64_t));
                if (op.probe_llc)
                    for (size_t i = 0; i < nv; i++) {
                        host_load_cacheable((volatile uint64_t *)(l + i * LF_REF_STRIDE), &r);
                        tmp[i] = r.latency_ticks;
                        sink += r.value_observed;
                    }
                if (op.probe_llc)
                    memcpy(W->lat_llc, tmp, nv * sizeof(uint64_t));
            }
            break;
        case LF_CMD_REF: {
            plat_dist_t d;
            for (unsigned i = 0; i < LF_REF_LINES; i++) {   /* hot: L1 hit */
                volatile uint64_t *v = (volatile uint64_t *)(rf + i * LF_REF_STRIDE);
                host_load_cacheable(v, &r);
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, LF_REF_LINES, &d);
            W->hot_ticks = (uint64_t)d.p50;
            for (unsigned i = 0; i < LF_REF_LINES; i++) {   /* llc: in L3 */
                volatile uint64_t *v = (volatile uint64_t *)(rf + i * LF_REF_STRIDE);
                host_load_cacheable(v, &r);
                __asm__ __volatile__("cldemote (%0)" :: "r"(v) : "memory");
                _mm_mfence();
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, LF_REF_LINES, &d);
            W->llc_ticks = (uint64_t)d.p50;
            for (unsigned i = 0; i < LF_REF_LINES; i++) {   /* cold: not here */
                volatile uint64_t *v = (volatile uint64_t *)(rf + i * LF_REF_STRIDE);
                _mm_clflush((const void *)v);
                _mm_mfence();
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, LF_REF_LINES, &d);
            W->cold_ticks = (uint64_t)d.p50;
            break;
        }
        case LF_CMD_NOP:
            break;
        case LF_CMD_STOP:
            W->sink = sink;
            __sync_synchronize();
            W->ack = last;
            free(tmp);
            return NULL;
        }
        W->sink = sink;
        __sync_synchronize();
        W->ack = last;
    }
}

/* Publish one command to the holder + every worker of the active pool and
 * block until all of them acked. @op is copied into g_operands BEFORE the
 * seq bump (operands first, then the command word, then the seq stores — a
 * worker that woke on the seq must see all three). @nw workers from @W at
 * @seq; the holder is acked through its own seq word. Back off between
 * polls: a tight remote read of a holder's ack line is ~10 M cross-socket
 * requests/s aimed at the very CHAs the helpers are being measured against. */
static void lf_broadcast(lf_worker_t *W, int nw, volatile int *seq,
                         lf_worker_t *holder, lf_cmd_t c,
                         const lf_operands_t *op)
{
    g_operands = *op;
    g_cmd = (int)c;
    __sync_synchronize();
    (*seq)++;
    g_seq_holder++;
    /* lf_busy_wait, not _mm_pause: a conductor that naps mid-broadcast
     * stretches the holders' wait past their C6 threshold (the same
     * shedding trap lf_busy_wait exists for). The W[].ack polls are
     * node-0-local, so the throttled rate is safe. */
    for (int i = 0; i < nw; i++)
        while (W[i].ack != *seq)
            lf_busy_wait();
    while (holder->ack != g_seq_holder)
        lf_busy_wait();
    __sync_synchronize();
}

/* ---------------------------------------------------------- arg parsing --- */

/* "32-63" / "32,34,36" / "32-39,48-55". Returns the count, or -1. */
static int lf_parse_cpu_list(const char *s, int *out, int max)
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
        if (*e == ',')       p = e + 1;
        else if (*e == '\0') break;
        else                 return -1;
    }
    return n ? n : -1;
}

/* One size with an optional K/M/G suffix. Returns -1 on a malformed token. */
static long long lf_parse_size(const char *p, char **end)
{
    char *e = NULL;
    long long v = strtoll(p, &e, 10);
    if (e == p || v < 0) return -1;              /* 0 = the no-pressure cell  */
    if      (*e == 'K' || *e == 'k') { v *= 1024LL;               e++; }
    else if (*e == 'M' || *e == 'm') { v *= 1024LL * 1024;        e++; }
    else if (*e == 'G' || *e == 'g') { v *= 1024LL * 1024 * 1024; e++; }
    *end = e;
    return v;
}

static int lf_parse_size_list(const char *s, size_t *out, int max)
{
    int n = 0;
    const char *p = s;

    while (*p) {
        char *e = NULL;
        long long v = lf_parse_size(p, &e);
        if (v < 0 || n >= max) return -1;
        if ((size_t)v % LF_LINE) return -1;          /* whole cache lines only */
        out[n++] = (size_t)v;
        if (*e == ',')       p = e + 1;
        else if (*e == '\0') break;
        else                 return -1;
    }
    return n ? n : -1;
}

/* Physical cores of @pkg (SMT twins skipped — they share one L2 and one SF
 * footprint). With SMT off this is every cpu of the package. */
static int lf_physical_cores_of_pkg(int pkg, int *out, int max)
{
    int n = 0;

    for (int cpu = 0; cpu < LF_MAX_WORKERS * 4; cpu++) {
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

/* The measured platform string for the manifest.
 *
 * This used to be the literal "SNC (4 nodes: 0/1 pkg0, 2/3 pkg1; SMT off)",
 * which was true of host-2 and of nothing else.  Every run of this
 * tool through 2026-08-16 therefore recorded mnode2's topology whatever it
 * actually ran on, and that is precisely the provenance failure
 * doc/opened_issues/local_sf_capacity_cross_rig.md exists to fix (its s6
 * action 1).  Read it out instead: NUMA node count, SMT state and the CPU
 * model all come from sysfs/procfs at run time.
 */
static void lf_topology_str(char *out, size_t n)
{
    int nodes = 0;
    for (int i = 0; i < 16; i++) {
        char p[96];
        struct stat st;
        snprintf(p, sizeof p, "/sys/devices/system/node/node%d", i);
        if (stat(p, &st) == 0) nodes++;
    }

    int smt = -1;
    FILE *f = fopen("/sys/devices/system/cpu/smt/active", "r");
    if (f) { if (fscanf(f, "%d", &smt) != 1) smt = -1; fclose(f); }

    char model[128] = "unknown";
    f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char *c = strchr(line, ':');
            if (!c || strncmp(line, "model name", 10) != 0) continue;
            c++;
            while (*c == ' ' || *c == '\t') c++;
            c[strcspn(c, "\n")] = '\0';
            snprintf(model, sizeof model, "%s", c);
            break;
        }
        fclose(f);
    }

    snprintf(out, n, "%d NUMA node(s); SMT %s; %s", nodes,
             smt == 1 ? "on" : smt == 0 ? "off" : "unknown", model);
}

/* The NUMA node a cpu is on, from the sysfs symlink. -1 on failure. */
static int lf_cpu_to_node(int cpu)
{
    char pat[128];
    snprintf(pat, sizeof pat, "/sys/bus/cpu/devices/cpu%d/node*", cpu);
    /* readlink is the cheap way; glob would drag in <glob.h>. */
    char base[128];
    snprintf(base, sizeof base, "/sys/bus/cpu/devices/cpu%d", cpu);
    struct stat st;
    for (int n = 0; n < 8; n++) {
        char p[160];
        snprintf(p, sizeof p, "%s/node%d", base, n);
        if (stat(p, &st) == 0) return n;
    }
    return -1;
}

/* ---------------------------------------------------------------- modes --- */

typedef enum { LF_MODE_E_ONLY = 0, LF_MODE_LLC_ONLY = 1, LF_MODE_MATRIX = 2,
               LF_MODE_CHA_DIST = 3 } lf_mode_t;

typedef enum { LF_ARM_MAIN = 0, LF_ARM_CLFLUSH = 1, LF_ARM_REMOTE = 2,
               LF_ARM_HALF = 3 } lf_arm_t;

static const char *lf_arm_name(lf_arm_t a)
{
    switch (a) {
    case LF_ARM_MAIN:     return "none";
    case LF_ARM_CLFLUSH:  return "clflush";
    case LF_ARM_REMOTE:   return "remote";
    case LF_ARM_HALF:     return "half-helper";
    }
    return "?";
}

/* ------------------------------------------------------------ reporting --- */

static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;    /* raw/run.log tee */
static char           G_CSV_DIR[1024];
static FILE          *G_CSV   = NULL;  /* csv/<mode>.csv */

/* cha-dist mode: the per-CHA CSV (spec §7.1) plus the row context it needs.
 * Set in main(); lf_run_cell writes one row per (rep, cha, event) when the
 * mode is LF_MODE_CHA_DIST. */
static FILE      *G_CHA_CSV = NULL;
static int        G_CHA_NODE = -1;
static int        G_CHA_LIST[PLAT_CHA_MAX];
static int        G_CHA_NACT = 0;

static void lf_say(const char *fmt, ...)
{
    va_list ap;
    char buf[4096];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    plat_report_say(G_REP, "%s", buf);
    if (G_LOG) fputs(buf, G_LOG);
}

static void lf_pt(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    lf_say("PT %s\n", buf);
}

static FILE *lf_csv_open(const char *name)
{
    char dir[1088], path[1248];
    snprintf(dir, sizeof dir, "%s/csv", G_CSV_DIR);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) fprintf(stderr, "[re_local_sf_capacity] csv open failed: %s\n", path);
    return f;
}

/* ------------------------------------------------------- PMON event sets --- */

/* Slot order is fixed per mode; the analyzer reads the slot sums from the
 * PT line, so any reorder here needs the PT line updated in lockstep. */
static const plat_cha_evt_t EV_E_ONLY[4] = {
    { "SF_EVICTION",     CHA_EV_SF_EVICTION, LF_UM_SF_EVICTION, 0 },
    { "LLC_VICTIMS",     CHA_EV_LLC_VICTIMS, LF_UM_LLC_VICTIMS, 0 },
    { "LLC_LOOKUP.SF_E", CHA_EV_LLC_LOOKUP,  LF_UM_SF_E,        LF_LOOKUP_EXT },
    { "LLC_LOOKUP.SF_S", CHA_EV_LLC_LOOKUP,  LF_UM_SF_S,        LF_LOOKUP_EXT },
};

static const plat_cha_evt_t EV_LLC_ONLY[4] = {
    { "LLC_VICTIMS",     CHA_EV_LLC_VICTIMS, LF_UM_LLC_VICTIMS, 0 },
    { "SF_EVICTION",     CHA_EV_SF_EVICTION, LF_UM_SF_EVICTION, 0 },
    { "LLC_LOOKUP.LLC_E", CHA_EV_LLC_LOOKUP, LF_UM_LLC_E,       LF_LOOKUP_EXT },
    { "LLC_LOOKUP.LLC_S", CHA_EV_LLC_LOOKUP, LF_UM_LLC_S,       LF_LOOKUP_EXT },
};

/* Wave walk for a private-E fill: @slice_bytes per helper, @cap_bytes held
 * at once per helper. The conductor issues one FILL per wave; wave w covers
 * [w*cap, min((w+1)*cap, slice)). Nothing else (the DEMOTE / FLUSHCTRL
 * fills hold nothing and run as one wave). */
static int lf_waves(size_t slice_bytes, size_t cap_bytes, size_t *offs,
                    size_t *lens, int max)
{
    int n = 0;
    size_t off = 0;
    while (off < slice_bytes && n < max) {
        size_t len = slice_bytes - off;
        if (len > cap_bytes) len = cap_bytes;
        offs[n] = off;
        lens[n] = len;
        n++;
        off += len;
    }
    return n;
}

/* ------------------------------------------------------------- one cell --- */

typedef struct {
    size_t   ne_bytes;   /* aggregate private-E pressure this cell          */
    size_t   nl_bytes;   /* aggregate LLC-resident pressure this cell       */
    lf_arm_t arm;
    lf_mode_t mode;
} lf_cell_t;

/* Equal per-helper slices: total_lines = agg/64, per_helper = ceil(total/nh).
 * The aggregate actually filled is nh * per_helper * 64 (a hair over the
 * step); the CSV row reports the EXACT filled lines/MiB, not the step. */
static size_t lf_per_helper_bytes(size_t agg, int nh)
{
    size_t total_lines = agg / LF_LINE;
    size_t ph = (total_lines + (size_t)nh - 1) / (size_t)nh;
    return ph * LF_LINE;
}

/* Per-(rep) holder samples + refs + classification of one victim kind. */
typedef struct {
    uint64_t *ticks;      /* nreps * nvic, pooled per rep in order          */
    uint64_t *hot, *llc, *cold;   /* holder refs per rep (ticks)            */
    int       nreps, nvic;
} lf_series_t;

/* One cell x arm x rep: flush -> seed -> (PMON window: fill waves + probe)
 * -> refs. @W/@nh is the ACTIVE helper pool, @press_sock the socket the
 * pressure lands on (the PMON sums come from its CHAs). Emits one CSV row
 * and one PT line. Returns 0 on success. */
static int lf_run_cell(plat_cha_t *cha, lf_worker_t *W, int nh,
                       lf_worker_t *holder, lf_cell_t *cell, int press_sock,
                       size_t cap_bytes, const char *csv_kind)
{
    lf_mode_t mode = cell->mode;
    lf_arm_t  arm  = cell->arm;
    int has_priv  = (mode == LF_MODE_E_ONLY || mode == LF_MODE_MATRIX ||
                     mode == LF_MODE_CHA_DIST);
    int has_llc   = (mode == LF_MODE_LLC_ONLY || mode == LF_MODE_MATRIX);
    /* Per-kind fill semantics: E pressure is HELD (private E, waves, L2
     * budget), LLC pressure is demoted, and the clflush arm flushes both. */
    int fill_e = (arm == LF_ARM_CLFLUSH) ? LF_FILL_FLUSHCTRL : LF_FILL_PRIVATE;
    int fill_l = (arm == LF_ARM_CLFLUSH) ? LF_FILL_FLUSHCTRL : LF_FILL_DEMOTE;
    int      nvic  = g_victims;
    int      nreps = g_reps;
    size_t   slice_e = lf_per_helper_bytes(cell->ne_bytes, nh);
    size_t   slice_l = lf_per_helper_bytes(cell->nl_bytes, nh);

    lf_series_t S, L;
    memset(&S, 0, sizeof S);
    memset(&L, 0, sizeof L);
    S.nvic = L.nvic = nvic;
    S.nreps = L.nreps = nreps;

    /* cha-dist: per-(rep, slot, cha) deltas of the pressure socket, kept
     * until the cell aggregates exist so every row can carry the cell-level
     * drop/percentile columns. [rep][slot][cha]. */
    int64_t *perrep = NULL;
    if (mode == LF_MODE_CHA_DIST)
        perrep = calloc((size_t)nreps * PLAT_CHA_SLOTS * PLAT_CHA_MAX,
                        sizeof(int64_t));
    if (mode == LF_MODE_CHA_DIST && !perrep) {
        fprintf(stderr, "cha-dist per-CHA buffer alloc failed\n");
        return -1;
    }
    S.ticks = calloc((size_t)nreps * (size_t)nvic, sizeof(uint64_t));
    L.ticks = calloc((size_t)nreps * (size_t)nvic, sizeof(uint64_t));
    S.hot = calloc((size_t)nreps, sizeof(uint64_t));
    S.llc = calloc((size_t)nreps, sizeof(uint64_t));
    S.cold = calloc((size_t)nreps, sizeof(uint64_t));
    if (!S.ticks || !L.ticks || !S.hot || !S.llc || !S.cold) {
        fprintf(stderr, "cell alloc failed\n");
        free(S.ticks); free(L.ticks);
        free(S.hot); free(S.llc); free(S.cold);
        return -1;
    }
    /* One holder reference set classifies BOTH victim kinds. */
    L.hot = S.hot; L.llc = S.llc; L.cold = S.cold;

    /* E waves for the private (held) fill; DEMOTE/FLUSHCTRL fills hold
     * nothing and run as one wave. The half-helper arm's halved cap comes
     * in through @cap_bytes. */
    size_t woff[64], wlen[64];
    int nwaves = 0;
    if (cell->ne_bytes) {
        size_t cap = (fill_e == LF_FILL_PRIVATE) ? cap_bytes : slice_e;
        if (cap < LF_LINE) cap = LF_LINE;
        nwaves = lf_waves(slice_e, cap, woff, wlen, 64);
    }

    lf_operands_t op;
    int64_t cell_pmon[4] = { 0, 0, 0, 0 };
    int64_t fill_ns_total = 0;

    for (int rep = 0; rep < nreps; rep++) {
        /* ---- flush this rep's lines everywhere (reseed rule 6.4) --------- */
        memset(&op, 0, sizeof op);
        op.flush_e_bytes   = slice_e;
        op.flush_l_bytes   = slice_l;
        op.flush_priv_vics = has_priv;
        op.flush_llc_vics  = has_llc;
        op.flush_skip      = (arm == LF_ARM_CLFLUSH);
        lf_broadcast(W, nh, W[0].seq, holder, LF_CMD_FLUSH, &op);

        /* ---- seed the victims -------------------------------------------- */
        memset(&op, 0, sizeof op);
        op.probe_priv = has_priv;
        op.probe_llc  = has_llc;
        lf_broadcast(W, nh, W[0].seq, holder, LF_CMD_SEED, &op);

        /* ---- PMON window: fill waves + probe ------------------------------ */
        plat_cha_snap_t a, b;
        plat_cha_delta_t d;
        plat_cha_snap(cha, &a);
        plat_cha_shutter(cha, 0);
        uint64_t t0 = host_tsc_begin();

        if (cell->ne_bytes) {
            for (int w = 0; w < nwaves; w++) {
                memset(&op, 0, sizeof op);
                op.fill_kind   = fill_e;
                op.fill_which  = 0;
                op.fill_off    = woff[w];
                op.fill_bytes  = wlen[w];
                op.fill_slice  = slice_e;
                lf_broadcast(W, nh, W[0].seq, holder, LF_CMD_FILL, &op);
            }
        }
        if (cell->nl_bytes) {
            memset(&op, 0, sizeof op);
            op.fill_kind   = fill_l;
            op.fill_which  = 1;
            op.fill_off    = 0;
            op.fill_bytes  = slice_l;
            op.fill_slice  = slice_l;
            lf_broadcast(W, nh, W[0].seq, holder, LF_CMD_FILL, &op);
        }

        memset(&op, 0, sizeof op);
        op.probe_priv = has_priv;
        op.probe_llc  = has_llc;
        lf_broadcast(W, nh, W[0].seq, holder, LF_CMD_PROBE, &op);

        plat_cha_shutter(cha, 1);
        fill_ns_total += (int64_t)host_tsc_to_ns(host_tsc_end(t0));
        plat_cha_snap(cha, &b);
        plat_cha_delta(&a, &b, &d);
        for (int s = 0; s < 4; s++)
            cell_pmon[s] += plat_cha_sum(&d, press_sock, s);
        if (perrep)
            for (int c = 0; c < PLAT_CHA_MAX; c++)
                for (int s = 0; s < 4; s++)
                    perrep[((size_t)rep * 4 + (size_t)s) * PLAT_CHA_MAX + (size_t)c]
                        = plat_cha_at(&d, press_sock, c, s);

        /* ---- per-phase references (same clock conditions as the probe) ---- */
        lf_broadcast(W, nh, W[0].seq, holder, LF_CMD_REF, &op);
        S.hot[rep] = holder->hot_ticks;
        S.llc[rep] = holder->llc_ticks;
        S.cold[rep] = holder->cold_ticks;

        /* ---- classify this rep -------------------------------------------- */
        if (has_priv)
            memcpy(&S.ticks[(size_t)rep * (size_t)nvic], holder->lat_priv,
                   (size_t)nvic * sizeof(uint64_t));
        if (has_llc)
            memcpy(&L.ticks[(size_t)rep * (size_t)nvic], holder->lat_llc,
                   (size_t)nvic * sizeof(uint64_t));
    }

    /* ---- aggregate ------------------------------------------------------- */
    /* drop% = mean of the per-rep drops (per-rep thresholds, per-rep clock);
     * p50/p90 = percentiles of the pooled samples. */
    double priv_drop = 0.0, llc_drop = 0.0;
    uint64_t *pool = calloc((size_t)nreps * (size_t)nvic, sizeof(uint64_t));
    double q[2];
    const double QQ[2] = { 0.50, 0.90 };
    uint64_t priv_p50 = 0, priv_p90 = 0, llc_p50 = 0, llc_p90 = 0;

    if (!pool) { free(S.ticks); free(L.ticks); free(S.hot); return -1; }
    if (has_priv) {
        size_t k = 0;
        for (int rep = 0; rep < nreps; rep++) {
            uint64_t thr = (S.hot[rep] + S.llc[rep]) / 2;   /* private cut    */
            size_t dropped = 0;
            for (int i = 0; i < nvic; i++) {
                uint64_t t = S.ticks[(size_t)rep * (size_t)nvic + (size_t)i];
                if (t > thr) dropped++;
                pool[k++] = host_tsc_to_ns(t);
            }
            priv_drop += 100.0 * (double)dropped / (double)nvic;
        }
        priv_drop /= (double)nreps;
        plat_dist_q_u64(pool, k, QQ, q, 2);
        priv_p50 = (uint64_t)q[0];
        priv_p90 = (uint64_t)q[1];
    }
    if (has_llc) {
        size_t k = 0;
        for (int rep = 0; rep < nreps; rep++) {
            uint64_t thr = (S.llc[rep] + S.cold[rep]) / 2;   /* LLC cut       */
            size_t dropped = 0;
            for (int i = 0; i < nvic; i++) {
                uint64_t t = L.ticks[(size_t)rep * (size_t)nvic + (size_t)i];
                if (t > thr) dropped++;
                pool[k++] = host_tsc_to_ns(t);
            }
            llc_drop += 100.0 * (double)dropped / (double)nvic;
        }
        llc_drop /= (double)nreps;
        plat_dist_q_u64(pool, k, QQ, q, 2);
        llc_p50 = (uint64_t)q[0];
        llc_p90 = (uint64_t)q[1];
    }
    free(pool);

    size_t ne_lines = slice_e / LF_LINE * (size_t)nh;
    size_t nl_lines = slice_l / LF_LINE * (size_t)nh;
    double ne_mib = (double)(ne_lines * LF_LINE) / 1048576.0;
    double nl_mib = (double)(nl_lines * LF_LINE) / 1048576.0;
    const char *arm_name = lf_arm_name(arm);

    lf_say("  %-9s %-12s N_E=%6.2f MiB N_LLC=%6.2f MiB | priv_drop=%5.1f%% "
           "llc_drop=%5.1f%% | p50 %llu/%llu p90 %llu/%llu ns | "
           "s0=%lld s1=%lld s2=%lld s3=%lld window=%.0f ms\n",
           csv_kind, arm_name, ne_mib, nl_mib, priv_drop, llc_drop,
           (unsigned long long)priv_p50, (unsigned long long)llc_p50,
           (unsigned long long)priv_p90, (unsigned long long)llc_p90,
           (long long)cell_pmon[0], (long long)cell_pmon[1],
           (long long)cell_pmon[2], (long long)cell_pmon[3],
           (double)fill_ns_total / 1e6);

    switch (mode) {
    case LF_MODE_E_ONLY:
        if (G_CSV)
            fprintf(G_CSV, "%s,%s,e_only,%zu,%.2f,%.2f,%llu,%llu,%lld,%lld,"
                    "%lld,%lld,%d,%d\n",
                    arm_name, g_label, ne_lines, ne_mib, priv_drop,
                    (unsigned long long)priv_p50, (unsigned long long)priv_p90,
                    (long long)cell_pmon[0], (long long)cell_pmon[1],
                    (long long)cell_pmon[2], (long long)cell_pmon[3],
                    nreps, nh);
        lf_pt("suite=local_sf mode=e_only ctrl=%s N_E_MiB=%.2f "
              "private_drop_pct=%.2f p50_ns=%llu p90_ns=%llu "
              "sf_evictions=%lld llc_victims=%lld",
              arm_name, ne_mib, priv_drop,
              (unsigned long long)priv_p50, (unsigned long long)priv_p90,
              (long long)cell_pmon[0], (long long)cell_pmon[1]);
        break;
    case LF_MODE_LLC_ONLY:
        if (G_CSV)
            fprintf(G_CSV, "%s,%s,llc_only,%zu,%.2f,%.2f,%llu,%llu,%lld,%lld,"
                    "%lld,%lld,%d,%d\n",
                    arm_name, g_label, nl_lines, nl_mib, llc_drop,
                    (unsigned long long)llc_p50, (unsigned long long)llc_p90,
                    (long long)cell_pmon[0], (long long)cell_pmon[1],
                    (long long)cell_pmon[2], (long long)cell_pmon[3],
                    nreps, nh);
        lf_pt("suite=local_sf mode=llc_only ctrl=%s N_LLC_MiB=%.2f "
              "llc_drop_pct=%.2f p50_ns=%llu p90_ns=%llu "
              "llc_victims=%lld sf_evictions=%lld",
              arm_name, nl_mib, llc_drop,
              (unsigned long long)llc_p50, (unsigned long long)llc_p90,
              (long long)cell_pmon[0], (long long)cell_pmon[1]);
        break;
    case LF_MODE_MATRIX:
        if (G_CSV)
            fprintf(G_CSV, "%s,%s,%zu,%.2f,%zu,%.2f,%.2f,%.2f,%llu,%llu,"
                    "%lld,%lld,%d,%d\n",
                    arm_name, g_label, ne_lines, ne_mib, nl_lines, nl_mib,
                    priv_drop, llc_drop,
                    (unsigned long long)priv_p50, (unsigned long long)llc_p50,
                    (long long)cell_pmon[0], (long long)cell_pmon[1],
                    nreps, nh);
        lf_pt("suite=local_sf mode=mixed_matrix ctrl=%s N_E_MiB=%.2f "
              "N_LLC_MiB=%.2f private_drop_pct=%.2f llc_drop_pct=%.2f "
              "sf_evictions=%lld llc_victims=%lld",
              arm_name, ne_mib, nl_mib, priv_drop, llc_drop,
              (long long)cell_pmon[0], (long long)cell_pmon[1]);
        break;
    case LF_MODE_CHA_DIST:
        /* One row per (rep, cha, event) of the pressure socket, every row
         * carrying the cell-level drop/percentile columns (spec §7.1).
         * Only ACTIVE CHAs are written: the analyzer must be able to tell
         * "present but zero" from "not there". */
        if (G_CHA_CSV)
            for (int rep = 0; rep < nreps; rep++)
                for (int ci = 0; ci < G_CHA_NACT; ci++)
                    for (int s = 0; s < 4; s++)
                        fprintf(G_CHA_CSV,
                                "%d,%s,%.2f,%d,%d,%s,%lld,%.1f,%llu,%llu\n",
                                G_CHA_NODE, arm_name, ne_mib, rep,
                                G_CHA_LIST[ci], EV_E_ONLY[s].name,
                                (long long)perrep[((size_t)rep * 4 +
                                                   (size_t)s) * PLAT_CHA_MAX +
                                                  G_CHA_LIST[ci]],
                                priv_drop,
                                (unsigned long long)priv_p50,
                                (unsigned long long)priv_p90);
        lf_pt("suite=local_sf mode=cha_dist node=%d ctrl=%s N_E_MiB=%.2f "
              "private_drop_pct=%.2f p50_ns=%llu p90_ns=%llu "
              "sf_evictions_total=%lld llc_victims_total=%lld "
              "sf_lookup_e_total=%lld sf_lookup_s_total=%lld",
              G_CHA_NODE, arm_name, ne_mib, priv_drop,
              (unsigned long long)priv_p50, (unsigned long long)priv_p90,
              (long long)cell_pmon[0], (long long)cell_pmon[1],
              (long long)cell_pmon[2], (long long)cell_pmon[3]);
        break;
    }
    free(S.ticks); free(L.ticks);
    free(S.hot); free(S.llc); free(S.cold);
    free(perrep);
    return 0;
}

/* --------------------------------------------------- holder-thp victims --- */

/* holder-thp victim buffer (--victim-alloc holder-thp). Deliberately NOT a
 * plat_buf_t: the holder victims never reach the FPGA, so no PA list is
 * needed, and the point of this path is to NOT use the plat allocator at
 * all. On 2026-08-14 the node3 arms of the cha-dist run degraded to ~99 %
 * drop at N_E=0 while every plat_buf_alloc'd victim buffer lost residency
 * under the worker protocol; identical code on numa_alloc + MADV_HUGEPAGE
 * buffers FAULTED BY THE HOLDER stayed clean
 * (results/20260814_051423_local_sf_cha_dist/README.md). Free with
 * lf_holder_thp_free, never plat_buf_free. */
typedef struct {
    void   *base;
    size_t  bytes;
    int     node;
    int     thp_kb;   /* AnonHugePages of the VMA after collapse, -1 unknown */
} lf_thp_buf_t;

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25   /* synchronous hugepage collapse (Linux 6.1+)     */
#endif

/* Did the mapping actually collapse into THP? Best-effort smaps read — this
 * is manifest evidence, not a gate (a THP-less kernel is still a valid run,
 * its refs will show it). */
static int lf_smaps_anon_huge_kb(const void *base)
{
    FILE *f = fopen("/proc/self/smaps", "r");
    if (!f)
        return -1;
    char line[512];
    int in_vma = 0, kb = -1;
    uintptr_t want = (uintptr_t)base;
    while (fgets(line, sizeof line, f)) {
        char *dash = strchr(line, '-');
        if (dash && dash > line && dash[1] != ' ') {
            in_vma = (strtoull(line, NULL, 16) == want);
        } else if (in_vma && strncmp(line, "AnonHugePages:", 14) == 0) {
            kb = atoi(line + 14);
            break;
        }
    }
    fclose(f);
    return kb;
}

static void lf_holder_thp_free(lf_thp_buf_t *b)
{
    if (!b)
        return;
    if (b->base && b->bytes) {
        munlock(b->base, b->bytes);
        numa_free(b->base, b->bytes);
    }
    memset(b, 0, sizeof *b);
}

/* numa_alloc_onnode -> MADV_HUGEPAGE -> holder-cpu fault-in -> mlock ->
 * per-page node verification. The fault-in core matters (pathology above):
 * the conductor is not pinned yet at this point, so save/restore its
 * affinity around the touch — the one affinity save/restore in this file
 * (L0 has no helper for it). */
static int lf_holder_thp_alloc(lf_thp_buf_t *b, size_t bytes, int node)
{
    const size_t THP = 2u * 1024 * 1024;

    memset(b, 0, sizeof *b);
    if (bytes == 0) {
        fprintf(stderr, "holder-thp: refusing a zero-byte allocation\n");
        return -1;
    }
    if (numa_available() < 0) {
        fprintf(stderr, "holder-thp: libnuma unavailable\n");
        return -1;
    }
    /* Round to the THP size so the mapping can collapse into whole 2 MiB
     * pages (plat_buf_alloc rounds to its page size the same way). */
    const size_t want = (bytes + THP - 1) / THP * THP;

    void *base = numa_alloc_onnode(want, node);
    if (!base) {
        fprintf(stderr, "holder-thp: numa_alloc_onnode(%zu B, node %d) "
                        "failed: %s\n", want, node, strerror(errno));
        return -1;
    }
    b->base = base;
    b->bytes = want;
    b->node = node;

    /* Ask khugepaged to collapse the range. Non-fatal on a kernel without
     * THP — the run's own latency refs are the gate, not this flag. */
    if (madvise(base, want, MADV_HUGEPAGE) != 0)
        fprintf(stderr, "[warn] holder-thp: MADV_HUGEPAGE failed: %s\n",
                strerror(errno));

    /* Fault-in FROM THE HOLDER CPU: every 4 KiB page, one write each. */
    cpu_set_t saved;
    int have_saved = sched_getaffinity(0, sizeof saved, &saved) == 0;
    if (plat_cpu_pin(g_holder_cpu) != 0)
        fprintf(stderr, "[warn] holder-thp: could not pin to holder cpu %d "
                        "for the fault-in touch\n", g_holder_cpu);
    for (size_t o = 0; o < want; o += 4096)
        ((volatile unsigned char *)base)[o] = 0;
    if (have_saved)
        sched_setaffinity(0, sizeof saved, &saved);

    /* Synchronous collapse — khugepaged's async pass can take seconds and a
     * victim buffer that spends the run on 4K pages is the very thing this
     * path exists to avoid (measured 2026-08-14: the smoke's first holder-thp
     * attempt read 84 % drop at N_E=0 with AnonHugePages still 0). */
    if (madvise(base, want, MADV_COLLAPSE) != 0)
        fprintf(stderr, "[warn] holder-thp: MADV_COLLAPSE failed: %s — the "
                        "victims may stay on 4K pages (khugepaged could "
                        "still collapse them later)\n", strerror(errno));
    b->thp_kb = lf_smaps_anon_huge_kb(base);
    if (b->thp_kb == 0)
        fprintf(stderr, "[warn] holder-thp: AnonHugePages still 0 after "
                        "MADV_COLLAPSE — the victims are on 4K pages\n");

    if (mlock(base, want) != 0) {
        fprintf(stderr, "holder-thp: mlock(%zu B) failed: %s "
                        "(ulimit -l unlimited?)\n",
                want, strerror(errno));
        goto fail;
    }

    /* Placement check, per page — same rule as plat_mem: a buffer that
     * quietly moved nodes is a different experiment. */
    for (size_t o = 0; o < want; o += 4096) {
        int got = -1;
        void *va = (void *)((unsigned char *)base + o);
        if (get_mempolicy(&got, NULL, 0, va, MPOL_F_NODE | MPOL_F_ADDR) != 0) {
            fprintf(stderr, "holder-thp: get_mempolicy(%p) failed: %s\n",
                    va, strerror(errno));
            goto fail;
        }
        if (got != node) {
            fprintf(stderr, "holder-thp: page %zu (%p) landed on node %d, "
                            "wanted %d\n", o / 4096, va, got, node);
            goto fail;
        }
    }
    return 0;

fail:
    lf_holder_thp_free(b);
    return -1;
}

/* ---------------------------------------------------------------- main --- */

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "re_local_sf_capacity",
                              "socket-wide local-SF capacity and SF/LLC "
                              "shared-pool sweeps (SF_SIZE_SHARED_POOL_PLAN)",
                              OPTS, &PRE);
    if (!ctx) return 1;

    int rc = 1;
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");
    if (ctx->out_dir) snprintf(G_CSV_DIR, sizeof G_CSV_DIR, "%s", ctx->out_dir);

    lf_mode_t mode;
    if      (!strcmp(g_mode_s, "e-only"))      mode = LF_MODE_E_ONLY;
    else if (!strcmp(g_mode_s, "llc-only"))    mode = LF_MODE_LLC_ONLY;
    else if (!strcmp(g_mode_s, "mixed-matrix"))mode = LF_MODE_MATRIX;
    else if (!strcmp(g_mode_s, "cha-dist"))    mode = LF_MODE_CHA_DIST;
    else {
        fprintf(stderr, "--mode %s is not implemented (e-only | llc-only | "
                        "mixed-matrix | cha-dist)\n", g_mode_s);
        goto out_ctx;
    }

    /* ctrl filter: which arms actually run. */
    int run_main = 1, run_clflush = 0, run_remote = 0, run_half = 0;
    if (mode == LF_MODE_CHA_DIST) {
        /* one (node, ctrl) pair per invocation (spec §3/§6): the analyzer
         * merges the four arms into the per-CHA distribution */
        if (!strcmp(g_ctrl, "all"))       { run_main = 1; run_clflush = 1; }
        else if (!strcmp(g_ctrl, "main")) { run_main = 1; }
        else if (!strcmp(g_ctrl, "clflush")) { run_clflush = 1; run_main = 0; }
        else {
            fprintf(stderr, "--ctrl %s is not implemented for cha-dist "
                            "(all | main | clflush)\n", g_ctrl);
            goto out_ctx;
        }
    } else if (!strcmp(g_ctrl, "all") || !strcmp(g_ctrl, "main")) {
        run_main = 1;
        if (!strcmp(g_ctrl, "all")) { run_clflush = 1; run_remote = 1; run_half = 1; }
    } else if (!strcmp(g_ctrl, "clflush"))      run_clflush = 1, run_main = 0;
    else if (!strcmp(g_ctrl, "remote"))         run_remote = 1, run_main = 0;
    else if (!strcmp(g_ctrl, "half-helper"))    run_half = 1, run_main = 0;
    else {
        fprintf(stderr, "--ctrl %s is not implemented (all | main | clflush | "
                        "remote | half-helper)\n", g_ctrl);
        goto out_ctx;
    }

    size_t e_steps[LF_MAX_STEPS], l_steps[LF_MAX_STEPS];
    int    ne_steps = 0, nl_steps = 0;
    if (mode == LF_MODE_E_ONLY || mode == LF_MODE_CHA_DIST) {
        const char *steps = (mode == LF_MODE_CHA_DIST) ? g_cha_steps : g_e_steps;
        ne_steps = lf_parse_size_list(steps, e_steps, LF_MAX_STEPS);
        if (ne_steps < 0) { fprintf(stderr, "bad --%s %s\n",
                                    mode == LF_MODE_CHA_DIST ? "cha-steps"
                                                             : "e-steps",
                                    steps); goto out_ctx; }
    } else if (mode == LF_MODE_LLC_ONLY) {
        nl_steps = lf_parse_size_list(g_llc_steps, l_steps, LF_MAX_STEPS);
        if (nl_steps < 0) { fprintf(stderr, "bad --llc-steps %s\n", g_llc_steps); goto out_ctx; }
    } else {
        ne_steps = lf_parse_size_list(g_matrix_e_steps, e_steps, LF_MAX_STEPS);
        nl_steps = lf_parse_size_list(g_matrix_llc_steps, l_steps, LF_MAX_STEPS);
        if (ne_steps < 0) { fprintf(stderr, "bad --matrix-e-steps %s\n", g_matrix_e_steps); goto out_ctx; }
        if (nl_steps < 0) { fprintf(stderr, "bad --matrix-llc-steps %s\n", g_matrix_llc_steps); goto out_ctx; }
    }
    if (g_victims < 1 || g_victims > LF_MAX_VICTIMS || g_reps < 1) {
        fprintf(stderr, "--victims must be 1..%d and --reps >= 1\n", LF_MAX_VICTIMS);
        goto out_ctx;
    }
    if (g_cap < 64 || g_cap % 64) {
        fprintf(stderr, "--per-helper-cap %lld must be a nonzero multiple of 64\n", g_cap);
        goto out_ctx;
    }
    plat_page_t page;
    if (!strcmp(g_page, "2M") || !strcmp(g_page, "2m"))      page = PLAT_PAGE_2M;
    else if (!strcmp(g_page, "4K") || !strcmp(g_page, "4k")) page = PLAT_PAGE_4K;
    else { fprintf(stderr, "bad --page %s (4K or 2M)\n", g_page); goto out_ctx; }

    int victim_thp = 0;
    if (!strcmp(g_victim_alloc, "plat"))         victim_thp = 0;
    else if (!strcmp(g_victim_alloc, "holder-thp")) victim_thp = 1;
    else {
        fprintf(stderr, "--victim-alloc %s is not implemented "
                        "(plat | holder-thp)\n", g_victim_alloc);
        goto out_ctx;
    }

    /* ---- cpu pools ------------------------------------------------------ */
    int main_cpus[LF_MAX_WORKERS], remote_cpus[LF_MAX_WORKERS];
    int n_main = 0, n_remote = 0;

    if (g_helper_cpus) {
        n_main = lf_parse_cpu_list(g_helper_cpus, main_cpus, LF_MAX_WORKERS);
        if (n_main < 0) { fprintf(stderr, "bad --helper-cpus %s\n", g_helper_cpus); goto out_ctx; }
    } else {
        n_main = lf_physical_cores_of_pkg(g_socket, main_cpus, LF_MAX_WORKERS);
        if (n_main < 1) { fprintf(stderr, "no physical cores on socket %d\n", g_socket); goto out_ctx; }
        for (int i = 0; i < n_main; i++)
            if (main_cpus[i] == g_holder_cpu) {  /* drop the holder           */
                memmove(&main_cpus[i], &main_cpus[i + 1],
                        (size_t)(n_main - i - 1) * sizeof main_cpus[0]);
                n_main--;
                break;
            }
    }
    int other_pkg = g_socket == 0 ? 1 : 0;
    if (g_remote_cpus) {
        n_remote = lf_parse_cpu_list(g_remote_cpus, remote_cpus, LF_MAX_WORKERS);
        if (n_remote < 0) { fprintf(stderr, "bad --remote-cpus %s\n", g_remote_cpus); goto out_ctx; }
    } else {
        n_remote = lf_physical_cores_of_pkg(other_pkg, remote_cpus, LF_MAX_WORKERS);
        if (n_remote > 1) {  /* drop the conductor cpu (first of the pkg)     */
            memmove(&remote_cpus[0], &remote_cpus[1],
                    (size_t)(n_remote - 1) * sizeof remote_cpus[0]);
            n_remote--;
        }
    }
    int main_cpu = plat_cpu_first_of_pkg(other_pkg);

    if (g_node < 0) g_node = lf_cpu_to_node(g_holder_cpu);
    if (g_remote_node < 0) g_remote_node = n_remote ? lf_cpu_to_node(remote_cpus[0]) : -1;
    if (g_node < 0 || g_node > 7) { fprintf(stderr, "cannot determine the buffer node\n"); goto out_ctx; }

    /* ---- sizing --------------------------------------------------------- */
    size_t max_e = 0, max_l = 0;
    if (mode == LF_MODE_E_ONLY || mode == LF_MODE_CHA_DIST) {
        for (int i = 0; i < ne_steps; i++) if (e_steps[i] > max_e) max_e = e_steps[i];
    } else if (mode == LF_MODE_LLC_ONLY) {
        for (int i = 0; i < nl_steps; i++) if (l_steps[i] > max_l) max_l = l_steps[i];
    } else {
        for (int i = 0; i < ne_steps; i++) if (e_steps[i] > max_e) max_e = e_steps[i];
        for (int i = 0; i < nl_steps; i++) if (l_steps[i] > max_l) max_l = l_steps[i];
    }
    size_t main_per_e = lf_per_helper_bytes(max_e, n_main);
    size_t main_per_l = lf_per_helper_bytes(max_l, n_main);
    size_t remote_per = lf_per_helper_bytes(max_e, n_remote);

    plat_report_kv(ctx->rep, "mode_str", "%s", g_mode_s);
    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(ctx->rep, "socket", g_socket);
    plat_report_kv_int(ctx->rep, "node", g_node);
    plat_report_kv_int(ctx->rep, "remote_node", g_remote_node);
    plat_report_kv_int(ctx->rep, "holder_cpu", g_holder_cpu);
    plat_report_kv_int(ctx->rep, "n_helpers", n_main);
    plat_report_kv_int(ctx->rep, "n_remote_helpers", n_remote);
    plat_report_kv_int(ctx->rep, "victims", g_victims);
    plat_report_kv_int(ctx->rep, "reps", g_reps);
    plat_report_kv_int(ctx->rep, "per_helper_cap_bytes", g_cap);
    plat_report_kv_int(ctx->rep, "max_e_bytes", (long long)max_e);
    plat_report_kv_int(ctx->rep, "max_llc_bytes", (long long)max_l);
    plat_report_kv(ctx->rep, "page", "%s", plat_page_name(page));
    plat_report_kv(ctx->rep, "victim_alloc", "%s", g_victim_alloc);
    plat_report_kv(ctx->rep, "ctrl", "%s", g_ctrl);
    plat_report_kv_bool(ctx->rep, "prefetch_disabled", !g_keep_pf);
    char topo[256];
    lf_topology_str(topo, sizeof topo);
    plat_report_kv(ctx->rep, "topology", "%s", topo);
    plat_report_kv_int(ctx->rep, "holder_node", lf_cpu_to_node(g_holder_cpu));

    if (ctx->dry_run) {
        plat_report_say(ctx->rep,
            "[dry-run] re_local_sf_capacity mode=%s socket=%d node=%d page=%s "
            "victim_alloc=%s\n"
            "[dry-run] holder=cpu%d helpers=%d (%s) remote=%d (%s) main_cpu=%d\n"
            "[dry-run] e-ladder %d steps to %zu B, llc-ladder %d steps to %zu B\n"
            "[dry-run] per-helper regions: E=%zu B LLC=%zu B (remote E=%zu B)\n"
            "[dry-run] victims=%d (one per 4 KiB), reps=%d, cap=%lld B/helper\n",
            g_mode_s, g_socket, g_node, plat_page_name(page), g_victim_alloc,
            g_holder_cpu, n_main, g_helper_cpus ? g_helper_cpus : "(socket cores)",
            n_remote, g_remote_cpus ? g_remote_cpus : "(other pkg minus conductor)",
            main_cpu, ne_steps, max_e, nl_steps, max_l,
            main_per_e, main_per_l, remote_per,
            g_victims, g_reps, g_cap);
        if (victim_thp)
            plat_report_say(ctx->rep,
                "[dry-run] victim_alloc=holder-thp: the HOLDER's vbufE/vbufL "
                "come from lf_holder_thp_alloc (numa_alloc + MADV_HUGEPAGE, "
                "faulted in on cpu%d); every other buffer stays plat_buf_alloc "
                "with page=%s.\n", g_holder_cpu, plat_page_name(page));
        int ncells = 0;
        if (mode == LF_MODE_E_ONLY)
            ncells = ne_steps * ((run_main ? 1 : 0) + (run_clflush ? 1 : 0) +
                                 (run_half ? 1 : 0) + (run_remote ? 1 : 0));
        else if (mode == LF_MODE_CHA_DIST)
            ncells = ne_steps * ((run_main ? 1 : 0) + (run_clflush ? 1 : 0));
        else if (mode == LF_MODE_LLC_ONLY)
            ncells = nl_steps * ((run_main ? 1 : 0) + (run_clflush ? 1 : 0));
        else
            ncells = ne_steps * nl_steps;
        plat_report_say(ctx->rep,
            "[dry-run] %d cell(s) x %d reps; each rep = flush + seed + "
            "(PMON window: fill + probe) + refs.\n", ncells, g_reps);
        plat_report_say(ctx->rep,
            "[dry-run] PMON slots: SF_EVICTION, LLC_VICTIMS, LLC_LOOKUP.SF_E/S "
            "(llc-only: LLC_VICTIMS, SF_EVICTION, LLC_LOOKUP.LLC_E/S).\n");
        if (mode == LF_MODE_CHA_DIST)
            plat_report_say(ctx->rep,
                "[dry-run] cha-dist: per-CHA deltas of socket %d's active CHAs "
                "written to csv/cha_dist_node%d.csv, one row per "
                "(rep, cha, event).\n", g_socket, g_node);
        return exp_finish(ctx);
    }

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); goto out_ctx; }
    for (int i = 0; i < n_main; i++) {
        int pkg = plat_cpu_pkg(main_cpus[i]);
        if (pkg != g_socket)
            fprintf(stderr, "[warn] helper cpu %d is on package %d, not --socket %d\n",
                    main_cpus[i], pkg, g_socket);
    }
    if (plat_cpu_pkg(g_holder_cpu) != g_socket) {
        fprintf(stderr, "holder cpu %d is not on socket %d — the victims would "
                        "be tracked by the wrong CHAs\n", g_holder_cpu, g_socket);
        goto out_ctx;
    }

    /* ---- worker + buffer allocation -------------------------------------- */
    lf_worker_t *holder  = aligned_alloc(64, sizeof *holder);
    lf_worker_t *Wmain   = aligned_alloc(64, sizeof *Wmain * (size_t)n_main);
    lf_worker_t *Wremote = aligned_alloc(64, sizeof *Wremote * (size_t)n_remote);
    pthread_t *th_main   = calloc((size_t)n_main, sizeof *th_main);
    pthread_t *th_remote = calloc((size_t)n_remote, sizeof *th_remote);
    pthread_t  th_holder;
    plat_buf_t vbufE = {0}, vbufL = {0}, hbuf = {0};
    lf_thp_buf_t tbufE = {0}, tbufL = {0};   /* holder-thp victims (never plat) */
    plat_buf_t *bufE  = calloc((size_t)n_main, sizeof *bufE);
    plat_buf_t *bufL  = calloc((size_t)n_main, sizeof *bufL);
    plat_buf_t *refs  = calloc((size_t)n_main, sizeof *refs);
    plat_buf_t *rbufE = calloc((size_t)n_remote, sizeof *rbufE);
    plat_buf_t *rrefs = calloc((size_t)n_remote, sizeof *rrefs);
    long long *pf_main = calloc((size_t)n_main, sizeof *pf_main);
    long long *pf_remote = calloc((size_t)n_remote, sizeof *pf_remote);
    long long  pf_holder = -1;
    int n_main_th = 0, n_remote_th = 0;
    int holder_started = 0;
    plat_cha_t *cha = NULL;

    if (!holder || !Wmain || !Wremote || !th_main || !th_remote ||
        !bufE || !bufL || !refs || !rbufE || !rrefs || !pf_main || !pf_remote) {
        fprintf(stderr, "host alloc failed\n");
        goto out_free;
    }
    memset(holder, 0, sizeof *holder);
    memset(Wmain, 0, sizeof *Wmain * (size_t)n_main);
    memset(Wremote, 0, sizeof *Wremote * (size_t)n_remote);

    size_t vic_bytes = (size_t)g_victims * LF_REF_STRIDE;
    /* --victim-alloc holder-thp changes ONLY the holder's victim buffers
     * (vbufE/vbufL). Helper pressure, refs and remote buffers stay on
     * plat_buf_alloc — the global allocator is untouched. */
    if (victim_thp) {
        if (lf_holder_thp_alloc(&tbufE, vic_bytes, g_node) != 0) goto out_free;
        if (lf_holder_thp_alloc(&tbufL, vic_bytes, g_node) != 0) goto out_free;
    } else {
        if (plat_buf_alloc(&vbufE, vic_bytes, g_node, page) != 0) goto out_free;
        if (plat_buf_alloc(&vbufL, vic_bytes, g_node, page) != 0) goto out_free;
    }
    if (plat_buf_alloc(&hbuf, LF_REF_LINES * LF_REF_STRIDE, g_node, page) != 0) goto out_free;
    if (victim_thp)
        plat_report_kv_int(ctx->rep, "victim_thp_anon_huge_kb", tbufE.thp_kb);

    for (int i = 0; i < n_main; i++) {
        if (main_per_e && plat_buf_alloc(&bufE[i], main_per_e, g_node, page) != 0) {
            fprintf(stderr, "helper E buffer alloc failed (%.2f MiB on node %d) — "
                            "reserve 2 MiB hugepages first\n",
                    (double)main_per_e / 1048576.0, g_node);
            goto out_free;
        }
        if (main_per_l && plat_buf_alloc(&bufL[i], main_per_l, g_node, page) != 0) {
            fprintf(stderr, "helper LLC buffer alloc failed\n");
            goto out_free;
        }
        if (plat_buf_alloc(&refs[i], LF_REF_LINES * LF_REF_STRIDE, g_node, page) != 0) goto out_free;
        Wmain[i].cpu     = main_cpus[i];
        Wmain[i].role    = LF_ROLE_HELPER;
        Wmain[i].seq     = &g_seq_main;
        Wmain[i].bufE    = (uint8_t *)bufE[i].base;
        Wmain[i].bufL    = (uint8_t *)bufL[i].base;
        Wmain[i].refbase = (uint8_t *)refs[i].base;
        size_t lb = ((size_t)g_victims * sizeof(uint64_t) + 63) & ~(size_t)63;
        Wmain[i].lat_priv = aligned_alloc(64, lb);
        Wmain[i].lat_llc  = aligned_alloc(64, lb);
        if (!Wmain[i].lat_priv || !Wmain[i].lat_llc) {
            fprintf(stderr, "lat alloc failed\n");
            goto out_free;
        }
        memset(Wmain[i].lat_priv, 0, lb);
        memset(Wmain[i].lat_llc, 0, lb);
    }
    holder->cpu     = g_holder_cpu;
    holder->role    = LF_ROLE_HOLDER;
    holder->seq     = &g_seq_holder;
    holder->bufE    = (uint8_t *)(victim_thp ? tbufE.base : vbufE.base);
    holder->bufL    = (uint8_t *)(victim_thp ? tbufL.base : vbufL.base);
    holder->refbase = (uint8_t *)hbuf.base;
    holder->nvic    = (size_t)g_victims;
    size_t lb = ((size_t)g_victims * sizeof(uint64_t) + 63) & ~(size_t)63;
    holder->lat_priv = aligned_alloc(64, lb);
    holder->lat_llc  = aligned_alloc(64, lb);
    if (!holder->lat_priv || !holder->lat_llc) {
        fprintf(stderr, "lat alloc failed\n");
        goto out_free;
    }
    memset(holder->lat_priv, 0, lb);
    memset(holder->lat_llc, 0, lb);

    for (int i = 0; i < n_remote; i++) {
        if (remote_per && plat_buf_alloc(&rbufE[i], remote_per, g_remote_node, page) != 0) {
            fprintf(stderr, "remote helper buffer alloc failed (node %d)\n", g_remote_node);
            goto out_free;
        }
        if (plat_buf_alloc(&rrefs[i], LF_REF_LINES * LF_REF_STRIDE, g_remote_node, page) != 0) goto out_free;
        Wremote[i].cpu     = remote_cpus[i];
        Wremote[i].role    = LF_ROLE_HELPER;
        Wremote[i].seq     = &g_seq_remote;
        Wremote[i].bufE    = (uint8_t *)rbufE[i].base;
        Wremote[i].refbase = (uint8_t *)rrefs[i].base;
        Wremote[i].lat_priv = aligned_alloc(64, lb);
        Wremote[i].lat_llc  = aligned_alloc(64, lb);
        if (!Wremote[i].lat_priv || !Wremote[i].lat_llc) {
            fprintf(stderr, "remote lat alloc failed\n");
            goto out_free;
        }
        memset(Wremote[i].lat_priv, 0, lb);
        memset(Wremote[i].lat_llc, 0, lb);
    }

    /* ---- cores: pin + ramp + prefetch ------------------------------------- */
    plat_cpu_freq_pin(main_cpu);
    plat_cpu_freq_pin(g_holder_cpu);
    for (int i = 0; i < n_main; i++) plat_cpu_freq_pin(main_cpus[i]);
    for (int i = 0; i < n_remote; i++) plat_cpu_freq_pin(remote_cpus[i]);
    if (plat_cpu_pin(main_cpu) != 0)
        fprintf(stderr, "[warn] could not pin the conductor to cpu %d\n", main_cpu);
    if (!g_keep_pf) {
        pf_holder = plat_cpu_prefetch_disable(g_holder_cpu);
        for (int i = 0; i < n_main; i++) pf_main[i] = plat_cpu_prefetch_disable(main_cpus[i]);
        for (int i = 0; i < n_remote; i++) pf_remote[i] = plat_cpu_prefetch_disable(remote_cpus[i]);
    }

    /* ---- PMON ------------------------------------------------------------- */
    const plat_cha_evt_t *evts = (mode == LF_MODE_LLC_ONLY) ? EV_LLC_ONLY : EV_E_ONLY;
    cha = plat_cha_open(2);
    if (!cha) {
        fprintf(stderr, "plat_cha_open failed (root? msr module? "
                        "sudo modprobe msr)\n");
        goto out_free;
    }
    int nactive = plat_cha_program(cha, evts, 4);
    plat_report_kv_int(ctx->rep, "n_active_cha_total", nactive);
    plat_report_kv_int(ctx->rep, "n_active_cha_s0", plat_cha_nactive(cha, 0));
    plat_report_kv_int(ctx->rep, "n_active_cha_s1", plat_cha_nactive(cha, 1));

    /* ---- threads ----------------------------------------------------------- */
    if (pthread_create(&th_holder, NULL, lf_worker_main, holder) != 0) {
        fprintf(stderr, "holder thread create failed\n");
        goto out_join;
    }
    holder_started = 1;
    for (int i = 0; i < n_main; i++) {
        if (pthread_create(&th_main[i], NULL, lf_worker_main, &Wmain[i]) != 0) {
            fprintf(stderr, "helper thread create failed\n");
            goto out_join;
        }
        n_main_th++;
    }
    /* Pool B is created only when the remote arm runs: 31 spinning cores are
     * real load, and the main arms do not need them. */
    if (run_remote) {
        for (int i = 0; i < n_remote; i++) {
            if (pthread_create(&th_remote[i], NULL, lf_worker_main, &Wremote[i]) != 0) {
                fprintf(stderr, "remote helper thread create failed\n");
                goto out_join;
            }
            n_remote_th++;
        }
    }

    /* ---- CSV --------------------------------------------------------------- */
    if (mode == LF_MODE_CHA_DIST) {
        /* the per-CHA sink (spec §7.1); merged across arms by the analyzer */
        char cname[128];
        snprintf(cname, sizeof cname, "cha_dist_node%d.csv", g_node);
        G_CHA_CSV = lf_csv_open(cname);
        if (G_CHA_CSV)
            fprintf(G_CHA_CSV,
                    "node,ctrl,N_E_MiB,rep,cha,event,delta,"
                    "private_drop_pct,private_p50_ns,private_p90_ns\n");
        G_CHA_NODE = g_node;
        G_CHA_NACT = plat_cha_active_list(cha, g_socket, G_CHA_LIST,
                                          PLAT_CHA_MAX);
        if (G_CHA_NACT < 1) {
            fprintf(stderr, "no active CHAs on socket %d\n", g_socket);
            goto out_join;
        }
        /* machine facts the analyzer needs, as PT lines (its only input
         * formats) — including the exact helper list (spec §5.2). */
        {
            char hbuf[1024] = "";
            for (int i = 0; i < n_main; i++) {
                char one[16];
                snprintf(one, sizeof one, "%s%d", i ? "," : "", main_cpus[i]);
                strncat(hbuf, one, sizeof hbuf - strlen(hbuf) - 1);
            }
            lf_pt("suite=local_sf mode=cha_dist info node=%d "
                  "n_active_cha_s0=%d n_active_cha_s1=%d helper_cpus=%s "
                  "holder_cpu=%d victim_alloc=%s",
                  g_node, plat_cha_nactive(cha, 0), plat_cha_nactive(cha, 1),
                  hbuf, g_holder_cpu, g_victim_alloc);
        }
    }
    const char *csv_name =
        mode == LF_MODE_E_ONLY   ? "sf_e_only_capacity.csv" :
        mode == LF_MODE_LLC_ONLY ? "llc_td_capacity.csv" :
                                   "sf_llc_mixed_matrix.csv";
    G_CSV = (mode == LF_MODE_CHA_DIST) ? NULL : lf_csv_open(csv_name);
    if (G_CSV) {
        if (mode == LF_MODE_E_ONLY)
            fprintf(G_CSV,
                    "ctrl,label,mode,N_E_lines,N_E_MiB,private_victim_drop_pct,"
                    "private_victim_p50_ns,private_victim_p90_ns,sf_evictions,"
                    "llc_victims,sf_lookup_e,sf_lookup_s,reps,n_helpers\n");
        else if (mode == LF_MODE_LLC_ONLY)
            fprintf(G_CSV,
                    "ctrl,label,mode,N_LLC_lines,N_LLC_MiB,llc_victim_drop_pct,"
                    "llc_victim_p50_ns,llc_victim_p90_ns,llc_victims,sf_evictions,"
                    "llc_lookup_e,llc_lookup_s,reps,n_helpers\n");
        else
            fprintf(G_CSV,
                    "ctrl,label,N_E_lines,N_E_MiB,N_LLC_lines,N_LLC_MiB,"
                    "private_drop_pct,llc_drop_pct,private_p50_ns,llc_p50_ns,"
                    "sf_evictions,llc_victims,reps,n_helpers\n");
    }

    lf_say("re_local_sf_capacity mode=%s label=%s socket=%d node=%d page=%s "
           "victim_alloc=%s\n"
           "  holder=cpu%d helpers=%d main_cpu=%d victims=%d reps=%d cap=%lld B\n"
           "  PMON: %s\n",
           g_mode_s, g_label, g_socket, g_node, plat_page_name(page),
           g_victim_alloc,
           g_holder_cpu, n_main, main_cpu, g_victims, g_reps, g_cap,
           mode == LF_MODE_LLC_ONLY
               ? "LLC_VICTIMS, SF_EVICTION, LLC_LOOKUP.LLC_E/S"
               : "SF_EVICTION, LLC_VICTIMS, LLC_LOOKUP.SF_E/S");
    if (victim_thp)
        lf_say("  holder victims: numa_alloc + MADV_HUGEPAGE + MADV_COLLAPSE "
               "-> AnonHugePages %d kB\n", tbufE.thp_kb);

    /* ---- the sweep --------------------------------------------------------- */
    /* MAIN / CLFLUSH / HALF are INTERLEAVED per cell (drift control: each
     * cell's arms run within ~100 ms of each other); REMOTE is a separate
     * sequential sweep with its own helper pool. */
    {
        lf_arm_t cell_arms[3];
        int n_cell_arms = 0;
        if (run_main)     cell_arms[n_cell_arms++] = LF_ARM_MAIN;
        if (run_clflush)  cell_arms[n_cell_arms++] = LF_ARM_CLFLUSH;
        if (run_half && mode != LF_MODE_LLC_ONLY)
                          cell_arms[n_cell_arms++] = LF_ARM_HALF;

        /* remote is the plan's §6.2 control for the E-only sweep: the
         * remote helpers hold only an E region, so the matrix's LLC fill
         * has nothing to walk there. */
        int run_remote_arm = run_remote && mode == LF_MODE_E_ONLY;

        int n_cells = (mode == LF_MODE_E_ONLY)   ? ne_steps :
                      (mode == LF_MODE_CHA_DIST) ? ne_steps :
                      (mode == LF_MODE_LLC_ONLY) ? nl_steps :
                                                   ne_steps * nl_steps;
        int cell_i = 0;

        /* one axis per mode: e-only / cha-dist walk N_E, llc-only walks
         * N_LLC, the matrix walks the product. */
        int n_i = (mode == LF_MODE_LLC_ONLY) ? nl_steps : ne_steps;
        int n_j = (mode == LF_MODE_MATRIX)   ? nl_steps : 1;
        for (int i = 0; i < n_i; i++) {
            for (int j = 0; j < n_j; j++) {
                size_t ne = (mode == LF_MODE_LLC_ONLY) ? 0 : e_steps[i];
                size_t nl = (mode == LF_MODE_E_ONLY || mode == LF_MODE_CHA_DIST)
                              ? 0
                              : ((mode == LF_MODE_MATRIX) ? l_steps[j]
                                                          : l_steps[i]);

                for (int a = 0; a < n_cell_arms; a++) {
                    lf_arm_t arm = cell_arms[a];
                    size_t cap = (arm == LF_ARM_HALF) ? (size_t)(g_cap / 2)
                                                     : (size_t)g_cap;
                    lf_cell_t c = { ne, nl, arm, mode };
                    const char *kind = (mode == LF_MODE_E_ONLY)   ? "e-only" :
                                       (mode == LF_MODE_CHA_DIST) ? "cha-dist" :
                                       (mode == LF_MODE_LLC_ONLY) ? "llc-only" :
                                                                    "matrix";
                    lf_say("\n=== cell %d/%d arm %s (N_E %.2f MiB, N_LLC %.2f MiB, "
                           "cap %lld B/helper) ===\n",
                           cell_i + 1, n_cells, lf_arm_name(arm),
                           (double)ne / 1048576.0, (double)nl / 1048576.0,
                           (long long)cap);
                    if (lf_run_cell(cha, Wmain, n_main, holder, &c, g_socket,
                                    cap, kind) != 0)
                        goto out_join;
                }
                cell_i++;
            }
        }

        if (run_remote_arm && n_remote > 0) {
            lf_say("\n=== remote arm (pressure socket %d, cap %lld B/helper) ===\n",
                   other_pkg, (long long)g_cap);
            for (int i = 0; i < ne_steps; i++) {
                lf_cell_t c = { e_steps[i], 0, LF_ARM_REMOTE, mode };
                lf_say("=== remote cell %d/%d (N_E %.2f MiB) ===\n",
                       i + 1, ne_steps, (double)e_steps[i] / 1048576.0);
                if (lf_run_cell(cha, Wremote, n_remote, holder, &c,
                                other_pkg, (size_t)g_cap, "e-only") != 0)
                    goto out_join;
            }
        } else if (run_remote_arm) {
            fprintf(stderr, "no remote helpers — skipping the remote arm\n");
        }
    }

    /* ---- holder/helper health --------------------------------------------- */
    {
        /* The ramp floors are taken under mutual load (32 spinning cores), so
         * the all-core bin reads ~29-35 ns, above the 26 ns SOLO turbo line.
         * Flag only a genuinely downclocked core (> 44 ns);
         * the per-rep references carry the classification either way. */
        int down = 0;
        lf_say("\n  bracket floors: holder %.0f ns",
               (double)host_tsc_to_ns(holder->floor_ticks));
        if (host_tsc_to_ns(holder->floor_ticks) > 44) down++;
        for (int i = 0; i < n_main; i++)
            if (host_tsc_to_ns(Wmain[i].floor_ticks) > 44) down++;
        lf_say("; %d worker(s) above the 44 ns downclock line\n", down);
        lf_say("  holder refs (last cell): hot %.0f  llc %.0f  cold %.0f ns\n",
               (double)host_tsc_to_ns(holder->hot_ticks),
               (double)host_tsc_to_ns(holder->llc_ticks),
               (double)host_tsc_to_ns(holder->cold_ticks));
        plat_report_kv_int(ctx->rep, "holder_floor_ns",
                           (long long)host_tsc_to_ns(holder->floor_ticks));
    }
    rc = 0;

out_join:
    /* STOP must reach every live worker or the join hangs. The ack-before-
     * exit contract makes the broadcast block until the whole pool is gone. */
    if (holder_started) {
        g_cmd = (int)LF_CMD_STOP;
        __sync_synchronize();
        g_seq_holder++;
        pthread_join(th_holder, NULL);
        holder_started = 0;
    }
    if (n_main_th) {
        g_cmd = (int)LF_CMD_STOP;
        __sync_synchronize();
        g_seq_main++;
        for (int i = 0; i < n_main_th; i++) pthread_join(th_main[i], NULL);
        n_main_th = 0;
    }
    if (n_remote_th) {
        g_cmd = (int)LF_CMD_STOP;
        __sync_synchronize();
        g_seq_remote++;
        for (int i = 0; i < n_remote_th; i++) pthread_join(th_remote[i], NULL);
        n_remote_th = 0;
    }
    if (!g_keep_pf) {
        if (pf_holder >= 0) plat_cpu_prefetch_restore(g_holder_cpu, pf_holder);
        for (int i = 0; i < n_main; i++) plat_cpu_prefetch_restore(main_cpus[i], pf_main[i]);
        for (int i = 0; i < n_remote; i++) plat_cpu_prefetch_restore(remote_cpus[i], pf_remote[i]);
    }
out_free:
    if (cha) plat_cha_close(cha);   /* restores the uncore AND unfreezes PMON */
    if (holder) { free(holder->lat_priv); free(holder->lat_llc); }
    if (Wmain) for (int i = 0; i < n_main; i++) { free(Wmain[i].lat_priv); free(Wmain[i].lat_llc); }
    if (Wremote) for (int i = 0; i < n_remote; i++) { free(Wremote[i].lat_priv); free(Wremote[i].lat_llc); }
    /* Both free paths are safe on zeroed descriptors, so the pair not used
     * by this run is a no-op — the thp buffers must never reach
     * plat_buf_free (their mapping came from numa_alloc_onnode). */
    lf_holder_thp_free(&tbufE); lf_holder_thp_free(&tbufL);
    plat_buf_free(&vbufE); plat_buf_free(&vbufL); plat_buf_free(&hbuf);
    if (bufE) for (int i = 0; i < n_main; i++) plat_buf_free(&bufE[i]);
    if (bufL) for (int i = 0; i < n_main; i++) plat_buf_free(&bufL[i]);
    if (refs) for (int i = 0; i < n_main; i++) plat_buf_free(&refs[i]);
    if (rbufE) for (int i = 0; i < n_remote; i++) plat_buf_free(&rbufE[i]);
    if (rrefs) for (int i = 0; i < n_remote; i++) plat_buf_free(&rrefs[i]);
    free(bufE); free(bufL); free(refs); free(rbufE); free(rrefs);
    free(holder); free(Wmain); free(Wremote);
    free(th_main); free(th_remote);
    free(pf_main); free(pf_remote);
out_ctx:
    return exp_finish(ctx) || rc;
}
