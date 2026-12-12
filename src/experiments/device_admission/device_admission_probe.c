/**
 * File: src/experiments/device_admission/device_admission_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The device_admission runner. Two experiments share it:
 *
 *     --experiment replacement   the SAME target batch fetched twice, once into
 *                                an empty DCOH host cache and once into one
 *                                whose buckets are already full, so the only
 *                                thing that changes is whether an install has
 *                                to pick a victim.
 *     --experiment window        the same stream under a configured global AXI
 *                                outstanding cap. REFUSED on a bitstream with
 *                                no limiter -- see the note at da_window_check().
 *
 *   Design authority (methodology; no measured number may be quoted from it):
 *     doc/specs/2026-09-08-device-allocation-replacement-ds.zh.md
 *     doc/specs/2026-09-08-device-outstanding-window-ds.zh.md   (schema, gates)
 *     doc/specs/2026-09-08-device-admission-plan.zh.md          (task order)
 *   Results owner: doc/opened_issues/device_admission/README.md
 *
 *   ONE TRIAL IS ONE COLD PASS. The batch is finite and it is walked exactly
 *   once: the second lap over the same addresses would be DCOH hits, which is
 *   the one thing that would make a "no replacement" fill look arbitrarily
 *   fast. Every trial therefore rebuilds its own start state -- flush, then
 *   optionally prefill, then one pass -- and the preparation traffic is kept
 *   out of the measured cohort by arming BSTAT after it.
 */
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_pmon.h"
#include "coherence/instruments.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "exp.h"
#include "experiments/device_admission/da_addr.h"
#include "experiments/device_admission/da_metrics.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_timer.h"
#include "platform/plat_walk.h"

/* The frozen schema (window ds section 7), 76 columns, verbatim and in order.
 * tests/unit/da_schema_test.py pins it; the replacement experiment adds no
 * column of its own -- it uses `regime` and `phase`. */
#define DA_SCHEMA_VERSION 1
#define DA_CSV_HEADER \
    "schema_version,run_id,cell_id,experiment,row,op,hint,ports,window_scope," \
    "window_bytes,alloc_bytes,max_outstanding,regime,rep,phase,counter_group," \
    "axi_hz,cha_hz,measure_cycles,host_window_ns,issued_ops,completed_ops," \
    "outstanding_start,outstanding_end,outstanding_acc,outstanding_mean," \
    "outstanding_max,reserved_max,p0_req_valid,p0_req_stall,p0_req_fire," \
    "p1_req_valid,p1_req_stall,p1_req_fire,p0_window_blocked,p1_window_blocked," \
    "p0_limiter_other_idle,p1_limiter_other_idle,p0_producer_idle,p1_producer_idle," \
    "p0_w_valid,p0_w_stall,p0_w_fire,p1_w_valid,p1_w_stall,p1_w_fire," \
    "request_valid_duty,ip_backpressure_frac,ip_backpressure_cycles_frac," \
    "ip_backpressure_ns_per_req,window_blocked_frac,accepted_gb_s,achieved_mops," \
    "achieved_gb_s,completion_latency_mean_ns,host_source,host_tor_mean_entries," \
    "requester_tor_mean_entries,host_tor_residency_ns,host_prq_inserts," \
    "host_prq_inserts_per_op,host_prq_rejects_per_insert,host_sf_evictions_per_op," \
    "imc_cas_rd_per_op,imc_cas_wr_per_op,cxl_req_inserts_per_op,cxl_req_ne_frac," \
    "cxl_req_full_frac,link_util_h2d,link_util_d2h,hmc_installs,hmc_evictions," \
    "boundary_overhead_frac,valid,gate_flags,raw_path\n"

#define DA_MAX_TRIALS 256

typedef struct {
    /* --- cli --- */
    const char *bdf, *experiment, *row, *op_s, *prefill_s, *regime_s, *order_s;
    const char *bucket_s, *tag_s, *geom_art, *counter_group;
    long long   batch_lines, target_seed, max_outstanding;
    int         ways, hmc_lines, trials, rep, pmon_socket, ctrl_cpu, calibrate, no_pmon;
    long long   uncore_ratio;
    /* --- resolved --- */
    exp_ctx_t     *ctx;
    tgen_handle_t  h;
    int            opened, node, hdm_node;
    bw_buf_t      *win;
    uint64_t       win_pa, win_va;
    da_geom_t      geom;
    da_plan_t      plan;
    da_geom_qc_t   qc;
    uint8_t        hint4, prefill4;
    int            is_write;
    double         cha_hz;
    char           run_id[64];
    long           ncells, nbad;
} da_t;

static da_t G;

/* ------------------------------------------------------------------------- */
/* op vocabulary                                                             */
/* ------------------------------------------------------------------------- */

static int op_hint(const char *s, uint8_t *hint4, int *is_write)
{
    if (!strcmp(s, "rd_shared")) { *hint4 = TGEN_HINT_RD_SHARED; *is_write = 0; return 0; }
    if (!strcmp(s, "rd_owned"))  { *hint4 = TGEN_HINT_RD_OWNED;  *is_write = 0; return 0; }
    if (!strcmp(s, "rd_nc"))     { *hint4 = TGEN_HINT_RD_NC;     *is_write = 0; return 0; }
    return -1;
}

/* The hint that appears in a figure legend, not the wire opcode: a DCOH hit
 * need not put the named opcode on the link (window ds section 3). */
static const char *op_legend(const char *op)
{
    if (!strcmp(op, "rd_shared")) return "RdShared";
    if (!strcmp(op, "rd_owned"))  return "RdOwn";
    if (!strcmp(op, "rd_nc"))     return "RdCurr";
    return op;
}

/* ------------------------------------------------------------------------- */
/* device open / restore                                                     */
/* ------------------------------------------------------------------------- */

static void da_restore(void)
{
    plat_uncore_restore_all();      /* paired with the pin; safe when never pinned */
    if (G.opened) {
        tgen_status_t st;
        (void)tgen_walk_disarm(&G.h);
        (void)tgen_pressure_disarm(&G.h);
        (void)tgen_set_mode(&G.h, 0);
        (void)tgen_window_set(&G.h, 0);   /* sticky like every other cfg reg */
        (void)tgen_ext_flush_host(&G.h, &st);
        (void)tgen_walk_disarm(&G.h);
    }
}

static void (*g_prev_sigint)(int)  = NULL;
static void (*g_prev_sigterm)(int) = NULL;

static void da_restore_sig(int sig)
{
    da_restore();
    void (*prev)(int) = (sig == SIGINT) ? g_prev_sigint : g_prev_sigterm;
    if (prev && prev != SIG_DFL && prev != SIG_IGN) { prev(sig); return; }
    signal(sig, SIG_DFL);
    raise(sig);
}

/* G_VERSION. A nonzero --max-outstanding needs the global limiter, which is a
 * bitstream feature. tgen_window_probe() is the ONLY thing that separates "the
 * cap was programmed" from "the write vanished into a decoded-but-unhandled
 * register": on an image without the limiter the three window registers read
 * back zero and a cell would land in the CSV as a window measurement that was
 * really unbounded. Refuse, and name the missing piece. */
