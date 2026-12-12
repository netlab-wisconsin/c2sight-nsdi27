/**
 * File: src/experiments/cxl_corner_pmon_refresh/main.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md
 *   Execution sheet: doc/specs/2026-09-08-cxl-corner-pmon-refresh-plan.zh.md
 *   Results: python/experiments/cxl_corner_pmon_refresh/
 *
 *   `bin/cxl_corner_refresh_probe` -- the demand and flush campaign of that
 *   spec. It is a NEW binary rather than a mode of cacheline_state_latency on
 *   purpose: ds section 8 requires checking the dirty work in that directory
 *   first, and main.c / device_arm.c / csl_internal.h were being edited by a
 *   second session in this tree on the morning of 2026-09-08. This program
 *   links the same L0/L1/L2 sources plus imc_pa_mapping's classifier and
 *   cha_imc_bottleneck's PA->box model, and touches none of their files.
 *
 *   THE ARM IS THE UNIT, AND EVERY ARM REBUILDS. One pair is
 *   idle_before / work / idle_after; all three construct the same start state
 *   with the counters OFF, and the two idle arms simply skip the target
 *   operation. Both snapshots are read with the shutters CLOSED. A zero
 *   tail measures `op`; a nonzero tail measures `total` on its own rebuild.
 *   No full PMON read is allowed inside the interval.
 *
 *   PHASE Z IS NOT HERE. --device-bias exists only to REFUSE, so a future
 *   reader can see that the omission is deliberate. Setting d2h_bypass with no
 *   software bias management is a known host-crash condition on this rig
 *   (CLAUDE.md, ds section 4.2), and the user's constraint is that it comes
 *   after all other rig work, from a boot that excludes the HDM from System
 *   RAM. The manifest records device_bias_status=deferred_or_skipped.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>

#include "exp.h"
#include "ccr_dev.h"
#include "ccr_plan.h"
#include "ccr_pmon.h"
#include "ccr_pool.h"
#include "ccr_state.h"
#include "ccr_stat.h"
#include "coherence/line_state.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "../imc_pa_mapping/ipm_class.h"

/* ------------------------------------------------------------------ opts -- */

static const char *g_bdf        = "0000:bd:00.1";
static const char *g_phase      = "A";
static const char *g_cells      = "";
static const char *g_passes     = "mem,dir,sf,tor_ins,tor_prq,tor_rrq,hitme";
static const char *g_map_in     = "log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt";
static const char *g_op_ns_file = "";
static const char *g_read_actor = "tasks";
static int    g_blocks    = CCR_BLOCKS_BASE;
static int    g_pairs     = CCR_PAIRS_PER_BLOCK;
static int    g_batch     = 1;
static int    g_hammer_k  = 4000;
static int    g_class_ops = 4000;
static int    g_settle_us = 200;
static int    g_tail_us   = 16;
static long long g_op_ns  = 0;          /* 0 = calibrate in phase A */
static long long g_arena_mb = 32;
static int    g_pool_cha  = 15;
static int    g_pool_box  = -1;
static double g_epsilon   = CCR_EPSILON_DEFAULT;
static long long g_seed   = 20260908;
static int    g_device_bias = 0;
static int    g_cpu_s0_keeper = 2, g_cpu_s0_cosharer = 6, g_cpu_s0_op = 4;
static int    g_cpu_s1_keeper = 34, g_cpu_s1_cosharer = 38, g_cpu_s1_op = 36;
static int    g_no_flush_phase = 0;
static const char *g_m_construct = "dram";   /* dram | fwd  */
static const char *g_i_construct = "plain";  /* plain | read | write */

static const plat_opt_t OPTS[] = {
    { "bdf",         PLAT_OPT_STR,  &g_bdf,        "device BDF" },
    { "phase",       PLAT_OPT_STR,  &g_phase,      "A|B|C|D|E|F (which cells to run)" },
    { "cells",       PLAT_OPT_STR,  &g_cells,      "explicit cell id list, overrides --phase" },
    { "passes",      PLAT_OPT_STR,  &g_passes,     "comma list: mem,dir,sf,tor_ins,tor_prq,tor_rrq,hitme" },
    { "read-actor", PLAT_OPT_STR, &g_read_actor, "tasks | walk (one prepared serial read task)" },
    { "map-in",      PLAT_OPT_STR,  &g_map_in,     "measured PA->CHA slice map" },
    { "blocks",      PLAT_OPT_INT,  &g_blocks,     "independent blocks per cell (ds: 5, extend to 10)" },
    { "pairs",       PLAT_OPT_INT,  &g_pairs,      "paired samples per block per pass (ds: 30)" },
    { "batch",       PLAT_OPT_INT,  &g_batch,      "16-line sub-windows accumulated per arm (1/4/16)" },
    { "hammer-k",    PLAT_OPT_INT,  &g_hammer_k,   "CHA probe iterations" },
    { "class-ops",   PLAT_OPT_INT,  &g_class_ops,  "iMC classifier ops per window" },
    { "settle-us",   PLAT_OPT_INT,  &g_settle_us,  "drain between construction and window" },
    { "tail-us",     PLAT_OPT_INT,  &g_tail_us,    "drain us: 0 measures op, nonzero measures total (independent runs)" },
    { "op-ns",       PLAT_OPT_U64,  &g_op_ns,      "one frozen op-segment length for every opcode; 0 = use --op-ns-file" },
    { "op-ns-file",  PLAT_OPT_STR,  &g_op_ns_file, "phase A WRITES the per-opcode window lengths here; later phases READ them" },
    { "arena-mb",    PLAT_OPT_U64,  &g_arena_mb,   "per-home arena size in MiB" },
    { "pool-cha",    PLAT_OPT_INT,  &g_pool_cha,   "home CHA every pool line must hash to (-1 = any)" },
    { "pool-box",    PLAT_OPT_INT,  &g_pool_box,   "target iMC box slot (-1 = the seed's)" },
    { "epsilon",     PLAT_OPT_DBL,  &g_epsilon,    "pre-registered resolution target, count/op" },
    { "seed",        PLAT_OPT_U64,  &g_seed,       "order/permutation seed" },
    { "cpu-s0-keeper",   PLAT_OPT_INT, &g_cpu_s0_keeper,   "S0 keeper core" },
    { "cpu-s0-cosharer", PLAT_OPT_INT, &g_cpu_s0_cosharer, "S0 co-sharer core" },
    { "cpu-s0-op",       PLAT_OPT_INT, &g_cpu_s0_op,       "S0 control core" },
    { "cpu-s1-keeper",   PLAT_OPT_INT, &g_cpu_s1_keeper,   "S1 keeper core" },
    { "cpu-s1-cosharer", PLAT_OPT_INT, &g_cpu_s1_cosharer, "S1 co-sharer core" },
    { "cpu-s1-op",       PLAT_OPT_INT, &g_cpu_s1_op,       "S1 control core" },
    { "no-flush-phase",  PLAT_OPT_FLAG,&g_no_flush_phase,  "skip phase F even when --phase F" },
    { "m-construct", PLAT_OPT_STR,  &g_m_construct,"dram (main matrix) | fwd (phase E control)" },
    { "i-construct", PLAT_OPT_STR,  &g_i_construct,"plain (main matrix) | read | write (phase E)" },
    { "device-bias", PLAT_OPT_FLAG, &g_device_bias,"REFUSED: phase Z is not implemented here" },
    { NULL, 0, NULL, NULL }
};

/* ------------------------------------------------------------------ util -- */

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void spin_ns(uint64_t ns)
{
    uint64_t t0 = mono_ns();
    while (mono_ns() - t0 < ns) { __builtin_ia32_pause(); }
}

static uint64_t rnd(uint64_t *s)
{
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15ull;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1Dull;
}

static FILE *open_csv(const char *dir, const char *name, const char *header)
{
    if (!dir) return NULL;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); return NULL; }
    fprintf(f, "%s\n", header);
    return f;
}

/* ---------------------------------------------------------------- schema -- */

#define H_MATRIX "schema_version,cell_id,phase,corner,home,holder,state,opcode," \
                 "construction_id,pool_id,block,order_idx,seed"
#define H_POOLS  "schema_version,pool_id,line_id,va,pa,home_socket,numa_node," \
                 "page_bytes,window_id,cha_req,cha_home,cha_holder,set_id," \
                 "imc_box,m2m_box,mapping_epoch,cha_map_sha,imc_model_sha," \
                 "cha_verified,imc_verified,purity,gate_flags"
#define H_WIN    "schema_version,cell_id,block,pair_id,batch_id,pass_id,arm," \
                 "segment,pool_id,construction_id,socket,pmu,box,event," \
                 "event_config,raw_count,window_ns,n_planned,n_completed," \
                 "n_validated,time_enabled_ns,time_running_ns,available,io_ok," \
                 "gate_flags"
#define H_LAT    "schema_version,cell_id,block,sample_id,pool_id,line_id,pa," \
                 "construction_id,frame,read_ns,write_aw_b_ns,barrier_ns," \
                 "fenced_ns,completion_ok,data_ok,gate_flags"
#define H_FLUSH  "schema_version,cell_id,phase,home,flush_op,flush_hint," \
                 "requested_state,seed_hint,state_observed,resident_lines," \
                 "evicted_lines,pool_id,bias_mode,seed_target_hdm," \
                 "flush_target_hdm,d2h_bypass,block,flush_done_ns," \
                 "empty_floor_ns,cleanup_ok,gate_flags"

/* --------------------------------------------------------------- context -- */

typedef struct {
    exp_ctx_t   *ctx;
    tgen_handle_t tg;
    int          have_tg;
    plat_cha_t  *cha;
    ccr_pmon_t  *pm;
    plat_addr_map_t map;
    ccr_pool_t   pool[2];       /* [ccr_home_t] */
    int          pool_ok[2];
    FILE        *f_matrix, *f_pools, *f_win, *f_lat, *f_flush, *f_boundary, *f_tasks;
    int diagnostic_block, diagnostic_pair;
    ccr_pass_t diagnostic_pass;
    uint64_t last_operation_ns;
    int active_state_bad;
    int state_bad[CCR_N_DEMAND];
    char         construction_id[64];
    uint64_t     op_ns[CCR_OP_N];
    unsigned     run_gates;
    long long    msr_1a4[2];
} run_t;

static run_t R;

