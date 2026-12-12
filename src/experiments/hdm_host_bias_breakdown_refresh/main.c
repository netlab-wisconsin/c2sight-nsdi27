/**
 * File: src/experiments/hdm_host_bias_breakdown_refresh/main.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md
 *   Execution sheet: doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-plan.zh.md
 *   Results: doc/opened_issues/hdm_host_bias_breakdown_refresh/
 *
 *   `bin/hdm_hb_refresh_probe` -- the HDM Host-Bias device-demand breakdown
 *   refresh. It LINKS cxl_corner_pmon_refresh's window, state, device and
 *   statistics modules rather than copying them (src/README.md allows a named
 *   cross-directory link for shared experiment code), and adds exactly what
 *   that instrument did not have: an HDM demand pool with a measured CHA index
 *   on BOTH sockets, the IPQ *occupancy* pass, an unfenced (plain) write
 *   actor, the RS address-history ladder, and this spec's own CSV schema.
 *
 *   HOST BIAS ONLY. d2h_bypass stays 0 on every request; --device-bias exists
 *   only to refuse. Host access to HDM concurrent with device-bias access is a
 *   known server-crash condition on this rig, there is no software bias
 *   management yet, and the user's constraint is that Device Bias comes after
 *   every other rig experiment (CLAUDE.md; ds sections 4.2 and 9).
 *
 *   TARGET-HDM IS NOT A GUESS. Every HDM line is placement-verified with
 *   get_mempolicy before it becomes a pool line, and target_hdm is taken from
 *   the cell, never from an address comparison. Misdriving that bit wedges the
 *   DCOH MSHR past every software reset.
 *
 *   WHAT THIS PROGRAM DOES NOT CLAIM. `R_req` and `R_snp` are TOR entry
 *   lifetimes on two different sockets; they overlap, and ds section 5.3
 *   forbids adding them into an end-to-end bar. The media tap's read-out loses
 *   beats by construction (the BEAT_DONE pop defect reproduced on 2026-09-08),
 *   so every trace row is written `capture_status=lower_bound`.
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "exp.h"
#include "hhb_plan.h"
#include "hhb_pool.h"
#include "../cxl_corner_pmon_refresh/ccr_dev.h"
#include "../cxl_corner_pmon_refresh/ccr_plan.h"
#include "../cxl_corner_pmon_refresh/ccr_pmon.h"
#include "../cxl_corner_pmon_refresh/ccr_pool.h"
#include "../cxl_corner_pmon_refresh/ccr_state.h"
#include "coherence/line_state.h"
#include "device/hdm_discover.h"
#include "device/avmm.h"
#include "device/hdm_drain.h"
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

static const char *g_bdf    = "0000:bd:00.1";
static const char *g_phase  = "A";
static const char *g_cells  = "";
static const char *g_passes = "mem,dir,sf,tor_ins,tor_prq,tor_rrq,tor_ipq,"
                              "snoop_split,snoop_resp,prq_reject,"
                              "llc_req";   /* llc_breakdown_counters ds s6.2 */
static const char *g_map_in = "log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt";
static const char *g_op_ns_file = "";
static int    g_blocks   = 5;
static int    g_pairs    = 30;
static int    g_lat_blocks = 5;
static int    g_lat_reps = 8;          /* rebuilds per block; 8 x 16 = 128    */
static int    g_hammer_k = 4000;
static int    g_ncand    = 1024;
static int    g_settle_us = 200;
static int    g_tail_us  = 0;          /* ds: the op segment is the default   */
static long long g_op_ns = 0;
static long long g_arena_mb = 16;
static long long g_host_arena_mb = 32;
static int    g_pool_cha = 15;
static double g_epsilon  = 0.10;
static long long g_seed  = 20260909;
static int    g_device_bias = 0;
static int    g_no_latency = 0, g_no_pmon = 0, g_trace = 0;
static int    g_trace_ops = 64;
static long long g_evict_mb = 96;
static int    g_cpu_s0_keeper = 2, g_cpu_s0_cosharer = 6, g_cpu_s0_op = 4;
static int    g_cpu_s1_keeper = 34, g_cpu_s1_cosharer = 38, g_cpu_s1_op = 36;

static const plat_opt_t OPTS[] = {
    { "bdf",        PLAT_OPT_STR, &g_bdf,       "device BDF" },
    { "phase",      PLAT_OPT_STR, &g_phase,     "A|B|C|D (which cells to run)" },
    { "cells",      PLAT_OPT_STR, &g_cells,     "explicit cell id list, overrides --phase" },
    { "passes",     PLAT_OPT_STR, &g_passes,    "comma list; tor_ipq is REQUIRED by the ds" },
    { "map-in",     PLAT_OPT_STR, &g_map_in,    "measured PA->CHA map (set geometry + host pools)" },
    { "blocks",     PLAT_OPT_INT, &g_blocks,    "independent PMON blocks per cell" },
    { "pairs",      PLAT_OPT_INT, &g_pairs,     "paired samples per block per pass" },
    { "lat-blocks", PLAT_OPT_INT, &g_lat_blocks,"independent latency blocks per cell" },
    { "lat-reps",   PLAT_OPT_INT, &g_lat_reps,  "state rebuilds per latency block (x16 lines)" },
    { "hammer-k",   PLAT_OPT_INT, &g_hammer_k,  "CHA probe iterations" },
    { "ncand",      PLAT_OPT_INT, &g_ncand,     "HDM candidate lines to hammer per socket" },
    { "settle-us",  PLAT_OPT_INT, &g_settle_us, "drain between construction and window" },
    { "tail-us",    PLAT_OPT_INT, &g_tail_us,   "0 measures op; nonzero measures total" },
    { "op-ns",      PLAT_OPT_U64, &g_op_ns,     "frozen op-segment length; 0 = --op-ns-file" },
    { "op-ns-file", PLAT_OPT_STR, &g_op_ns_file,"phase A writes the per-opcode window lengths here" },
    { "arena-mb",   PLAT_OPT_U64, &g_arena_mb,  "HDM arena per pool, MiB" },
    { "host-arena-mb", PLAT_OPT_U64, &g_host_arena_mb, "host-DRAM arena per positive-control pool" },
    { "pool-cha",   PLAT_OPT_INT, &g_pool_cha,  "host-DRAM pool home CHA (-1 = any)" },
    { "epsilon",    PLAT_OPT_DBL, &g_epsilon,   "pre-registered resolution target, count/op" },
    { "seed",       PLAT_OPT_U64, &g_seed,      "order/permutation seed" },
    { "evict-mb",   PLAT_OPT_U64, &g_evict_mb,  "silent-evict walk buffer on the RS, MiB" },
    { "trace",      PLAT_OPT_FLAG,&g_trace,     "run the HDM media tap pilot (lower bound by construction)" },
    { "trace-ops",  PLAT_OPT_INT, &g_trace_ops, "device ops per traced cell" },
    { "no-latency", PLAT_OPT_FLAG,&g_no_latency,"skip the latency phase" },
    { "no-pmon",    PLAT_OPT_FLAG,&g_no_pmon,   "skip the counted windows" },
    { "cpu-s0-keeper",   PLAT_OPT_INT, &g_cpu_s0_keeper,   "S0 keeper core" },
    { "cpu-s0-cosharer", PLAT_OPT_INT, &g_cpu_s0_cosharer, "S0 co-sharer core" },
    { "cpu-s0-op",       PLAT_OPT_INT, &g_cpu_s0_op,       "S0 control core" },
    { "cpu-s1-keeper",   PLAT_OPT_INT, &g_cpu_s1_keeper,   "S1 keeper core" },
    { "cpu-s1-cosharer", PLAT_OPT_INT, &g_cpu_s1_cosharer, "S1 co-sharer core" },
    { "cpu-s1-op",       PLAT_OPT_INT, &g_cpu_s1_op,       "S1 control core" },
    { "device-bias", PLAT_OPT_FLAG, &g_device_bias, "REFUSED: this experiment is Host Bias only" },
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
    while (mono_ns() - t0 < ns) __builtin_ia32_pause();
}

/* One MSR read, opened and closed around it -- the same shape rsf_ws_bwlat
 * uses to record 0x620 as found. */
static long long msr_peek(int cpu, uint32_t addr)
{
    int fd = -1;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0 || fd < 0) return -1;
    const uint64_t v = read_msr(fd, addr);
    close(fd);
    return (long long)v;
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
/* ds section 7. Extending these is append-only; changing what a column MEANS
 * bumps HHB_SCHEMA_VERSION. */

#define H_MATRIX "schema_version,cell_id,case,role,home,bias,holder_socket," \
                 "holder_state,op,hint,write_mode,rsf_history,plotted"
#define H_POOLS  "schema_version,pool_id,line_id,va,pa,hdm_address,hdm_node," \
                 "ls_cha,rs_cha,ls_purity,rs_purity,set_id,channel," \
                 "validation_status,ls_nslice,rs_nslice"
#define H_LAT    "schema_version,run_id,cell_id,case,pool_id,block,sample,pa," \
                 "write_mode,latency_scope,task_ops,issued,responses,cycles," \
                 "clock_hz,latency_ns,gate_flags"
