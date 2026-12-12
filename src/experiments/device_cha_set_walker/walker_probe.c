/**
 * File: src/experiments/device_cha_set_walker/walker_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   M3 of the TGEN walker -- the PMON witness.  M2 (tests/smoke/
 *   tgen_walk_shadow_test) proved that the walker's tree reproduces the host
 *   golden model address for address; it issued nothing and so said nothing
 *   about WHERE those addresses land.  This probe solves a real family for a
 *   real (CHA, set) on a real 1 GiB window, shadow-checks it again on the
 *   device, then ISSUES it and asks every CHA of the socket who saw the
 *   inserts.  The claim under test: the device's request for a PA homes to
 *   the CHA the host's measured hash says it should.
 *
 *   MINIMAL MATRIX (plan 2026-08-23-ldir-sf-busy-device-rows §Task 3): the
 *   rows ds 2026-08-21-ldir-sf-busy §4.3 step 0 (c) needs -- `g0_calib`,
 *   `single` (len 25) and `full` (len 2^m) -- plus nothing else.  `split`,
 *   `wrap`, `owned` and `free_set` of the walker ds §7 are NOT run here; the
 *   CSV header is the walker ds §10 schema frozen in full so adding them later
 *   changes no column.
 *
 *   Design: doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md (§6.1 flow,
 *   §8 gates G0/G4/G5, §10 output).  Host manual: doc/tgen_walker_host_guide.md.
 */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bandwidth/bw_alloc.h"
#include "coherence/cha_sieve.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "exp.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_walk.h"

/* walker ds §10, frozen.  31 columns.  tests/unit/test_walker_csv_schema.py
 * pins this literal. */
#define WP_CSV_HEADER \
    "run_id,row,rep,phase,port,window_pa,target_cha,target_set,m,m_full,npivot,gray,len,loop,op," \
    "base_pa,golden_acc,hw_acc,acc_match,cnt,req_counter,resp_counter,status,cycles," \
    "cha_hit_ops,cha_other_max,cha_other_sum,cha_ia_ops,witness_ok,gate,note\n"

#define WP_G0_LEN      4096u
#define WP_SINGLE_LEN  25u
#define WP_NCHA        4       /* random CHAs per rep (walker ds §7)         */
#define WP_NSET        2       /* random sets per CHA                         */
#define WP_HAMMER_K    64
#define WP_SPOT_N      8       /* G_solve spot checks per family              */
#define WP_SPOT_MIN_DECIDED 4  /* of the 8, at least this many must localize (and none wrongly) */
#define WP_WITNESS_HI  0.90
#define WP_WITNESS_LO  0.05

/* --- E5-p0, the walker WRITE smoke (work order 2026-09-02-round2 §E5-p0) ---
 * The walker has only ever issued reads.  Neither guard forbids a write on a
 * walking ISSUE task -- tgen_walk_launch_bad_s() tests cache_hint[5] only, not
 * cache_hint[4] -- but doc/tgen_walker_host_guide.md §11 item 9 says in so many
 * words that write hints are "permitted but untested", because TGEN_PATTERN
 * advances independently of the walked address family and nobody had checked
 * what the write-back traffic does to the PRQ witness.  --hint is what tests
 * it.  TGEN_MODE_PRESSURE stays out of reach: tgen_pressure_launch_bad()
 * refuses cache_hint[4] outright, so the write family is walked by an ordinary
 * ISSUE task with TIMES = k * 2^m, which laps the SAME set of addresses k
 * times and can never leave the window.
 *
 * The pattern is written as a fixed word plus a per-request delta of one line,
 * copying bw_tgen.c's BW_WR_PATTERN / BW_WR_PATTERN_DELTA, so a beat that
 * lands in DRAM identifies the request that wrote it. */
#define WP_WR_PATTERN        0xA5A5A5A5A5A5A5A5ull
#define WP_WR_PATTERN_DELTA  0x40ull
/* WOWrInvF costs the home two memory writes per op (the holder's line back,
 * then the device's full line) and ItoMWr costs it none -- the device keeps
 * the line dirty in the DCOH.  So the CAS_COUNT.WR gate can only be asked of
 * WOWrInvF; wr_push's witness is the CHA one.  wr_saturation/README.md §3. */
#define WP_CAS_WR_SHARE_MIN  0.85

typedef struct {
    /* cli */
    const char *bdf, *map_in, *rows_s, *hint_s;
    int node, reps, idle_ms, hammer_cpu, laps;
    long long seed;
    /* the resolved --hint: the 4-bit TGEN cache hint and the write bit */
    uint8_t hint4;
    int     is_write;
    /* resolved */
    exp_ctx_t      *ctx;
    tgen_handle_t   h;
    int             opened;
    plat_cha_t     *cha;
    plat_imc_t     *imc;         /* CAS_COUNT.{RD,WR} on --node's socket */
    int             sock;
    bw_buf_t       *win;
    uint64_t        win_pa, win_va;
    plat_addr_map_t map;
    int             g0_cha, g0_ok;
    int             do_g0, do_single, do_full;
    char            run_id[64];
} wp_t;

static wp_t G;

/* Every exit path: the walker banks disarmed, the device's copies flushed
 * (rd_nc allocates nothing, but the flush is idempotent and the rule is the
 * rule -- doc/tgen_walker_host_guide.md §8.1). */