/*
 * The IDLE arm's spin, and it is NOT a quiet one on purpose.
 *
 * A WORK arm spends its whole window inside tgen_run_*'s MMIO poll loop, which
 * issues real uncore reads through the BAR. A _mm_pause spin issues none, so a
 * quiet idle arm under-estimates the background by exactly the instrument's own
 * traffic -- the known limitation behind cacheline_latency's `--pmon-idle
 * matched` note, where duration-matching helps the RRQ/PRQ columns and can make
 * the core-side column worse. Polling the same DEVICE_READY register for the
 * same wall time makes the two arms alike in KIND as well as in length.
 *
 * It does not make them identical: the WORK arm also writes the task registers
 * and the device answers on the coherence path. What is subtracted is the poll
 * loop, not the transaction.
 */
static void idle_like_work(uint64_t ns)
{
    uint64_t t0 = mono_ns();
    if (!R.have_tg) { spin_ns(ns); return; }
    /* A final BAR read can overshoot a short window by an entire round trip.
     * Reserve a common 2 us deadline guard for both arms; keep the bulk of
     * the padding as MMIO, and finish without another transaction. */
    const uint64_t guard_ns = 2000;
    while (ns > guard_ns && mono_ns() - t0 < ns - guard_ns)
        tgen_check_ready(&R.tg);
    while (mono_ns() - t0 < ns) __builtin_ia32_pause();
}

/* The frozen per-opcode op-segment length (ds section 4: "phase A picks a
 * common IDLE length per opcode from sacrificial samples and FREEZES it before
 * the main measurement"). Each phase is its own process, so the freeze has to
 * survive on disk or phase B silently falls back to the compiled-in default
 * and every G_WINDOW_NULL fails. */
static int op_ns_load(const char *path)
{
    if (!path || !path[0]) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char name[64];
    unsigned long long ns;
    int n = 0;
    while (fscanf(f, "%63s %llu", name, &ns) == 2) {
        ccr_op_t o;
        if (ccr_op_parse(name, &o) != 0) {
            /* A name this build does not know means the file and the binary
             * disagree about the opcode set. SKIPPING it would leave the
             * unnamed opcode on the compiled-in default and report success. */
            fprintf(stderr, "op-ns-file %s: unknown opcode '%s'\n", path, name);
            fclose(f);
            return -1;
        }
        R.op_ns[o] = (uint64_t)ns;
        n++;
    }
    fclose(f);
    return n == CCR_OP_N ? 0 : -1;
}

static int op_ns_save(const char *path)
{
    if (!path || !path[0]) return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    for (int o = 0; o < CCR_OP_N; o++)
        fprintf(f, "%s %" PRIu64 "\n", ccr_op_name((ccr_op_t)o), R.op_ns[o]);
    fclose(f);
    return 0;
}


/* Which sockets the cell touches. */
static int sock_of_home(ccr_home_t h)   { return h == CCR_HOME_LS ? 1 : 0; }
static int sock_of_holder(ccr_holder_t h)
{
    return h == CCR_HOLD_LS ? 1 : h == CCR_HOLD_RS ? 0 : 0;
}

static void state_cfg_for(const ccr_cell_t *c, ccr_state_cfg_t *sc)
{
    int hold = sock_of_holder(c->holder);
    int home = sock_of_home(c->home);
    memset(sc, 0, sizeof(*sc));
    sc->state        = c->state;
    sc->keeper_cpu   = hold ? g_cpu_s1_keeper   : g_cpu_s0_keeper;
    sc->cosharer_cpu = hold ? g_cpu_s1_cosharer : g_cpu_s0_cosharer;
    sc->home_cpu     = home ? g_cpu_s1_keeper   : g_cpu_s0_keeper;
    /* The frozen corner names put the I constructor on S0 for both homes. */
    sc->ctor_cpu     = g_cpu_s0_keeper;
    sc->m_mode       = strcmp(g_m_construct, "fwd") == 0 ? LS_M_FWD : LS_M_DRAM;
    sc->i_mode       = strcmp(g_i_construct, "write") == 0 ? LS_I_WRITE
                     : strcmp(g_i_construct, "read")  == 0 ? LS_I_READ
                     : LS_I_PLAIN;
}

/* ------------------------------------------------------ the counted window -- */

/* Accumulator across the `batch` sub-windows of one arm. Counter differences
 * are summed; every sub-window opens and closes the counters on its own, so
 * the construction between them can never be inside the count. */
typedef struct {
    int64_t  imc[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS][CCR_SEG_N];
    int64_t  m2m[2][PLAT_IMC_MAX_BOX][CCR_M2M_EVTS][CCR_SEG_N];
    int64_t  cha[2][PLAT_CHA_MAX][CCR_MAX_EVT][CCR_SEG_N];
    uint8_t  imc_ok[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS];
    uint8_t  m2m_ok[2][PLAT_IMC_MAX_BOX][CCR_M2M_EVTS];
    uint64_t en_ns[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS];
    uint64_t run_ns[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS];
    uint64_t ns[2][CCR_SEG_N];
    int boundary_bad[2];
    uint64_t n_completed;
    uint64_t n_validated;
    int      io_ok;
} acc_t;

static void acc_init(acc_t *a)
{
    memset(a, 0, sizeof(*a));
    for (int s = 0; s < 2; s++)
        for (int b = 0; b < PLAT_IMC_MAX_BOX; b++) {
            for (int e = 0; e < CCR_IMC_EVTS; e++) a->imc_ok[s][b][e] = 1;
            for (int e = 0; e < CCR_M2M_EVTS; e++) a->m2m_ok[s][b][e] = 1;
        }
    a->io_ok = 1;
}

static void acc_take(acc_t *a, const ccr_snap_t *p, const ccr_snap_t *q,
                     ccr_seg_t seg)
{
    for (int s = 0; s < ccr_pmon_nsock(R.pm); s++) {
        int nb = ccr_pmon_imc_nbox(R.pm, s);
        for (int b = 0; b < nb; b++)
            for (int e = 0; e < CCR_IMC_EVTS; e++) {
                int64_t d = 0; uint64_t en = 0, rn = 0;
                if (ccr_win_imc(p, q, s, b, e, &d, &en, &rn)) {
                    a->imc[s][b][e][seg] += d;
                    a->en_ns[s][b][e]    += en;
                    a->run_ns[s][b][e]   += rn;
                } else {
                    a->imc_ok[s][b][e] = 0;
                }
            }
        int mb = ccr_pmon_m2m_nbox(R.pm, s);
        for (int b = 0; b < mb; b++)
            for (int e = 0; e < CCR_M2M_EVTS; e++) {
                int64_t d = 0;
                if (ccr_win_m2m(p, q, s, b, e, &d, NULL, NULL))
                    a->m2m[s][b][e][seg] += d;
                else
                    a->m2m_ok[s][b][e] = 0;
            }
    }
    /* ONE difference for the whole CHA array, not one per (cha, slot). */
    int nev = ccr_pmon_cha_nevt(R.pm);
    if (nev > 0) {
        plat_cha_delta_t d;
        ccr_win_cha_all(R.pm, p, q, &d);
        for (int s = 0; s < ccr_pmon_nsock(R.pm); s++)
            for (int c = 0; c < PLAT_CHA_MAX; c++)
                for (int e = 0; e < nev; e++)
                    a->cha[s][c][e][seg] += plat_cha_at(&d, s, c, e);
    }
}

/* One arm: OFF -> construct -> settle -> baseline -> ON -> operations and
 * optional drain -> OFF -> snapshot. There is exactly ONE measured segment;
 * per-event perf times belong to it, never to multiple synthetic segments. */
