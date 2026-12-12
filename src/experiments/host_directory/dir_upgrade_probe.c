/**
 * File: src/experiments/host_directory/dir_upgrade_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Does a host S1 write to an S0-homed line UPGRADE the home's in-memory
 *   directory (DIR S->A), and does the answer depend on how the S1 share was
 *   built? Follow-up to events 10/11/12 (closed) and the Bucket-5 event-24
 *   discussion: the device owned-shared pair (S0.S1_S.CXL_R) fired ~0
 *   dir_update, explained as "DIR was already A after the S1-keeper-first
 *   construction (I->A on the keeper's E install), and A->A needs no write;
 *   socket-1-internal ownership reshuffles are invisible to the home".
 *   This probe builds the state that model says MUST differ: an S1 share
 *   installed as genuinely SHARED (DIR=S), then watches the upgrade.
 *
 *   Arms (bucket of N lines on ONE S0-home CHA; counters frozen during
 *   construction, open only around the probed ops; WORK-IDLE, 4 passes):
 *     new_W : S0 reads (E local, DIR=I) -> S1A reads (snoop-forward, S+S,
 *             DIR I->S) -> S1B reads (third sharer) -> S0 host_evict_self
 *             (SILENT drop: SF/DIR not notified) -> [count] S1A writes.
 *             Predict: the S1 socket state is shared -> the upgrade MUST
 *             visit the S0 home: dir_update ~= 1/op (S->A), dir_lookup
 *             fires at S0, write latency = cross-socket upgrade class.
 *     old_W : S1A reads FIRST (E, DIR I->A in construction) -> S1B reads
 *             -> [count] S1A writes. Predict: socket-1 state is exclusive
 *             -> local upgrade, home not involved: dir_update ~= 0, action
 *             (snoops) at the S1 CHA, write latency < new_W.
 *     ctor  : S0 reads -> [count] S1A first reads. Counts the I->S DIR
 *             write itself (~1/op) AND proves the per-rep DIR reset works
 *             (a failed reset would decay this to 0 after rep 1).
 *   Reset per rep: S1A dirties every line (the timed write / a plain write)
 *   then CLFLUSHes it — the dirty writeback rewrites the DRAM ECC line, and
 *   the DIR bits ride that write back to I (events 10/11/12 identity).
 *
 *   Both sockets' CHA[bucket-index] are read (PA->CHA hash is socket-
 *   symmetric), so the s0/s1 columns show WHERE the coherence action ran.
 *   All workers plat_cpu_pin_and_ramp (holder-downclock trap; see the note
 *   in worker_fn -- this probe pins FOUR cpus and was the headline victim
 *   of the old 2-entry freqpin table, so its numbers move after this fix).
 *
 *   Usage:
 *     sudo bin/dir_upgrade_probe [--node N] [--pages N] [--lines N]
 *          [--reps N] [--passes N] [--thrash-mb N]
 *          [--cpu-main N] [--cpu-s0 N] [--cpu-s1a N] [--cpu-s1b N]
 *     defaults: node=0 pages=8 lines=8 reps=40 passes=4 thrash-mb=96
 *               cpu-main=4 cpu-s0=2 cpu-s1a=32 cpu-s1b=34
 */

#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "platform/plat_log.h"

#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define LINES_PAGE  (PAGE_SIZE / LINE_SIZE)
#define MAX_SOCKETS PLAT_CHA_SOCKETS
#define NUM_SLOTS   PLAT_CHA_SLOTS
#define HAMMER_K    64
#define MAX_LINES   32
#define MAX_PASSES  8

/* Slot indices of the experiment event table (EXP_EVTS, below). */
enum { SLOT_DIRUPD = 0, SLOT_DLK_NOSNP, SLOT_HITME_LK, SLOT_HITME_UPD };
#define UM_DIR_UPDATE_ANY 0x03   /* HA|TOR (cacheline_state_latency.c:640) */

/* One plat_cha handle owns the CHA PMON for this process. The hand-rolled
 * g_fd / g_cha_active / program_socket_slots / snap / delta_set block is gone;
 * plat_cha_delta() also adds the 48-bit mask + clamp this file never had, so a
 * glitched read-back can no longer land a 1e16 spike in a per-CHA figure. */