#define H_WIN    "schema_version,run_id,cell_id,case,pool_id,block,pair,arm," \
                 "segment,pass,socket,cha,pmu,box,event,event_code,umask," \
                 "filter,unit,raw_count,open_before_ns,open_after_ns," \
                 "close_before_ns,close_after_ns,time_enabled,time_running," \
                 "read_ok,n_completed,n_planned,window_ns,gate_flags"
#define H_STATE  "schema_version,run_id,cell_id,pool_id,block,pa," \
                 "requested_state,seed_hint,keeper_cpu,cosharer_cpu," \
                 "witness_kind,value,unit,observed_state,gate_flags"
#define H_TRACE  "schema_version,run_id,cell_id,pool_id,block,sample,pa,source," \
                 "channel,clock_domain,timestamp_ticks,timestamp_ns,event," \
                 "raw_address,capture_status"

/* --------------------------------------------------------------- context -- */

/* One arena the arms walk: sixteen lines plus the two CHA indices whose rows
 * the window writer emits. Both pool builders feed this, so the measurement
 * path does not branch on where the lines came from. */
typedef struct {
    char     pool_id[48];
    int      nline;
    volatile uint64_t *va[HHB_POOL_LINES];
    uint64_t pa[HHB_POOL_LINES];
    int      target_hdm;
    int      cha_ls, cha_rs;         /* the single index, or -1 when several  */
    uint8_t  set[2][PLAT_CHA_MAX];   /* [socket] the slices the pool occupies */
    int      nset[2];
    int      ok;
} arena_t;

typedef struct {
    exp_ctx_t    *ctx;
    char          run_id[64];
    tgen_handle_t tg;
    int           have_tg;
    plat_cha_t   *cha;
    ccr_pmon_t   *pm;
    plat_addr_map_t map;
    hhb_pool_t    hdm, hdm_virgin;
    ccr_pool_t    host[2];          /* [ccr_home_t] for the positives */
    int           host_ok[2];
    arena_t       a_hdm, a_virgin, a_host[2];
    plat_buf_t    evict;
    int           have_evict;
    int           hdm_node;
    FILE         *f_matrix, *f_pools, *f_win, *f_lat, *f_state, *f_trace;
    uint64_t      op_ns[CCR_OP_N];
    uint64_t      last_operation_ns;
    unsigned      run_gates;
    int           blk, pr;
    ccr_pass_t    cur_pass;
    uint64_t      rtl_tag;
} run_t;

static run_t R;

/* ------------------------------------------------------------ the actors -- */

static void idle_like_work(uint64_t ns)
{
    uint64_t t0 = mono_ns();
    if (!R.have_tg) { spin_ns(ns); return; }
    const uint64_t guard_ns = 2000;
    while (ns > guard_ns && mono_ns() - t0 < ns - guard_ns)
        tgen_check_ready(&R.tg);
    while (mono_ns() - t0 < ns) __builtin_ia32_pause();
}

/*
 * ONE device demand at @pa. The write path is the difference from
 * ccr_dev_op(): ds section 2 forbids injecting a Write-Barrier into the main
 * measurement, so a plain write is a single unfenced write task and its
 * latency ends on the CAFU's B response (`latency_scope=cafu_b`). The fenced
 * twin keeps the historical actor, so the two timing scopes stay separable.
 */
static int hhb_dev_op(const hhb_cell_t *c, uint64_t pa, uint64_t pattern,
                      ccr_dev_res_t *out)
{
    if (!R.have_tg || !out) return -1;
    if (!ccr_op_is_write(c->op))
        return ccr_dev_op(&R.tg, c->op, pa, c->target_hdm, pattern, out);
    if (c->write_mode == HHB_WR_FENCED)
        return ccr_dev_op(&R.tg, c->op, pa, c->target_hdm, pattern, out);

    tgen_config_t cfg = {
        .address = pa, .pattern = pattern, .times = 1, .stride = 0,
        .cache_hint = ccr_dev_hint(c->op), .is_write = 1,
        .target_hdm = c->target_hdm,
    };
    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t cyc = 0;
    int rc = tgen_run_timed(&R.tg, &cfg, &st, &cyc);
    memset(out, 0, sizeof(*out));
    out->rc = rc; out->status = st; out->cycles = cyc;
    out->ns = tgen_cycles_to_ns(cyc);
    out->completed = (rc == 0 && st == TGEN_STATUS_SUCCESS);
    return rc;
}

static const arena_t *arena_for(const hhb_cell_t *c)
{
    if (c->kind == HHB_KIND_POSITIVE)
        return &R.a_host[strcmp(c->home, "S1") == 0 ? CCR_HOME_LS : CCR_HOME_RS];
    if (c->rsf_history == HHB_RSF_NEVER) return &R.a_virgin;
    return &R.a_hdm;
}

static void state_cfg_for(const hhb_cell_t *c, ccr_state_cfg_t *sc)
{
    int hold = (c->holder == CCR_HOLD_LS);
    memset(sc, 0, sizeof(*sc));
    sc->state        = c->state;
    sc->keeper_cpu   = hold ? g_cpu_s1_keeper   : g_cpu_s0_keeper;
    sc->cosharer_cpu = hold ? g_cpu_s1_cosharer : g_cpu_s0_cosharer;
    sc->home_cpu     = g_cpu_s1_keeper;
    sc->ctor_cpu     = g_cpu_s0_keeper;   /* the frozen `S0_I` constructor */
    sc->m_mode       = LS_M_DRAM;
    sc->i_mode       = LS_I_PLAIN;
}

/*
 * The RS address history, applied with the counters OFF and rebuilt for every
 * arm exactly like the state itself (ds section 4.2).
 *
 * `never_rs` is not implemented here at all: it is a POOL property (the virgin
 * pool the RS has never touched, hhb_pool.h), because any construction step
 * that runs on the RS would be the very access the control excludes.
 */
static int apply_rsf_history(const hhb_cell_t *c, const arena_t *a)
{
    if (c->rsf_history != HHB_RSF_FLUSH && c->rsf_history != HHB_RSF_SILENT)
        return 0;

    /* Give the RS a clean copy first: E on the RS keeper. */
    ccr_state_cfg_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.state        = CCR_ST_E;
    sc.keeper_cpu   = g_cpu_s0_keeper;
    sc.cosharer_cpu = g_cpu_s0_cosharer;
    sc.home_cpu     = g_cpu_s1_keeper;
    sc.ctor_cpu     = g_cpu_s0_keeper;
    sc.m_mode       = LS_M_DRAM;
    sc.i_mode       = LS_I_PLAIN;
    if (ccr_state_build(&sc, (volatile uint64_t *const *)a->va, NULL, a->nline) != 0)
        return -1;

    if (plat_cpu_pin(g_cpu_s0_keeper) != 0) return -1;
    if (c->rsf_history == HHB_RSF_FLUSH) {
        /* An explicit CLFLUSH from the holder core. The host cache is I; what
         * the home and the LS RSF still believe is the measurement. */
        for (int i = 0; i < a->nline; i++)
            ls_seed_line_i(a->va[i], LS_I_PLAIN, 0);
    } else if (R.have_evict) {
        /* A CLEAN copy dropped by capacity leaves no message behind -- that is
         * what makes this rung different from the CLFLUSH one. The walk runs
         * on the RS keeper so the victim is the RS's own hierarchy. */
        volatile uint64_t sink = 0;
        for (size_t ch = 0; ch < R.evict.nchunks; ch++) {
            const plat_chunk_t *k = &R.evict.chunks[ch];
            for (uint64_t off = 0; off + 64 <= k->bytes; off += 64)
                sink += *(volatile uint64_t *)((char *)k->virt + off);
        }
        (void)sink;
    } else {
        return -1;
    }
    ls_settle_us(50);
    return 0;
}

/* ------------------------------------------------------ the counted window -- */