static int run_arm(const ccr_cell_t *cell, const ccr_pool_t *pool,
                   ccr_arm_t arm, acc_t *acc, uint64_t *lat_ns,
                   int *lat_ok, int extra_prepare)
{
    volatile uint64_t *w[CCR_POOL_LINES];
    uint64_t mval[CCR_POOL_LINES];
    ccr_state_cfg_t sc;
    state_cfg_for(cell, &sc);

    int n = ccr_pool_lines(pool, w, CCR_POOL_LINES);
    if (n <= 0) return -1;
    for (int i = 0; i < n; i++) mval[i] = 0xD1000000ull + (uint64_t)i;

    int is_work = (arm == CCR_ARM_WORK);
    int is_null = strncmp(cell->cell_id, "NULL", 4) == 0;
    int short_read = !strcmp(g_read_actor, "walk") && !ccr_op_is_write(cell->op);
    ccr_seg_t segment = g_tail_us ? CCR_SEG_TOTAL : CCR_SEG_OP;
    uint64_t op_target = R.op_ns[cell->op];

    for (int b = 0; b < g_batch; b++) {
        ccr_pmon_enable(R.pm, 0);

        /* The null_b arm deliberately does FOUR times the preparation, all of
         * it outside the count. If preparation leaked into the window this
         * arm would read four times the null_a arm. */
        int reps = extra_prepare ? 4 : 1;
        for (int r = 0; r < reps; r++)
            if (ccr_state_build(&sc, w, mval, n) != 0) return -1;
        ls_settle_us((unsigned)g_settle_us);

        /* Back to the control core: the measured operation is the DEVICE's,
         * and a control thread sitting on the keeper would add its own
         * traffic to the very slice under test. */
        plat_cpu_pin(g_cpu_s1_op);

        tgen_status_t task_status = TGEN_STATUS_INVALID;
        uint32_t task_cycles = 0;
        int task_rc = -1;
        if (short_read) {
            int real = is_work && !is_null;
            tgen_config_t cfg = {
                .address = real ? pool->walk.base : 0,
                .times = (uint32_t)n,
                .cache_hint = real ? ccr_dev_hint(cell->op) : TGEN_HINT_EXT_BARRIER,
                .is_write = !real,
            };
            if (real) {
                if (pool->walk.m != 4 || n != CCR_POOL_LINES) return -1;
                cfg.walk.en = 1;
                cfg.walk.m = pool->walk.m;
                cfg.walk.base = pool->walk.base;
                for (int j = 0; j < pool->walk.m; j++) cfg.walk.basis[j] = pool->walk.basis[j];
            }
            if (tgen_set_mode(&R.tg, TGEN_MODE_SERIALIZE) || tgen_prepare(&R.tg, &cfg))
                return -1;
        }
        ccr_snap_t s0, s1;
        uint64_t snap0_start = mono_ns();
        if (ccr_pmon_snap(R.pm, &s0) != 0) return -1;
        uint64_t snap0_ns = mono_ns() - snap0_start;
        struct rusage ru0, ru1;
        getrusage(RUSAGE_THREAD, &ru0);
        ccr_pmon_enable(R.pm, 1);
        uint64_t t0 = mono_ns();

        if (short_read) {
            task_rc = tgen_run_prepared_timed(&R.tg, &task_status, &task_cycles);
            if (task_rc || task_status != TGEN_STATUS_SUCCESS) acc->io_ok = 0;
        } else if (is_work && !is_null) {
            for (int i = 0; i < n; i++) {
                ccr_dev_res_t d;
                int rc = ccr_dev_op(R.have_tg ? &R.tg : NULL, cell->op,
                                    pool->line[i].pa, 0,
                                    0xDA7A0000ull + (uint64_t)i, &d);
                if (lat_ns) lat_ns[i] = d.ns;
                if (lat_ok) lat_ok[i] = d.completed;
                if (rc == 0 && d.completed) acc->n_completed++;
                else acc->io_ok = 0;
            }
        } else {
            /* A fenced write invokes TWO tasks; a read invokes ONE. */
            int tasks = ccr_op_is_write(cell->op) ? 2 : 1;
            for (int i = 0; i < n * tasks; i++) {
                ccr_dev_res_t d;
                if (ccr_dev_barrier(R.have_tg ? &R.tg : NULL, &d) != 0)
                    acc->io_ok = 0;
            }
            if (is_work && is_null) acc->n_completed += (uint64_t)n;
        }
        /* Both arms use the same padding and the calibration excludes PMON
         * snapshots. Do not pad IDLE with snapshot costs paid only by WORK. */
        uint64_t so_far = mono_ns() - t0;
        if (so_far < op_target) idle_like_work(op_target - so_far);
        uint64_t op_end = mono_ns();
        R.last_operation_ns = op_end - t0;
        if (g_tail_us) spin_ns((uint64_t)g_tail_us * 1000ull);
        uint64_t tail_end = mono_ns();
        ccr_pmon_enable(R.pm, 0);
        getrusage(RUSAGE_THREAD, &ru1);
        uint64_t snap1_start = mono_ns();
        if (ccr_pmon_snap(R.pm, &s1) != 0) return -1;
        uint64_t snap1_ns = mono_ns() - snap1_start;
        ccr_boundary_t bd;
        ccr_pmon_boundary(R.pm, &bd);
        acc_take(acc, &s0, &s1, segment);
        for (int sock = 0; sock < ccr_pmon_nsock(R.pm); sock++) {
            uint64_t ns = bd.close_ns[sock] - bd.open_ns[sock];
            acc->ns[sock][segment] += ns;
            if (!bd.ok[sock] || !ns ||
                (bd.open_span_ns[sock] + bd.close_span_ns[sock]) / 2 > ns / 20)
                acc->boundary_bad[sock] = 1;
            if (R.f_boundary)
                fprintf(R.f_boundary,
                    "%d,%s,%d,%d,%d,%s,%s,%s,S%d,%" PRIu64 ",%" PRIu64
                    ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                    ",%" PRIu64 ",%" PRIu64 ",%ld,%ld,%ld,%ld\n",
                    CCR_SCHEMA_VERSION, cell->cell_id, R.diagnostic_block,
                    R.diagnostic_pair, b, ccr_pass_name(R.diagnostic_pass),
                    ccr_arm_name(arm), ccr_seg_name(segment), sock,
                    bd.open_ns[sock], bd.close_ns[sock],
                    bd.open_span_ns[sock], bd.close_span_ns[sock],
                    op_end - t0, tail_end - op_end, snap0_ns, snap1_ns,
                    ru1.ru_minflt - ru0.ru_minflt, ru1.ru_majflt - ru0.ru_majflt,
                    ru1.ru_nvcsw - ru0.ru_nvcsw, ru1.ru_nivcsw - ru0.ru_nivcsw);
        }

        if (short_read) {
            uint32_t issued = 0, responses = 0;
            tgen_walk_rb_t rb = {0};
            int real = is_work && !is_null;
            int counts_ok = tgen_task_counts(&R.tg, &issued, &responses) == 0;
            int walk_ok = !real || (tgen_walk_readback(&R.tg, 1, &rb) == 0 &&
                rb.en && rb.m == 4 && !rb.gray && rb.mode == TGEN_WALK_ISSUE &&
                rb.cnt == (uint32_t)n &&
                rb.addr_rb == plat_walk_addr(&pool->walk, (uint32_t)n - 1, 0) &&
                rb.acc == plat_walk_acc(&pool->walk, (uint32_t)n, 0));
            if (!counts_ok || !walk_ok || issued != (uint32_t)n || responses != (uint32_t)n)
                acc->io_ok = 0;
            if (is_work && !task_rc && counts_ok) acc->n_completed += responses;
            if (R.f_tasks)
                fprintf(R.f_tasks,
                    "%d,%s,%d,%d,%d,%s,%s,%u,%" PRIu64 ",%u,%u,%d,%u,0x%" PRIx64
                    ",0x%" PRIx64 ",%d,%d\n",
                    CCR_SCHEMA_VERSION, cell->cell_id, R.diagnostic_block,
                    R.diagnostic_pair, b, ccr_pass_name(R.diagnostic_pass),
                    ccr_arm_name(arm), task_cycles, tgen_cycles_to_ns(task_cycles),
                    issued, responses, real, rb.cnt, rb.addr_rb, rb.acc,
                    walk_ok, acc->io_ok);
            if (tgen_set_mode(&R.tg, 0)) return -1;
        }

        /* Did the write land? Only a host read can say, and a host read
         * changes the line's state -- so it happens AFTER the window closed
         * and before the next arm rebuilds, never in front of the target
         * operation. Reads have no equivalent: the traffic generator discards
         * the returned data and exposes no readback register, so a read arm
         * leaves n_validated at 0 rather than pretending. */
        if (is_work && !is_null && ccr_op_is_write(cell->op)) {
            for (int i = 0; i < n; i++) {
                host_op_result_t r;
                host_load_cacheable(w[i], &r);
                if (r.value_observed == (0xDA7A0000ull + (uint64_t)i))
                    acc->n_validated++;
            }
        }
    }
    return 0;
}

/* -------------------------------------------------------------- csv rows -- */

/* Which CHA boxes get their own row. The rest of a socket is written once as
 * the leak control, per ds section 5.1 ("the other CHAs as a leak control").
 * Writing all 64 per arm per segment would be 20 GB of csv for the same
 * information. */
typedef struct { int cha[3]; int n; } cha_sel_t;

static void cha_select(const ccr_cell_t *cell, const ccr_pool_t *pool,
                       cha_sel_t *out)
{
    memset(out, 0, sizeof(*out));
    out->cha[out->n++] = pool->want_cha;                 /* home CHA         */
    int req = pool->nline ? pool->line[0].cha_req : -1;
    if (req >= 0 && req != pool->want_cha) out->cha[out->n++] = req;
    (void)cell;
}

/* One windows.csv line. Every column is passed explicitly, because the schema
 * is frozen and a positional fprintf with twenty conversions is exactly how a
 * column silently changes meaning. @raw is NULL when the counter was
 * UNAVAILABLE for this window -- the field is then written EMPTY, never 0. */
static void win_row(const ccr_cell_t *cell, int block, int pair, int batch,
                    ccr_pass_t pass, ccr_arm_t arm, ccr_seg_t seg,
                    const ccr_pool_t *pool, int sock, const char *pmu,
                    const char *box, const char *event, const char *cfgstr,
                    const int64_t *raw, uint64_t win_ns, int n_planned,
                    uint64_t n_completed, uint64_t n_validated,
                    uint64_t en_ns, uint64_t run_ns, int available, int io_ok,
                    const char *gates)
{
    char cnt[32];
    if (raw) snprintf(cnt, sizeof(cnt), "%" PRId64, *raw);
    else     cnt[0] = '\0';

    fprintf(R.f_win,
            "%d,%s,%d,%d,%d,%s,%s,%s,%s,%s,S%d,%s,%s,%s,%s,%s,%" PRIu64
            ",%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d,%d,%s\n",
            CCR_SCHEMA_VERSION, cell->cell_id, block, pair, batch,
            ccr_pass_name(pass), ccr_arm_name(arm), ccr_seg_name(seg),
            pool->pool_id, R.construction_id, sock, pmu, box, event, cfgstr,
            cnt, win_ns, n_planned, n_completed, n_validated, en_ns, run_ns,
            available, io_ok, gates);
}

/* Which CHA boxes get their own row. The rest of a socket is written once as
 * the leak control, per ds section 5.1 ("the other CHAs as a leak control").
 * Writing all 64 per arm per segment would be tens of gigabytes of csv for the
 * same information. */