static plat_cha_t *g_cha = NULL;
static int g_nsock = 0;

/* PA->CHA hammer: needs an IA-filtered TOR_INSERTS slot. Slots 0 and 1 both
 * carry it so the slot-0 read-back still identifies an active slice while the
 * hammer reads slot 1 (the caller's @slot). */
static const plat_cha_evt_t HAMMER_EVTS[2] = {
    { "tor_ins", CHA_EV_TOR_INSERTS, TOR_UMASK_IA, TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "tor_ins", CHA_EV_TOR_INSERTS, TOR_UMASK_IA, TOR_XTRA_IA << TOR_XTRA_SHIFT },
};

/* The experiment slots, both sockets. HITME_UPDATE is counted because "the
 * upgrade records precise state in the HitMe directory-cache, not the in-memory
 * DIR" is the live alternative to "install writes A" -- even though 0x60/0x61
 * read 0 on this part, so a 0 here means "dead counter", not "did not happen". */
static const plat_cha_evt_t EXP_EVTS[NUM_SLOTS] = {
    { "dir_upd",   CHA_EV_DIR_UPDATE,   UM_DIR_UPDATE_ANY,   0 },
    { "dlk_nosnp", CHA_EV_DIR_LOOKUP,   0x02 /* nosnp */,    0 },
    { "hitme_lk",  CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "hitme_upd", CHA_EV_HITME_UPDATE, UM_HITME_UPD_ANY,    0 },
};

static int line_home_cha_ins(volatile uint64_t *va, int sock, int K, int slot)
{
    plat_cha_snap_t a, b; plat_cha_delta_t d;
    plat_cha_snap(g_cha, &a);
    plat_cha_shutter(g_cha, 0);
    for (int i = 0; i < K; i++) { (void)*va; _mm_clflush((void *)va); _mm_mfence(); }
    plat_cha_shutter(g_cha, 1);
    plat_cha_snap(g_cha, &b);
    plat_cha_delta(&a, &b, &d);
    int best = -1; int64_t bv = 0, sv = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {   /* inactive slices read an exact 0 */
        int64_t v = plat_cha_at(&d, sock, i, slot);
        if (v > bv) { sv = bv; bv = v; best = i; }
        else if (v > sv) { sv = v; }
    }
    if (best < 0 || bv < K / 4 || bv < 2 * sv) return -1;
    return best;
}

/* ------ worker mailbox ------------------------------------------------ */

enum { W_S0 = 0, W_S1A, W_S1B, NWORK };
enum { OP_NONE = 0, OP_LOAD, OP_WRITE_TIMED, OP_WRITE, OP_CLFLUSH, OP_EVICT, OP_EXIT };

/* One-word command mailbox: (ticket<<8) | (who<<4) | op. Packing op+who+ticket
 * into a SINGLE atomic closes the stale-op/new-who race (two separate atomics
 * let a third worker pair an old op with a new who and deref a stale g_line —
 * observed as a NULL-load segfault on the S0 worker). Workers dedupe by ticket. */
static _Atomic uint64_t      g_cmd;
static volatile uint64_t    *g_line;
static _Atomic int           g_seq;       /* completion counter */
static _Atomic int           g_up[NWORK];

static uint64_t *g_wlat;                  /* S1A timed-write ticks */
static _Atomic int g_wn;

typedef struct { int idx, cpu; void *thrash; size_t thrash_bytes; } worker_arg_t;