static void wp_restore(void)
{
    if (G.opened) {
        tgen_status_t st;
        (void)tgen_walk_disarm(&G.h);
        (void)tgen_pressure_disarm(&G.h);
        (void)tgen_ext_flush_host(&G.h, &st);
        (void)tgen_walk_disarm(&G.h);
    }
}
static void wp_restore_sig(int sig)
{
    wp_restore();
    signal(sig, SIG_DFL);
    raise(sig);
}

/* ---- one CSV row --------------------------------------------------------- */
static void wp_csv(const char *row, int rep, const char *phase, int port,
                   int cha, int set, const plat_walk_t *w, uint32_t len,
                   const char *op, uint64_t golden, uint64_t hw, int acc_match,
                   uint32_t cnt, uint32_t req, uint32_t resp, int status,
                   uint32_t cycles, int64_t hit, int64_t omax, int64_t osum,
                   int64_t ia, int witness, const char *gate, const char *note)
{
    char b_acc[20], b_hw[20], b_match[4], b_hit[24], b_omax[24], b_osum[24], b_ia[24], b_wit[4];
    if (acc_match >= 0) { snprintf(b_acc, sizeof b_acc, "0x%016" PRIx64, golden);
                          snprintf(b_hw, sizeof b_hw, "0x%016" PRIx64, hw);
                          snprintf(b_match, sizeof b_match, "%d", acc_match); }
    else b_acc[0] = b_hw[0] = b_match[0] = '\0';
    if (witness >= 0) { snprintf(b_hit, sizeof b_hit, "%" PRId64, hit);
                        snprintf(b_omax, sizeof b_omax, "%" PRId64, omax);
                        snprintf(b_osum, sizeof b_osum, "%" PRId64, osum);
                        snprintf(b_ia, sizeof b_ia, "%" PRId64, ia);
                        snprintf(b_wit, sizeof b_wit, "%d", witness); }
    else b_hit[0] = b_omax[0] = b_osum[0] = b_ia[0] = b_wit[0] = '\0';
    plat_report_csv_row(G.ctx->rep,
        "%s,%s,%d,%s,%d,0x%016" PRIx64 ",%d,%d,%d,%d,%d,%d,%u,%d,%s,"
        "0x%016" PRIx64 ",%s,%s,%s,%u,%u,%u,%s,%u,"
        "%s,%s,%s,%s,%s,%s,%s",
        G.run_id, row, rep, phase, port, G.win_pa, cha, set,
        w ? w->m : 0, w ? w->m_full : 0, w ? w->npivot : 0, 0, len, 0, op,
        w ? w->base : 0, b_acc, b_hw, b_match, cnt, req, resp,
        status >= 0 ? tgen_status_str((tgen_status_t)status) : "", cycles,
        b_hit, b_omax, b_osum, b_ia, b_wit, gate, note ? note : "");
}

/* ---- ① window ------------------------------------------------------------ */
static int wp_window(void)
{
    int hdm = -1;
    if (hdm_discover(&hdm) != 0) { fprintf(stderr, "REFUSED: hdm_discover failed; cannot prove --node %d is host-attached\n", G.node); return -1; }
    if (G.node == hdm) { fprintf(stderr, "REFUSED: --node %d is the HDM node\n", G.node); return -1; }
    G.win = bw_alloc(1ULL << 30, G.node, BW_HP_1G);
    if (!G.win || G.win->hp_bytes != BW_HP_1G || G.win->nchunks != 1) {
        fprintf(stderr, "REFUSED: need ONE 1 GiB hugepage on node %d (got %s).  "
                "echo 1 | sudo tee /sys/devices/system/node/node%d/hugepages/hugepages-1048576kB/nr_hugepages\n",
                G.node, G.win ? "a fallback page size" : "nothing", G.node);
        return -1;
    }
    if (bw_buf_pa_within_node(G.win, hdm) != 0) { fprintf(stderr, "REFUSED: the window is inside (or cannot be proven outside) the HDM node's PA ranges\n"); return -1; }
    G.win_pa = G.win->chunks[0].phys;
    G.win_va = (uint64_t)(uintptr_t)G.win->chunks[0].virt;
    memset(G.win->chunks[0].virt, 0, (size_t)1 << 30);   /* fault in + a known pattern */
    plat_report_kv(G.ctx->rep, "window_pa", "0x%016" PRIx64, G.win_pa);
    plat_report_kv_int(G.ctx->rep, "node", G.node);
    plat_report_kv_int(G.ctx->rep, "hdm_node", hdm);
    printf("[window] 1 GiB at PA 0x%016" PRIx64 " on node %d (HDM node %d)\n", G.win_pa, G.node, hdm);
    return 0;
}