static int da_window_check(void)
{
    uint64_t cap = 0;
    int version = 0, nwidth = 0;

    if (G.max_outstanding == 0) return 0;
    if (G.max_outstanding > TGEN_WINDOW_N_MAX) {
        fprintf(stderr, "REFUSED: --max-outstanding %lld is above the limiter's %u\n",
                G.max_outstanding, TGEN_WINDOW_N_MAX);
        return -1;
    }
    if (tgen_window_probe(&G.h, &cap, &version, &nwidth) != 0) {
        fprintf(stderr,
            "REFUSED (G_VERSION): --max-outstanding %lld needs the global AXI window\n"
            "  limiter, and TGEN_WINDOW_CAP reads 0x%016" PRIx64 " on this bitstream.\n"
            "  A finite N cannot be configured or read back here, and running unbounded\n"
            "  under the label N=%lld would be a fabricated axis. Load the limiter\n"
            "  bitstream first (doc/specs/2026-09-08-device-admission-plan.zh.md Tasks 1-4).\n",
            G.max_outstanding, cap, G.max_outstanding);
        return -1;
    }
    plat_report_kv(G.ctx->rep, "window_abi", "cap=0x%016" PRIx64 " v%d nwidth=%d", cap, version, nwidth);
    plat_report_kv(G.ctx->rep, "credit_return_policy", "%s", "next_cycle");
    return 0;
}