static void *worker_fn(void *argp)
{
    worker_arg_t *a = argp;
    /* THE holder-downclock trap, and this probe was its headline victim: the old
     * freqpin table held only 2 cpus, so every pin past index 1 was DROPPED with
     * no diagnostic and those workers ran at ~800 MHz -- which slows their snoop
     * RESPONSES to DRAM class, not just their own samples. plat_cpu's table is
     * sized to the host, and pin+ramp is now one call that returns the achieved
     * floor. Anything above ~26 ns means this worker's data is downclocked. */
    uint64_t floor_ticks = plat_cpu_pin_and_ramp(a->cpu);
    if (floor_ticks == 0)
        fprintf(stderr, "[warn] worker %d pin cpu%d failed\n", a->idx, a->cpu);
    else
        fprintf(stderr, "[freq] worker %d cpu%d ramp floor = %lu ns\n",
                a->idx, a->cpu, (unsigned long)host_tsc_to_ns(floor_ticks));
    atomic_store_explicit(&g_up[a->idx], 1, memory_order_release);
    host_op_result_t r;
    uint64_t last_ticket = 0;
    for (;;) {
        uint64_t c = atomic_load_explicit(&g_cmd, memory_order_acquire);
        int op = (int)(c & 0xF), who = (int)((c >> 4) & 0xF);
        uint64_t ticket = c >> 8;
        if (op == OP_EXIT) break;
        if (ticket == last_ticket || who != a->idx) { _mm_pause(); continue; }
        switch (op) {
        case OP_LOAD:        host_load_cacheable(g_line, &r); break;
        case OP_WRITE_TIMED: host_store_cacheable(g_line, 0xD1D1D1D1ull, &r);
                             { int n = atomic_load_explicit(&g_wn, memory_order_relaxed);
                               g_wlat[n] = r.latency_ticks;
                               atomic_store_explicit(&g_wn, n + 1, memory_order_relaxed); }
                             break;
        case OP_WRITE:       host_store_cacheable(g_line, 0xC0C0C0C0ull, &r); break;
        case OP_CLFLUSH:     _mm_clflush((void *)g_line); _mm_mfence(); break;
        case OP_EVICT:       host_evict_self(a->thrash, a->thrash_bytes, &r); break;
        default: break;
        }
        _mm_mfence();
        last_ticket = ticket;
        atomic_fetch_add_explicit(&g_seq, 1, memory_order_release);
    }
    return NULL;
}

static void do_op(int who, int op, volatile uint64_t *line)
{
    static uint64_t ticket = 0;            /* main-thread only */
    int s0 = atomic_load_explicit(&g_seq, memory_order_acquire);
    g_line = line;                          /* published by the release below */
    ticket++;
    atomic_store_explicit(&g_cmd, (ticket << 8) | ((uint64_t)who << 4) | (uint64_t)op,
                          memory_order_release);
    while (atomic_load_explicit(&g_seq, memory_order_acquire) == s0) _mm_pause();
}

/* ------ arm runner ---------------------------------------------------- */

typedef struct {
    const char *name;
    int build_s0_first;   /* new construction: S0 reads before S1 */
    int count_ctor;       /* count the S1A first-read window, not the write */
} arm_cfg_t;

typedef struct {
    double perop[MAX_SOCKETS][NUM_SLOTS];  /* mean of per-pass per-op values  */
    double pmin[MAX_SOCKETS][NUM_SLOTS], pmax[MAX_SOCKETS][NUM_SLOTS];
    double wmed, wp25, wp75;               /* timed-write ns (TSC frame)      */
    int    nops;
} arm_res_t;