static void write_win_rows(const ccr_cell_t *cell, int block, int pair,
                           ccr_pass_t pass, ccr_arm_t arm, const acc_t *a,
                           const ccr_pool_t *pool, const cha_sel_t *sel,
                           int n_planned)
{
    if (!R.f_win) return;
    char cfgbuf[48];
    int home_sock = sock_of_home(cell->home);

    for (int seg = 0; seg < CCR_SEG_N; seg++) {
        for (int s = 0; s < ccr_pmon_nsock(R.pm); s++) {
            if (!a->ns[s][seg]) continue;
            const char *G = R.active_state_bad
                ? (a->boundary_bad[s] ? "G_STATE_DATA|G_WINDOW_BOUNDARY" : "G_STATE_DATA")
                : (a->boundary_bad[s] ? "G_WINDOW_BOUNDARY" : "ok");
            /* ---- iMC: the pool's target box, then the rest of the socket -- */
            for (int e = 0; e < CCR_IMC_EVTS; e++) {
                const char *nm = (e == CCR_IMC_CAS_RD) ? "cas_rd" : "cas_wr";
                unsigned um = (e == CCR_IMC_CAS_RD) ? PLAT_IMC_UM_CAS_RD
                                                    : PLAT_IMC_UM_CAS_WR;
                snprintf(cfgbuf, sizeof(cfgbuf), "0x%02x%02x",
                         PLAT_IMC_EV_CAS, um);
                int nb = ccr_pmon_imc_nbox(R.pm, s);
                int tb = (s == home_sock) ? pool->want_box : -1;

                if (tb >= 0 && tb < nb) {
                    char bx[16];
                    snprintf(bx, sizeof(bx), "%d",
                             ccr_pmon_imc_box_id(R.pm, s, tb));
                    int ok = a->imc_ok[s][tb][e];
                    int64_t v = a->imc[s][tb][e][seg];
                    win_row(cell, block, pair, 0, pass, arm, (ccr_seg_t)seg,
                            pool, s, "imc", bx, nm, cfgbuf, ok ? &v : NULL,
                            a->ns[s][seg], n_planned, a->n_completed,
                            a->n_validated, a->en_ns[s][tb][e],
                            a->run_ns[s][tb][e], ok, a->io_ok, G);
                }
                int64_t rest = 0;
                int rest_ok = 1;
                for (int b = 0; b < nb; b++) {
                    if (s == home_sock && b == tb) continue;
                    rest += a->imc[s][b][e][seg];
                    if (!a->imc_ok[s][b][e]) rest_ok = 0;
                }
                win_row(cell, block, pair, 0, pass, arm, (ccr_seg_t)seg, pool,
                        s, "imc", "rest", nm, cfgbuf, rest_ok ? &rest : NULL,
                        a->ns[s][seg], n_planned, a->n_completed, a->n_validated,
                        0, 0, rest_ok, a->io_ok, G);
            }
            /* ---- M2M: every box, there are only four per socket ----------- */
            for (int e = 0; e < CCR_M2M_EVTS; e++) {
                const char *nm = (e == CCR_M2M_RD) ? "m2m_rd" : "m2m_wr";
                unsigned ev = (e == CCR_M2M_RD) ? PLAT_M2M_EV_IMC_READS
                                                : PLAT_M2M_EV_IMC_WRITES;
                snprintf(cfgbuf, sizeof(cfgbuf), "0x%02x", ev);
                int nb = ccr_pmon_m2m_nbox(R.pm, s);
                for (int b = 0; b < nb; b++) {
                    char bx[16];
                    snprintf(bx, sizeof(bx), "%d",
                             ccr_pmon_m2m_box_id(R.pm, s, b));
                    int ok = a->m2m_ok[s][b][e];
                    int64_t v = a->m2m[s][b][e][seg];
                    win_row(cell, block, pair, 0, pass, arm, (ccr_seg_t)seg,
                            pool, s, "m2m", bx, nm, cfgbuf, ok ? &v : NULL,
                            a->ns[s][seg], n_planned, a->n_completed,
                            a->n_validated, 0, 0, ok, a->io_ok, G);
                }
            }
            /* ---- CHA: the named slices, then the rest of the socket -------- */
            int nev = ccr_pmon_cha_nevt(R.pm);
            for (int e = 0; e < nev; e++) {
                snprintf(cfgbuf, sizeof(cfgbuf), "0x%02x%02x%016" PRIx64,
                         ccr_pmon_cha_evt_event(R.pm, e),
                         ccr_pmon_cha_evt_umask(R.pm, e),
                         ccr_pmon_cha_evt_ext(R.pm, e));
                const char *nm = ccr_pmon_cha_evt_name(R.pm, e);
                int64_t rest = 0;
                for (int c = 0; c < PLAT_CHA_MAX; c++) {
                    int named = 0;
                    for (int k = 0; k < sel->n; k++)
                        if (sel->cha[k] == c) named = 1;
                    if (!named) rest += a->cha[s][c][e][seg];
                }
                for (int k = 0; k < sel->n; k++) {
                    int c = sel->cha[k];
                    if (c < 0 || c >= PLAT_CHA_MAX) continue;
                    char bx[16];
                    snprintf(bx, sizeof(bx), "%d", c);
                    int ok = ccr_pmon_cha_active(R.pm, s, c);
                    int64_t v = a->cha[s][c][e][seg];
                    win_row(cell, block, pair, 0, pass, arm, (ccr_seg_t)seg,
                            pool, s, "cha", bx, nm, cfgbuf, ok ? &v : NULL,
                            a->ns[s][seg], n_planned, a->n_completed,
                            a->n_validated, 0, 0, ok, a->io_ok, G);
                }
                win_row(cell, block, pair, 0, pass, arm, (ccr_seg_t)seg, pool,
                        s, "cha", "rest", nm, cfgbuf, &rest, a->ns[s][seg],
                        n_planned, a->n_completed, a->n_validated, 0, 0, 1,
                        a->io_ok, G);
            }
        }
    }
}

/* Defined with the rest of the selection helpers, below the phases that use
 * them: a phase asks "is this pass in --passes" before the parser is in scope. */
static int pass_selected(ccr_pass_t p);

/* --------------------------------------------------------------- phase A -- */

/*
 * Instrument and mapping (ds section 4, phase A). Nothing here is a matrix
 * result; it is what has to pass before one can be believed:
 *
 *   1. the pools, already built and written to pools.csv, each anchored on a
 *      MEASURED (pa, imc_box) by the DRAM classifier -- that classifier IS the
 *      run's `control_dram_classifier` positive control, and ds section 3.2
 *      forbids letting it stand in for the matrix's cold-I corner;
 *   2. the WORK-arm length of each opcode, measured on a sacrificial pool run,
 *      so the two IDLE arms of the main matrix can be matched to it and frozen;
 *   3. the NULL windows: two idle arms whose only difference is that one does
 *      FOUR TIMES the preparation, all of it outside the count. If preparation
 *      leaked into the window, null_b would read four times null_a.
 */
static int run_phase_a(void)
{
    const ccr_pool_t *pool = &R.pool[CCR_HOME_LS];
    if (!R.pool_ok[CCR_HOME_LS] || pool->nline <= 0) {
        fprintf(stderr, "phase A: no LS pool, nothing to calibrate\n");
        return -1;
    }
    plat_report_kv_dbl(R.ctx->rep, "positive_control_cas_rd_per_op",
        pool->seed_ops ? (double)pool->seed_cas_rd / (double)pool->seed_ops : 0.0);
    plat_report_kv_dbl(R.ctx->rep, "positive_control_m2m_rd_per_op",
        pool->seed_ops ? (double)pool->seed_m2m_rd / (double)pool->seed_ops : 0.0);
    plat_report_kv_dbl(R.ctx->rep, "pool_purity_ls", ccr_pool_purity(pool));
    plat_report_kv_dbl(R.ctx->rep, "pool_purity_rs",
                       ccr_pool_purity(&R.pool[CCR_HOME_RS]));

    ccr_cell_t cells[CCR_N_DEMAND];
    ccr_plan_demand(cells, CCR_N_DEMAND);
    ccr_pmon_program(R.pm, CCR_PASS_MEM);

    /* ---- 2. the op-segment length of each opcode ------------------------- */
    for (int o = 0; o < CCR_OP_N; o++) {
        const ccr_cell_t *c = NULL;
        for (int i = 0; i < CCR_N_DEMAND && !c; i++)
            if (cells[i].op == (ccr_op_t)o && cells[i].phase == 'B')
                c = &cells[i];
        if (!c)                       /* the writes have no phase-B cell */
            for (int i = 0; i < CCR_N_DEMAND && !c; i++)
                if (cells[i].op == (ccr_op_t)o && cells[i].home == CCR_HOME_LS &&
                    cells[i].state == CCR_ST_I)
                    c = &cells[i];
        if (!c) continue;

        /* MEDIAN, not max: the idle arms have to sit within 5 % of a typical
         * work arm (G_WINDOW_NULL), and the largest of five sacrificial
         * samples is by construction the least typical one. The spread is
         * reported so a reader can see whether one frozen length is honest
         * for this opcode at all. */
        enum { NCAL = 5 };
        uint64_t cal[NCAL];
        int ncal = 0;
        for (int k = 0; k < NCAL; k++) {
            acc_t a;
            uint64_t lat[CCR_POOL_LINES];
            int ok[CCR_POOL_LINES];
            acc_init(&a);
            if (run_arm(c, pool, CCR_ARM_WORK, &a, lat, ok, 0) != 0) break;
            cal[ncal++] = R.last_operation_ns;
        }
        if (ncal > 0) {
            plat_dist_t dcal;
            plat_dist_u64(cal, (size_t)ncal, &dcal);
            R.op_ns[o] = (uint64_t)(dcal.p50 + 0.5);
            char key[64];
            snprintf(key, sizeof(key), "op_ns_%s", ccr_op_name((ccr_op_t)o));
            plat_report_kv_int(R.ctx->rep, key, (long long)R.op_ns[o]);
            snprintf(key, sizeof(key), "op_ns_spread_%s", ccr_op_name((ccr_op_t)o));
            plat_report_kv_dbl(R.ctx->rep, key,
                               dcal.p50 > 0 ? (dcal.max - dcal.min) / dcal.p50 : 0.0);
            plat_report_say(R.ctx->rep,
                "  op_ns[%s] = %" PRIu64 "  (n=%d, min %.0f max %.0f, "
                "spread %.1f%% of the median)\n",
                ccr_op_name((ccr_op_t)o), R.op_ns[o], ncal, dcal.min, dcal.max,
                dcal.p50 > 0 ? 100.0 * (dcal.max - dcal.min) / dcal.p50 : 0.0);
        }
    }

    if (op_ns_save(g_op_ns_file) == 0)
        plat_report_say(R.ctx->rep, "  frozen the op-segment lengths into %s\n",
                        g_op_ns_file);

    /* ---- 2b. the state witness (ds section 3.3) -------------------------- */
    /* SACRIFICIAL: timing a keeper store to tell E from S destroys the state
     * it just proved, so it runs on its own rebuild and never in front of a
     * measured operation. E is the reference; the discriminator is
     * line_state's own (a store onto genuine S pays the upgrade, ratio > 3). */
    {
        volatile uint64_t *w[CCR_POOL_LINES];
        int n = ccr_pool_lines(pool, w, CCR_POOL_LINES);
        double e_ref = 0.0;
        for (int hold = 0; hold < 2 && n > 0; hold++) {
            ccr_cell_t probe;
            memset(&probe, 0, sizeof(probe));
            probe.home   = CCR_HOME_LS;
            probe.holder = hold ? CCR_HOLD_RS : CCR_HOLD_LS;
            for (int st = 0; st < 4; st++) {
                static const ccr_state_t ORDER[4] =
                    { CCR_ST_E, CCR_ST_M, CCR_ST_S, CCR_ST_I };
                probe.state = ORDER[st];
                if (probe.state == CCR_ST_I && hold) continue;  /* I has no holder */
                ccr_state_cfg_t sc;
                state_cfg_for(&probe, &sc);
                ccr_witness_t wit;
                if (ccr_state_witness(&sc, w, n, e_ref, &wit) != 0) continue;
                if (probe.state == CCR_ST_E && !hold) e_ref = wit.keeper_store_ns;
                char key[64];
                snprintf(key, sizeof(key), "witness_%s_%s_store_ns",
                         ccr_holder_name(probe.holder),
                         ccr_state_name(probe.state));
                plat_report_kv_dbl(R.ctx->rep, key, wit.keeper_store_ns);
                plat_report_say(R.ctx->rep,
                    "  witness holder=%s state=%s store=%.1f ns %s (%s)\n",
                    ccr_holder_name(probe.holder), ccr_state_name(probe.state),
                    wit.keeper_store_ns, wit.ok ? "PASS" : "FAIL", wit.note);
                if (probe.state == CCR_ST_S) {
                    snprintf(key, sizeof(key), "witness_%s_S_cosharer_load_ns",
                             ccr_holder_name(probe.holder));
                    plat_report_kv_dbl(R.ctx->rep, key, wit.cosharer_load_ns);
                    snprintf(key, sizeof(key), "witness_%s_S_keeper_load_ns",
                             ccr_holder_name(probe.holder));
                    plat_report_kv_dbl(R.ctx->rep, key, wit.keeper_load_ns);
                }
                if (!wit.ok) R.run_gates |= CCR_G_STATE_DATA;
            }
        }
        plat_report_kv_int(R.ctx->rep, "run_gate_flags", (long long)R.run_gates);
    }

    /* ---- 3. the null window ---------------------------------------------- */
    /*
     * THE NULL IS A PAIR OF IDLE ARMS WITH DIFFERENT PREPARATION.  Both do the
     * same construction outside the count; one does it FOUR TIMES.  If any of
     * the preparation leaked into the counted window the second arm would read
     * about four times the first, and G_WINDOW_NULL would fail.
     *
     * It is written under the cell id NULL01 and with the ordinary arm names,
     * so the SAME reducer path -- signed subtraction, block-level interval,
     * the same epsilon -- judges it.  A separate null estimator would be a
     * second definition of the thing it is checking.  The work row carries
     * n_completed = n_planned so the per-op denominator is the one the matrix
     * uses, even though no target operation ran.
     */
    {
        ccr_cell_t nc = cells[0];
        snprintf(nc.cell_id, sizeof(nc.cell_id), "NULL01");
        cha_sel_t sel;
        cha_select(&nc, pool, &sel);
        int planned = pool->nline * g_batch;
        for (int blk = 0; blk < g_blocks; blk++)
            for (int pr = 0; pr < g_pairs; pr++) {
                acc_t a1, a4, a2;
                acc_init(&a1); acc_init(&a4); acc_init(&a2);
                if (run_arm(&nc, pool, CCR_ARM_NULL_A, &a1, NULL, NULL, 0) != 0)
                    break;
                if (run_arm(&nc, pool, CCR_ARM_NULL_B, &a4, NULL, NULL, 1) != 0)
                    break;
                if (run_arm(&nc, pool, CCR_ARM_NULL_A, &a2, NULL, NULL, 0) != 0)
                    break;
                a4.n_completed = (uint64_t)planned;
                write_win_rows(&nc, blk, pr, CCR_PASS_MEM, CCR_ARM_IDLE_BEFORE,
                               &a1, pool, &sel, planned);
                write_win_rows(&nc, blk, pr, CCR_PASS_MEM, CCR_ARM_WORK,
                               &a4, pool, &sel, planned);
                write_win_rows(&nc, blk, pr, CCR_PASS_MEM, CCR_ARM_IDLE_AFTER,
                               &a2, pool, &sel, planned);
            }
    }
    return 0;
}