typedef struct {
    int64_t  imc[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS];
    int64_t  m2m[2][PLAT_IMC_MAX_BOX][CCR_M2M_EVTS];
    int64_t  cha[2][PLAT_CHA_MAX][CCR_MAX_EVT];
    uint8_t  imc_ok[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS];
    uint8_t  m2m_ok[2][PLAT_IMC_MAX_BOX][CCR_M2M_EVTS];
    uint64_t en_ns[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS];
    uint64_t run_ns[2][PLAT_IMC_MAX_BOX][CCR_IMC_EVTS];
    uint64_t ns[2];
    ccr_boundary_t bd;
    int      boundary_bad[2];
    uint64_t n_completed;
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

static void acc_take(acc_t *a, const ccr_snap_t *p, const ccr_snap_t *q)
{
    for (int s = 0; s < ccr_pmon_nsock(R.pm); s++) {
        int nb = ccr_pmon_imc_nbox(R.pm, s);
        for (int b = 0; b < nb; b++)
            for (int e = 0; e < CCR_IMC_EVTS; e++) {
                int64_t d = 0; uint64_t en = 0, rn = 0;
                if (ccr_win_imc(p, q, s, b, e, &d, &en, &rn)) {
                    a->imc[s][b][e] += d;
                    a->en_ns[s][b][e] += en;
                    a->run_ns[s][b][e] += rn;
                } else a->imc_ok[s][b][e] = 0;
            }
        int mb = ccr_pmon_m2m_nbox(R.pm, s);
        for (int b = 0; b < mb; b++)
            for (int e = 0; e < CCR_M2M_EVTS; e++) {
                int64_t d = 0;
                if (ccr_win_m2m(p, q, s, b, e, &d, NULL, NULL)) a->m2m[s][b][e] += d;
                else a->m2m_ok[s][b][e] = 0;
            }
    }
    int nev = ccr_pmon_cha_nevt(R.pm);
    if (nev > 0) {
        plat_cha_delta_t d;
        ccr_win_cha_all(R.pm, p, q, &d);
        for (int s = 0; s < ccr_pmon_nsock(R.pm); s++)
            for (int c = 0; c < PLAT_CHA_MAX; c++)
                for (int e = 0; e < nev; e++)
                    a->cha[s][c][e] += plat_cha_at(&d, s, c, e);
    }
}

/*
 * One arm: OFF -> construct -> settle -> baseline snapshot -> ON -> the
 * operations -> OFF -> snapshot. The IDLE arms run the SAME construction and
 * differ only in that they issue barriers instead of the target operation, so
 * what is subtracted is the background of an identically prepared machine.
 */
static int run_arm(const hhb_cell_t *cell, const arena_t *a, int is_work,
                   int is_null, acc_t *acc, uint64_t *lat_ns, int *lat_ok,
                   int extra_prepare)
{
    ccr_state_cfg_t sc;
    state_cfg_for(cell, &sc);
    uint64_t mval[HHB_POOL_LINES];
    for (int i = 0; i < a->nline; i++) mval[i] = 0xD1000000ull + (uint64_t)i;

    ccr_pmon_enable(R.pm, 0);

    int reps = extra_prepare ? 4 : 1;
    for (int r = 0; r < reps; r++) {
        if (apply_rsf_history(cell, a) != 0) return -1;
        if (cell->dev_holder) {
            /* The DEVICE holds the line: empty both device partitions, then
             * seed with the requested hint. The host copy stays I. */
            ccr_dev_res_t f;
            ccr_dev_flush(&R.tg, CCR_FL_HOST, 0, 0, &f);
            ccr_dev_flush(&R.tg, CCR_FL_DEV,  0, 0, &f);
            for (int i = 0; i < a->nline; i++)
                ls_seed_line_i(a->va[i], LS_I_PLAIN, 0);
            ccr_dev_seed_state(&R.tg, cell->state, a->pa, a->nline, a->target_hdm);
        } else {
            if (ccr_state_build(&sc, (volatile uint64_t *const *)a->va,
                                mval, a->nline) != 0) return -1;
        }
    }
    ls_settle_us((unsigned)g_settle_us);
    plat_cpu_pin(g_cpu_s1_op);

    ccr_snap_t s0, s1;
    if (ccr_pmon_snap(R.pm, &s0) != 0) return -1;
    ccr_pmon_enable(R.pm, 1);
    uint64_t t0 = mono_ns();

    if (is_work && !is_null) {
        for (int i = 0; i < a->nline; i++) {
            ccr_dev_res_t d;
            int rc = hhb_dev_op(cell, a->pa[i], 0xDA7A0000ull + (uint64_t)i, &d);
            if (lat_ns) lat_ns[i] = d.ns;
            if (lat_ok) lat_ok[i] = d.completed;
            if (rc == 0 && d.completed) acc->n_completed++;
            else acc->io_ok = 0;
        }
    } else {
        /* The instrument's own MMIO cost, at the same task count: a fenced
         * write invokes two tasks, everything else one. */
        int tasks = (ccr_op_is_write(cell->op) &&
                     cell->write_mode == HHB_WR_FENCED) ? 2 : 1;
        for (int i = 0; i < a->nline * tasks; i++) {
            ccr_dev_res_t d;
            if (ccr_dev_barrier(&R.tg, &d) != 0) acc->io_ok = 0;
        }
        if (is_work && is_null) acc->n_completed += (uint64_t)a->nline;
    }

    uint64_t so_far = mono_ns() - t0;
    uint64_t target = R.op_ns[cell->op];
    if (so_far < target) idle_like_work(target - so_far);
    R.last_operation_ns = mono_ns() - t0;
    if (g_tail_us) spin_ns((uint64_t)g_tail_us * 1000ull);
    ccr_pmon_enable(R.pm, 0);
    if (ccr_pmon_snap(R.pm, &s1) != 0) return -1;
    ccr_pmon_boundary(R.pm, &acc->bd);
    acc_take(acc, &s0, &s1);
    for (int s = 0; s < ccr_pmon_nsock(R.pm); s++) {
        uint64_t ns = acc->bd.close_ns[s] - acc->bd.open_ns[s];
        acc->ns[s] = ns;
        if (!acc->bd.ok[s] || !ns ||
            (acc->bd.open_span_ns[s] + acc->bd.close_span_ns[s]) / 2 > ns / 20)
            acc->boundary_bad[s] = 1;
    }
    return 0;
}

/* -------------------------------------------------------------- csv rows -- */

/* One windows.csv line. `raw == NULL` means the counter was UNAVAILABLE for
 * this window -- a failed read, a missing fd, or enabled != running -- and the
 * field then stays EMPTY. ds section 5.3: an unavailable counter is not a 0. */
static void win_row2(const hhb_cell_t *c, const arena_t *a, const char *arm,
                     int sock, int cha, const char *pmu, const char *box,
                     const char *event, unsigned code, unsigned umask,
                     uint64_t filt, const int64_t *raw, uint64_t en, uint64_t rn,
                     int read_ok, const acc_t *acc, int n_planned)
{
    if (!R.f_win) return;
    char cha_s[16] = "";
    if (cha >= 0) snprintf(cha_s, sizeof(cha_s), "%d", cha);
    char raw_s[32] = "";
    if (raw) snprintf(raw_s, sizeof(raw_s), "%" PRId64, *raw);
    char gates[128];
    unsigned bad = 0;
    if (acc->boundary_bad[sock]) bad |= CCR_G_WINDOW_NULL;
    if (!acc->io_ok)             bad |= CCR_G_COUNTER;
    if (!read_ok)                bad |= CCR_G_COUNTER;
    ccr_gate_str(bad, gates, sizeof(gates));

    fprintf(R.f_win,
        "%d,%s,%s,%s,%s,%d,%d,%s,%s,%s,S%d,%s,%s,%s,%s,0x%02x,0x%02x,0x%" PRIx64
        ",count,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
        ",%" PRIu64 ",%" PRIu64 ",%d,%" PRIu64 ",%d,%" PRIu64 ",%s\n",
        HHB_SCHEMA_VERSION, R.run_id, c->cell_id, c->kase, a->pool_id,
        R.blk, R.pr, arm, g_tail_us ? "total" : "op",
        ccr_pass_name(R.cur_pass), sock, cha_s, pmu, box, event, code, umask,
        filt, raw_s,
        acc->bd.open_ns[sock] - acc->bd.open_span_ns[sock] / 2,
        acc->bd.open_ns[sock] + acc->bd.open_span_ns[sock] / 2,
        acc->bd.close_ns[sock] - acc->bd.close_span_ns[sock] / 2,
        acc->bd.close_ns[sock] + acc->bd.close_span_ns[sock] / 2,
        en, rn, read_ok, acc->n_completed, n_planned, acc->ns[sock], gates);
}

/*
 * Every CHA event twice per socket: once summed over the slices THIS POOL
 * occupies, once over every other active CHA as the leak control. Plus -- in
 * the memory-witness pass only -- the per-box iMC and M2M counters; repeating
 * those in every CHA pass would multiply the file for rows that are the same
 * measurement.
 *
 * The pool row is a SUM over a set, not a slice, because an HDM pool does not
 * always group onto one index (ds section 3 allows the fallback and requires
 * saying so). Occupancy and inserts are summed over the same set, so their
 * ratio is still one mean entry lifetime; `cha` carries the index only when
 * the set has exactly one member.
 */
static void write_win_rows(const hhb_cell_t *c, const arena_t *a,
                           const char *arm, const acc_t *acc, int n_planned)
{
    int nev = ccr_pmon_cha_nevt(R.pm);
    for (int s = 0; s < ccr_pmon_nsock(R.pm); s++) {
        int single = -1;
        if (a->nset[s] == 1)
            for (int cx = 0; cx < PLAT_CHA_MAX; cx++)
                if (a->set[s][cx]) { single = cx; break; }
        for (int e = 0; e < nev; e++) {
            int64_t pool = 0, rest = 0;
            for (int cx = 0; cx < PLAT_CHA_MAX; cx++) {
                if (!ccr_pmon_cha_active(R.pm, s, cx)) continue;
                if (a->set[s][cx]) pool += acc->cha[s][cx][e];
                else               rest += acc->cha[s][cx][e];
            }
            win_row2(c, a, arm, s, single, "cha", "pool",
                     ccr_pmon_cha_evt_name(R.pm, e),
                     ccr_pmon_cha_evt_event(R.pm, e),
                     ccr_pmon_cha_evt_umask(R.pm, e),
                     ccr_pmon_cha_evt_ext(R.pm, e), &pool, 0, 0, 1, acc,
                     n_planned);
            win_row2(c, a, arm, s, -1, "cha", "rest",
                     ccr_pmon_cha_evt_name(R.pm, e),
                     ccr_pmon_cha_evt_event(R.pm, e),
                     ccr_pmon_cha_evt_umask(R.pm, e),
                     ccr_pmon_cha_evt_ext(R.pm, e), &rest, 0, 0, 1, acc,
                     n_planned);
        }
        if (R.cur_pass != CCR_PASS_MEM) continue;

        int nimc = 0, nm2m = 0;
        const plat_imc_evt_t *ie = ccr_pmon_imc_evt(&nimc);
        const plat_imc_evt_t *me = ccr_pmon_m2m_evt(&nm2m);
        for (int b = 0; b < ccr_pmon_imc_nbox(R.pm, s); b++)
            for (int e = 0; e < nimc; e++) {
                char box[24];
                snprintf(box, sizeof(box), "%d", ccr_pmon_imc_box_id(R.pm, s, b));
                int64_t v = acc->imc[s][b][e];
                win_row2(c, a, arm, s, -1, "imc", box, ie[e].name,
                         ie[e].event, ie[e].umask & 0xff, 0,
                         acc->imc_ok[s][b][e] ? &v : NULL,
                         acc->en_ns[s][b][e], acc->run_ns[s][b][e],
                         acc->imc_ok[s][b][e], acc, n_planned);
            }
        for (int b = 0; b < ccr_pmon_m2m_nbox(R.pm, s); b++)
            for (int e = 0; e < nm2m; e++) {
                char box[24];
                snprintf(box, sizeof(box), "%d", ccr_pmon_m2m_box_id(R.pm, s, b));
                int64_t v = acc->m2m[s][b][e];
                win_row2(c, a, arm, s, -1, "m2m", box, me[e].name,
                         me[e].event, me[e].umask & 0xff, 0,
                         acc->m2m_ok[s][b][e] ? &v : NULL, 0, 0,
                         acc->m2m_ok[s][b][e], acc, n_planned);
            }
    }
}

/* -------------------------------------------------------------- latency -- */

/*
 * The latency phase, which is NOT the PMON phase's timing.
 *
 * Every block rebuilds the start state and then issues ONE request per line,
 * so a sample is a DCOH miss on a freshly constructed line rather than the
 * second visit to a line the previous sample warmed. `--lat-reps` rebuilds per
 * block x 16 lines is the sample count the ds asks for (8 x 16 = 128).
 */
static void run_latency_cell(const hhb_cell_t *c)
{
    const arena_t *a = arena_for(c);
    if (!a->ok) {
        plat_report_say(R.ctx->rep, "  latency %s SKIPPED: no pool\n", c->cell_id);
        return;
    }
    ccr_state_cfg_t sc;
    state_cfg_for(c, &sc);
    uint64_t mval[HHB_POOL_LINES];
    for (int i = 0; i < a->nline; i++) mval[i] = 0xD1000000ull + (uint64_t)i;

    plat_dist_t d;
    uint64_t *samp = calloc((size_t)g_lat_blocks * (size_t)g_lat_reps *
                            (size_t)a->nline, sizeof(*samp));
    size_t ns_n = 0;

    for (int blk = 0; blk < g_lat_blocks; blk++) {
        for (int rep = 0; rep < g_lat_reps; rep++) {
            if (apply_rsf_history(c, a) != 0) continue;
            if (c->kind == HHB_KIND_FLUSH || c->dev_holder) {
                ccr_dev_res_t f;
                ccr_dev_flush(&R.tg, CCR_FL_HOST, 0, 0, &f);
                ccr_dev_flush(&R.tg, CCR_FL_DEV,  0, 0, &f);
                for (int i = 0; i < a->nline; i++)
                    ls_seed_line_i(a->va[i], LS_I_PLAIN, 0);
                ccr_dev_seed_state(&R.tg, c->state, a->pa, a->nline, a->target_hdm);
            } else if (ccr_state_build(&sc, (volatile uint64_t *const *)a->va,
                                       mval, a->nline) != 0) {
                continue;
            }
            ls_settle_us((unsigned)g_settle_us);
            plat_cpu_pin(g_cpu_s1_op);

            for (int i = 0; i < a->nline; i++) {
                ccr_dev_res_t r;
                uint64_t floor_ns = 0;
                if (c->kind == HHB_KIND_FLUSH) {
                    ccr_dev_flush(&R.tg, CCR_FL_LINE, a->pa[i], a->target_hdm, &r);
                    ccr_dev_res_t r2;
                    ccr_dev_flush(&R.tg, CCR_FL_LINE, a->pa[i], a->target_hdm, &r2);
                    floor_ns = r2.ns;   /* the empty floor of the same line */
                } else {
                    hhb_dev_op(c, a->pa[i], 0xDA7A0000ull + (uint64_t)i, &r);
                }
                if (r.completed && samp) samp[ns_n++] = r.ns;
                if (R.f_lat)
                    fprintf(R.f_lat,
                        "%d,%s,%s,%s,%s,%d,%d,0x%" PRIx64 ",%s,%s,1,%d,%d,%u,"
                        "%llu,%" PRIu64 ",%s\n",
                        HHB_SCHEMA_VERSION, R.run_id, c->cell_id, c->kase,
                        a->pool_id, blk, rep * a->nline + i, a->pa[i],
                        hhb_wr_name(c->write_mode), hhb_scope_name(c),
                        r.completed, r.completed, r.cycles,
                        (unsigned long long)TGEN_TIMER_HZ, r.ns,
                        r.completed ? "ok" : "G_COMPLETION");
                if (c->kind == HHB_KIND_FLUSH && R.f_lat)
                    fprintf(R.f_lat,
                        "%d,%s,%s,%s@empty_floor,%s,%d,%d,0x%" PRIx64
                        ",%s,%s,1,1,1,0,%llu,%" PRIu64 ",ok\n",
                        HHB_SCHEMA_VERSION, R.run_id, c->cell_id, c->kase,
                        a->pool_id, blk, rep * a->nline + i, a->pa[i],
                        hhb_wr_name(c->write_mode), hhb_scope_name(c),
                        (unsigned long long)TGEN_TIMER_HZ, floor_ns);
            }
        }
    }
    if (samp && ns_n) {
        plat_dist_u64(samp, ns_n, &d);
        plat_report_say(R.ctx->rep,
            "  latency %-5s %-28s n=%zu  p50 %.0f ns  [p25 %.0f, p75 %.0f]  "
            "min %.0f max %.0f (%s)\n",
            c->cell_id, c->kase, ns_n, d.p50, d.p25, d.p75, d.min, d.max,
            hhb_scope_name(c));
    }
    free(samp);
}

/* ---------------------------------------------------------------- trace -- */

/*
 * The HDM media tap pilot (ds section 5.4).
 *
 * IT IS A LOWER BOUND BY CONSTRUCTION, and this run does not get to decide
 * otherwise: the 0x300 frame's BEAT_DONE pop suppresses the next latch, which
 * was reproduced in RTL simulation on 2026-09-08
 * (log/hdm_host_bias_saturation/tap_instrument_check_20260908: 4 injected, 2
 * read out). So every row is written capture_status=lower_bound, a zero AR
 * proves nothing, and one AW does not prove a single write.
 */
static void run_trace_cell(const hhb_cell_t *c)
{
    const arena_t *a = arena_for(c);
    if (!a->ok || !R.f_trace) return;

    hdm_drain_cfg_t dc = { .bdf = g_bdf, .poll_ns = 0, .cap_max = 4096 };
    hdm_drain_t *dr = hdm_drain_start(&dc);
    if (!dr) {
        fprintf(R.f_trace,
            "%d,%s,%s,%s,0,0,,hdm_monitor,,pld_400mhz,,,drain_open_failed,,"
            "unavailable\n",
            HHB_SCHEMA_VERSION, R.run_id, c->cell_id, a->pool_id);
        return;
    }
    ccr_state_cfg_t sc;
    state_cfg_for(c, &sc);
    uint64_t mval[HHB_POOL_LINES];
    for (int i = 0; i < a->nline; i++) mval[i] = 0xD1000000ull + (uint64_t)i;

    /* THE CONSTRUCTION TOUCHES THE SAME MEDIA. A host store that builds the M
     * state is an HDM write, and it lands on the same AXI bus as the demand.
     * So the capture buffer is armed only around the demand loop and disarmed
     * across every rebuild -- the cumulative counters stay whole-window and
     * are reported as such. Even then the split is approximate: the drain
     * thread pops asynchronously, so a beat latched during a rebuild can be
     * appended just after the arm. */
    /* THE CONSTRUCTION TOUCHES THE SAME MEDIA. A host store that builds the M
     * state is an HDM write, and it lands on the same AXI bus as the demand.
     * So the capture is armed only around the demand loop -- and because
     * arming RESETS the fill pointer, each rep's beats are written out before
     * the next rebuild. Even then the split is approximate: the drain thread
     * pops asynchronously, so a beat latched during a rebuild can be appended
     * just after the arm. The cumulative counters stay whole-window and are
     * reported as such. */
    static const char *PH[4] = { "AR", "R", "AW", "B" };
    hdm_drain_run_start(dr);
    int issued = 0, written = 0;
    for (int rep = 0; rep * a->nline < g_trace_ops; rep++) {
        hdm_drain_capture_disarm(dr);
        if (!c->dev_holder &&
            ccr_state_build(&sc, (volatile uint64_t *const *)a->va, mval,
                            a->nline) != 0) break;
        ls_settle_us((unsigned)g_settle_us);
        plat_cpu_pin(g_cpu_s1_op);
        hdm_drain_capture_arm(dr);
        for (int i = 0; i < a->nline; i++) {
            ccr_dev_res_t r;
            hhb_dev_op(c, a->pa[i], 0xDA7A0000ull + (uint64_t)i, &r);
            issued += (r.completed != 0);
        }
        ls_settle_us(2000);
        hdm_drain_capture_disarm(dr);

        const trace_evt_t *ev = hdm_drain_capture_buf(dr);
        unsigned nev = hdm_drain_capture_n(dr);
        for (unsigned k = 0; ev && k < nev; k++) {
            if (ev[k].source != TRC_HDM) continue;
            fprintf(R.f_trace,
                "%d,%s,%s,%s,%d,%u,,hdm_monitor,%s,pld_400mhz,%" PRIu64
                ",%.0f,%s,0x%" PRIx64 ",lower_bound\n",
                HHB_SCHEMA_VERSION, R.run_id, c->cell_id, a->pool_id, rep, k,
                ev[k].sub < 4 ? PH[ev[k].sub] : "?", ev[k].ts,
                (double)ev[k].ts * HDM_DRAIN_NS_PER_TICK,
                ev[k].sub < 4 ? PH[ev[k].sub] : "?", ev[k].addr);
            written++;
        }
    }
    ls_settle_us(5000);
    hdm_drain_run_stop(dr);

    hdm_drain_counts_t cnt;
    memset(&cnt, 0, sizeof(cnt));
    hdm_drain_counts(dr, &cnt);
    plat_report_say(R.ctx->rep,
        "  trace %s: %d ops issued; WHOLE-WINDOW AR %llu R %llu AW %llu B %llu "
        "(construction included); %d beat(s) captured inside the demand loops; "
        "cap_lost %llu; err %d -- LOWER BOUND (BEAT_DONE pop defect)\n",
        c->cell_id, issued, (unsigned long long)cnt.hdm_ar,
        (unsigned long long)cnt.hdm_r, (unsigned long long)cnt.hdm_aw,
        (unsigned long long)cnt.hdm_b, written, (unsigned long long)cnt.cap_lost,
        hdm_drain_err(dr));
    fprintf(R.f_trace,
        "%d,%s,%s,%s,0,0,,hdm_monitor,summary,pld_400mhz,,,"
        "issued=%d;window_ar=%llu;window_r=%llu;window_aw=%llu;window_b=%llu;"
        "demand_captured=%d;cap_lost=%llu,,lower_bound\n",
        HHB_SCHEMA_VERSION, R.run_id, c->cell_id, a->pool_id, issued,
        (unsigned long long)cnt.hdm_ar, (unsigned long long)cnt.hdm_r,
        (unsigned long long)cnt.hdm_aw, (unsigned long long)cnt.hdm_b, written,
        (unsigned long long)cnt.cap_lost);
    hdm_drain_stop(dr);
}

/* --------------------------------------------------------------- phase A -- */

static int cell_selected(const hhb_cell_t *c);

/* The sacrificial state check, on THIS process's actual pools (ds section 3).
 * Timing a keeper store to tell E from S destroys the state it proves, so it
 * never runs in front of a measured operation. */
static void run_state_witness(const hhb_cell_t *cells, int n)
{
    for (int i = 0; i < n; i++) {
        const hhb_cell_t *c = &cells[i];
        if (!cell_selected(c) || c->dev_holder || c->state == CCR_ST_I) continue;
        const arena_t *a = arena_for(c);
        if (!a->ok) continue;
        ccr_state_cfg_t sc, ec;
        state_cfg_for(c, &sc);
        ec = sc;
        ec.state = CCR_ST_E;
        ccr_witness_t ew = { 0 }, w = { 0 };
        if (ccr_state_witness(&ec, (volatile uint64_t *const *)a->va,
                              a->nline, 0.0, &ew) != 0) continue;
        if (ccr_state_witness(&sc, (volatile uint64_t *const *)a->va,
                              a->nline, ew.keeper_store_ns, &w) != 0) continue;
        if (!ew.ok || !w.ok) R.run_gates |= CCR_G_STATE_DATA;
        if (R.f_state) {
            const char *kinds[3] = { "keeper_store_ns", "cosharer_load_ns",
                                     "keeper_load_ns" };
            double vals[3] = { w.keeper_store_ns, w.cosharer_load_ns,
                               w.keeper_load_ns };
            for (int k = 0; k < 3; k++)
                fprintf(R.f_state,
                    "%d,%s,%s,%s,0,0x%" PRIx64 ",%s,%s,%d,%d,%s,%.3f,ns,%s,%s\n",
                    HHB_SCHEMA_VERSION, R.run_id, c->cell_id, a->pool_id,
                    a->pa[0], ccr_state_name(c->state), "host_construction",
                    sc.keeper_cpu, sc.cosharer_cpu, kinds[k], vals[k],
                    w.ok ? ccr_state_name(c->state) : "unavailable",
                    w.ok ? "ok" : "G_STATE_DATA");
            fprintf(R.f_state,
                "%d,%s,%s,%s,0,0x%" PRIx64 ",E,reference,%d,%d,"
                "reference_e_store_ns,%.3f,ns,E,%s\n",
                HHB_SCHEMA_VERSION, R.run_id, c->cell_id, a->pool_id, a->pa[0],
                ec.keeper_cpu, ec.cosharer_cpu, ew.keeper_store_ns,
                ew.ok ? "ok" : "G_STATE_DATA");
        }
        plat_report_say(R.ctx->rep,
            "  witness %-5s %-28s store %.1f ns (E ref %.1f) %s %s\n",
            c->cell_id, c->kase, w.keeper_store_ns, ew.keeper_store_ns,
            w.ok ? "PASS" : "FAIL", w.note);
    }
}

static int op_ns_load(const char *path)
{
    if (!path || !path[0]) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int got = 0;
    char name[64];
    unsigned long long v;
    while (fscanf(f, "%63s %llu", name, &v) == 2)
        for (int i = 0; i < CCR_OP_N; i++)
            if (!strcmp(name, ccr_op_name((ccr_op_t)i))) { R.op_ns[i] = v; got++; }
    fclose(f);
    return got > 0 ? 0 : -1;
}

static int op_ns_save(const char *path)
{
    if (!path || !path[0]) return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    for (int i = 0; i < CCR_OP_N; i++)
        fprintf(f, "%s %" PRIu64 "\n", ccr_op_name((ccr_op_t)i), R.op_ns[i]);
    fclose(f);
    return 0;
}

/*
 * Phase A. Nothing here is a matrix result; it is what has to pass before one
 * can be believed (ds section 4.3): the pools and their two-sided CHA
 * grouping, the frozen per-opcode window length, the state witness, the
 * preparation null, and the host-DRAM positives that give the OSB / IPQ / RRQ
 * classes a signal this run has actually seen.
 */
static int run_phase_a(const hhb_cell_t *cells, int n)
{
    if (!R.a_hdm.ok) {
        fprintf(stderr, "phase A: no HDM pool, nothing to calibrate\n");
        return -1;
    }
    ccr_pmon_program(R.pm, CCR_PASS_MEM);
    R.cur_pass = CCR_PASS_MEM;

    /* ---- the op-segment length of each opcode --------------------------- */
    for (int o = 0; o < CCR_OP_N; o++) {
        const hhb_cell_t *c = NULL;
        for (int i = 0; i < n && !c; i++)
            if (cells[i].kind == HHB_KIND_DEMAND && cells[i].op == (ccr_op_t)o &&
                cells[i].state == CCR_ST_I) c = &cells[i];
        if (!c) continue;
        enum { NCAL = 5 };
        uint64_t cal[NCAL];
        int ncal = 0;
        for (int k = 0; k < NCAL; k++) {
            acc_t a;
            acc_init(&a);
            if (run_arm(c, &R.a_hdm, 1, 0, &a, NULL, NULL, 0) != 0) break;
            cal[ncal++] = R.last_operation_ns;
        }
        if (!ncal) continue;
        plat_dist_t d;
        plat_dist_u64(cal, (size_t)ncal, &d);
        R.op_ns[o] = (uint64_t)(d.p50 + 0.5);
        char key[64];
        snprintf(key, sizeof(key), "op_ns_%s", ccr_op_name((ccr_op_t)o));
        plat_report_kv_int(R.ctx->rep, key, (long long)R.op_ns[o]);
        plat_report_say(R.ctx->rep,
            "  op_ns[%s] = %" PRIu64 " ns (n=%d, min %.0f max %.0f, spread %.1f%%)\n",
            ccr_op_name((ccr_op_t)o), R.op_ns[o], ncal, d.min, d.max,
            d.p50 > 0 ? 100.0 * (d.max - d.min) / d.p50 : 0.0);
    }
    if (op_ns_save(g_op_ns_file) == 0)
        plat_report_say(R.ctx->rep, "  frozen the op-segment lengths into %s\n",
                        g_op_ns_file);

    /* ---- the state witness ---------------------------------------------- */
    run_state_witness(cells, n);

    /* ---- the preparation null ------------------------------------------- *
     * Two idle arms whose ONLY difference is that one prepares four times.
     * If preparation leaked into the counted window, null_b would read about
     * four times null_a, and the reducer -- the same one the matrix uses --
     * would see it. */
    {
        hhb_cell_t nc = cells[0];
        snprintf(nc.cell_id, sizeof(nc.cell_id), "NULL01");
        for (int blk = 0; blk < g_blocks; blk++)
            for (int pr = 0; pr < g_pairs; pr++) {
                acc_t a1, a4, a2;
                acc_init(&a1); acc_init(&a4); acc_init(&a2);
                R.blk = blk; R.pr = pr;
                if (run_arm(&nc, &R.a_hdm, 0, 1, &a1, NULL, NULL, 0) != 0) break;
                if (run_arm(&nc, &R.a_hdm, 1, 1, &a4, NULL, NULL, 1) != 0) break;
                if (run_arm(&nc, &R.a_hdm, 0, 1, &a2, NULL, NULL, 0) != 0) break;
                a4.n_completed = (uint64_t)R.a_hdm.nline;
                write_win_rows(&nc, &R.a_hdm, "idle_before", &a1, R.a_hdm.nline);
                write_win_rows(&nc, &R.a_hdm, "work",        &a4, R.a_hdm.nline);
                write_win_rows(&nc, &R.a_hdm, "idle_after",  &a2, R.a_hdm.nline);
            }
    }
    plat_report_kv_int(R.ctx->rep, "run_gate_flags", (long long)R.run_gates);
    return 0;
}

/* ------------------------------------------------------------- selection -- */

static int cell_selected(const hhb_cell_t *c)
{
    if (g_cells[0]) {
        char needle[32];
        snprintf(needle, sizeof(needle), "%s", c->cell_id);
        const char *p = strstr(g_cells, needle);
        return p != NULL;
    }
    switch (g_phase[0]) {
    /* Phase A validates exactly the states phase B will measure: its op-length
     * calibration and its null pick their own cells, but the state witness
     * runs over this selection, and a witness over nothing is not a check. */
    case 'A': return c->phase == 'B';
    case 'B': return c->phase == 'B';
    case 'D': return c->phase == 'B';         /* the robustness repeat */
    default:  return 1;                       /* C: everything */
    }
}

static int pass_selected(ccr_pass_t p)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "%s", ccr_pass_name(p));
    return strstr(g_passes, needle) != NULL;
}