static void run_arm(const arm_cfg_t *c, volatile uint64_t **lines, int nv,
                    int home_cha, int reps, int passes, arm_res_t *out)
{
    memset(out, 0, sizeof *out);
    for (int s = 0; s < MAX_SOCKETS; s++)
        for (int e = 0; e < NUM_SLOTS; e++)
            { out->pmin[s][e] = 1e18; out->pmax[s][e] = -1e18; }
    atomic_store(&g_wn, 0);

    for (int p = 0; p < passes; p++) {
        plat_cha_snap_t a, b, ia, ib; plat_cha_delta_t dw, di;
        double open_wall = 0;

        plat_cha_snap(g_cha, &a);
        for (int r = 0; r < reps; r++) {
            /* --- construction, counters FROZEN ------------------------ */
            if (c->build_s0_first) {
                for (int i = 0; i < nv; i++) do_op(W_S0, OP_LOAD, lines[i]);
                if (!c->count_ctor) {
                    for (int i = 0; i < nv; i++) do_op(W_S1A, OP_LOAD, lines[i]);
                    for (int i = 0; i < nv; i++) do_op(W_S1B, OP_LOAD, lines[i]);
                    do_op(W_S0, OP_EVICT, NULL);      /* silent drop of S0 copies */
                }
            } else {
                for (int i = 0; i < nv; i++) do_op(W_S1A, OP_LOAD, lines[i]);
                for (int i = 0; i < nv; i++) do_op(W_S1B, OP_LOAD, lines[i]);
            }
            /* --- probed ops, counters OPEN ---------------------------- */
            uint64_t t0 = host_tsc_begin();
            plat_cha_shutter(g_cha, 0);
            if (c->count_ctor)
                for (int i = 0; i < nv; i++) do_op(W_S1A, OP_LOAD, lines[i]);
            else
                for (int i = 0; i < nv; i++) do_op(W_S1A, OP_WRITE_TIMED, lines[i]);
            plat_cha_shutter(g_cha, 1);
            open_wall += (double)host_tsc_to_ns(host_tsc_end(t0));
            /* --- reset: dirty each line at S1A, then flush ------------ */
            if (c->count_ctor)
                for (int i = 0; i < nv; i++) do_op(W_S1A, OP_WRITE, lines[i]);
            for (int i = 0; i < nv; i++) do_op(W_S1A, OP_CLFLUSH, lines[i]);
        }
        plat_cha_snap(g_cha, &b);
        plat_cha_delta(&a, &b, &dw);

        /* matched IDLE window: shutter open, everyone parked */
        plat_cha_snap(g_cha, &ia);
        uint64_t t0 = host_tsc_begin();
        plat_cha_shutter(g_cha, 0);
        { static volatile uint64_t scratch[8] __attribute__((aligned(64)));
          host_op_result_t r;
          while ((double)host_tsc_to_ns(host_tsc_end(t0)) < open_wall)
              for (int i = 0; i < 64; i++) host_load_cacheable(scratch, &r); }
        plat_cha_shutter(g_cha, 1);
        plat_cha_snap(g_cha, &ib);
        plat_cha_delta(&ia, &ib, &di);

        int ops = reps * nv;
        for (int s = 0; s < g_nsock; s++)
            for (int e = 0; e < NUM_SLOTS; e++) {
                double v = (double)(plat_cha_at(&dw, s, home_cha, e)
                                  - plat_cha_at(&di, s, home_cha, e)) / ops;
                out->perop[s][e] += v / passes;
                if (v < out->pmin[s][e]) out->pmin[s][e] = v;
                if (v > out->pmax[s][e]) out->pmax[s][e] = v;
            }
        out->nops += ops;
    }

    /* timed-write stats over every pass (ctor arm has none) */
    int n = atomic_load(&g_wn);
    if (n > 0) {
        plat_dist_t d; plat_dist_u64(g_wlat, (size_t)n, &d);
        out->wmed = (double)host_tsc_to_ns((uint64_t)d.p50);
        out->wp25 = (double)host_tsc_to_ns((uint64_t)d.p25);
        out->wp75 = (double)host_tsc_to_ns((uint64_t)d.p75);
    } else { out->wmed = out->wp25 = out->wp75 = -1; }
}

/* ------ main ----------------------------------------------------------- */

static void usage(const char *a0)
{
    fprintf(stderr,
        "Usage: sudo %s [--node N] [--pages N] [--lines N] [--reps N]\n"
        "            [--passes N] [--thrash-mb N] [--cpu-main N] [--cpu-s0 N]\n"
        "            [--cpu-s1a N] [--cpu-s1b N]\n"
        "  defaults: node=0 pages=8 lines=8 reps=40 passes=4 thrash-mb=96\n"
        "            cpu-main=4 cpu-s0=2 cpu-s1a=32 cpu-s1b=34\n", a0);
}