/* --------------------------------------------------------------- phase F -- */

/*
 * The three device flushes (ds section 4.1). A SEPARATE matrix with a
 * different denominator: ONE completed flush command, never inserts per line.
 * The demand matrix's `inserts ~= 1/line` gate does not apply and must not be
 * borrowed.
 *
 * Everything here is HOST BIAS. d2h_bypass stays 0, including for FD --
 * "Flush Entire DCOH Device Cache" is a bulk command over the device's own
 * cache, not a bias mode. The two bulk flushes are ADDRESSLESS: the helper
 * writes address 0 / target_hdm 0, and passing an address there would turn a
 * bulk command into an addressed one.
 */
typedef struct {
    const uint64_t *pa;      /* the lines to seed                            */
    volatile uint64_t **va;  /* their host mappings, for the pre-clean; may be NULL */
    int             n;
    int             target_hdm;
} seed_set_t;

/* Empty BOTH partitions and the host's own copies, so a rep starts from a
 * known cache rather than from the previous rep's residue. */
static void flush_pre_clean(const seed_set_t *sd)
{
    ccr_dev_res_t r;
    ccr_dev_flush(&R.tg, CCR_FL_HOST, 0, 0, &r);
    ccr_dev_flush(&R.tg, CCR_FL_DEV,  0, 0, &r);
    if (sd && sd->va)
        for (int i = 0; i < sd->n; i++)
            ls_seed_line_i(sd->va[i], LS_I_PLAIN, 0);
    ls_settle_us((unsigned)g_settle_us);
}

/* One counted flush arm. @do_flush = 0 makes it the matched idle arm: the same
 * seeding, the same drain, the same counter boundaries, no flush. */
static int run_flush_arm(const ccr_flush_cell_t *fc, const seed_set_t *sd,
                         ccr_arm_t arm, int do_flush, acc_t *acc,
                         uint64_t *done_ns, int *resident, uint64_t idle_ns)
{
    flush_pre_clean(sd);

    int seeded = 0;
    if (fc->req_state != CCR_ST_I && sd->n > 0)
        seeded = ccr_dev_seed_state(&R.tg, fc->req_state, sd->pa,
                                    sd->n, sd->target_hdm);
    if (resident) *resident = seeded;

    ccr_dev_res_t b;
    ccr_dev_barrier(&R.tg, &b);          /* drain every port before counting */
    ls_settle_us((unsigned)g_settle_us);
    plat_cpu_pin(g_cpu_s1_op);

    ccr_snap_t s0, s1;
    ccr_pmon_enable(R.pm, 0);
    ccr_pmon_snap(R.pm, &s0);
    ccr_pmon_enable(R.pm, 1);

    uint64_t t0 = mono_ns();
    if (do_flush) {
        ccr_dev_res_t f;
        uint64_t pa = (fc->flush == CCR_FL_LINE && sd->n > 0) ? sd->pa[0] : 0;
        int thdm = (fc->flush == CCR_FL_LINE) ? fc->flush_target_hdm : 0;
        ccr_dev_flush(&R.tg, fc->flush, pa, thdm, &f);
        if (done_ns) *done_ns = f.ns;
        if (f.completed) acc->n_completed++;
        else acc->io_ok = 0;
    } else {
        /* An FH walk over a full host cache is milliseconds; a single-line
         * flush is hundreds of nanoseconds. One frozen idle length for both
         * would fail G_WINDOW_NULL on every bulk cell, so the idle arms spin
         * for THIS cell's own pilot-measured flush time. */
        idle_like_work(idle_ns);
    }
    (void)t0;

    if (g_tail_us) spin_ns((uint64_t)g_tail_us * 1000ull);
    ccr_pmon_enable(R.pm, 0);
    if (ccr_pmon_snap(R.pm, &s1) != 0) return -1;
    ccr_boundary_t bd;
    ccr_pmon_boundary(R.pm, &bd);
    ccr_seg_t seg = g_tail_us ? CCR_SEG_TOTAL : CCR_SEG_OP;
    acc_take(acc, &s0, &s1, seg);
    for (int s = 0; s < ccr_pmon_nsock(R.pm); s++) {
        uint64_t ns = bd.close_ns[s] - bd.open_ns[s];
        acc->ns[s][seg] = ns;
        if (!bd.ok[s] || !ns ||
            (bd.open_span_ns[s] + bd.close_span_ns[s]) / 2 > ns / 20)
            acc->boundary_bad[s] = 1;
    }
    (void)arm;
    return 0;
}

static int cell_selected(const ccr_cell_t *c);

/* Sacrificial state checks on THIS process's actual demand pool. */
static void validate_selected_states(const ccr_cell_t *cells)
{
    FILE *f = open_csv(R.ctx->out_dir, "state_witness.csv",
        "schema_version,cell_id,pool_id,state,reference_e_ns,keeper_store_ns,"
        "keeper_load_ns,cosharer_load_ns,ok");
    for (int i = 0; i < CCR_N_DEMAND; i++) {
        const ccr_cell_t *c = &cells[i];
        if (!cell_selected(c)) continue;
        const ccr_pool_t *p = &R.pool[c->home];
        volatile uint64_t *w[CCR_POOL_LINES];
        int n = ccr_pool_lines(p, w, CCR_POOL_LINES);
        ccr_state_cfg_t sc;
        state_cfg_for(c, &sc);
        ccr_state_cfg_t ec = sc;
        ec.state = CCR_ST_E;
        ccr_witness_t ew = {0}, witness = {0};
        int rc = n <= 0 ? -1 : ccr_state_witness(&ec, w, n, 0, &ew);
        if (!rc) rc = ccr_state_witness(&sc, w, n, ew.keeper_store_ns, &witness);
        R.state_bad[i] = rc != 0 || !ew.ok || !witness.ok;
        if (f)
            fprintf(f, "%d,%s,%s,%s,%.3f,%.3f,%.3f,%.3f,%d\n",
                CCR_SCHEMA_VERSION, c->cell_id, p->pool_id, ccr_state_name(c->state),
                ew.keeper_store_ns, witness.keeper_store_ns, witness.keeper_load_ns,
                witness.cosharer_load_ns, !R.state_bad[i]);
        plat_report_say(R.ctx->rep, "  demand witness %s %s\n", c->cell_id,
                        R.state_bad[i] ? "FAIL" : "PASS");
    }
    if (f) fclose(f);
}