/* ---- ② map: G_map, then rebased onto this window --------------------------- */
static int wp_map(void)
{
    plat_addr_map_t m; plat_addr_map_init(&m);
    if (plat_addr_map_load(&m, G.map_in) != 0) { fprintf(stderr, "REFUSED: cannot load --map-in %s\n", G.map_in); return -1; }
    if (!m.linear || plat_addr_nsets(&m) == 0 || m.c0 < 0 || m.base_cha < 0) {
        fprintf(stderr, "REFUSED (G_map): %s has linear=%d nsets=%u c0=%d base_cha=%d\n",
                G.map_in, m.linear, plat_addr_nsets(&m), m.c0, m.base_cha);
        return -1;
    }
    if (m.nslice != 32)
        fprintf(stderr, "[warn] map nslice=%d (this rig has 32; the walker ds §9 expectation of 16 was written for an SNC-on boot)\n", m.nslice);
    if (plat_addr_map_rebase(&m, G.win_pa, &G.map) != 0) {
        fprintf(stderr, "REFUSED (G_map): the map's high table cannot place window 0x%016" PRIx64 "\n", G.win_pa);
        return -1;
    }
    plat_report_kv(G.ctx->rep, "map_source", "loaded:%s", G.map_in);
    plat_report_kv_int(G.ctx->rep, "map_set_lo", G.map.set_lo);
    plat_report_kv_int(G.ctx->rep, "map_set_hi", G.map.set_hi);
    plat_report_kv_int(G.ctx->rep, "map_nslice", G.map.nslice);
    plat_report_kv_int(G.ctx->rep, "map_base_cha_window", G.map.base_cha);
    printf("[map] %s: linear, %u sets [%d,%d], nslice %d; window base_cha %d\n",
           G.map_in, plat_addr_nsets(&G.map), G.map.set_lo, G.map.set_hi, G.map.nslice, G.map.base_cha);
    return 0;
}

/* ---- ⑤ device ------------------------------------------------------------ */
static int wp_device(void)
{
    uint64_t id = 0, ts = 0;
    if (tgen_open(&G.h, G.bdf) != 0) { fprintf(stderr, "REFUSED: tgen_open(%s)\n", G.bdf); return -1; }
    G.opened = 1;
    atexit(wp_restore);
    signal(SIGINT, wp_restore_sig);
    signal(SIGTERM, wp_restore_sig);
    if (tgen_walk_probe(&G.h, &id) != 0) {
        fprintf(stderr, "REFUSED: TGEN_WALK_ID = 0x%016" PRIx64 " -- no walker in this bitstream, or the BAR is not enabled (setpci -s %s COMMAND)\n", id, G.bdf);
        return -1;
    }
    (void)avmm_mem_read64(&G.h.mem, TIMESTAMP_OFFSET, &ts);
    plat_report_kv(G.ctx->rep, "bitstream_timestamp", "0x%016" PRIx64, ts);
    plat_report_kv(G.ctx->rep, "walk_id", "0x%016" PRIx64, id);
    plat_report_kv_int(G.ctx->rep, "solver_version", 1);
    (void)tgen_walk_disarm(&G.h);
    (void)tgen_pressure_disarm(&G.h);
    printf("[device] %s TIMESTAMP 0x%016" PRIx64 " TGEN_WALK_ID 0x%016" PRIx64 "\n", G.bdf, ts, id);
    return 0;
}