int main(int argc, char **argv)
{
    int node = 0, pages = 8, nlines = 8, reps = 40, passes = 4, thrash_mb = 96;
    int cpu_main = 4, cpu_s0 = 2, cpu_s1a = 32, cpu_s1b = 34;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--node")      && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pages")     && i+1 < argc) pages = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lines")     && i+1 < argc) nlines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reps")      && i+1 < argc) reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--passes")    && i+1 < argc) passes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--thrash-mb") && i+1 < argc) thrash_mb = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-main")  && i+1 < argc) cpu_main = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-s0")    && i+1 < argc) cpu_s0 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-s1a")   && i+1 < argc) cpu_s1a = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-s1b")   && i+1 < argc) cpu_s1b = atoi(argv[++i]);
        else { usage(argv[0]); return 2; }
    }
    if (nlines > MAX_LINES) nlines = MAX_LINES;
    if (passes > MAX_PASSES) passes = MAX_PASSES;

    host_timer_calibrate();
    /* cpufreq pin FIRST (it only raises the governor's floor), then the P-state
     * ramp. All FOUR cpus are pinned -- the old FREQPIN_MAX was 2, so cpu_s1a
     * and cpu_s1b were silently left dynamic. plat_cpu_freq_restore_all() at the
     * end is the matching obligation. */
    plat_cpu_freq_pin(cpu_main); plat_cpu_freq_pin(cpu_s0);
    plat_cpu_freq_pin(cpu_s1a);  plat_cpu_freq_pin(cpu_s1b);
    { uint64_t f = plat_cpu_pin_and_ramp(cpu_main);
      if (!f) { perror("pin"); return 1; }
      fprintf(stderr, "[freq] main cpu%d ramp floor = %lu ns\n",
              cpu_main, (unsigned long)host_tsc_to_ns(f)); }
    long long pf_main = plat_cpu_prefetch_disable(cpu_main);
    long long pf_s0   = plat_cpu_prefetch_disable(cpu_s0);
    long long pf_s1a  = plat_cpu_prefetch_disable(cpu_s1a);
    long long pf_s1b  = plat_cpu_prefetch_disable(cpu_s1b);

    if (plat_cpu_first_of_pkg(1) < 0) { fprintf(stderr, "need 2 sockets\n"); return 1; }
    g_cha = plat_cha_open(MAX_SOCKETS);
    if (!g_cha) { fprintf(stderr, "open msr cpu%d failed\n", cpu_main); return 1; }
    g_nsock = MAX_SOCKETS;

    /* buffers: candidate lines on the home node; S0 thrash for evict_self */
    size_t bytes = (size_t)pages * PAGE_SIZE;
    plat_buf_t candbuf;
    if (plat_buf_alloc(&candbuf, bytes, node, PLAT_PAGE_4K) != 0) {
        fprintf(stderr, "alloc failed\n"); return 1; }
    char *buf = (char *)candbuf.base;
    /* The thrash buffer stays on the plain numa_alloc path: it is neither
     * madvise'd nor mlock'd here, so plat_buf_alloc is not a 1:1 replacement.
     * See README.md "Known blind spots". */
    size_t tb = (size_t)thrash_mb << 20;
    void *thrash = numa_alloc_onnode(tb, node);
    if (!thrash) { fprintf(stderr, "alloc failed\n"); return 1; }
    memset(buf, 0xA5, bytes);
    memset(thrash, 1, tb);
    int ncand = pages * (int)LINES_PAGE;
    volatile uint64_t **cand = malloc((size_t)ncand * sizeof *cand);
    int *cand_cha = malloc((size_t)ncand * sizeof *cand_cha);
    for (int i = 0; i < ncand; i++)
        cand[i] = (volatile uint64_t *)(buf + (size_t)i * LINE_SIZE);
    g_wlat = malloc((size_t)reps * nlines * passes * sizeof *g_wlat + 64);

    printf("[dir_upgrade] node=%d main=cpu%d S0ctor=cpu%d S1A=cpu%d S1B=cpu%d "
           "lines=%d reps=%d passes=%d thrash=%dMiB\n",
           node, cpu_main, cpu_s0, cpu_s1a, cpu_s1b, nlines, reps, passes, thrash_mb);

    /* phase 1: PA->CHA hammer. TOR_INSERTS.IA needs its xtra filter in
     * umask_ext (pre-shifted by TOR_XTRA_SHIFT) or the event counts nothing. */
    plat_cha_program(g_cha, HAMMER_EVTS, 2);
    int per_cha[PLAT_CHA_MAX]; memset(per_cha, 0, sizeof per_cha);
    for (int i = 0; i < ncand; i++) {
        cand_cha[i] = line_home_cha_ins(cand[i], node, HAMMER_K, 1);
        if (cand_cha[i] >= 0) per_cha[cand_cha[i]]++;
    }
    int home_cha = -1, bv = -1;
    for (int c = 0; c < PLAT_CHA_MAX; c++)
        if (per_cha[c] > bv) { bv = per_cha[c]; home_cha = c; }
    if (bv < nlines) { fprintf(stderr, "top CHA has %d < %d lines\n", bv, nlines); return 1; }
    volatile uint64_t *lines[MAX_LINES]; int nv = 0;
    for (int i = 0; i < ncand && nv < nlines; i++)
        if (cand_cha[i] == home_cha) lines[nv++] = cand[i];
    printf("[dir_upgrade] home_cha=%d (%d candidates)\n", home_cha, bv);

    /* phase 2: experiment slots on BOTH sockets (the PA->CHA hash is socket-
     * symmetric, so the s0/s1 columns show WHERE the coherence action ran). */
    plat_cha_program(g_cha, EXP_EVTS, NUM_SLOTS);
    plat_cha_shutter(g_cha, 1);

    /* workers */
    pthread_t th[NWORK];
    worker_arg_t wa[NWORK] = {
        [W_S0]  = { W_S0,  cpu_s0,  thrash, tb },
        [W_S1A] = { W_S1A, cpu_s1a, NULL, 0 },
        [W_S1B] = { W_S1B, cpu_s1b, NULL, 0 },
    };
    atomic_store(&g_cmd, 0); atomic_store(&g_seq, 0);
    for (int w = 0; w < NWORK; w++) {
        atomic_store(&g_up[w], 0);
        if (pthread_create(&th[w], NULL, worker_fn, &wa[w]) != 0) {
            fprintf(stderr, "pthread_create %d failed\n", w); return 1;
        }
    }
    for (int w = 0; w < NWORK; w++)
        while (!atomic_load_explicit(&g_up[w], memory_order_acquire)) _mm_pause();

    const arm_cfg_t arms[] = {
        { "ctor  (count S1A 1st read; expect dir_update~1 = I->S)", 1, 1 },
        { "new_W (S0rd,S1A,S1B,S0-evict; expect dir_update~1 = S->A @S0)", 1, 0 },
        { "old_W (S1A-first,S1B; expect dir_update~0, S1-local)", 0, 0 },
    };
    printf("\n%-8s %-4s %8s %9s %9s %9s   %s\n", "arm", "sock",
           "dir_upd", "dlk_nosnp", "hitme_lk", "hitme_upd", "writer ns med[p25,p75]");
    arm_res_t res[3];
    for (int a = 0; a < 3; a++) {
        run_arm(&arms[a], lines, nv, home_cha, reps, passes, &res[a]);
        for (int s = 0; s < g_nsock; s++)
            printf("%-8.8s S%-3d %8.3f %9.3f %9.3f %9.3f   %s%.1f [%.1f,%.1f]\n",
                   arms[a].name, s,
                   res[a].perop[s][SLOT_DIRUPD], res[a].perop[s][SLOT_DLK_NOSNP],
                   res[a].perop[s][SLOT_HITME_LK], res[a].perop[s][SLOT_HITME_UPD],
                   s == 0 ? "" : "", res[a].wmed, res[a].wp25, res[a].wp75);
        printf("         (dir_upd per-pass range S%d: [%.3f, %.3f])\n",
               node, res[a].pmin[node][SLOT_DIRUPD], res[a].pmax[node][SLOT_DIRUPD]);
        fflush(stdout);
    }

    /* teardown: OP_EXIT is checked before the who/ticket match — broadcast */
    atomic_store_explicit(&g_cmd, (0xFFFFull << 8) | OP_EXIT, memory_order_release);
    for (int w = 0; w < NWORK; w++) pthread_join(th[w], NULL);
    /* plat_cha_close() re-opens the shutter and closes the fds; leaving the
     * global freeze bit set would zero every uncore counter on the box for
     * every later tool. */
    plat_cha_close(g_cha); g_cha = NULL;
    plat_cpu_prefetch_restore(cpu_main, pf_main); plat_cpu_prefetch_restore(cpu_s0, pf_s0);
    plat_cpu_prefetch_restore(cpu_s1a, pf_s1a);  plat_cpu_prefetch_restore(cpu_s1b, pf_s1b);
    plat_cpu_freq_restore_all();
    plat_buf_free(&candbuf);
    return 0;
}