static void write_matrix(const hhb_cell_t *cells, int n)
{
    if (!R.f_matrix) return;
    for (int i = 0; i < n; i++) {
        const hhb_cell_t *c = &cells[i];
        fprintf(R.f_matrix, "%d,%s,%s,%s,%s,host,%s,%s,%s,0x%x,%s,%s,%d\n",
                HHB_SCHEMA_VERSION, c->cell_id, c->kase, hhb_kind_name(c->kind),
                c->home,
                c->dev_holder ? "device" : ccr_holder_name(c->holder),
                ccr_state_name(c->state), ccr_op_name(c->op),
                ccr_dev_hint(c->op), hhb_wr_name(c->write_mode),
                hhb_rsf_name(c->rsf_history), c->plotted);
    }
}

static void arena_from_hdm(arena_t *a, const hhb_pool_t *p)
{
    memset(a, 0, sizeof(*a));
    snprintf(a->pool_id, sizeof(a->pool_id), "%s", p->pool_id);
    a->nline = p->nline;
    for (int i = 0; i < p->nline; i++) { a->va[i] = p->line[i].va; a->pa[i] = p->line[i].pa; }
    a->target_hdm = 1;
    a->cha_ls = p->want_ls_cha;
    a->cha_rs = p->want_rs_cha;
    for (int i = 0; i < p->nline; i++) {
        int c = p->line[i].ls_cha;
        if (c >= 0 && c < PLAT_CHA_MAX && !a->set[1][c]) { a->set[1][c] = 1; a->nset[1]++; }
        c = p->line[i].rs_cha;
        if (c >= 0 && c < PLAT_CHA_MAX && !a->set[0][c]) { a->set[0][c] = 1; a->nset[0]++; }
    }
    a->ok = hhb_pool_verified(p);
}