/* ---- the witness triple ---------------------------------------------------- */
static const plat_cha_evt_t WITNESS[3] = {
    { "TOR_INSERTS.PRQ_NON_IOSF", CHA_EV_TOR_INSERTS, TOR_UMASK_PRQ_NON_IOSF,
      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "TOR_INSERTS.IA",           CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "REQUESTS.READS_LOCAL",     CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS_LOCAL, 0 },
};
static const plat_cha_evt_t HAM[1] = {
    { "TOR_INSERTS.IA", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
};

/* per-CHA read-out of one slot after a shuttered window (counters were zeroed
 * by plat_cha_program, so the snapshot IS the window) */
static void wp_witness(const plat_cha_snap_t *snap, int slot, int target,
                       int64_t *hit, int64_t *omax, int64_t *osum)
{
    plat_cha_snap_t zero; plat_cha_delta_t d;
    memset(&zero, 0, sizeof zero);
    plat_cha_delta(&zero, snap, &d);
    *hit = plat_cha_at(&d, G.sock, target, slot);
    *omax = 0; *osum = 0;
    for (int c = 0; c < PLAT_CHA_MAX; c++) {
        if (c == target) continue;
        int64_t x = plat_cha_at(&d, G.sock, c, slot);
        *osum += x;
        if (x > *omax) *omax = x;
    }
}

/* ---- G0: which CHA does a DEVICE read of a KNOWN line light up? ------------- */
static int wp_g0(void)
{
    uint64_t off = 64ull << 12;                     /* page 1 of the window, any line */
    volatile uint64_t *va = (volatile uint64_t *)(uintptr_t)(G.win_va + off);
    uint64_t pa = G.win_pa + off;
    uint64_t best = 0, second = 0;
    if (plat_cha_program(G.cha, HAM, 1) < 0) return -1;
    int known = cha_sieve_hammer(G.cha, G.sock, 0, G.hammer_cpu, va, WP_HAMMER_K, &best, &second);
    int mapped = plat_addr_cha_of(&G.map, pa);
    printf("[g0] calibration line PA 0x%016" PRIx64 ": hammer -> CHA %d (best %" PRIu64 " second %" PRIu64 "), map -> CHA %d\n",
           pa, known, best, second, mapped);
    if (known < 0) { fprintf(stderr, "G0: the hammer cannot localize the calibration line (box busy? prefetchers on?)\n"); return -1; }
    if (known != mapped) fprintf(stderr, "[warn] G0: hammer (%d) and map (%d) disagree on the calibration line\n", known, mapped);
    G.g0_cha = known;
    G.g0_ok = 0;
    for (int rep = 0; rep < G.reps; rep++) {
        plat_cha_snap_t snap; tgen_status_t st = TGEN_STATUS_INVALID;
        if (plat_cha_program(G.cha, WITNESS, 3) < 0) return -1;
        usleep((useconds_t)G.idle_ms * 1000);
        plat_cha_shutter(G.cha, 0);
        (void)tgen_run_read(&G.h, pa, WP_G0_LEN, 0, TGEN_HINT_RD_NC, 0, &st);   /* stride 0: one line */
        plat_cha_shutter(G.cha, 1);
        plat_cha_snap(G.cha, &snap);
        int64_t ia_hit, ia_omax, ia_osum;
        wp_witness(&snap, 1, known, &ia_hit, &ia_omax, &ia_osum);
        for (int slot = 0; slot < 3; slot++) {
            int64_t hit, omax, osum;
            wp_witness(&snap, slot, known, &hit, &omax, &osum);
            int okw = (st == TGEN_STATUS_SUCCESS
                       && hit >= (int64_t)(WP_WITNESS_HI * WP_G0_LEN)
                       && omax <= (int64_t)(WP_WITNESS_LO * WP_G0_LEN));
            printf("[g0] rep %d slot %d %-26s target %" PRId64 " other_max %" PRId64 " other_sum %" PRId64 " -> %s\n",
                   rep, slot, WITNESS[slot].name, hit, omax, osum, okw ? "ok" : "no");
            wp_csv("g0_calib", rep, "issue", 1, known, -1, NULL, WP_G0_LEN, "rd_nc",
                   0, 0, -1, 0, 0, 0, (int)st, 0,
                   hit, omax, osum, ia_hit,
                   okw, okw ? "ok" : "witness", WITNESS[slot].name);
            if (slot == 0 && okw) G.g0_ok = 1;
        }
    }
    plat_report_kv_int(G.ctx->rep, "g0_cha", G.g0_cha);
    plat_report_kv(G.ctx->rep, "g0_umask", "0x%02x", TOR_UMASK_PRQ_NON_IOSF);
    plat_report_kv(G.ctx->rep, "g0_xtra", "0x%" PRIx64, (uint64_t)TOR_XTRA_NOFILT);
    plat_report_kv_bool(G.ctx->rep, "g0_ok", G.g0_ok);
    plat_report_say(G.ctx->rep, "G0 %s: device RdCurr of a known line lands on CHA %d in TOR_INSERTS.PRQ_NON_IOSF%s\n",
                    G.g0_ok ? "ok" : "FAILED", G.g0_cha,
                    G.g0_ok ? "" : " -- witness uncalibrated, the matrix is not run");
    return G.g0_ok ? 0 : -1;
}

/* ---- ③④ solve + verify + spot checks (G_solve) --------------------------- */
static int wp_solve(int cha, uint32_t set, plat_walk_t *w, FILE *lf)
{
    int rc = plat_walk_solve(&G.map, cha, set, w);
    if (rc != 0) { if (lf) fprintf(lf, "solve cha %d set %u -> %d\n", cha, set, rc); return -1; }
    uint32_t bad = 0;
    if (!plat_walk_verify(&G.map, w, &bad)) {
        if (lf) fprintf(lf, "VERIFY FAILED at i=%u -- solver bug, NOT going to hardware\n", bad);
        fprintf(stderr, "[solve] cha %d set %u: plat_walk_verify failed at i=%u\n", cha, set, bad);
        return -1;
    }
    if (lf) plat_walk_print(w, lf);
    if (plat_cha_program(G.cha, HAM, 1) < 0) return -1;
    int ok = 0, undec = 0, wrong = 0;
    for (int t = 0; t < WP_SPOT_N; t++) {
        uint32_t i = (uint32_t)rand() & ((1u << w->m) - 1u);
        volatile uint64_t *va = (volatile uint64_t *)(uintptr_t)(G.win_va + (plat_walk_addr(w, i, 0) - G.win_pa));
        uint64_t best = 0, second = 0;
        int got = cha_sieve_hammer(G.cha, G.sock, 0, G.hammer_cpu, va, WP_HAMMER_K, &best, &second);
        if (lf) fprintf(lf, "spot i=%u hammer->cha %d (best %" PRIu64 " second %" PRIu64 ")\n", i, got, best, second);
        if (got == cha) ok++; else if (got < 0) undec++; else wrong++;
    }
    /* UNDECIDED IS THE INSTRUMENT, WRONG IS THE SOLVER (the sfb_purity rule,
     * home_interf_probe.c): the hammer's argmax needs a clear winner and a busy
     * uncore denies it one now and then.  A line that hammers to ANOTHER CHA
     * is the failure this gate exists for; a line it could not read is not. */
    if (lf) fprintf(lf, "spot checks: %d/%d on CHA %d, %d on another CHA, %d undecided\n",
                    ok, WP_SPOT_N, cha, wrong, undec);
    return (wrong == 0 && ok >= WP_SPOT_MIN_DECIDED) ? 0 : -1;
}

/* ---- ⑥ shadow on the real family (§A.7) ----------------------------------- */
static void wp_cfg(tgen_config_t *c, const plat_walk_t *w, tgen_walk_mode_t mode, uint32_t times)
{
    memset(c, 0, sizeof *c);
    c->address = w->base; c->stride = 64; c->times = times;
    c->cache_hint = G.hint4; c->is_write = G.is_write;
    if (G.is_write) { c->pattern = WP_WR_PATTERN; c->pattern_delta = WP_WR_PATTERN_DELTA; }
    c->walk.en = 1; c->walk.gray = 0; c->walk.mode = mode; c->walk.m = w->m; c->walk.base = w->base;
    memcpy(c->walk.basis, w->basis, sizeof c->walk.basis);
}

/* --hint -> (cache_hint[3:0], write bit).  The names are bw_run's
 * (src/bandwidth/bw_run.c:461-469), one vocabulary for both actors. */
static int wp_parse_hint(const char *n, uint8_t *h4, int *wr)
{
    if (!strcmp(n, "nc"))        { *h4 = TGEN_HINT_RD_NC;      *wr = 0; return 0; }
    if (!strcmp(n, "shared"))    { *h4 = TGEN_HINT_RD_SHARED;  *wr = 0; return 0; }
    if (!strcmp(n, "owned"))     { *h4 = TGEN_HINT_RD_OWNED;   *wr = 0; return 0; }
    if (!strcmp(n, "wr_nc"))     { *h4 = TGEN_HINT_WR_NC;      *wr = 1; return 0; }
    if (!strcmp(n, "wr_owned"))  { *h4 = TGEN_HINT_WR_OWNED;   *wr = 1; return 0; }
    if (!strcmp(n, "wr_nc_push")){ *h4 = TGEN_HINT_WR_NC_PUSH; *wr = 1; return 0; }
    return -1;
}

/* The iMC witness for one ISSUE window: CAS_COUNT.RD and .WR over every box of
 * --node's socket, summed.  One handle, two events on four counters, so this
 * cannot hit the multiplexing bug audited in
 * doc/opened_issues/host_bw_lat/imc_mux_audit.md. */
static const plat_imc_evt_t WP_IMC[2] = {
    { "cas_rd", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_RD },
    { "cas_wr", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_WR },
};

static int wp_shadow(const plat_walk_t *w, const char *row, int rep, int cha, int set, FILE *lf)
{
    tgen_config_t c; tgen_status_t st; tgen_walk_rb_t rb; tgen_batch_result_t res;
    uint32_t n = w->m == 0 ? 8u : (1u << w->m) - 1u;
    int ok = 1;
    wp_cfg(&c, w, TGEN_WALK_SHADOW_FREE, n);
    if (tgen_run(&G.h, &c, &st) != 0 || st != TGEN_STATUS_SUCCESS) { if (lf) fprintf(lf, "shadow_free: %s\n", tgen_status_str(st)); ok = 0; }
    memset(&rb, 0, sizeof rb);
    tgen_walk_readback(&G.h, 1, &rb);
    uint64_t g = plat_walk_acc(w, n, 0);
    int fok = ok && rb.cnt == n && rb.acc == g && rb.addr_rb == plat_walk_addr(w, n - 1, 0)
              && rb.en == 1 && rb.m == w->m && rb.mode == TGEN_WALK_SHADOW_FREE;
    if (lf) fprintf(lf, "shadow_free n=%u cnt=%u acc=%016" PRIx64 " golden=%016" PRIx64 " xor=%016" PRIx64 " addr_rb=%" PRIx64 " -> %s\n",
                    n, rb.cnt, rb.acc, g, rb.acc ^ g, rb.addr_rb, fok ? "ok" : "MISMATCH");
    wp_csv(row, rep, "shadow_free", 1, cha, set, w, n, G.hint_s, g, rb.acc, fok, rb.cnt, rb.cnt, rb.cnt,
           (int)st, 0, 0, 0, 0, 0, -1, fok ? "ok" : "shadow", NULL);
    ok = fok;

    wp_cfg(&c, w, TGEN_WALK_SHADOW_STEP, 32);
    int sok = 1;
    if (tgen_reset(&G.h) || tgen_check_ready(&G.h) || tgen_dual_launch(&G.h, &c, NULL, 0) != 0) sok = 0;
    for (uint32_t k = 0; sok && k < 32; k++) {
        uint64_t a = 0, ga = plat_walk_addr(w, k, 0);
        if (tgen_walk_step(&G.h, 1, k + 1, &a, 1000) != 0) { if (lf) fprintf(lf, "shadow_step %u timed out\n", k); sok = 0; break; }
        if (a != ga) { if (lf) fprintf(lf, "shadow_step %u: hw 0x%" PRIx64 " golden 0x%" PRIx64 " xor 0x%" PRIx64 "\n", k, a, ga, a ^ ga); sok = 0; break; }
    }
    (void)tgen_wait_batch(&G.h, &res);
    if (sok && res.p1.req_counter != 32) sok = 0;
    wp_csv(row, rep, "shadow_step", 1, cha, set, w, 32, G.hint_s, 0, 0, sok, res.p1.req_counter,
           res.p1.req_counter, res.p1.resp_counter, (int)res.p1.status, res.p1.cycles,
           0, 0, 0, 0, -1, sok ? "ok" : "shadow", NULL);
    (void)tgen_walk_disarm(&G.h);
    return (ok && sok) ? 0 : -1;
}

/* ---- ⑦ ISSUE + witness (G4 acc, G5 witness, G_status) --------------------- */
static int wp_issue(const plat_walk_t *w, uint32_t len, const char *row, int rep,
                    int cha, int set, FILE *lf)
{
    tgen_config_t c; tgen_status_t st = TGEN_STATUS_INVALID; tgen_walk_rb_t rb; plat_cha_snap_t snap;
    plat_imc_snap_t iA, iB, i0, i1; plat_imc_delta_t id; int have_imc = 0;
    struct timespec tA, tB, t0, t1;
    tgen_batch_result_t res; memset(&res, 0, sizeof res);
    wp_cfg(&c, w, TGEN_WALK_ISSUE, len);
    if (plat_cha_program(G.cha, WITNESS, 3) < 0) return -1;
    /* THE IDLE ARM.  The iMC counters are socket-wide, so the WORK window's
     * CAS counts carry whatever else the box is doing; on a 25-op task that
     * ambient is three orders of magnitude larger than the signal.  So the
     * probe's own settle sleep is measured as a matched IDLE window and its
     * rate is subtracted, scaled by the two windows' wall times -- the
     * WORK-IDLE window of the repo's rule 4, with the wrinkle that the two
     * durations differ by ~100x and so the scale has to be explicit. */
    if (G.imc && plat_imc_snap(G.imc, &iA) == 0) {
        clock_gettime(CLOCK_MONOTONIC, &tA);
        usleep((useconds_t)G.idle_ms * 1000);
        clock_gettime(CLOCK_MONOTONIC, &tB);
        have_imc = (plat_imc_snap(G.imc, &iB) == 0);
    } else {
        usleep((useconds_t)G.idle_ms * 1000);
    }
    if (have_imc) have_imc = (plat_imc_snap(G.imc, &i0) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    plat_cha_shutter(G.cha, 0);
    if (tgen_reset(&G.h) || tgen_check_ready(&G.h) || tgen_set_mode(&G.h, 0)
        || tgen_dual_launch(&G.h, &c, NULL, 0) != 0) { plat_cha_shutter(G.cha, 1); return -1; }
    (void)tgen_wait_batch(&G.h, &res);
    plat_cha_shutter(G.cha, 1);
    if (have_imc && plat_imc_snap(G.imc, &i1) != 0) have_imc = 0;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    plat_cha_snap(G.cha, &snap);
    st = res.p1.status;
    memset(&rb, 0, sizeof rb);
    tgen_walk_readback(&G.h, 1, &rb);
    uint32_t r = res.p1.req_counter;
    uint64_t g = plat_walk_acc(w, r, 0);
    int acc_ok = (rb.cnt == (r & TGEN_WALK_STATUS_CNT_MASK)) && ((r % 128) == 0 || rb.acc == g);   /* G4 */
    int64_t hit, omax, osum, ia_hit, ia_omax, ia_osum;
    wp_witness(&snap, 0, cha, &hit, &omax, &osum);
    wp_witness(&snap, 1, cha, &ia_hit, &ia_omax, &ia_osum);
    int wit_ok = hit >= (int64_t)(WP_WITNESS_HI * len) && omax <= (int64_t)(WP_WITNESS_LO * len);   /* G5 */
    int st_ok = (st == TGEN_STATUS_SUCCESS && r == len);

    /* G_WR (E5-p0): did memory actually see the writes?  Only WOWrInvF is
     * asked -- ItoMWr leaves the line dirty in the DCOH and legitimately reads
     * cas_wr/op ~ 0 on a near home (wr_saturation/README.md §3), so for it the
     * CHA witness above is the whole gate.  The share is over CAS_RD+CAS_WR of
     * the WHOLE socket, ambient subtracted, so it is only meaningful when the
     * task is long enough for the device to dominate -- use the `full` row
     * with --laps, not the 25-line `single` row. */
    char note[160]; note[0] = '\0';
    int wr_ok = 1;
    if (have_imc && r) {
        double rd, wr, share, ard, awr, sw, si, scale;
        plat_imc_delta(&i0, &i1, &id);
        rd = (double)plat_imc_sum(&id, 0);
        wr = (double)plat_imc_sum(&id, 1);
        plat_imc_delta(&iA, &iB, &id);
        ard = (double)plat_imc_sum(&id, 0);
        awr = (double)plat_imc_sum(&id, 1);
        sw = (double)(t1.tv_sec - t0.tv_sec) + 1e-9 * (double)(t1.tv_nsec - t0.tv_nsec);
        si = (double)(tB.tv_sec - tA.tv_sec) + 1e-9 * (double)(tB.tv_nsec - tA.tv_nsec);
        scale = si > 0.0 ? sw / si : 0.0;
        rd -= ard * scale;
        wr -= awr * scale;
        if (rd < 0.0) rd = 0.0;
        if (wr < 0.0) wr = 0.0;
        share = (rd + wr) > 0.0 ? wr / (rd + wr) : 0.0;
        snprintf(note, sizeof note,
                 "cas_rd/op=%.3f cas_wr/op=%.3f wr_share=%.3f amb_rd/s=%.3g amb_wr/s=%.3g work_s=%.6f",
                 rd / (double)r, wr / (double)r, share,
                 si > 0.0 ? ard / si : 0.0, si > 0.0 ? awr / si : 0.0, sw);
        if (G.is_write && G.hint4 == TGEN_HINT_WR_NC)
            wr_ok = share >= WP_CAS_WR_SHARE_MIN;
    }
    const char *gate = !st_ok ? "status" : !acc_ok ? "acc" : !wit_ok ? "witness"
                     : !wr_ok ? "cas_wr" : "ok";
    if (lf) fprintf(lf, "issue len=%u hint=%s status=%s req=%u cnt=%u acc=%016" PRIx64 " golden=%016" PRIx64 "%s | PRQ target %" PRId64 " other_max %" PRId64 " other_sum %" PRId64 " | IA target %" PRId64 " | %s -> %s\n",
                    len, G.hint_s, tgen_status_str(st), r, rb.cnt, rb.acc, g, (r % 128) == 0 ? " (acc degenerate, cnt only)" : "",
                    hit, omax, osum, ia_hit, note[0] ? note : "(no imc)", gate);
    wp_csv(row, rep, "issue", 1, cha, set, w, len, G.hint_s, g, rb.acc, acc_ok, rb.cnt, r,
           res.p1.resp_counter, (int)st, res.p1.cycles, hit, omax, osum, ia_hit, wit_ok, gate,
           note[0] ? note : NULL);
    (void)tgen_walk_disarm(&G.h);
    return strcmp(gate, "ok") == 0 ? 0 : -1;
}

/* ---- the matrix ------------------------------------------------------------ */
static int wp_matrix(void)
{
    uint32_t nsets = plat_addr_nsets(&G.map);
    int  chas[WP_NCHA]; uint32_t sets[WP_NSET];
    /* the (cha, set) combination is drawn ONCE and fixed for every rep */
    for (int i = 0; i < WP_NCHA; i++) {
        int c;
        for (;;) {
            c = rand() % G.map.nslice;
            int dup = 0; for (int j = 0; j < i; j++) if (chas[j] == c) dup = 1;
            if (!dup) break;
        }
        chas[i] = c;
    }
    for (int i = 0; i < WP_NSET; i++) sets[i] = (uint32_t)rand() % nsets;
    plat_report_kv(G.ctx->rep, "matrix_chas", "%d,%d,%d,%d", chas[0], chas[1], chas[2], chas[3]);
    plat_report_kv(G.ctx->rep, "matrix_sets", "%u,%u", sets[0], sets[1]);

    int cells = 0, bad = 0;
    for (int rep = 0; rep < G.reps; rep++)
    for (int ci = 0; ci < WP_NCHA; ci++)
    for (int si = 0; si < WP_NSET; si++) {
        int cha = chas[ci]; uint32_t set = sets[si];
        char name[96]; snprintf(name, sizeof name, "cell.rep%d.cha%02d.set%04u.log", rep, cha, set);
        FILE *lf = plat_report_raw(G.ctx->rep, name);
        plat_walk_t w;
        if (wp_solve(cha, set, &w, lf) != 0) {
            wp_csv("single", rep, "solve", 1, cha, (int)set, &w, 0, G.hint_s, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, 0, 0, -1, "solve", NULL);
            bad++; cells++; continue;
        }
        wp_csv("single", rep, "verify", 1, cha, (int)set, &w, 1u << w.m, G.hint_s, 0, 0, -1, 0, 0, 0, -1, 0, 0, 0, 0, 0, -1, "ok", NULL);
        if (wp_shadow(&w, "single", rep, cha, (int)set, lf) != 0) { bad++; cells++; continue; }
        if (G.do_single) { cells++; if (wp_issue(&w, WP_SINGLE_LEN, "single", rep, cha, (int)set, lf) != 0) bad++; }
        if (G.do_full)   { cells++; if (wp_issue(&w, (uint32_t)G.laps << w.m, "full", rep, cha, (int)set, lf) != 0) bad++; }
        sync();
    }
    plat_report_kv_int(G.ctx->rep, "cells", cells);
    plat_report_kv_int(G.ctx->rep, "cells_failed", bad);
    plat_report_say(G.ctx->rep, "matrix: %d cells, %d failed a gate\n", cells, bad);
    return bad ? -1 : 0;
}

int main(int argc, char **argv)
{
    memset(&G, 0, sizeof G);
    G.bdf = "0000:bd:00.1"; G.node = 1; G.reps = 3; G.idle_ms = 200;
    G.rows_s = "g0,single,full"; G.map_in = NULL; G.hammer_cpu = -1; G.seed = 20260823;
    G.hint_s = "nc"; G.laps = 1;
    const plat_opt_t opts[] = {
        { "bdf",        PLAT_OPT_STR, &G.bdf,        "PCI BDF of the CXL device (default 0000:bd:00.1)" },
        { "node",       PLAT_OPT_INT, &G.node,       "DRAM node of the 1 GiB window (default 1 = the device's socket)" },
        { "map-in",     PLAT_OPT_STR, &G.map_in,     "the measured addr_map.txt with a fitted high table (REQUIRED)" },
        { "rows",       PLAT_OPT_STR, &G.rows_s,     "comma list of g0,single,full (default all three)" },
        { "reps",       PLAT_OPT_INT, &G.reps,       "repetitions (default 3)" },
        { "idle-ms",    PLAT_OPT_INT, &G.idle_ms,    "IDLE window before each cell, ms (default 200)" },
        { "hammer-cpu", PLAT_OPT_INT, &G.hammer_cpu, "core that hammers lines for G0/G_solve; default = first core of --node's socket" },
        { "seed",       PLAT_OPT_U64, &G.seed,       "matrix draw seed (default 20260823)" },
        { "hint",       PLAT_OPT_STR, &G.hint_s,     "the walked task's CXL.cache intent: nc (RdCurr, default) | shared | owned | "
                                                     "wr_nc (WOWrInvF) | wr_owned (RdOwnNoData) | wr_nc_push (ItoMWr).  The three "
                                                     "wr_* names set the write bit and a per-request pattern; they are E5-p0, the "
                                                     "first time the walker has issued a write (walker guide §11 item 9).  g0_calib "
                                                     "always stays a RdCurr read -- it is the CHA identity calibration." },
        { "laps",       PLAT_OPT_INT, &G.laps,       "the `full` row issues TIMES = laps * 2^m, i.e. it walks the WHOLE family "
                                                     "`laps` times (default 1).  Binary code order repeats each lap verbatim, so "
                                                     "every address stays inside the solved family and inside the 1 GiB window no "
                                                     "matter how large this is -- that is the property that makes a long write "
                                                     "task safe (walker guide section 5)." },
        { NULL, 0, NULL, NULL }
    };
    const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1, .need_bar = 1, .unfreeze_pmon = 1 };
    G.ctx = exp_init(argc, argv, "walker_probe",
                     "device_cha_set_walker M3: solve a (CHA,set) family, shadow it, issue it, "
                     "and ask every CHA who saw it (spec: doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md)",
                     opts, &PRE);
    if (!G.ctx) return 1;
    int rc = 1;
    if (!G.map_in) { fprintf(stderr, "REFUSED: --map-in is required\n"); goto out; }
    G.sock = G.node == 0 ? 0 : 1;
    if (G.hammer_cpu < 0) G.hammer_cpu = G.sock ? 60 : 31;
    G.do_g0 = strstr(G.rows_s, "g0") != NULL;
    G.do_single = strstr(G.rows_s, "single") != NULL;
    G.do_full = strstr(G.rows_s, "full") != NULL;
    if (wp_parse_hint(G.hint_s, &G.hint4, &G.is_write) != 0) {
        fprintf(stderr, "REFUSED: --hint %s (nc|shared|owned|wr_nc|wr_owned|wr_nc_push)\n", G.hint_s);
        goto out;
    }
    if (G.laps < 1) { fprintf(stderr, "REFUSED: --laps %d must be >= 1\n", G.laps); goto out; }
    snprintf(G.run_id, sizeof G.run_id, "m3_%lld", (long long)time(NULL));
    srand((unsigned)G.seed);
    plat_report_kv(G.ctx->rep, "rows", "%s", G.rows_s);
    plat_report_kv_int(G.ctx->rep, "seed", G.seed);
    plat_report_kv_int(G.ctx->rep, "hammer_cpu", G.hammer_cpu);
    plat_report_kv(G.ctx->rep, "hint", "%s", G.hint_s);
    plat_report_kv(G.ctx->rep, "cache_hint_reg", "0x%03x",
                   (unsigned)(G.hint4 & 0xFu) | (G.is_write ? 0x10u : 0u));
    plat_report_kv_bool(G.ctx->rep, "is_write", G.is_write);
    plat_report_kv_int(G.ctx->rep, "laps", G.laps);
    if (G.is_write) {
        plat_report_kv(G.ctx->rep, "pattern", "0x%016" PRIx64, (uint64_t)WP_WR_PATTERN);
        plat_report_kv(G.ctx->rep, "pattern_delta", "0x%" PRIx64, (uint64_t)WP_WR_PATTERN_DELTA);
    }
    if (G.ctx->dry_run) { printf("[dry-run] rows %s reps %d node %d hint %s laps %d map %s\n",
                                 G.rows_s, G.reps, G.node, G.hint_s, G.laps, G.map_in); rc = 0; goto out; }

    plat_cpu_freq_pin(G.hammer_cpu);
    if (plat_cpu_pin_and_ramp(G.hammer_cpu) == 0) fprintf(stderr, "[warn] could not pin to cpu %d\n", G.hammer_cpu);
    plat_report_csv_header(G.ctx->rep, WP_CSV_HEADER);
    if (wp_window() || wp_map() || wp_device()) goto out;
    G.cha = plat_cha_open(2);
    if (!G.cha) { fprintf(stderr, "REFUSED: plat_cha_open failed\n"); goto out; }
    plat_cha_uncore_pin(G.cha, 0x17);
    plat_report_kv_bool(G.ctx->rep, "uncore_pinned", 1);
    /* The iMC witness is a nice-to-have on a read row and the G_WR gate on a
     * wr_nc row, so a failure to open it is only fatal for wr_nc. */
    G.imc = plat_imc_open(G.sock, WP_IMC, 2);
    plat_report_kv_bool(G.ctx->rep, "imc_open", G.imc != NULL);
    if (G.imc) {
        plat_report_kv_int(G.ctx->rep, "imc_boxes", plat_imc_nbox(G.imc));
        plat_report_kv_int(G.ctx->rep, "imc_unavailable", plat_imc_unavailable(G.imc));
    } else if (G.is_write && G.hint4 == TGEN_HINT_WR_NC) {
        fprintf(stderr, "REFUSED: --hint wr_nc needs the iMC CAS witness (G_WR) and "
                        "plat_imc_open(socket %d) failed\n", G.sock);
        goto out;
    }

    rc = 0;
    if (G.do_g0 && wp_g0() != 0) { rc = 2; goto out; }
    if ((G.do_single || G.do_full) && wp_matrix() != 0) rc = 3;
out:
    wp_restore();
    if (G.imc) plat_imc_close(G.imc);
    if (G.cha) plat_cha_close(G.cha);
    if (G.opened) { tgen_close(&G.h); G.opened = 0; }
    if (G.win) bw_free(G.win);
    if (exp_finish(G.ctx) != 0 && rc == 0) rc = 1;
    return rc;
}