static int run_flush_phase(void)
{
    ccr_flush_cell_t fl[CCR_N_FLUSH];
    if (ccr_plan_flush(fl, CCR_N_FLUSH) != CCR_N_FLUSH) return -1;

    /* The HDM scratch. Host Bias, Target-HDM = 1 on every addressed request:
     * misdriving that bit wedges the DCOH MSHR past every software reset. */
    int hdm_node = -1;
    void *hdm = NULL;
    uint64_t hdm_pa[CCR_POOL_LINES];
    volatile uint64_t *hdm_va[CCR_POOL_LINES];
    int hdm_n = 0;
    if (hdm_discover(&hdm_node) == 0) {
        hdm = hdm_alloc(2ull << 20, hdm_node);
        if (hdm) {
            for (int i = 0; i < CCR_POOL_LINES; i++) {
                volatile uint64_t *v =
                    (volatile uint64_t *)((char *)hdm + (size_t)i * 4096);
                *v = 0;
                uint64_t pa = plat_virt_to_phys((const void *)v);
                if (!pa) continue;
                hdm_va[hdm_n] = v;
                hdm_pa[hdm_n] = pa;
                hdm_n++;
            }
        }
    }
    plat_report_kv_int(R.ctx->rep, "hdm_node", hdm_node);
    plat_report_kv_int(R.ctx->rep, "hdm_scratch_lines", hdm_n);

    /* flush_cells.csv is rewritten with the MEASURED columns filled in. */
    if (R.f_flush) {
        fclose(R.f_flush);
        R.f_flush = open_csv(R.ctx->out_dir, "flush_cells.csv", H_FLUSH);
    }

    /* Sweep the SAME pass list as the demand matrix. Phase F was written to
     * run the memory pass only, which is the one pass that cannot resolve at
     * this window length (results doc section 7.5): a flush is a DEVICE
     * operation, so the counters that can see it are the device-filtered CHA
     * classes, exactly as for the demand matrix. */
    for (int pi = 0; pi < CCR_PASS_N; pi++) {
      if (!pass_selected((ccr_pass_t)pi)) continue;
      if (ccr_pmon_program(R.pm, (ccr_pass_t)pi) < 0) continue;
      ccr_pass_t fpass = (ccr_pass_t)pi;
      for (int i = 0; i < CCR_N_FLUSH; i++) {
        const ccr_flush_cell_t *fc = &fl[i];
        seed_set_t sd = { 0 };
        const ccr_pool_t *pool = NULL;
        uint64_t hostpa[CCR_POOL_LINES];
        volatile uint64_t *hostva[CCR_POOL_LINES];

        if (strcmp(fc->home, "HDM") == 0) {
            if (hdm_n <= 0) {
                plat_report_say(R.ctx->rep,
                    "  %s SKIPPED: no HDM scratch (node %d)\n",
                    fc->cell_id, hdm_node);
                continue;
            }
            sd.pa = hdm_pa; sd.va = hdm_va;
            sd.n = fc->resident_lines > hdm_n ? hdm_n : fc->resident_lines;
            sd.target_hdm = 1;
        } else {
            ccr_home_t h = (strcmp(fc->home, "LS") == 0) ? CCR_HOME_LS : CCR_HOME_RS;
            if (!R.pool_ok[h] || R.pool[h].nline <= 0) {
                plat_report_say(R.ctx->rep, "  %s SKIPPED: no %s pool\n",
                                fc->cell_id, fc->home);
                continue;
            }
            pool = &R.pool[h];
            for (int k = 0; k < pool->nline; k++) {
                hostpa[k] = pool->line[k].pa;
                hostva[k] = pool->line[k].va;
            }
            sd.pa = hostpa; sd.va = hostva;
            sd.n = fc->resident_lines > pool->nline ? pool->nline
                                                    : fc->resident_lines;
            sd.target_hdm = 0;
        }

        /* Pilot: one sacrificial flush arm, so the idle arms of this cell can
         * be matched to its own duration. Not counted, not written. */
        uint64_t idle_ns = R.op_ns[CCR_OP_RDCURR];
        {
            acc_t pilot;
            acc_init(&pilot);
            uint64_t pns = 0;
            run_flush_arm(fc, &sd, CCR_ARM_WORK, 1, &pilot, &pns, NULL, idle_ns);
            if (pns > 0) idle_ns = pns;
        }

        for (int blk = 0; blk < g_blocks; blk++) {
            uint64_t done_sum = 0, floor_sum = 0;
            int reps = 0, resident = 0;
            char observed[64];
            snprintf(observed, sizeof(observed), "unavailable");

            for (int rp = 0; rp < g_pairs; rp++) {
                acc_t before, work, after;
                acc_init(&before); acc_init(&work); acc_init(&after);
                uint64_t dns = 0;

                run_flush_arm(fc, &sd, CCR_ARM_IDLE_BEFORE, 0, &before, NULL, NULL, idle_ns);
                run_flush_arm(fc, &sd, CCR_ARM_WORK, 1, &work, &dns, &resident, idle_ns);

                /* The empty floor: the SAME command again, on a cache the
                 * first one just emptied. It is the instrument's own cost,
                 * and for a cross-partition control it is also the survivor
                 * check -- if the other partition really kept its lines, an
                 * addressed flush of one of them still pays an eviction. */
                ccr_dev_res_t f2;
                uint64_t pa2 = (fc->flush == CCR_FL_LINE && sd.n > 0) ? sd.pa[0] : 0;
                int thdm2 = (fc->flush == CCR_FL_LINE) ? fc->flush_target_hdm : 0;
                ccr_dev_flush(&R.tg, fc->flush, pa2, thdm2, &f2);

                if (strcmp(fc->role, "cross_partition_control") == 0 && sd.n > 0) {
                    ccr_dev_res_t sv;
                    ccr_dev_flush(&R.tg, CCR_FL_LINE, sd.pa[0], sd.target_hdm, &sv);
                    snprintf(observed, sizeof(observed),
                             "survivor_line_flush_ns=%" PRIu64, sv.ns);
                }

                run_flush_arm(fc, &sd, CCR_ARM_IDLE_AFTER, 0, &after, NULL, NULL, idle_ns);

                ccr_cell_t fake;
                memset(&fake, 0, sizeof(fake));
                snprintf(fake.cell_id, sizeof(fake.cell_id), "%s", fc->cell_id);
                fake.home = (strcmp(fc->home, "RS") == 0) ? CCR_HOME_RS : CCR_HOME_LS;
                cha_sel_t sel;
                const ccr_pool_t *pp = pool ? pool : &R.pool[CCR_HOME_LS];
                cha_select(&fake, pp, &sel);
                write_win_rows(&fake, blk, rp, fpass, CCR_ARM_IDLE_BEFORE,
                               &before, pp, &sel, 1);
                write_win_rows(&fake, blk, rp, fpass, CCR_ARM_WORK,
                               &work, pp, &sel, 1);
                write_win_rows(&fake, blk, rp, fpass, CCR_ARM_IDLE_AFTER,
                               &after, pp, &sel, 1);

                done_sum += dns;
                floor_sum += f2.ns;
                reps++;
            }

            if (R.f_flush && reps && fpass == CCR_PASS_MEM)
                fprintf(R.f_flush,
                        "%d,%s,F,%s,%s,0x%x,%s,%s,%s,%d,,%s,host_bias,%d,%d,%d,"
                        "%d,%" PRIu64 ",%" PRIu64 ",%d,%s\n",
                        CCR_SCHEMA_VERSION, fc->cell_id, fc->home,
                        ccr_flush_name(fc->flush), fc->flush_hint,
                        ccr_state_name(fc->req_state), fc->seed_hint, observed,
                        resident, pool ? pool->pool_id : "hdm_scratch",
                        fc->seed_target_hdm, fc->flush_target_hdm,
                        fc->d2h_bypass, blk,
                        done_sum / (uint64_t)reps, floor_sum / (uint64_t)reps,
                        1, "ok");
        }
        plat_report_say(R.ctx->rep, "  [%s] %s %s/%s done\n",
                        ccr_pass_name(fpass), fc->cell_id,
                        ccr_flush_name(fc->flush), ccr_state_name(fc->req_state));
      }
    }

    /* Leave both partitions empty behind us. */
    ccr_dev_res_t r;
    ccr_dev_flush(&R.tg, CCR_FL_HOST, 0, 0, &r);
    ccr_dev_flush(&R.tg, CCR_FL_DEV,  0, 0, &r);
    if (hdm) hdm_free(hdm, 2ull << 20);
    return 0;
}

/* ------------------------------------------------------------- selection -- */

static int cell_selected(const ccr_cell_t *c)
{
    if (g_cells && g_cells[0]) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", c->cell_id);
        return strstr(g_cells, buf) != NULL;
    }
    if (!g_phase || !g_phase[0]) return 1;
    switch (g_phase[0]) {
    case 'A': return 0;                    /* phase A runs no matrix cell    */
    case 'B': return c->phase == 'B';
    /* ds section 4: C is "the OTHER 72". B's twelve are reused, not measured
     * again -- re-running them here would put two independent estimates of the
     * same cell in one summary and invite someone to average them. */
    case 'C': return c->phase != 'B';
    case 'D': return c->phase == 'B';      /* D re-checks B on other boxes   */
    case 'E': return c->phase == 'B';
    case 'F': return 0;                    /* F is the flush matrix          */
    default:  return 0;
    }
}

static int pass_selected(ccr_pass_t p)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%s", ccr_pass_name(p));
    return strstr(g_passes, buf) != NULL;
}

/* ------------------------------------------------------------------ main -- */

static int write_matrix(void)
{
    ccr_cell_t cells[CCR_N_DEMAND];
    ccr_flush_cell_t fl[CCR_N_FLUSH];
    if (ccr_plan_demand(cells, CCR_N_DEMAND) != CCR_N_DEMAND) return -1;
    if (ccr_plan_flush(fl, CCR_N_FLUSH) != CCR_N_FLUSH) return -1;

    if (R.f_matrix)
        for (int i = 0; i < CCR_N_DEMAND; i++) {
            const ccr_cell_t *c = &cells[i];
            /* `home` and `holder` are the coverage.csv spelling, LS/RS, so the
             * two files JOIN. The S0/S1 spelling the ds reserves is for the
             * `socket` column of windows.csv, which names a package. */
            fprintf(R.f_matrix, "%d,%s,%c,%s,%s,%s,%s,%s,%s,%s,,%d,%lld\n",
                    CCR_SCHEMA_VERSION, c->cell_id, c->phase, c->corner,
                    ccr_home_label(c->home), ccr_holder_name(c->holder),
                    ccr_state_name(c->state), ccr_op_name(c->op),
                    R.construction_id, "", c->idx, g_seed);
        }
    if (R.f_flush)
        for (int i = 0; i < CCR_N_FLUSH; i++) {
            const ccr_flush_cell_t *c = &fl[i];
            fprintf(R.f_flush,
                    "%d,%s,F,%s,%s,0x%x,%s,%s,%s,%d,,,host_bias,%d,%d,%d,,,,,\n",
                    CCR_SCHEMA_VERSION, c->cell_id, c->home,
                    ccr_flush_name(c->flush), c->flush_hint,
                    ccr_state_name(c->req_state), c->seed_hint,
                    "unavailable", c->resident_lines,
                    c->seed_target_hdm, c->flush_target_hdm, c->d2h_bypass);
        }
    return 0;
}