static void arena_from_host(arena_t *a, const ccr_pool_t *p, int ok)
{
    memset(a, 0, sizeof(*a));
    snprintf(a->pool_id, sizeof(a->pool_id), "%s", p->pool_id);
    a->nline = p->nline;
    for (int i = 0; i < p->nline; i++) { a->va[i] = p->line[i].va; a->pa[i] = p->line[i].pa; }
    a->target_hdm = 0;
    a->cha_ls = p->nline ? p->line[0].cha_req : -1;
    a->cha_rs = p->want_cha;
    for (int i = 0; i < p->nline; i++) {
        int c = p->line[i].cha_req;
        if (c >= 0 && c < PLAT_CHA_MAX && !a->set[1][c]) { a->set[1][c] = 1; a->nset[1]++; }
        c = p->line[i].cha_home;
        if (c >= 0 && c < PLAT_CHA_MAX && !a->set[0][c]) { a->set[0][c] = 1; a->nset[0]++; }
    }
    a->ok = ok && p->nline == CCR_POOL_LINES;
}

static void write_pools(void)
{
    if (!R.f_pools) return;
    const hhb_pool_t *pools[2] = { &R.hdm, &R.hdm_virgin };
    for (int k = 0; k < 2; k++) {
        const hhb_pool_t *p = pools[k];
        for (int i = 0; i < p->nline; i++)
            fprintf(R.f_pools,
                "%d,%s,%d,%p,0x%" PRIx64 ",1,%d,%d,%d,,,%u,hdm,%s,%d,%d\n",
                HHB_SCHEMA_VERSION, p->pool_id, i, (void *)p->line[i].va,
                p->line[i].pa, p->node, p->line[i].ls_cha, p->line[i].rs_cha,
                p->line[i].set_id, p->validation_status, p->ls_nset,
                p->rs_nset);
    }
    for (int h = 0; h < 2; h++) {
        const ccr_pool_t *p = &R.host[h];
        for (int i = 0; i < p->nline; i++)
            fprintf(R.f_pools,
                "%d,%s,%d,%p,0x%" PRIx64 ",0,%d,%d,%d,%.3f,,%u,host_dram,%s,"
                "%d,%d\n",
                HHB_SCHEMA_VERSION, p->pool_id, i, (void *)p->line[i].va,
                p->line[i].pa, p->home_node, p->line[i].cha_req,
                p->line[i].cha_home, p->line[i].purity, p->line[i].set_id,
                R.host_ok[h] ? "host_verified" : "host_refused",
                R.a_host[h].nset[1], R.a_host[h].nset[0]);
    }
}