static int da_device(void)
{
    uint64_t id = 0, ts = 0;
    if (tgen_open(&G.h, G.bdf) != 0) { fprintf(stderr, "REFUSED: tgen_open(%s)\n", G.bdf); return -1; }
    G.opened = 1;
    atexit(da_restore);
    g_prev_sigint  = signal(SIGINT, da_restore_sig);
    g_prev_sigterm = signal(SIGTERM, da_restore_sig);
    if (tgen_walk_probe(&G.h, &id) != 0) {
        fprintf(stderr, "REFUSED: TGEN_WALK_ID = 0x%016" PRIx64 " -- no walker in this bitstream, or the BAR is\n"
                        "  not enabled (sudo setpci -s %s COMMAND=0x006)\n", id, G.bdf);
        return -1;
    }
    (void)avmm_mem_read64(&G.h.mem, TIMESTAMP_OFFSET, &ts);
    plat_report_kv(G.ctx->rep, "bitstream_ts", "0x%016" PRIx64, ts);
    plat_report_kv(G.ctx->rep, "walk_id", "0x%016" PRIx64, id);
    {   /* Record what the limiter says even when this run does not use it: an
         * unbounded row from an image WITH a limiter and one from an image
         * without are different facts about the machine. */
        uint64_t cap = 0; int version = 0, nwidth = 0;
        if (tgen_window_probe(&G.h, &cap, &version, &nwidth) == 0)
            plat_report_kv(G.ctx->rep, "window_capability",
                           "cap=0x%016" PRIx64 " v%d nwidth=%d", cap, version, nwidth);
        else
            plat_report_kv(G.ctx->rep, "window_capability", "%s", "absent");
    }
    (void)tgen_window_set(&G.h, 0);
    (void)tgen_walk_disarm(&G.h);
    (void)tgen_pressure_disarm(&G.h);
    (void)tgen_set_mode(&G.h, 0);
    plat_report_say(G.ctx->rep, "[device] %s TIMESTAMP 0x%016" PRIx64 " TGEN_WALK_ID 0x%016" PRIx64 "\n",
                    G.bdf, ts, id);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* window                                                                    */
/* ------------------------------------------------------------------------- */

static int da_window(void)
{
    if (hdm_discover(&G.hdm_node) != 0) {
        fprintf(stderr, "REFUSED: hdm_discover failed; cannot prove node %d is host-attached\n", G.node);
        return -1;
    }
    if (G.node == G.hdm_node) { fprintf(stderr, "REFUSED: node %d is the HDM node\n", G.node); return -1; }
    G.win = bw_alloc(1ULL << 30, G.node, BW_HP_1G);
    if (!G.win || G.win->hp_bytes != BW_HP_1G || G.win->nchunks != 1) {
        fprintf(stderr, "REFUSED: need ONE 1 GiB hugepage on node %d (got %s).\n"
                "  echo 1 | sudo tee /sys/devices/system/node/node%d/hugepages/hugepages-1048576kB/nr_hugepages\n",
                G.node, G.win ? "a fallback page size" : "nothing", G.node);
        return -1;
    }
    if (bw_buf_pa_outside_node(G.win, G.hdm_node) != 1) {
        fprintf(stderr, "REFUSED: the window overlaps (or cannot be proven outside) the HDM PA range\n");
        return -1;
    }
    G.win_pa = G.win->chunks[0].phys;
    G.win_va = (uint64_t)(uintptr_t)G.win->chunks[0].virt;
    if (G.win_pa & ((1ull << 30) - 1)) {
        fprintf(stderr, "REFUSED: window PA 0x%" PRIx64 " is not 1 GiB aligned\n", G.win_pa);
        return -1;
    }
    memset(G.win->chunks[0].virt, 0, (size_t)1 << 30);
    plat_report_kv(G.ctx->rep, "window_pa", "0x%016" PRIx64, G.win_pa);
    plat_report_kv_int(G.ctx->rep, "node", G.node);
    plat_report_kv_int(G.ctx->rep, "hdm_node", G.hdm_node);
    plat_report_say(G.ctx->rep, "[window] 1 GiB at PA 0x%016" PRIx64 " on node %d (HDM node %d)\n",
                    G.win_pa, G.node, G.hdm_node);
    return 0;
}

static uint64_t pa_to_va(uint64_t pa) { return G.win_va + (pa - G.win_pa); }

/* ------------------------------------------------------------------------- */
/* one launch of one walker family pair (both ports)                         */
/* ------------------------------------------------------------------------- */

typedef struct {
    tgen_batch_result_t res;
    tgen_walk_rb_t      rb[DA_NPORT];
    int                 ok;
    uint32_t            issued, completed;
    /* The iMC bracket, taken around the START..COMPLETION of the batch and
     * NOT around the whole call: programming both engines and reading the 45
     * BSTAT counters back is ~200 us of MMIO, which would put eight times more
     * ambient DRAM traffic inside the window than the batch itself.  MEASURED
     * 2026-09-08: a wide bracket read 0.8-2.5 CAS per op on a stream that can
     * only be 1. */
    uint64_t            cas_rd, cas_wr;
    int                 have_imc;
    double              batch_wall_ns;
} da_launch_t;

static void fam_to_cfg(const da_fam_t *f, uint8_t hint4, int is_write, tgen_config_t *c)
{
    memset(c, 0, sizeof *c);
    c->address    = f->w.base;
    c->stride     = 64;
    c->times      = f->nlines;
    c->cache_hint = hint4;
    c->is_write   = is_write;
    c->target_hdm = 0;      /* host-attached DRAM only; see spec section 9 */
    c->d2h_bypass = 0;
    c->walk.en    = 1;
    c->walk.gray  = 0;
    c->walk.mode  = TGEN_WALK_ISSUE;
    c->walk.m     = f->w.m;
    c->walk.base  = f->w.base;
    memcpy(c->walk.basis, f->w.basis, sizeof c->walk.basis);
}

/* Launch T (or P) on both ports and wait. @bstat may be NULL for preparation
 * traffic: a NULL means "do not arm", which is what keeps the prefill out of
 * the measured cohort. */
static int da_launch(const da_fam_t fam[DA_NPORT], uint8_t hint4, int is_write,
                     tgen_bstat_t *bstat, da_launch_t *o, uint32_t timeout_ms,
                     uint32_t window_n, bw_imc_t *imc)
{
    tgen_config_t c1, c0;
    bw_imc_res_t  i0, i1;
    uint64_t      tb = 0;
    memset(o, 0, sizeof *o);
    fam_to_cfg(&fam[0], hint4, is_write, &c1);
    fam_to_cfg(&fam[1], hint4, is_write, &c0);

    if (tgen_reset(&G.h) != 0 || tgen_check_ready(&G.h) != 0 || tgen_set_mode(&G.h, 0) != 0)
        return -1;
    /* The cap is programmed HERE, on a drained generator, and only for the
     * measured pass -- preparation traffic runs unbounded because it is not in
     * the cohort and its rate is not a result. */
    if (tgen_window_set(&G.h, window_n) != 0) {
        fprintf(stderr, "window_set(%u) failed: %s\n", window_n, strerror(errno));
        return -1;
    }
    /* tgen_reset() is folded into the BSTAT disarm strobe, so the arm has to
     * come after it and before the launch -- see traffic_generator.h. */
    if (bstat && tgen_bstat_arm(&G.h) != 0) return -1;
    o->have_imc = (imc && bw_imc_read(imc, &i0) == 0);
    tb = host_tsc_begin();
    if (tgen_dual_launch(&G.h, &c1, &c0, 0) != 0) return -1;
    o->ok = (tgen_wait_batch_timeout(&G.h, &o->res, timeout_ms) == 0);
    o->batch_wall_ns = (double)host_tsc_to_ns(host_tsc_end(tb));
    if (o->have_imc && bw_imc_read(imc, &i1) == 0) {
        o->cas_rd = i1.cas_read  - i0.cas_read;
        o->cas_wr = i1.cas_write - i0.cas_write;
    } else {
        o->have_imc = 0;
    }
    if (bstat && tgen_bstat_snapshot(&G.h, bstat, 0) != 0) o->ok = 0;
    for (int p = 0; p < DA_NPORT; p++)
        tgen_walk_readback(&G.h, p == 0 ? 1 : 0, &o->rb[p]);
    (void)tgen_walk_disarm(&G.h);
    o->issued    = o->res.p1.req_counter  + o->res.p0.req_counter;
    o->completed = o->res.p1.resp_counter + o->res.p0.resp_counter;
    return o->ok ? 0 : -1;
}

/* R_MISS's address half: the engine consumed exactly the addresses the host
 * model says it should have, in order. The digest is degenerate every 128
 * addresses (a 64-bit rotate-1 accumulator), so cnt is checked always and acc
 * only when it carries information. */
static int da_walk_ok(const da_fam_t fam[DA_NPORT], const da_launch_t *o, char *why, size_t n)
{
    for (int p = 0; p < DA_NPORT; p++) {
        uint32_t want = fam[p].nlines;
        if (o->rb[p].cnt != (want & TGEN_WALK_STATUS_CNT_MASK)) {
            snprintf(why, n, "R_MISS: port %d walked %u addresses, not %u",
                     p == 0 ? 1 : 0, o->rb[p].cnt, want);
            return -1;
        }
        if ((want % 128) != 0 && o->rb[p].acc != da_fam_acc(&fam[p], want)) {
            snprintf(why, n, "R_MISS: port %d walker digest 0x%016" PRIx64 " != golden 0x%016" PRIx64,
                     p == 0 ? 1 : 0, o->rb[p].acc, da_fam_acc(&fam[p], want));
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* state construction (spec section 3, the six steps)                        */
/* ------------------------------------------------------------------------- */

static int flush_targets_from_host(void)
{
    for (int p = 0; p < DA_NPORT; p++)
        for (uint32_t i = 0; i < G.plan.t[p].nlines; i++)
            _mm_clflush((const void *)(uintptr_t)pa_to_va(da_fam_addr(&G.plan.t[p], i)));
    _mm_mfence();
    return 0;
}

/* Steps 1-4. `prefill` selects the arm.
 *
 * THE ORDER IS THE EXPERIMENT. The whole-cache flush must happen BEFORE the
 * prefill, never after: a flush after the prefill would take P out with it and
 * silently turn the "prefilled" arm into a second copy of the empty one. The
 * targets' host copies are cleared with CLFLUSH, which touches T only and
 * leaves P's device-held lines alone. */
static int da_prepare(int prefill, char *why, size_t n)
{
    tgen_status_t st = TGEN_STATUS_INVALID;
    da_launch_t pre;

    if (tgen_check_ready(&G.h) != 0) { snprintf(why, n, "device not idle before preparation"); return -1; }
    if (tgen_ext_flush_host(&G.h, &st) != 0 || st != TGEN_STATUS_SUCCESS) {
        snprintf(why, n, "FLUSH_HOST failed: %s", tgen_status_str(st));
        return -1;
    }
    if (prefill) {
        if (da_launch(G.plan.p, G.prefill4, 0, NULL, &pre, TGEN_BATCH_WAIT_MS, 0, NULL) != 0) {
            snprintf(why, n, "prefill batch failed: %s", tgen_status_str(pre.res.agg));
            return -1;
        }
        if (pre.completed != G.plan.prefill_lines) {
            snprintf(why, n, "prefill completed %u of %u lines", pre.completed, G.plan.prefill_lines);
            return -1;
        }
        if (da_walk_ok(G.plan.p, &pre, why, n) != 0) return -1;
    }
    flush_targets_from_host();
    return 0;
}

/* ------------------------------------------------------------------------- */
/* host counters                                                             */
/* ------------------------------------------------------------------------- */

/* PRQ_NON_IOSF is the CXL device's own request class at the home CHA: on an
 * otherwise idle machine nothing else inserts into it, which is what makes a
 * microsecond-long batch measurable at all. CLOCKTICKS rides along so the
 * occupancy -> ns conversion uses each CHA's own clock. */
#define TOR_EXT(xtra) (((uint64_t)(xtra)) << 32)

static const plat_cha_evt_t DA_CHA_PRQ[3] = {
    { "tor_occ_prq", CHA_EV_TOR_OCCUPANCY, TOR_UMASK_PRQ_NON_IOSF, TOR_EXT(TOR_XTRA_NOFILT) },
    { "tor_ins_prq", CHA_EV_TOR_INSERTS,   TOR_UMASK_PRQ_NON_IOSF, TOR_EXT(TOR_XTRA_NOFILT) },
    { "tor_clk",     CHA_EV_CLOCKTICKS,    0,                      0                        },
};

typedef struct {
    double occ, ins, clk;
    int    nactive;
} da_cha_sum_t;

static void cha_sum(const plat_cha_delta_t *d, int sock, da_cha_sum_t *o)
{
    memset(o, 0, sizeof *o);
    for (int c = 0; c < PLAT_CHA_MAX; c++) {
        if (d->d[sock][c][2] == 0 && d->d[sock][c][1] == 0 && d->d[sock][c][0] == 0) continue;
        o->occ += (double)d->d[sock][c][0];
        o->ins += (double)d->d[sock][c][1];
        o->clk += (double)d->d[sock][c][2];
        o->nactive++;
    }
}

/* ------------------------------------------------------------------------- */
/* one measured trial                                                        */
/* ------------------------------------------------------------------------- */

typedef struct {
    int      prefill;
    int      trial;
    int      valid;
    char     gate[192];
    da_dev_t dev;
    da_host_t host;
    double   host_window_ns;
    double   device_window_ns;
    double   imc_rd_per_op, imc_wr_per_op, imc_ambient_rd;
    double   cha_work_ins, cha_idle_ins, cha_work_occ, cha_idle_occ;
    double   cha_hz_derived;
    int      ncha;
    const char *host_source;
} da_trial_t;

static const char *regime_name(int prefill) { return prefill ? "prefilled_replace" : "empty_fill"; }

/* Busy-wait @ns on the TSC. The IDLE window must be the same LENGTH as the
 * work it stands in for, or the ambient it measures is not the ambient the
 * work window caught. */
static void spin_ns(double ns)
{
    uint64_t t0 = host_tsc_begin();
    if (ns <= 0.0) return;
    while ((double)host_tsc_to_ns(host_tsc_end(t0)) < ns)
        __builtin_ia32_pause();
}

/* One counting window: open the shutter, read the iMC, run @body, read the iMC
 * again, close the shutter. Both instruments therefore bracket the SAME thing,
 * and the iMC's window is the batch rather than the (much wider) CHA envelope. */
typedef struct {
    plat_cha_delta_t cha;
    uint64_t         cas_rd, cas_wr;
    double           wall_ns;       /* inside the envelope: the work itself   */
    double           env_ns;        /* snapshot start to snapshot start -- the
                                     * only length a CHA delta may be divided
                                     * by                                      */
    double           shutter_ns;    /* the whole shutter-open span, for audit  */
    double           batch_ns;      /* the tight iMC bracket inside it        */
    int              have_imc;
} da_window_t;

/* WHICH LENGTH DOES A CHA COUNTER DELTA ACTUALLY COVER?
 *
 * Not the work, and not the shutter-to-shutter envelope either. A snapshot
 * reads one CHA at a time -- 34 CHAs x 3 slots x 2 sockets is ~1.2 ms of
 * pread on this machine -- so CHA i is read at t_A + i*d in the opening
 * snapshot and at t_B + i*d in the closing one. Its delta therefore covers
 * exactly t_B - t_A: the gap between the two snapshots' STARTS. The trailing
 * snapshot is outside every CHA's window even though it is inside the shutter.
 *
 * MEASURED 2026-09-08, and this is how the bug was found: dividing CLOCKTICKS
 * by the inner work time put the derived uncore clock at ~10 GHz; dividing by
 * the full shutter-to-shutter envelope put it at 1.31 GHz. With the uncore
 * PINNED at 2.3 GHz (MSR 0x620 = 0x1717, verified by perf on
 * uncore_cha_0 and by a 100 ms control window that reads 2.273 GHz), the
 * snapshot-start to snapshot-start gap is the only one of the three that
 * gives the right answer -- the envelope was 1/0.57 too long, which is
 * one snapshot. */
static void win_open(inst_t *inst, da_window_t *w, uint64_t *t_env)
{
    memset(w, 0, sizeof *w);
    *t_env = host_tsc_begin();
    if (inst) inst_begin(inst);
}

static void win_work_begin(uint64_t *t0) { *t0 = host_tsc_begin(); }

static void win_close(inst_t *inst, da_window_t *w, uint64_t t_env, uint64_t t0)
{
    w->wall_ns = (double)host_tsc_to_ns(host_tsc_end(t0));
    w->env_ns  = (double)host_tsc_to_ns(host_tsc_end(t_env));   /* snapA -> snapB */
    if (inst) { inst_end(inst); inst_last(inst, &w->cha); }
    w->shutter_ns = (double)host_tsc_to_ns(host_tsc_end(t_env));
}

static int da_trial(int prefill, int trial, inst_t *inst, bw_imc_t *imc, da_trial_t *o)
{
    tgen_bstat_t b;
    da_launch_t  L;
    da_window_t  work, idle;
    uint64_t t0 = 0, tenv = 0;
    char why[192] = "";

    memset(o, 0, sizeof *o);
    o->prefill = prefill;
    o->trial   = trial;
    o->host_source = "unverified";
    o->imc_rd_per_op = o->imc_wr_per_op = DA_NA;
    o->host.tor_mean_entries = o->host.tor_residency_ns = o->host.prq_inserts_per_op = DA_NA;

    /* ---- WORK ---------------------------------------------------------- */
    if (da_prepare(prefill, o->gate, sizeof o->gate) != 0) return -1;
    win_open(inst, &work, &tenv);
    win_work_begin(&t0);
    /* Budget: even a fully serialized 4096-line pass is under 10 ms, so the
     * default 5 s deadline is a wedge detector, not a schedule. */
    if (da_launch(G.plan.t, G.hint4, G.is_write, &b, &L, TGEN_BATCH_WAIT_MS,
                  (uint32_t)G.max_outstanding, imc) != 0) {
        win_close(inst, &work, tenv, t0);
        snprintf(o->gate, sizeof o->gate, "batch failed: %s", tgen_status_str(L.res.agg));
        return -1;
    }
    win_close(inst, &work, tenv, t0);
    work.have_imc = L.have_imc;
    work.cas_rd = L.cas_rd; work.cas_wr = L.cas_wr;
    work.batch_ns = L.batch_wall_ns;
    o->host_window_ns = work.env_ns;

    /* The batch's own length, latched by the hardware at each port's DONE.
     * Both engines start on the same START_BOTH edge, so the batch spans until
     * the slower one finishes. Using the armed window instead would fold this
     * process's own MMIO tail into the rate -- see da_metrics.h. */
    {
        uint32_t c1 = L.res.p1.cycles, c0 = L.res.p0.cycles;
        uint64_t batch_cycles = (c1 > c0 ? c1 : c0);
        if (L.res.p1.cycles_ovfl || L.res.p0.cycles_ovfl) {
            snprintf(o->gate, sizeof o->gate, "task cycle counter saturated"); return -1;
        }
        if (da_dev_reduce(&b, DA_NPORT, G.is_write, TGEN_PLD_CLK_HZ, batch_cycles, &o->dev) != 0) {
            snprintf(o->gate, sizeof o->gate, "empty BSTAT window"); return -1;
        }
    }
    o->device_window_ns = (double)o->dev.measure_cycles / TGEN_PLD_CLK_HZ * 1e9;

    if (da_dev_identities(&o->dev, why, sizeof why) != 0) {
        snprintf(o->gate, sizeof o->gate, "%s", why); return -1;
    }
    if (o->dev.completed_ops != G.plan.batch_lines) {
        snprintf(o->gate, sizeof o->gate, "R_COHORT: %llu ops completed, B = %u",
                 (unsigned long long)o->dev.completed_ops, G.plan.batch_lines);
        return -1;
    }
    if (da_walk_ok(G.plan.t, &L, o->gate, sizeof o->gate) != 0) return -1;

    /* ---- IDLE (the L2 instrument contract, include/coherence/instruments.h)
     *
     * The start state is rebuilt EXACTLY as in WORK -- same flush, same
     * prefill -- and only the measured batch is replaced by a CPU spin of the
     * batch's own length. NET = WORK - IDLE is then this batch's coherence
     * cost on that state, with the machine's ambient removed from BOTH
     * instruments. Without it the CHA delta is whatever else touched the
     * PRQ during a 280 us envelope, and the iMC delta was measured at 2.2-2.5
     * CAS per op on 2026-09-08 for a stream that can only be 1.
     *
     * The rebuild's own device traffic sits OUTSIDE the window, exactly as in
     * WORK: da_prepare() runs before win_open(). */
    memset(&idle, 0, sizeof idle);
    if (inst || imc) {
        bw_imc_res_t i0, i1;
        if (da_prepare(prefill, o->gate, sizeof o->gate) != 0) return -1;
        win_open(inst, &idle, &tenv);
        win_work_begin(&t0);
        /* Each instrument's IDLE matches ITS OWN work window: the iMC bracket
         * matches the batch's wall time, the CHA envelope matches the whole
         * launch call.  Matching one length to both would leave the other's
         * ambient in the difference. */
        idle.have_imc = (imc && bw_imc_read(imc, &i0) == 0);
        spin_ns(work.batch_ns > 0 ? work.batch_ns : o->device_window_ns);
        if (idle.have_imc && bw_imc_read(imc, &i1) == 0) {
            idle.cas_rd = i1.cas_read  - i0.cas_read;
            idle.cas_wr = i1.cas_write - i0.cas_write;
        } else {
            idle.have_imc = 0;
        }
        spin_ns(work.wall_ns - (double)host_tsc_to_ns(host_tsc_end(t0)));
        win_close(inst, &idle, tenv, t0);
    }

    if (inst) {
        da_cha_sum_t sw, si;
        da_host_in_t in;
        memset(&in, 0, sizeof in);
        cha_sum(&work.cha, G.pmon_socket, &sw);
        cha_sum(&idle.cha, G.pmon_socket, &si);
        in.tor_occupancy = sw.occ - si.occ;
        in.tor_inserts   = sw.ins - si.ins;
        in.clockticks    = sw.clk;              /* the clock, not a net */
        in.ncha          = sw.nactive;
        in.cha_hz        = G.cha_hz;            /* 0 -> derived from clockticks */
        in.completed_ops = o->dev.completed_ops;
        in.device_window_ns = o->device_window_ns;
        /* CLOCKTICKS ran for the ENVELOPE, so that is what turns it into a
         * frequency. G_FRAME then compares the same envelope against the
         * batch, which is the comparison that decides whether a mean entry
         * COUNT exists at all. */
        in.host_window_ns   = work.env_ns;
        da_host_reduce(&in, &o->host);
        o->cha_work_ins = sw.ins;
        o->cha_idle_ins = si.ins;
        o->cha_work_occ = sw.occ;
        o->cha_idle_occ = si.occ;
        o->ncha = sw.nactive;
        o->cha_hz_derived = o->host.cha_hz;
    }
    if (work.have_imc && idle.have_imc && o->dev.completed_ops) {
        double rd = (double)work.cas_rd - (double)idle.cas_rd;
        double wr = (double)work.cas_wr - (double)idle.cas_wr;
        o->imc_rd_per_op = rd / (double)o->dev.completed_ops;
        o->imc_wr_per_op = wr / (double)o->dev.completed_ops;
        /* R_SOURCE (spec section 5): a pure-DRAM read costs one CAS per user op.
         * Anything else is `mixed` and may not be read as a DRAM-served batch. */
        o->host_source = (o->imc_rd_per_op >= 0.95 && o->imc_rd_per_op <= 1.05) ? "dram" : "mixed";
        o->imc_ambient_rd = (double)idle.cas_rd;
    }
    o->valid = 1;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* CSV                                                                       */
/* ------------------------------------------------------------------------- */

/* Every NA is an EMPTY FIELD. `%s` with this helper, never "%.4f" with -1. */
static const char *fnum(double v, char *buf, size_t n, const char *fmt)
{
    if (v == DA_NA || (v != v)) { buf[0] = '\0'; return buf; }
    snprintf(buf, n, fmt, v);
    return buf;
}

static void da_csv(const da_trial_t *t)
{
    char cell[96], f1[32], f2[32], f3[32], f4[32], f5[32], f6[32], f7[32], f8[32], f9[32];
    char gates[288];
    const da_dev_t *d = &t->dev;

    snprintf(cell, sizeof cell, "%s_b%u_%s_t%d_r%d",
             G.op_s, G.plan.batch_lines, t->prefill ? "full" : "empty", t->trial, G.rep);
    /* gate_flags is the reason column: `ok`, or the first failed gate, plus the
     * standing host-frame note when a short batch made the entry count NA. */
    snprintf(gates, sizeof gates, "%s%s%s",
             t->valid ? "ok" : (t->gate[0] ? t->gate : "invalid"),
             (t->valid && t->host.frame_limited && G.no_pmon == 0) ? ";host_frame_limited" : "",
             (t->valid && G.max_outstanding == 0) ? ";unbounded_window" : "");

    plat_report_csv_row(G.ctx->rep,
        "%d,%s,%s,%s,%s,%s,%s,%d,%s,"                       /* .. window_scope */
        "%llu,%llu,%lld,%s,%d,%s,%s,"                       /* .. counter_group */
        "%.0f,%s,%llu,%s,%llu,%llu,"                        /* .. completed_ops */
        "%d,%d,%llu,%s,"                                    /* .. outstanding_mean */
        "%llu,,"                                            /* outstanding_max,reserved_max */
        "%llu,%llu,%llu,%llu,%llu,%llu,"                    /* p0/p1 req v/s/f */
        ",,,,,,"                                            /* window_blocked, limiter_other_idle, producer_idle */
        "%llu,%llu,%llu,%llu,%llu,%llu,"                    /* p0/p1 w v/s/f */
        "%s,%s,%s,"                                         /* duty, bp_frac, bp_cycles_frac */
        "%s,,%s,%s,"                                        /* bp_ns_per_req, window_blocked_frac, accepted, mops */
        "%s,%s,%s,"                                         /* achieved_gb_s, completion_lat, host_source */
        "%s,,%s,%s,"                                        /* tor_entries, requester_tor, residency, prq_inserts */
        "%s,,,"                                             /* inserts_per_op, rejects, sf_evict */
        "%s,%s,,,,,,"                                       /* imc rd/wr, cxl_*, link_* */
        ",,"                                                /* hmc_installs, hmc_evictions */
        ",%d,%s,%s",                                        /* boundary, valid, gate_flags, raw_path */
        DA_SCHEMA_VERSION, G.run_id, cell, G.experiment, G.row, G.op_s,
        op_legend(G.op_s), DA_NPORT, "target_batch",
        (unsigned long long)(64ull * G.plan.batch_lines), (unsigned long long)(1ull << 30),
        G.max_outstanding, regime_name(t->prefill), G.rep, "whole", G.counter_group,
        /* the clock that was USED, which is the derived one unless a caller
         * passed an explicit value -- never the configured pin, which is only
         * what the machine was asked for. */
        TGEN_PLD_CLK_HZ, fnum(t->host.cha_hz, f1, sizeof f1, "%.0f"),
        (unsigned long long)d->measure_cycles,
        fnum(t->host_window_ns, f2, sizeof f2, "%.0f"),
        (unsigned long long)d->issued_ops, (unsigned long long)d->completed_ops,
        0, 0, (unsigned long long)d->outstanding_acc,
        fnum(d->outstanding_mean, f3, sizeof f3, "%.4f"),
        (unsigned long long)d->outstanding_max,
        (unsigned long long)d->req_valid[1], (unsigned long long)d->req_stall[1], (unsigned long long)d->req_fire[1],
        (unsigned long long)d->req_valid[0], (unsigned long long)d->req_stall[0], (unsigned long long)d->req_fire[0],
        (unsigned long long)d->w_valid[1], (unsigned long long)d->w_stall[1], (unsigned long long)d->w_fire[1],
        (unsigned long long)d->w_valid[0], (unsigned long long)d->w_stall[0], (unsigned long long)d->w_fire[0],
        fnum(d->request_valid_duty, f4, sizeof f4, "%.6f"),
        fnum(d->ip_backpressure_frac, f5, sizeof f5, "%.6f"),
        fnum(d->ip_backpressure_cycles_frac, f6, sizeof f6, "%.6f"),
        fnum(d->ip_backpressure_ns_per_req, f7, sizeof f7, "%.4f"),
        fnum(d->accepted_gb_s, f8, sizeof f8, "%.4f"),
        fnum(d->achieved_mops, f9, sizeof f9, "%.4f"),
        fnum(d->achieved_gb_s, (char[32]){0}, 32, "%.4f"),
        fnum(d->completion_latency_mean_ns, (char[32]){0}, 32, "%.2f"),
        t->host_source,
        fnum(t->host.tor_mean_entries, (char[32]){0}, 32, "%.4f"),
        fnum(t->host.tor_residency_ns, (char[32]){0}, 32, "%.2f"),
        fnum(t->host.prq_inserts_per_op * (double)d->completed_ops, (char[32]){0}, 32, "%.0f"),
        fnum(t->host.prq_inserts_per_op, (char[32]){0}, 32, "%.4f"),
        fnum(t->imc_rd_per_op, (char[32]){0}, 32, "%.4f"),
        fnum(t->imc_wr_per_op, (char[32]){0}, 32, "%.4f"),
        t->valid, gates, "");
}

/* ------------------------------------------------------------------------- */
/* calibration (spec section 3 step 4): DESTRUCTIVE, so never inside a trial  */
/* ------------------------------------------------------------------------- */

/* One serialized single-line read, in ns. A DCOH hit and a CXL round trip
 * differ by an order of magnitude, which is what makes this a state witness
 * and not a timing measurement. */
static double serial_probe_ns(uint64_t pa, uint8_t hint4)
{
    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t cyc = 0;
    if (tgen_reset(&G.h) || tgen_check_ready(&G.h) || tgen_set_mode(&G.h, TGEN_MODE_SERIALIZE))
        return -1.0;
    if (tgen_run_read_timed(&G.h, pa, hint4, 0, &st, &cyc) != 0 || st != TGEN_STATUS_SUCCESS) {
        (void)tgen_set_mode(&G.h, 0);
        return -1.0;
    }
    (void)tgen_set_mode(&G.h, 0);
    return (double)tgen_cycles_to_ns(cyc);
}

static int da_calibrate(void)
{
    char why[192] = "";
    uint64_t t_addr = da_fam_addr(&G.plan.t[0], 0);
    uint64_t p_addr = da_fam_addr(&G.plan.p[0], 0);
    double after_flush, p_after_prefill, t_after_prefill, t_hit;
    FILE *f;

    /* (1) empty arm: a target must MISS. */
    if (da_prepare(0, why, sizeof why) != 0) { fprintf(stderr, "calib: %s\n", why); return -1; }
    after_flush = serial_probe_ns(t_addr, G.hint4);
    /* (2) the same line again, now resident: the hit reference. Only meaningful
     *     for an allocating hint -- rd_nc never installs. */
    t_hit = serial_probe_ns(t_addr, G.hint4);

    /* (3) prefilled arm: P must HIT (the prefill landed) and T must still MISS
     *     (the prefill did not touch the targets). */
    if (da_prepare(1, why, sizeof why) != 0) { fprintf(stderr, "calib: %s\n", why); return -1; }
    p_after_prefill = serial_probe_ns(p_addr, G.prefill4);
    t_after_prefill = serial_probe_ns(t_addr, G.hint4);

    plat_report_say(G.ctx->rep,
        "[calib] op=%s  target after flush %.1f ns | same line again %.1f ns\n"
        "        after prefill: a prefill line %.1f ns, a target %.1f ns\n",
        G.op_s, after_flush, t_hit, p_after_prefill, t_after_prefill);
    plat_report_kv_dbl(G.ctx->rep, "calib_target_after_flush_ns", after_flush);
    plat_report_kv_dbl(G.ctx->rep, "calib_target_second_read_ns", t_hit);
    plat_report_kv_dbl(G.ctx->rep, "calib_prefill_line_after_prefill_ns", p_after_prefill);
    plat_report_kv_dbl(G.ctx->rep, "calib_target_after_prefill_ns", t_after_prefill);

    if ((f = plat_report_raw(G.ctx->rep, "calib.csv")) != NULL) {
        fprintf(f, "op,probe,ns\n");
        fprintf(f, "%s,target_after_flush,%.2f\n", G.op_s, after_flush);
        fprintf(f, "%s,target_second_read,%.2f\n", G.op_s, t_hit);
        fprintf(f, "%s,prefill_line_after_prefill,%.2f\n", G.op_s, p_after_prefill);
        fprintf(f, "%s,target_after_prefill,%.2f\n", G.op_s, t_after_prefill);
        fflush(f);
    }
    /* The verdict is left to the analyzer -- this probe reports the four
     * numbers and does not hard-code a threshold between them. */
    return 0;
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

static const plat_opt_t OPTS[] = {
    { "bdf",             PLAT_OPT_STR, &G.bdf,             "PCIe BDF of the device (default 0000:bd:00.1)" },
    { "experiment",      PLAT_OPT_STR, &G.experiment,      "replacement (default) | window" },
    { "row",             PLAT_OPT_STR, &G.row,             "d__s1dram = LS-homed host DRAM (Path 2, default) | d__s0dram = RS-homed (Path 4)" },
    { "op",              PLAT_OPT_STR, &G.op_s,            "rd_shared (default) | rd_owned | rd_nc" },
    { "prefill-hint",    PLAT_OPT_STR, &G.prefill_s,       "auto (default: the same hint, or shared for rd_nc) | shared | owned" },
    { "batch-lines",     PLAT_OPT_U64, &G.batch_lines,     "|T|, the target batch size in lines (default 4096)" },
    { "regime",          PLAT_OPT_STR, &G.regime_s,        "pair (default: both arms, interleaved) | empty_fill | prefilled_replace" },
    { "order",           PLAT_OPT_STR, &G.order_s,         "ab (default: empty first on even trials) | ba" },
    { "trials",          PLAT_OPT_INT, &G.trials,          "independent cold trials per arm (default 20)" },
    { "rep",             PLAT_OPT_INT, &G.rep,             "rep-block number recorded in every row (default 1)" },
    { "target-seed",     PLAT_OPT_U64, &G.target_seed,     "picks the tag constant: a new seed is new LINES over the SAME buckets" },
    { "bucket-bits",     PLAT_OPT_STR, &G.bucket_s,        "PA bits that select the DCOH bucket, from a verified dcoh_geometry run" },
    { "tag-bits",        PLAT_OPT_STR, &G.tag_s,           "PA bits the bucket map ignores (its kernel), from the same run" },
    { "ways",            PLAT_OPT_INT, &G.ways,            "lines one bucket holds (default 4)" },
    { "hmc-lines",       PLAT_OPT_INT, &G.hmc_lines,       "total DCOH host-cache lines (default 4096)" },
    { "geom-artifact",   PLAT_OPT_STR, &G.geom_art,        "path of the geometry.json the two bit lists came from (recorded, not read)" },
    { "counter-group",   PLAT_OPT_STR, &G.counter_group,   "prq (default: CHA TOR_OCCUPANCY/INSERTS.PRQ_NON_IOSF + CLOCKTICKS) | none" },
    { "pmon-socket",     PLAT_OPT_INT, &G.pmon_socket,     "socket whose CHAs are read (default: the home socket of --row)" },
    { "ctrl-cpu",        PLAT_OPT_INT, &G.ctrl_cpu,        "CPU this control thread is pinned to (default 4)" },
    { "max-outstanding", PLAT_OPT_U64, &G.max_outstanding, "global AXI outstanding cap; 0 = unbounded. NONZERO NEEDS THE LIMITER BITSTREAM" },
    { "calibrate",       PLAT_OPT_FLAG,&G.calibrate,       "run the destructive state witnesses instead of the matrix" },
    { "no-pmon",         PLAT_OPT_FLAG,&G.no_pmon,         "skip every host counter (device metrics only)" },
    { NULL, 0, NULL, NULL }
};

int main(int argc, char **argv)
{
    char why[224] = "";
    int rc = 1;
    inst_t *inst = NULL;
    bw_imc_t *imc = NULL;
    plat_pre_cfg_t pre;

    G.bdf = "0000:bd:00.1"; G.experiment = "replacement"; G.row = "d__s1dram";
    G.op_s = "rd_shared"; G.prefill_s = "auto"; G.regime_s = "pair"; G.order_s = "ab";
    G.bucket_s = NULL; G.tag_s = NULL; G.geom_art = "";
    G.counter_group = "prq";
    G.batch_lines = 4096; G.target_seed = 1; G.max_outstanding = 0;
    G.ways = 4; G.hmc_lines = 4096; G.trials = 20; G.rep = 1;
    G.pmon_socket = -1; G.ctrl_cpu = 4; G.uncore_ratio = 23;

    memset(&pre, 0, sizeof pre);
    pre.need_bar = 1;
    pre.bdf = NULL;   /* set below, after parsing, via the report keys */

    G.ctx = exp_init(argc, argv, "device_admission_probe",
                     "device_admission: the same target batch into an empty vs a prefilled DCOH",
                     OPTS, NULL);
    if (!G.ctx) return 1;

    if (strcmp(G.experiment, "replacement") != 0) {
        fprintf(stderr, "REFUSED: --experiment %s is not implemented in this build.\n"
                        "  Only `replacement` runs without the window limiter bitstream.\n", G.experiment);
        goto out;
    }
    if (!strcmp(G.row, "d__s1dram"))      G.node = 1;
    else if (!strcmp(G.row, "d__s0dram")) G.node = 0;
    else { fprintf(stderr, "REFUSED: --row must be d__s1dram or d__s0dram\n"); goto out; }
    if (G.pmon_socket < 0) G.pmon_socket = G.node;
    if (op_hint(G.op_s, &G.hint4, &G.is_write) != 0) {
        fprintf(stderr, "REFUSED: --op must be rd_shared, rd_owned or rd_nc\n"); goto out;
    }
    if (!strcmp(G.prefill_s, "auto"))
        G.prefill4 = (!strcmp(G.op_s, "rd_nc")) ? TGEN_HINT_RD_SHARED : G.hint4;
    else if (!strcmp(G.prefill_s, "shared")) G.prefill4 = TGEN_HINT_RD_SHARED;
    else if (!strcmp(G.prefill_s, "owned"))  G.prefill4 = TGEN_HINT_RD_OWNED;
    else { fprintf(stderr, "REFUSED: --prefill-hint must be auto, shared or owned\n"); goto out; }
    if (G.trials < 1 || G.trials > DA_MAX_TRIALS) {
        fprintf(stderr, "REFUSED: --trials must be 1..%d\n", DA_MAX_TRIALS); goto out;
    }
    if (!G.bucket_s || !G.tag_s) {
        fprintf(stderr, "REFUSED: --bucket-bits and --tag-bits are mandatory. Take them from a verified\n"
                        "  dcoh_geometry run's geometry.json (bucket_bits / kernel_bits) and pass\n"
                        "  --geom-artifact with its path. This probe never guesses the bucket map.\n");
        goto out;
    }
    if (da_geom_init(&G.geom, G.bucket_s, G.tag_s, G.ways, G.hmc_lines, why, sizeof why) != 0) {
        fprintf(stderr, "REFUSED: %s\n", why); goto out;
    }
    /* Built against a placeholder base; re-based onto the real window below. */
    if (da_plan_build(&G.plan, &G.geom, 0, 1ull << 30, (uint32_t)G.batch_lines,
                      (uint64_t)G.target_seed, why, sizeof why) != 0) {
        fprintf(stderr, "REFUSED: %s\n", why); goto out;
    }

    snprintf(G.run_id, sizeof G.run_id, "da_%s_%s_b%lld_r%d_%lld",
             G.row, G.op_s, G.batch_lines, G.rep, (long long)time(NULL));
    plat_report_kv(G.ctx->rep, "run_id", "%s", G.run_id);
    plat_report_kv(G.ctx->rep, "schema_version", "%d", DA_SCHEMA_VERSION);
    plat_report_kv(G.ctx->rep, "geom_artifact", "%s", G.geom_art);
    plat_report_kv(G.ctx->rep, "bucket_bits", "%s", G.bucket_s);
    plat_report_kv(G.ctx->rep, "tag_bits", "%s", G.tag_s);
    plat_report_kv_int(G.ctx->rep, "ways", G.geom.ways);
    plat_report_kv_int(G.ctx->rep, "hmc_lines", G.geom.hmc_lines);
    plat_report_kv_int(G.ctx->rep, "buckets", 1 << G.geom.nbucket_bits);
    plat_report_kv_int(G.ctx->rep, "per_bucket_targets", G.plan.per_bucket);
    plat_report_kv_int(G.ctx->rep, "prefill_lines", (int)G.plan.prefill_lines);
    plat_report_kv_int(G.ctx->rep, "split_bit", G.plan.split_bit);
    plat_report_kv_int(G.ctx->rep, "sep_bit", G.plan.sep_bit);
    plat_report_kv(G.ctx->rep, "prefill_hint", "%s",
                   G.prefill4 == TGEN_HINT_RD_OWNED ? "owned" : "shared");
    plat_report_kv_int(G.ctx->rep, "msr_1a4_before_run",
                       G.ctx->dry_run ? -1 : plat_cpu_prefetch_read(0));

    if (G.ctx->dry_run) {
        char ms[256];
        printf("[dry-run] row=%s node=%d op=%s B=%u per-bucket=%d prefill=%u lines seed=%lld\n",
               G.row, G.node, G.op_s, G.plan.batch_lines, G.plan.per_bucket,
               G.plan.prefill_lines, G.target_seed);
        for (int p = 0; p < DA_NPORT; p++) {
            da_fam_masks_str(&G.plan.t[p], ms, sizeof ms);
            printf("[dry-run]   %s base+0x%09" PRIx64 " m=%d n=%u masks=%s\n",
                   G.plan.t[p].name, G.plan.t[p].w.base, G.plan.t[p].w.m, G.plan.t[p].nlines, ms);
        }
        for (int p = 0; p < DA_NPORT; p++) {
            da_fam_masks_str(&G.plan.p[p], ms, sizeof ms);
            printf("[dry-run]   %s base+0x%09" PRIx64 " m=%d n=%u masks=%s\n",
                   G.plan.p[p].name, G.plan.p[p].w.base, G.plan.p[p].w.m, G.plan.p[p].nlines, ms);
        }
        if (da_plan_check(&G.plan, &G.geom, 0, 1ull << 30, &G.qc, why, sizeof why) != 0) {
            fprintf(stderr, "[dry-run] R_GEOM FAILS: %s\n", why); goto out;
        }
        printf("[dry-run] R_GEOM ok: %u buckets, %d target(s) and %d prefill line(s) each, disjoint\n",
               G.qc.t_buckets_touched, G.qc.t_max_per_bucket, G.qc.p_max_per_bucket);
        printf("[dry-run] %d trials x %s = %d measured batches\n",
               G.trials, strcmp(G.regime_s, "pair") ? "1 arm" : "2 arms",
               G.trials * (strcmp(G.regime_s, "pair") ? 1 : 2));
        rc = 0; goto out;
    }

    if (plat_cpu_pin(G.ctrl_cpu) != 0)
        fprintf(stderr, "WARN: could not pin the control thread to CPU %d\n", G.ctrl_cpu);
    host_timer_calibrate();
    plat_report_csv_header(G.ctx->rep, DA_CSV_HEADER);
    if (da_window() != 0 || da_device() != 0 || da_window_check() != 0) goto out;

    /* Re-base every family onto the real window and re-run R_GEOM there. */
    for (int p = 0; p < DA_NPORT; p++) {
        G.plan.t[p].w.base += G.win_pa;
        G.plan.p[p].w.base += G.win_pa;
    }
    G.plan.base_t += G.win_pa;
    G.plan.base_p += G.win_pa;
    if (da_plan_check(&G.plan, &G.geom, G.win_pa, 1ull << 30, &G.qc, why, sizeof why) != 0) {
        fprintf(stderr, "REFUSED: %s\n", why); goto out;
    }
    plat_report_say(G.ctx->rep,
        "[R_GEOM] %u buckets, %d target(s) + %d prefill line(s) per bucket, T and P disjoint\n",
        G.qc.t_buckets_touched, G.qc.t_max_per_bucket, G.qc.p_max_per_bucket);

    /* The PA list is the run's evidence that the addresses were what the plan
     * says: written once, not re-derived by the analyzer. */
    {
        FILE *f = plat_report_raw(G.ctx->rep, "pa_list.csv");
        if (f) {
            fprintf(f, "set,port,i,pa,bucket\n");
            for (int p = 0; p < DA_NPORT; p++)
                for (uint32_t i = 0; i < G.plan.t[p].nlines; i++) {
                    uint64_t a = da_fam_addr(&G.plan.t[p], i);
                    fprintf(f, "T,%d,%u,0x%012" PRIx64 ",%u\n", p == 0 ? 1 : 0, i, a, da_bucket_of(&G.geom, a));
                }
            for (int p = 0; p < DA_NPORT; p++)
                for (uint32_t i = 0; i < G.plan.p[p].nlines; i++) {
                    uint64_t a = da_fam_addr(&G.plan.p[p], i);
                    fprintf(f, "P,%d,%u,0x%012" PRIx64 ",%u\n", p == 0 ? 1 : 0, i, a, da_bucket_of(&G.geom, a));
                }
            fflush(f);
        }
    }

    if (G.calibrate) { rc = da_calibrate() == 0 ? 0 : 3; goto out; }

    if (!G.no_pmon && !strcmp(G.counter_group, "prq")) {
        /* PIN THE UNCORE BEFORE THE FIRST WINDOW, not between arms.
         * Everything the CHA reports is in uncore cycles, and with DVFS live
         * the clock during a busy batch is not the clock during the ~1.5 ms of
         * MSR reads that bracket it. MEASURED 2026-09-08 unpinned: CLOCKTICKS
         * over the counting envelope came back at 1.22-1.31 GHz, so a TOR
         * residency converted with it was wrong by whatever DVFS happened to
         * be doing. exp_init()'s restore hooks do not cover this one, so the
         * restore is registered here as well. */
        if (G.uncore_ratio > 0) {
            if (plat_uncore_pin_all((uint64_t)G.uncore_ratio) != 0)
                fprintf(stderr, "WARN: could not pin the uncore ratio on every package\n");
            atexit(plat_uncore_restore_all);
            plat_report_kv_int(G.ctx->rep, "uncore_ratio_pinned", G.uncore_ratio);
        }
        inst = inst_open(DA_CHA_PRQ, 3, 2);
        if (!inst) fprintf(stderr, "WARN: CHA PMU unavailable; host columns stay NA\n");
        imc = bw_imc_open(G.node);
        if (!imc) fprintf(stderr, "WARN: iMC PMON unavailable; host_source stays unverified\n");
        /* cha_hz stays 0: da_host_reduce() derives it from the CLOCKTICKS
         * counter programmed in the same pass, so the conversion cannot
         * disagree with the counters it converts (window ds section 5.2). */
        G.cha_hz = 0.0;
    }

    for (int t = 0; t < G.trials; t++) {
        int arms[2], n = 0;
        if (!strcmp(G.regime_s, "empty_fill"))            { arms[n++] = 0; }
        else if (!strcmp(G.regime_s, "prefilled_replace")) { arms[n++] = 1; }
        else {
            /* AB on even trials, BA on odd (or the reverse under --order ba):
             * an arm that always ran second would carry every drift the first
             * one left behind. */
            int ab = (!strcmp(G.order_s, "ba")) ? ((t % 2) == 1) : ((t % 2) == 0);
            arms[n++] = ab ? 0 : 1;
            arms[n++] = ab ? 1 : 0;
        }
        for (int k = 0; k < n; k++) {
            da_trial_t tr;
            int bad = da_trial(arms[k], t, inst, imc, &tr) != 0;
            da_csv(&tr);
            G.ncells++;
            if (bad) {
                G.nbad++;
                fprintf(stderr, "[trial %d %s] INVALID: %s\n", t, regime_name(arms[k]), tr.gate);
            } else {
                FILE *hf = plat_report_raw(G.ctx->rep, "host_counters.csv");
                if (hf) {
                    if (ftell(hf) == 0)
                        fprintf(hf, "trial,regime,ncha,cha_work_ins,cha_idle_ins,"
                                    "cha_work_occ,cha_idle_occ,imc_ambient_cas_rd,"
                                    "device_window_ns,host_window_ns,"
                                    "batch_cycles,armed_cycles,cha_hz\n");
                    fprintf(hf, "%d,%s,%d,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%llu,%llu,%.0f\n",
                            t, regime_name(arms[k]), tr.ncha, tr.cha_work_ins,
                            tr.cha_idle_ins, tr.cha_work_occ, tr.cha_idle_occ,
                            tr.imc_ambient_rd, tr.device_window_ns, tr.host_window_ns,
                            (unsigned long long)tr.dev.measure_cycles,
                            (unsigned long long)tr.dev.armed_cycles,
                            tr.cha_hz_derived);
                }
            }
            if (!bad && ((t % 5) == 0 || t == G.trials - 1)) {
                plat_report_say(G.ctx->rep,
                    "[trial %2d %-17s] %8.3f GB/s  %6.2f us  mean O %6.2f  IP stall %5.1f%%  %s\n",
                    t, regime_name(arms[k]), tr.dev.achieved_gb_s,
                    tr.device_window_ns / 1000.0, tr.dev.outstanding_mean,
                    tr.dev.ip_backpressure_frac == DA_NA ? 0.0 : 100.0 * tr.dev.ip_backpressure_frac,
                    tr.host_source);
            }
        }
    }
    plat_report_say(G.ctx->rep, "[done] %ld rows, %ld invalid\n", G.ncells, G.nbad);
    plat_report_kv_int(G.ctx->rep, "cells", G.ncells);
    plat_report_kv_int(G.ctx->rep, "cells_invalid", G.nbad);
    rc = (G.nbad == 0) ? 0 : 3;
out:
    if (inst) inst_close(inst);
    if (imc) bw_imc_close(imc);
    da_restore();
    if (G.opened) { tgen_close(&G.h); G.opened = 0; }
    if (G.win) bw_free(G.win);
    if (exp_finish(G.ctx) != 0 && rc == 0) rc = 1;
    return rc;
}