static void write_pools(void)
{
    if (!R.f_pools) return;
    for (int h = 0; h < 2; h++) {
        if (!R.pool_ok[h]) continue;
        const ccr_pool_t *p = &R.pool[h];
        char gbuf[128];
        ccr_gate_str(p->gate_flags, gbuf, sizeof(gbuf));
        for (int i = 0; i < p->nline; i++) {
            const ccr_line_t *L = &p->line[i];
            fprintf(R.f_pools,
                "%d,%s,%d,%p,0x%" PRIx64 ",S%d,%d,%zu,%d,%d,%d,%d,%u,%d,%d,"
                "%s,%s,%s,%d,%d,%.4f,%s\n",
                CCR_SCHEMA_VERSION, p->pool_id, L->line_id, (void *)L->va,
                L->pa, sock_of_home(p->home), p->home_node,
                (size_t)(p->buf.page == PLAT_PAGE_2M ? (2u << 20) : 4096u),
                0, L->cha_req, L->cha_home, -1, L->set_id,
                L->imc_box_id, L->m2m_box,
                "", "", "", L->cha_verified, L->imc_verified, L->purity, gbuf);
        }
    }
}

int main(int argc, char **argv)
{
    plat_pre_cfg_t pre = {
        .need_root = 1, .need_msr = 1, .need_bar = 1,
        .bdf = NULL, .unfreeze_pmon = 1,
    };
    /* preflight runs INSIDE exp_init, i.e. before --bdf can be read back out
     * of the option table, so it checks PLAT_DEFAULT_BDF. A run on a
     * non-default BDF gets its BAR check from tgen_open() instead, and the
     * manifest records both. */
    memset(&R, 0, sizeof(R));
    R.ctx = exp_init(argc, argv, "cxl_corner_refresh_probe",
                     "device-demand + device-flush PMON refresh "
                     "(ds 2026-09-08-cxl-corner-pmon-refresh)", OPTS, &pre);
    if (!R.ctx) return 1;

    if (strcmp(g_read_actor, "tasks") && strcmp(g_read_actor, "walk")) {
        fprintf(stderr, "invalid --read-actor (tasks or walk)\n");
        exp_finish(R.ctx);
        return 2;
    }
    if (g_device_bias) {
        fprintf(stderr,
            "REFUSED: --device-bias. Phase Z is deliberately not implemented.\n"
            "  Host access to HDM concurrent with device-bias access is a known\n"
            "  server-crash condition on this rig and there is no software bias\n"
            "  management yet. See ds section 4.2 and section 9.1, and CLAUDE.md.\n");
        plat_report_kv(R.ctx->rep, "device_bias_status", "refused_not_implemented");
        exp_finish(R.ctx);
        return 2;
    }
    plat_report_kv(R.ctx->rep, "device_bias_status", "deferred_or_skipped");
    plat_report_kv(R.ctx->rep, "spec",
                   "doc/specs/2026-09-08-cxl-corner-pmon-refresh-ds.zh.md");
    plat_report_kv_int(R.ctx->rep, "schema_version", CCR_SCHEMA_VERSION);
    plat_report_kv_dbl(R.ctx->rep, "epsilon", g_epsilon);
    plat_report_kv(R.ctx->rep, "phase", "%s", g_phase);
    plat_report_kv(R.ctx->rep, "passes", "%s", g_passes);

    snprintf(R.construction_id, sizeof(R.construction_id),
             "m=%s;i=%s;s=two_core;r=%s;v3", g_m_construct, g_i_construct, g_read_actor);

    R.f_matrix = open_csv(R.ctx->out_dir, "matrix.csv", H_MATRIX);
    R.f_pools  = open_csv(R.ctx->out_dir, "pools.csv",  H_POOLS);
    R.f_win    = open_csv(R.ctx->out_dir, "windows.csv", H_WIN);
    R.f_lat    = open_csv(R.ctx->out_dir, "latency.csv", H_LAT);
    R.f_flush  = open_csv(R.ctx->out_dir, "flush_cells.csv", H_FLUSH);
    R.f_boundary = open_csv(R.ctx->out_dir, "boundaries.csv",
        "schema_version,cell_id,block,pair_id,batch_id,pass_id,arm,segment,socket,open_ns,close_ns,"
        "open_span_ns,close_span_ns,operation_ns,drain_ns,snapshot_before_ns,"
        "snapshot_after_ns,minor_faults,major_faults,voluntary_switches,involuntary_switches");
    R.f_tasks = open_csv(R.ctx->out_dir, "tasks.csv",
        "schema_version,cell_id,block,pair_id,batch_id,pass_id,arm,task_cycles,task_ns,"
        "issued,responses,walk_expected,walk_count,walk_last_pa,walk_acc,walk_ok,io_ok");
    write_matrix();

    if (R.ctx->dry_run) {
        plat_report_say(R.ctx->rep,
            "dry run: %d demand cells + %d flush cells written, no hardware "
            "touched\n", CCR_N_DEMAND, CCR_N_FLUSH);
        goto done;
    }

    host_timer_calibrate();
    for (int i = 0; i < CCR_OP_N; i++)
        R.op_ns[i] = g_op_ns > 0 ? (uint64_t)g_op_ns : 20000ull;
    if (g_op_ns <= 0 && op_ns_load(g_op_ns_file) == 0) {
        plat_report_kv(R.ctx->rep, "op_ns_source", "%s", g_op_ns_file);
        for (int i = 0; i < CCR_OP_N; i++)
            plat_report_say(R.ctx->rep, "  frozen op_ns[%s] = %" PRIu64 "\n",
                            ccr_op_name((ccr_op_t)i), R.op_ns[i]);
    } else if (g_phase[0] != 'A') {
        plat_report_kv(R.ctx->rep, "op_ns_source", "%s",
                       g_op_ns > 0 ? "--op-ns"
                                   : "COMPILED-IN DEFAULT (phase A was not run, "
                                     "or --op-ns-file is missing): the idle arms "
                                     "will not match the work arm and "
                                     "G_WINDOW_NULL will fail");
    }

    /* ---- hardware -------------------------------------------------------- */
    if (tgen_open(&R.tg, g_bdf) != 0) {
        fprintf(stderr, "tgen_open(%s) failed\n", g_bdf);
        goto done;
    }
    R.have_tg = 1;
    if (!strcmp(g_read_actor, "walk")) {
        uint64_t walk_id = 0;
        if (tgen_walk_probe(&R.tg, &walk_id)) {
            fprintf(stderr, "REFUSED: read actor requires the FPGA walker\n");
            goto done;
        }
        plat_report_kv_int(R.ctx->rep, "walk_id", (long long)walk_id);
    }

    /* RESET THE FSM BEFORE THE FIRST TASK. tgen's task registers are STICKY --
     * MODE, RATE and PRESSURE_OPS all carry over from whoever ran last -- and
     * the previous tenant on this box is routinely bw_run in PRESSURE mode. A
     * task that inherits MODE[3] issues its requests and never raises
     * LAST_TASK_DONE, because manual pressure ends on STOP_BOTH and nothing
     * else. Measured 2026-09-08: without this line every classifier window
     * timed out with req = resp = 500 and DONE still clear, which reads like a
     * dead device and is not one. imc_pa_map_probe has always done this. */
    tgen_reset(&R.tg);
    if (tgen_check_ready(&R.tg) != 0)
        fprintf(stderr, "WARN: the traffic generator did not come ready after "
                        "a soft reset\n");

    plat_addr_map_init(&R.map);
    if (plat_addr_map_load(&R.map, g_map_in) != 0) {
        fprintf(stderr, "REFUSED: --map-in %s could not be read\n", g_map_in);
        goto done;
    }
    R.cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!R.cha) { fprintf(stderr, "plat_cha_open failed\n"); goto done; }

    if (plat_cha_set_access_cpu(R.cha, 1, g_cpu_s1_op) < 0) {
        fprintf(stderr, "cannot use LS control CPU for PMON access\n");
        goto done;
    }
    plat_report_kv_int(R.ctx->rep, "pmon_access_cpu_s0", plat_cpu_first_of_pkg(0));
    plat_report_kv_int(R.ctx->rep, "pmon_access_cpu_s1", g_cpu_s1_op);
    plat_report_kv(R.ctx->rep, "pmon_boundary_method", "%s", "per-socket-nested-v2");

    R.msr_1a4[0] = plat_cpu_prefetch_read(plat_cpu_first_of_pkg(0));
    R.msr_1a4[1] = plat_cpu_prefetch_read(plat_cpu_first_of_pkg(1));
    plat_report_kv_int(R.ctx->rep, "msr_1a4_before_run", R.msr_1a4[0]);
    plat_report_kv_int(R.ctx->rep, "msr_1a4_before_run_s1", R.msr_1a4[1]);

    /* THE CHA HAMMER NEEDS THE PREFETCHERS OFF on the core doing the hammering:
     * a prefetcher turns one line's load/CLFLUSH loop into a neighbourhood's
     * and smears the argmax across the slices its neighbours hash to.
     * exp_init only RESTORES 0x1a4 -- it never disables -- so the probe has to.
     * plat_cpu_prefetch_off() remembers the value it FOUND and registers the
     * restore on atexit and on SIGINT/SIGTERM, so a Ctrl-C cannot leave 0x2f
     * behind for the next tenant. */
    {
        const int cpus[6] = { g_cpu_s0_keeper, g_cpu_s0_cosharer, g_cpu_s0_op,
                              g_cpu_s1_keeper, g_cpu_s1_cosharer, g_cpu_s1_op };
        for (int i = 0; i < 6; i++) plat_cpu_prefetch_off(cpus[i]);
        plat_report_kv_int(R.ctx->rep, "prefetch_disabled_cpus",
                           plat_cpu_prefetch_count());
    }

    /* ---- pools, with their own classifier handles ------------------------ */
    {
        const plat_cha_evt_t EVT[2] = {
            { "req_rd", CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS, 0 },
            { "tor_ia", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
              (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
        };
        if (plat_cha_program(R.cha, EVT, 2) < 0) {
            fprintf(stderr, "plat_cha_program (pool phase) failed\n");
            goto done;
        }
        plat_cha_shutter(R.cha, 0);

        int nimc = 0, nm2m = 0;
        const plat_imc_evt_t *ie = ipm_imc_evt(&nimc);
        const plat_imc_evt_t *me = ipm_m2m_evt(&nm2m);

        for (int h = 0; h < 2; h++) {
            int sock = sock_of_home((ccr_home_t)h);
            plat_imc_t *imc = plat_imc_open(sock, ie, nimc);
            plat_imc_t *m2m = plat_m2m_open(sock, me, nm2m);
            if (!imc) {
                fprintf(stderr, "plat_imc_open(sock %d) failed\n", sock);
                if (m2m) plat_imc_close(m2m);
                continue;
            }
            ccr_pool_cfg_t pc = {
                .home = (ccr_home_t)h, .home_node = sock,
                .walk = !strcmp(g_read_actor, "walk"),
                .probe_cpu_home = sock ? g_cpu_s1_op : g_cpu_s0_op,
                .probe_cpu_ls   = g_cpu_s1_op,
                .arena_bytes = (uint64_t)g_arena_mb << 20,
                .page = PLAT_PAGE_2M,
                .want_cha = g_pool_cha, .want_box = g_pool_box,
                .hammer_k = g_hammer_k, .class_ops = (uint32_t)g_class_ops,
                .settle_us = g_settle_us, .map = &R.map,
                .cha = R.cha, .cha_slot = 0,
                .imc = imc, .m2m = m2m, .tgen = &R.tg,
                .seed = (uint64_t)g_seed + (uint64_t)h,
            };
            /* ds section 3.1: an UNDER-FILLED bucket is REFUSED, not used --
             * "extend the arena and re-verify; do not continue with an
             * under-filled bucket". Three attempts, each moving exactly one
             * thing:
             *   0  the arena and slice as asked (--pool-cha, ds prefers 15);
             *   1  twice the arena, same slice -- too few lines of that slice;
             *   2  ANY slice, most populated. CHA 15 is the ds's preferred
             *      FIRST CANDIDATE, not a requirement, and the archived slice
             *      map was measured on socket 1: there is no guarantee the
             *      same index is reachable on socket 0's arena.
             * Still short after that and this home has no pool: its cells fail
             * rather than running on eleven lines nobody notices. */
            for (int attempt = 0; attempt < 3; attempt++) {
                if (attempt == 1) {
                    ccr_pool_free(&R.pool[h]);
                    pc.arena_bytes *= 2;
                    plat_report_say(R.ctx->rep,
                        "pool %s: retrying with a %llu MiB arena\n",
                        ccr_home_label((ccr_home_t)h),
                        (unsigned long long)(pc.arena_bytes >> 20));
                } else if (attempt == 2) {
                    if (pc.want_cha < 0) break;   /* already unconstrained */
                    ccr_pool_free(&R.pool[h]);
                    plat_report_say(R.ctx->rep,
                        "pool %s: CHA %d could not be filled; retrying with the "
                        "most-populated slice of the arena\n",
                        ccr_home_label((ccr_home_t)h), pc.want_cha);
                    pc.want_cha = -1;
                }
                int rc = ccr_pool_build(&pc, &R.pool[h]);
                R.pool_ok[h] = (rc == 0 && ccr_pool_verified(&R.pool[h]));
                if (R.pool_ok[h]) break;
            }
            plat_report_say(R.ctx->rep,
                "pool %s: %d/%d lines, cha=%d box=%d purity=%.3f gates=0x%x %s\n",
                ccr_home_label((ccr_home_t)h), R.pool[h].nline, CCR_POOL_LINES,
                R.pool[h].want_cha, R.pool[h].want_box,
                ccr_pool_purity(&R.pool[h]), R.pool[h].gate_flags,
                R.pool_ok[h] ? "VERIFIED" : "REFUSED");
            if (!R.pool_ok[h]) R.run_gates |= CCR_G_TOPOLOGY_MAP;
            plat_imc_close(imc);
            if (m2m) plat_imc_close(m2m);
        }
        plat_cha_shutter(R.cha, 1);
    }
    write_pools();

    /* ---- the measurement handles, opened only after the pools are done --- */
    R.pm = ccr_pmon_open(R.cha, PLAT_CHA_SOCKETS);
    if (!R.pm) { fprintf(stderr, "ccr_pmon_open failed\n"); goto done; }
    plat_report_kv_int(R.ctx->rep, "pmon_unavailable", ccr_pmon_unavailable(R.pm));

    if (g_phase[0] == 'A') {
        run_phase_a();
        goto done;
    }
    if (g_phase[0] == 'F' && !g_no_flush_phase) {
        plat_report_say(R.ctx->rep, "phase F: %d device-flush cells, Host Bias, "
                        "d2h_bypass=0 throughout\n", CCR_N_FLUSH);
        run_flush_phase();
        goto done;
    }

    /* ---- the matrix ------------------------------------------------------ */
    ccr_cell_t cells[CCR_N_DEMAND];
    ccr_plan_demand(cells, CCR_N_DEMAND);
    validate_selected_states(cells);

    /* Units are (cell, pass); the order inside a block is permuted from the
     * seed, and a unit's 30 pairs run consecutively so the two idle arms are
     * always adjacent to their work arm. */
    typedef struct { int cell, pass; } unit_t;
    unit_t *unit = calloc((size_t)CCR_N_DEMAND * CCR_PASS_N, sizeof(*unit));
    int nunit = 0;
    for (int i = 0; i < CCR_N_DEMAND; i++) {
        if (!cell_selected(&cells[i])) continue;
        for (int p = 0; p < CCR_PASS_N; p++) {
            if (!pass_selected((ccr_pass_t)p)) continue;
            unit[nunit].cell = i;
            unit[nunit].pass = p;
            nunit++;
        }
    }
    plat_report_kv_int(R.ctx->rep, "units", nunit);
    plat_report_kv_int(R.ctx->rep, "blocks", g_blocks);
    plat_report_kv_int(R.ctx->rep, "pairs_per_block", g_pairs);
    plat_report_kv_int(R.ctx->rep, "batch", g_batch);

    uint64_t t_start = mono_ns();
    long done_units = 0;
    for (int blk = 0; blk < g_blocks; blk++) {
        uint64_t s = (uint64_t)g_seed * 1000003ull + (uint64_t)blk;
        for (int i = nunit - 1; i > 0; i--) {
            int j = (int)(rnd(&s) % (uint64_t)(i + 1));
            unit_t t = unit[i]; unit[i] = unit[j]; unit[j] = t;
        }
        for (int u = 0; u < nunit; u++) {
            const ccr_cell_t *cell = &cells[unit[u].cell];
            ccr_pass_t pass = (ccr_pass_t)unit[u].pass;
            const ccr_pool_t *pool = &R.pool[cell->home];
            if (!R.pool_ok[cell->home] || pool->nline <= 0) continue;

            if (ccr_pmon_program(R.pm, pass) < 0) continue;
            R.diagnostic_pass = pass;
            R.active_state_bad = R.state_bad[unit[u].cell];
            cha_sel_t sel;
            cha_select(cell, pool, &sel);

            const ccr_cell_t *demand = cell;
            for (int control = 0; control < 2; control++) {
                ccr_cell_t null_cell = *demand;
                if (control) {
                    snprintf(null_cell.cell_id, sizeof(null_cell.cell_id), "NULL_%s", demand->cell_id);
                    cell = &null_cell;
                } else cell = demand;
                for (int pr = 0; pr < g_pairs; pr++) {
                    R.diagnostic_block = blk;
                    R.diagnostic_pair = pr;
                    acc_t before, work, after;
                    /* Initialised, because a WORK arm that fails on its first line
                     * still reaches the latency writer below, and an uninitialised
                     * stack array there would publish garbage nanoseconds. With
                     * --batch > 1 these hold the LAST sub-window's samples: one
                     * latency row per line per pair, not per sub-window. */
                    uint64_t lat[CCR_POOL_LINES] = { 0 };
                    int lok[CCR_POOL_LINES] = { 0 };

                    acc_init(&before); acc_init(&work); acc_init(&after);
                    if (run_arm(cell, pool, CCR_ARM_IDLE_BEFORE, &before,
                                NULL, NULL, 0) != 0) break;
                    if (run_arm(cell, pool, CCR_ARM_WORK, &work, lat, lok, 0) != 0)
                        break;
                    if (run_arm(cell, pool, CCR_ARM_IDLE_AFTER, &after,
                                NULL, NULL, 0) != 0) break;

                    write_win_rows(cell, blk, pr, pass, CCR_ARM_IDLE_BEFORE,
                                   &before, pool, &sel, pool->nline * g_batch);
                    write_win_rows(cell, blk, pr, pass, CCR_ARM_WORK,
                                   &work, pool, &sel, pool->nline * g_batch);
                    write_win_rows(cell, blk, pr, pass, CCR_ARM_IDLE_AFTER,
                                   &after, pool, &sel, pool->nline * g_batch);

                    if (R.f_lat && !control && pass == CCR_PASS_MEM &&
                        (strcmp(g_read_actor, "walk") || ccr_op_is_write(cell->op)))
                        for (int i = 0; i < pool->nline; i++)
                            fprintf(R.f_lat,
                                "%d,%s,%d,%d,%s,%d,0x%" PRIx64 ",%s,%s,%" PRIu64
                                ",,,%" PRIu64 ",%d,,\n",
                                CCR_SCHEMA_VERSION, cell->cell_id, blk, pr,
                                pool->pool_id, i, pool->line[i].pa,
                                R.construction_id,
                                ccr_op_is_write(cell->op) ? "fenced" : "read",
                                ccr_op_is_write(cell->op) ? (uint64_t)0 : lat[i],
                                ccr_op_is_write(cell->op) ? lat[i] : (uint64_t)0,
                                lok[i]);
                }
            }
            done_units++;
            if ((done_units % 25) == 0)
                plat_report_say(R.ctx->rep, "  block %d: %ld/%d units, %.1f s\n",
                                blk, done_units, nunit,
                                (double)(mono_ns() - t_start) / 1e9);
        }
    }
    free(unit);
    plat_report_kv_dbl(R.ctx->rep, "run_seconds",
                       (double)(mono_ns() - t_start) / 1e9);

done:
    if (R.pm)  ccr_pmon_close(R.pm);
    if (R.cha) { plat_cha_shutter(R.cha, 0); plat_cha_close(R.cha); }
    for (int h = 0; h < 2; h++) ccr_pool_free(&R.pool[h]);
    if (R.have_tg) { tgen_set_mode(&R.tg, 0); tgen_close(&R.tg); }
    if (R.f_matrix) fclose(R.f_matrix);
    if (R.f_pools)  fclose(R.f_pools);
    if (R.f_win)    fclose(R.f_win);
    if (R.f_lat)    fclose(R.f_lat);
    if (R.f_flush)  fclose(R.f_flush);
    if (R.f_boundary) fclose(R.f_boundary);
    if (R.f_tasks) fclose(R.f_tasks);
    return exp_finish(R.ctx) == 0 ? 0 : 1;
}