/* ------------------------------------------------------------------ main -- */

int main(int argc, char **argv)
{
    plat_pre_cfg_t pre = {
        .need_root = 1, .need_msr = 1, .need_bar = 1,
        .bdf = NULL, .unfreeze_pmon = 1,
    };
    memset(&R, 0, sizeof(R));
    R.ctx = exp_init(argc, argv, "hdm_hb_refresh_probe",
                     "HDM Host-Bias device-demand breakdown refresh "
                     "(ds 2026-09-09-hdm-host-bias-breakdown-refresh)", OPTS, &pre);
    if (!R.ctx) return 1;

    if (g_device_bias) {
        fprintf(stderr,
            "REFUSED: --device-bias. This experiment is Host Bias only.\n"
            "  There is no software bias management on this rig; host access to\n"
            "  HDM concurrent with device-bias access is a known server-crash\n"
            "  condition, and Device Bias is the user's LAST scheduled rig work.\n"
            "  See CLAUDE.md and ds sections 4.2 and 9.\n");
        plat_report_kv(R.ctx->rep, "device_bias_status", "refused_not_implemented");
        exp_finish(R.ctx);
        return 2;
    }
    /* Phase A programs the memory pass only (it calibrates the window and
     * runs the null), so the requirement lands on the phases that actually
     * sweep the matrix. The driver enforces it on the whole campaign. */
    if (g_phase[0] != 'A' && !pass_selected(CCR_PASS_TOR_IPQ) && !g_no_pmon) {
        fprintf(stderr,
            "REFUSED: --passes has no tor_ipq. ds section 5.1 makes the holder\n"
            "  IPQ OCCUPANCY pass required for this refresh; inserts alone are\n"
            "  not a residency and were already available before this run.\n");
        exp_finish(R.ctx);
        return 2;
    }
    plat_report_kv(R.ctx->rep, "device_bias_status", "refused_not_implemented");
    plat_report_kv(R.ctx->rep, "spec",
                   "doc/specs/2026-09-09-hdm-host-bias-breakdown-refresh-ds.zh.md");
    plat_report_kv_int(R.ctx->rep, "schema_version", HHB_SCHEMA_VERSION);
    plat_report_kv_dbl(R.ctx->rep, "epsilon", g_epsilon);
    plat_report_kv(R.ctx->rep, "bias", "host");
    plat_report_kv(R.ctx->rep, "write_mode_main", "plain");

    {   /* run_id identifies the RUN, so a phase directory carries its parent
         * too: "v1_20260909/phaseC", not the bare "phaseC" that every campaign
         * would share. */
        const char *dir = R.ctx->out_dir ? R.ctx->out_dir : "run";
        const char *b = strrchr(dir, '/');
        if (b && !strncmp(b + 1, "phase", 5)) {
            const char *a = b;
            while (a > dir && a[-1] != '/') a--;
            snprintf(R.run_id, sizeof(R.run_id), "%s", a);
        } else {
            snprintf(R.run_id, sizeof(R.run_id), "%s", b ? b + 1 : dir);
        }
    }
    plat_report_kv(R.ctx->rep, "run_id", "%s", R.run_id);

    hhb_cell_t cells[HHB_N_CELLS];
    int ncell = hhb_plan(cells, HHB_N_CELLS);
    if (ncell != HHB_N_CELLS) {
        fprintf(stderr, "the matrix generator produced %d of %d cells\n",
                ncell, HHB_N_CELLS);
        exp_finish(R.ctx);
        return 2;
    }

    R.f_matrix = open_csv(R.ctx->out_dir, "matrix.csv", H_MATRIX);
    R.f_pools  = open_csv(R.ctx->out_dir, "pools.csv",  H_POOLS);
    R.f_win    = open_csv(R.ctx->out_dir, "windows.csv", H_WIN);
    R.f_lat    = open_csv(R.ctx->out_dir, "latency.csv", H_LAT);
    R.f_state  = open_csv(R.ctx->out_dir, "state_witness.csv", H_STATE);
    R.f_trace  = open_csv(R.ctx->out_dir, "trace_events.csv", H_TRACE);
    write_matrix(cells, ncell);

    if (R.ctx->dry_run) {
        int sel = 0, pm = 0, lat = 0;
        for (int i = 0; i < ncell; i++) {
            if (!cell_selected(&cells[i])) continue;
            sel++;
            pm  += cells[i].pmon;
            lat += cells[i].latency;
        }
        plat_report_say(R.ctx->rep,
            "dry run: %d cells written (%d plotted); phase %s selects %d "
            "(%d PMON, %d latency); passes: %s; no hardware touched\n",
            ncell, HHB_N_PLOTTED, g_phase, sel, pm, lat, g_passes);
        for (int i = 0; i < ncell; i++)
            plat_report_say(R.ctx->rep, "  %-5s %-28s %-18s %-13s %-12s %s%s\n",
                cells[i].cell_id, cells[i].kase, hhb_kind_name(cells[i].kind),
                hhb_rsf_name(cells[i].rsf_history),
                hhb_wr_name(cells[i].write_mode), hhb_scope_name(&cells[i]),
                cells[i].plotted ? "  [figure]" : "");
        goto done;
    }

    host_timer_calibrate();
    for (int i = 0; i < CCR_OP_N; i++)
        R.op_ns[i] = g_op_ns > 0 ? (uint64_t)g_op_ns : 20000ull;
    if (g_op_ns <= 0 && op_ns_load(g_op_ns_file) == 0) {
        plat_report_kv(R.ctx->rep, "op_ns_source", "%s", g_op_ns_file);
    } else if (g_phase[0] != 'A') {
        plat_report_kv(R.ctx->rep, "op_ns_source", "%s",
            g_op_ns > 0 ? "--op-ns"
                        : "COMPILED-IN DEFAULT (phase A was not run): the idle "
                          "arms will not match the work arm and G_WINDOW_NULL "
                          "will fail");
    }

    /* ---- hardware -------------------------------------------------------- */
    if (tgen_open(&R.tg, g_bdf) != 0) {
        fprintf(stderr, "tgen_open(%s) failed\n", g_bdf);
        goto done;
    }
    R.have_tg = 1;
    tgen_reset(&R.tg);
    if (tgen_check_ready(&R.tg) != 0)
        fprintf(stderr, "WARN: the traffic generator did not come ready\n");
    if (avmm_mem_read64(&R.tg.mem, TIMESTAMP_OFFSET, &R.rtl_tag) != 0)
        R.rtl_tag = 0;
    plat_report_kv(R.ctx->rep, "rtl_timestamp_tag", "0x%016" PRIx64, R.rtl_tag);

    if (hdm_discover(&R.hdm_node) != 0) {
        fprintf(stderr, "REFUSED: no CXL HDM NUMA node discovered\n");
        goto done;
    }
    plat_report_kv_int(R.ctx->rep, "hdm_node", R.hdm_node);

    plat_addr_map_init(&R.map);
    if (plat_addr_map_load(&R.map, g_map_in) != 0) {
        fprintf(stderr, "REFUSED: --map-in %s could not be read\n", g_map_in);
        goto done;
    }
    R.cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!R.cha) { fprintf(stderr, "plat_cha_open failed\n"); goto done; }
    if (plat_cha_set_access_cpu(R.cha, 1, g_cpu_s1_op) < 0) {
        fprintf(stderr, "cannot use the LS control CPU for PMON access\n");
        goto done;
    }
    plat_report_kv_int(R.ctx->rep, "msr_1a4_before_run",
                       plat_cpu_prefetch_read(plat_cpu_first_of_pkg(0)));
    plat_report_kv_int(R.ctx->rep, "msr_1a4_before_run_s1",
                       plat_cpu_prefetch_read(plat_cpu_first_of_pkg(1)));
    {
        const int cpus[6] = { g_cpu_s0_keeper, g_cpu_s0_cosharer, g_cpu_s0_op,
                              g_cpu_s1_keeper, g_cpu_s1_cosharer, g_cpu_s1_op };
        for (int i = 0; i < 6; i++) plat_cpu_prefetch_off(cpus[i]);
        plat_report_kv_int(R.ctx->rep, "prefetch_disabled_cpus",
                           plat_cpu_prefetch_count());
    }
    /* Residency is occupancy/inserts in UNCORE cycles, so the mesh clock has
     * to stand still for the whole run (ds section 3: ratio 23, read back).
     * plat_cha_close() restores it. */
    plat_report_kv_int(R.ctx->rep, "uncore_0x620_before_s0",
                       msr_peek(plat_cpu_first_of_pkg(0), 0x620));
    plat_report_kv_int(R.ctx->rep, "uncore_0x620_before_s1",
                       msr_peek(plat_cpu_first_of_pkg(1), 0x620));
    plat_cha_uncore_pin(R.cha, 0x17);
    plat_report_kv_int(R.ctx->rep, "uncore_0x620_pinned_s0",
                       msr_peek(plat_cpu_first_of_pkg(0), 0x620));
    plat_report_kv_int(R.ctx->rep, "uncore_0x620_pinned_s1",
                       msr_peek(plat_cpu_first_of_pkg(1), 0x620));

    /* ---- pools ----------------------------------------------------------- */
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

        hhb_pool_cfg_t pc = {
            .node = R.hdm_node, .arena_bytes = (size_t)g_arena_mb << 20,
            .cpu_ls = g_cpu_s1_op, .cpu_rs = g_cpu_s0_op,
            .cha = R.cha, .cha_slot = 0, .hammer_k = g_hammer_k,
            .ncand = g_ncand, .probe_rs = 1, .map = &R.map,
            .seed = (uint64_t)g_seed,
        };
        if (hhb_pool_build(&pc, &R.hdm) != 0)
            fprintf(stderr, "the HDM pool could not be built\n");
        arena_from_hdm(&R.a_hdm, &R.hdm);

        /* The virgin pool for `never_rs`: LS-hammered only, and its lines are
         * excluded from the main pool so the two histories cannot collide. */
        uint64_t avoid[HHB_POOL_LINES];
        for (int i = 0; i < R.hdm.nline; i++) avoid[i] = R.hdm.line[i].pa;
        pc.probe_rs = 0;
        pc.seed = (uint64_t)g_seed + 977;
        pc.avoid_pa = avoid;
        pc.navoid = R.hdm.nline;
        if (hhb_pool_build(&pc, &R.hdm_virgin) != 0)
            fprintf(stderr, "the virgin HDM pool could not be built\n");
        arena_from_hdm(&R.a_virgin, &R.hdm_virgin);
        /* A virgin pool has no RS index by construction, so hhb_pool_verified
         * cannot ask for one: accept it on the LS grouping alone. */
        R.a_virgin.ok = hhb_pool_verified(&R.hdm_virgin);

        /* The host-DRAM positives need real host pools, built by the
         * instrument that already validates them. */
        int nimc = 0, nm2m = 0;
        const plat_imc_evt_t *ie = ipm_imc_evt(&nimc);
        const plat_imc_evt_t *me = ipm_m2m_evt(&nm2m);
        for (int h = 0; h < 2; h++) {
            int sock = (h == CCR_HOME_LS) ? 1 : 0;
            plat_imc_t *imc = plat_imc_open(sock, ie, nimc);
            plat_imc_t *m2m = plat_m2m_open(sock, me, nm2m);
            if (!imc) { if (m2m) plat_imc_close(m2m); continue; }
            ccr_pool_cfg_t hp = {
                .home = (ccr_home_t)h, .home_node = sock,
                .probe_cpu_home = sock ? g_cpu_s1_op : g_cpu_s0_op,
                .probe_cpu_ls = g_cpu_s1_op,
                .arena_bytes = (uint64_t)g_host_arena_mb << 20,
                .page = PLAT_PAGE_2M, .want_cha = g_pool_cha, .want_box = -1,
                .hammer_k = g_hammer_k, .class_ops = 4000,
                .settle_us = g_settle_us, .map = &R.map,
                .cha = R.cha, .cha_slot = 0, .imc = imc, .m2m = m2m,
                .tgen = &R.tg, .seed = (uint64_t)g_seed + (uint64_t)h,
            };
            for (int attempt = 0; attempt < 2; attempt++) {
                if (attempt == 1) {
                    if (hp.want_cha < 0) break;
                    ccr_pool_free(&R.host[h]);
                    hp.want_cha = -1;
                }
                int rc = ccr_pool_build(&hp, &R.host[h]);
                R.host_ok[h] = (rc == 0 && ccr_pool_verified(&R.host[h]));
                if (R.host_ok[h]) break;
            }
            arena_from_host(&R.a_host[h], &R.host[h], R.host_ok[h]);
            plat_report_say(R.ctx->rep, "host pool %s: %d/%d lines cha=%d %s\n",
                            ccr_home_label((ccr_home_t)h), R.host[h].nline,
                            CCR_POOL_LINES, R.host[h].want_cha,
                            R.host_ok[h] ? "VERIFIED" : "REFUSED");
            plat_imc_close(imc);
            if (m2m) plat_imc_close(m2m);
        }
        plat_cha_shutter(R.cha, 1);
    }
    write_pools();
    plat_report_say(R.ctx->rep,
        "HDM pool: %d lines, grouping=%s ls_cha=%d rs_cha=%d %s | virgin: %d "
        "lines ls_cha=%d %s\n",
        R.hdm.nline, R.hdm.validation_status, R.hdm.want_ls_cha,
        R.hdm.want_rs_cha, R.a_hdm.ok ? "VERIFIED" : "REFUSED",
        R.hdm_virgin.nline, R.hdm_virgin.want_ls_cha,
        R.a_virgin.ok ? "VERIFIED" : "REFUSED");
    plat_report_kv(R.ctx->rep, "hdm_pool_validation", "%s", R.hdm.validation_status);
    plat_report_kv_int(R.ctx->rep, "hdm_pool_ls_cha", R.hdm.want_ls_cha);
    plat_report_kv_int(R.ctx->rep, "hdm_pool_rs_cha", R.hdm.want_rs_cha);
    if (!R.a_hdm.ok) R.run_gates |= CCR_G_TOPOLOGY_MAP;

    /* The RS eviction buffer for the silent-evict rung. */
    if (plat_buf_alloc(&R.evict, (uint64_t)g_evict_mb << 20, 0, PLAT_PAGE_2M) == 0)
        R.have_evict = 1;
    else
        fprintf(stderr, "WARN: no RS eviction buffer; silent_evict cells fail\n");

    R.pm = ccr_pmon_open(R.cha, PLAT_CHA_SOCKETS);
    if (!R.pm) { fprintf(stderr, "ccr_pmon_open failed\n"); goto done; }
    plat_report_kv_int(R.ctx->rep, "pmon_unavailable", ccr_pmon_unavailable(R.pm));

    if (g_phase[0] == 'A') {
        run_phase_a(cells, ncell);
        goto done;
    }

    /* ---- the matrix ------------------------------------------------------ */
    run_state_witness(cells, ncell);

    uint64_t t_start = mono_ns();
    if (!g_no_pmon) {
        typedef struct { int cell, pass; } unit_t;
        unit_t *unit = calloc((size_t)ncell * CCR_PASS_N, sizeof(*unit));
        int nunit = 0;
        for (int i = 0; i < ncell; i++) {
            if (!cell_selected(&cells[i]) || !cells[i].pmon) continue;
            if (!arena_for(&cells[i])->ok) continue;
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

        long done_units = 0;
        for (int blk = 0; blk < g_blocks; blk++) {
            uint64_t s = (uint64_t)g_seed * 1000003ull + (uint64_t)blk;
            for (int i = nunit - 1; i > 0; i--) {
                int j = (int)(rnd(&s) % (uint64_t)(i + 1));
                unit_t t = unit[i]; unit[i] = unit[j]; unit[j] = t;
            }
            for (int u = 0; u < nunit; u++) {
                const hhb_cell_t *demand = &cells[unit[u].cell];
                ccr_pass_t pass = (ccr_pass_t)unit[u].pass;
                const arena_t *a = arena_for(demand);
                if (ccr_pmon_program(R.pm, pass) < 0) continue;
                R.cur_pass = pass;

                for (int control = 0; control < 2; control++) {
                    hhb_cell_t nc = *demand;
                    const hhb_cell_t *cell = demand;
                    if (control) {
                        snprintf(nc.cell_id, sizeof(nc.cell_id), "NULL_%s",
                                 demand->cell_id);
                        cell = &nc;
                    }
                    for (int pr = 0; pr < g_pairs; pr++) {
                        acc_t before, work, after;
                        acc_init(&before); acc_init(&work); acc_init(&after);
                        R.blk = blk; R.pr = pr;
                        if (run_arm(cell, a, 0, control, &before, NULL, NULL, 0) != 0) break;
                        if (run_arm(cell, a, 1, control, &work, NULL, NULL, 0) != 0) break;
                        if (run_arm(cell, a, 0, control, &after, NULL, NULL, 0) != 0) break;
                        write_win_rows(cell, a, "idle_before", &before, a->nline);
                        write_win_rows(cell, a, "work",        &work,   a->nline);
                        write_win_rows(cell, a, "idle_after",  &after,  a->nline);
                    }
                }
                done_units++;
                if ((done_units % 20) == 0)
                    plat_report_say(R.ctx->rep, "  block %d: %ld/%d units, %.1f s\n",
                                    blk, done_units, nunit,
                                    (double)(mono_ns() - t_start) / 1e9);
            }
        }
        free(unit);
    }

    if (!g_no_latency) {
        plat_report_say(R.ctx->rep, "latency phase\n");
        for (int i = 0; i < ncell; i++) {
            if (!cell_selected(&cells[i]) || !cells[i].latency) continue;
            run_latency_cell(&cells[i]);
        }
    }

    if (g_trace) {
        plat_report_say(R.ctx->rep, "media tap pilot (lower bound)\n");
        for (int i = 0; i < ncell; i++) {
            if (!cell_selected(&cells[i]) || !cells[i].plotted) continue;
            run_trace_cell(&cells[i]);
        }
    }

    plat_report_kv_dbl(R.ctx->rep, "run_seconds",
                       (double)(mono_ns() - t_start) / 1e9);
    plat_report_kv_int(R.ctx->rep, "run_gate_flags", (long long)R.run_gates);

done:
    if (R.pm)  ccr_pmon_close(R.pm);
    if (R.cha) { plat_cha_shutter(R.cha, 0); plat_cha_close(R.cha); }
    hhb_pool_free(&R.hdm);
    hhb_pool_free(&R.hdm_virgin);
    for (int h = 0; h < 2; h++) ccr_pool_free(&R.host[h]);
    if (R.have_evict) plat_buf_free(&R.evict);
    if (R.have_tg) {
        /* Leave both device partitions empty behind us. */
        ccr_dev_res_t r;
        ccr_dev_flush(&R.tg, CCR_FL_HOST, 0, 0, &r);
        ccr_dev_flush(&R.tg, CCR_FL_DEV,  0, 0, &r);
        tgen_set_mode(&R.tg, 0);
        tgen_close(&R.tg);
    }
    if (R.f_matrix) fclose(R.f_matrix);
    if (R.f_pools)  fclose(R.f_pools);
    if (R.f_win)    fclose(R.f_win);
    if (R.f_lat)    fclose(R.f_lat);
    if (R.f_state)  fclose(R.f_state);
    if (R.f_trace)  fclose(R.f_trace);
    return exp_finish(R.ctx) == 0 ? 0 : 1;
}
