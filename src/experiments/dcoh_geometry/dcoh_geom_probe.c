/**
 * File: src/experiments/dcoh_geometry/dcoh_geom_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   DCOH host-cache geometry: which PA bits pick a bucket (set x slice), how
 *   many are XOR-folded, and how many ways a bucket holds.  The device's port 1
 *   walks a single-PA-bit walker family under TGEN_MODE_SERIALIZE; per-op ns
 *   from the task's cycle count is the witness (hit ~device-internal, miss ~a
 *   CXL round trip).  Every launch is one CSV row; ALL verdicts live in
 *   python/experiments/dcoh_geometry/analyze_geometry.py.
 *
 *   Design spec: doc/specs/2026-08-24-dcoh-geometry-ds.zh.md (§3 shape, §5 gates,
 *   §7 output).  Model: src/experiments/device_cha_set_walker/walker_probe.c.
 */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#include "bandwidth/bw_alloc.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "exp.h"
#include "experiments/dcoh_geometry/dg_family.h"
#include "platform/plat_cpu.h"
#include "platform/plat_walk.h"

/* spec §7, frozen. 23 columns. tests/unit/test_dcoh_geom_csv_schema.py pins it. */
#define DG_CSV_HEADER \
    "run_id,round,phase,hint,family,base_pa,masks,nlines,launch,lap,times," \
    "status,cycles,cycles_ovfl,req_counter,resp_counter,walk_cnt,walk_acc,acc_golden," \
    "t_op_ns,witness,prq_ins_sum,gate_flags\n"

#define DG_MAX_FAM   256
#define DG_MAX_LIST  32

typedef struct {
    /* cli */
    const char *bdf, *phase, *hint_s, *triple_s, *kernel_s, *bucket_s, *pairs_s, *bits_s;
    const char *ps_tenants_s;
    int node, round, nlines, laps, wayscan_max, num_of_slices;
    long long seed, base_offset;
    /* resolved */
    exp_ctx_t     *ctx;
    tgen_handle_t  h;
    int            opened;
    bw_buf_t      *win;
    uint64_t       win_pa, win_va, base;
    uint8_t        hint4;
    int            triple[3], ntriple;
    int            kernel[DG_MAX_LIST], nkernel;
    int            bucket[DG_MAX_LIST], nbucket;
    int            bits_lo, bits_hi;
    dg_family_t    fam[DG_MAX_FAM];
    int            nfam;
    char           run_id[64];
} dg_t;

static dg_t G;

/* ---- list parsing ("29,28,27", "6-29", "6^7,6^8") ------------------------- */
static int parse_list(const char *s, int *out, int max)
{
    int n = 0;
    if (!s || !*s) return 0;
    while (*s) {
        if (n >= max) return -1;   /* more elements than the caller can hold: refuse, don't truncate */
        char *end; long v = strtol(s, &end, 10);
        if (end == s) return -1;
        out[n++] = (int)v; s = end;
        if (*s == ',') s++; else if (*s) return -1;
    }
    return n;
}
static int parse_range(const char *s, int *lo, int *hi)
{
    char *end; long a = strtol(s, &end, 10);
    if (end == s || *end != '-') return -1;
    long b = strtol(end + 1, &end, 10);
    if (*end) return -1;
    *lo = (int)a; *hi = (int)b;
    return 0;
}

/* ---- family enumeration per phase (spec §3.3) ------------------------------ */
static int add_fam(const dg_family_t *f)
{
    if (G.nfam >= DG_MAX_FAM) {
        fprintf(stderr, "REFUSED: more than %d families in one phase\n", DG_MAX_FAM);
        return -1;
    }
    if (dg_family_check(f, G.win_pa, 1ull << 30) != 0) {
        fprintf(stderr, "REFUSED (G-A): family %s fails the window/mask check\n", f->name);
        return -1;
    }
    G.fam[G.nfam++] = *f;
    return 0;
}

/* Names the failure when the family itself cannot be built (out-of-range bit,
 * duplicate mask, etc.) -- without this, "dg_family_bits(...) || add_fam(&f)"
 * short-circuits on the LEFT side and enumerate() returns -1 with no message
 * at all, leaving the user to guess which of the family's bits was bad. */
static int build_fam(int rc, const char *desc)
{
    if (rc != 0) {
        fprintf(stderr, "REFUSED: cannot build family %s\n", desc);
        return -1;
    }
    return 0;
}

/* Fisher-Yates over fam[from..nfam) with the run's seed (spec §4: shuffled
 * inside a phase; `triple` is never shuffled). */
static void shuffle_from(int from)
{
    uint64_t z = (uint64_t)G.seed * 0x9E3779B97F4A7C15ull + (uint64_t)G.round;
    for (int i = G.nfam - 1; i > from; i--) {
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull; z ^= z >> 27;
        int j = from + (int)(z % (uint64_t)(i - from + 1));
        dg_family_t t = G.fam[i]; G.fam[i] = G.fam[j]; G.fam[j] = t;
    }
}

/* True iff b is one of the three T* bits (all three, not just the two fixed
 * ones dg_family_pair itself checks -- spec 2026-08-25 amendment sec 3.4). */
static int is_triple_bit(int b)
{
    for (int j = 0; j < G.ntriple && j < 3; j++) if (G.triple[j] == b) return 1;
    return 0;
}

static int enumerate(void)
{
    dg_family_t f;
    G.nfam = 0;
    if (strcmp(G.phase, "calib0") == 0 || strcmp(G.phase, "triple") == 0) {
        if (build_fam(dg_family_bits(&f, "C0", G.base, NULL, 0), "C0") || add_fam(&f)) return -1;
    }
    if (strcmp(G.phase, "triple") == 0) {
        /* sliding triples {29,28,27} ... {22,21,20}, in this order, never shuffled */
        for (int t = DG_BIT_HI; t - 2 >= 20; t--) {
            int bits[3] = { t, t - 1, t - 2 }; char nm[32];
            snprintf(nm, sizeof nm, "T%d.%d.%d", t, t - 1, t - 2);
            if (build_fam(dg_family_bits(&f, nm, G.base, bits, 3), nm) || add_fam(&f)) return -1;
        }
        return 0;
    }
    if (strcmp(G.phase, "bitscan") == 0) {
        if (G.ntriple != 3) { fprintf(stderr, "REFUSED: --phase bitscan needs --triple a,b,c\n"); return -1; }
        /* F_b = F(T*[0..1] u {b}), nfixed = 2 (spec 2026-08-25 amendment, sec 3.4):
         * only the top two T* bits are fixed. b still ranges over --bits minus
         * ALL THREE T* bits, so the exclusion below is unchanged and the count
         * for the default 6-29 range stays 21. */
        for (int b = G.bits_lo; b <= G.bits_hi; b++) {
            int in = 0; for (int j = 0; j < 3; j++) if (G.triple[j] == b) in = 1;
            if (in) continue;
            char desc[32]; snprintf(desc, sizeof desc, "b%d", b);
            if (build_fam(dg_family_flip(&f, G.base, G.triple, 2, b), desc) || add_fam(&f)) return -1;
        }
        shuffle_from(0);
        return 0;
    }
    if (strcmp(G.phase, "ladder") == 0) {
        if (G.nkernel < 6) { fprintf(stderr, "REFUSED: --phase ladder needs --kernel-bits with >= 6 bits (K*)\n"); return -1; }
        for (int k = 0; k <= 6; k++) {
            char nm[32]; snprintf(nm, sizeof nm, "H%d", k);
            if (build_fam(dg_family_bits(&f, nm, G.base, G.kernel, k), nm) || add_fam(&f)) return -1;
        }
        shuffle_from(0);
        return 0;
    }
    if (strcmp(G.phase, "pairscan") == 0) {
        if (G.ntriple != 3) { fprintf(stderr, "REFUSED: --phase pairscan needs --triple\n"); return -1; }
        /* F(T*[0..1] u {bit(b1)^bit(b2)}), nfixed = 2 (spec 2026-08-25 amendment,
         * sec 3.4). dg_family_pair only refuses b1/b2 equal to a FIXED bit; with
         * nfixed = 2, T*[2] is no longer fixed, so it would slip through that
         * check. T*[2] is a kernel bit and never belongs in --bucket-bits/--pairs
         * (bitscan never classifies a T* bit), so refuse it here explicitly. */
        if (G.pairs_s && *G.pairs_s) {
            const char *s = G.pairs_s;
            while (*s) {
                char *end; long a = strtol(s, &end, 10);
                if (end == s || *end != '^') { fprintf(stderr, "REFUSED: bad --pairs near '%s'\n", s); return -1; }
                long b = strtol(end + 1, &end, 10);
                if (is_triple_bit((int)a) || is_triple_bit((int)b)) {
                    fprintf(stderr, "REFUSED: --pairs bit %ld is a T* bit (pairscan only pairs bucket bits)\n",
                            is_triple_bit((int)a) ? a : b);
                    return -1;
                }
                char desc[32]; snprintf(desc, sizeof desc, "b%ld^b%ld", a, b);
                if (build_fam(dg_family_pair(&f, G.base, G.triple, 2, (int)a, (int)b), desc) || add_fam(&f)) return -1;
                s = end; if (*s == ',') s++; else if (*s) { fprintf(stderr, "REFUSED: bad --pairs\n"); return -1; }
            }
        } else {
            if (G.nbucket < 2) { fprintf(stderr, "REFUSED: --phase pairscan needs --bucket-bits (>= 2) or --pairs\n"); return -1; }
            for (int i = 0; i < G.nbucket; i++)
                if (is_triple_bit(G.bucket[i])) {
                    fprintf(stderr, "REFUSED: --bucket-bits bit %d is a T* bit (pairscan only pairs bucket bits)\n", G.bucket[i]);
                    return -1;
                }
            for (int i = 0; i < G.nbucket; i++) for (int j = i + 1; j < G.nbucket; j++) {
                char desc[32]; snprintf(desc, sizeof desc, "b%d^b%d", G.bucket[i], G.bucket[j]);
                if (build_fam(dg_family_pair(&f, G.base, G.triple, 2, G.bucket[i], G.bucket[j]), desc) || add_fam(&f)) return -1;
            }
        }
        shuffle_from(0);
        return 0;
    }
    if (strcmp(G.phase, "wayscan") == 0) {
        if (G.nkernel < 4) { fprintf(stderr, "REFUSED: --phase wayscan needs --kernel-bits with >= 4 bits\n"); return -1; }
        for (uint32_t n = 1; n <= (uint32_t)G.wayscan_max; n++) {
            char desc[32]; snprintf(desc, sizeof desc, "W%u", n);
            if (build_fam(dg_family_prefix(&f, G.base, G.kernel, 4, n), desc) || add_fam(&f)) return -1;
        }
        shuffle_from(0);
        return 0;
    }
    if (strcmp(G.phase, "calib0") == 0) return 0;
    fprintf(stderr, "REFUSED: unknown --phase %s\n", G.phase);
    return -1;
}

/* ---- window (spec §3.2, §9 item 3/8) ---------------------------------------- */
static int dg_window(void)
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
    if (bw_buf_pa_outside_node(G.win, hdm) != 1) { fprintf(stderr, "REFUSED: the window overlaps (or cannot be proven outside) the HDM node's PA ranges (spec 9 item 3)\n"); return -1; }
    G.win_pa = G.win->chunks[0].phys;
    G.win_va = (uint64_t)(uintptr_t)G.win->chunks[0].virt;
    if (G.win_pa & ((1ull << 30) - 1)) { fprintf(stderr, "REFUSED: window PA 0x%" PRIx64 " is not 1 GiB aligned (spec 3.2)\n", G.win_pa); return -1; }
    memset(G.win->chunks[0].virt, 0, (size_t)1 << 30);
    /* re-base every family onto the real window (they were built at offset 0) */
    for (int i = 0; i < G.nfam; i++) {
        G.fam[i].w.base += G.win_pa;
        if (dg_family_check(&G.fam[i], G.win_pa, 1ull << 30) != 0) { fprintf(stderr, "REFUSED (G-A): %s after rebase\n", G.fam[i].name); return -1; }
    }
    plat_report_kv(G.ctx->rep, "window_pa", "0x%016" PRIx64, G.win_pa);
    plat_report_kv_int(G.ctx->rep, "node", G.node);
    plat_report_kv_int(G.ctx->rep, "hdm_node", hdm);
    printf("[window] 1 GiB at PA 0x%016" PRIx64 " on node %d (HDM node %d); BASE = +0x%" PRIx64 "\n", G.win_pa, G.node, hdm, G.base);
    return 0;
}

/* ---- device (spec §9 item 4) -------------------------------------------------- */
static void dg_restore(void)
{
    if (G.opened) {
        tgen_status_t st;
        (void)tgen_walk_disarm(&G.h);
        (void)tgen_pressure_disarm(&G.h);
        (void)tgen_set_mode(&G.h, 0);
        (void)tgen_ext_flush_host(&G.h, &st);
        (void)tgen_walk_disarm(&G.h);
    }
}
/* exp_init() installs its OWN SIGINT/SIGTERM restore handler (via sigaction,
 * see exp_install_restore_hooks() in src/platform/exp.c) before dg_device()
 * runs -- but only where the disposition was still SIG_DFL when it ran.
 * signal() below UNCONDITIONALLY replaces whatever is currently installed,
 * so without the chaining a Ctrl-C would run dg_restore() and stop there,
 * silently skipping exp_init()'s own prefetcher/cpufreq restore. Saving the
 * previous handler and chaining to it (unless it is SIG_DFL/SIG_IGN, in
 * which case there is nothing useful to chain to) keeps that restore alive. */
static void (*g_prev_sigint)(int)  = NULL;
static void (*g_prev_sigterm)(int) = NULL;

static void dg_restore_sig(int sig)
{
    dg_restore();
    void (*prev)(int) = (sig == SIGINT) ? g_prev_sigint : g_prev_sigterm;
    if (prev != NULL && prev != SIG_DFL && prev != SIG_IGN) {
        prev(sig);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static int dg_device(void)
{
    uint64_t id = 0, ts = 0;
    if (tgen_open(&G.h, G.bdf) != 0) { fprintf(stderr, "REFUSED: tgen_open(%s)\n", G.bdf); return -1; }
    G.opened = 1;
    atexit(dg_restore);
    g_prev_sigint  = signal(SIGINT, dg_restore_sig);
    g_prev_sigterm = signal(SIGTERM, dg_restore_sig);
    if (tgen_walk_probe(&G.h, &id) != 0) {
        fprintf(stderr, "REFUSED: TGEN_WALK_ID = 0x%016" PRIx64 " -- no walker in this bitstream, or the BAR is not enabled (setpci -s %s COMMAND)\n", id, G.bdf);
        return -1;
    }
    (void)avmm_mem_read64(&G.h.mem, TIMESTAMP_OFFSET, &ts);
    plat_report_kv(G.ctx->rep, "bitstream_ts", "0x%016" PRIx64, ts);
    plat_report_kv(G.ctx->rep, "walk_id", "0x%016" PRIx64, id);
    (void)tgen_walk_disarm(&G.h);
    (void)tgen_pressure_disarm(&G.h);
    printf("[device] %s TIMESTAMP 0x%016" PRIx64 " TGEN_WALK_ID 0x%016" PRIx64 "\n", G.bdf, ts, id);
    return 0;
}

/* ---- one launch = one CSV row ------------------------------------------------ */
typedef struct { uint32_t cycles, req, resp, cnt; int status, ovfl, acc_ok; uint64_t acc, golden; } dg_launch_t;

static int dg_launch(const dg_family_t *f, uint32_t times, dg_launch_t *o)
{
    tgen_config_t c; tgen_batch_result_t res; tgen_walk_rb_t rb;
    memset(&c, 0, sizeof c); memset(&res, 0, sizeof res); memset(o, 0, sizeof *o);
    c.address = f->w.base; c.stride = 64; c.times = times;
    c.cache_hint = G.hint4; c.is_write = 0; c.target_hdm = 0; c.d2h_bypass = 0;
    c.walk.en = 1; c.walk.gray = 0; c.walk.mode = TGEN_WALK_ISSUE; c.walk.m = f->w.m; c.walk.base = f->w.base;
    memcpy(c.walk.basis, f->w.basis, sizeof c.walk.basis);
    if (tgen_reset(&G.h) || tgen_check_ready(&G.h) || tgen_set_mode(&G.h, TGEN_MODE_SERIALIZE)
        || tgen_dual_launch(&G.h, &c, NULL, 0) != 0) { o->status = -1; return -1; }
    int wait_ok = (tgen_wait_batch(&G.h, &res) == 0);
    memset(&rb, 0, sizeof rb);
    tgen_walk_readback(&G.h, 1, &rb);
    o->status = (int)res.p1.status; o->cycles = res.p1.cycles; o->ovfl = res.p1.cycles_ovfl;
    o->req = res.p1.req_counter; o->resp = res.p1.resp_counter;
    o->cnt = rb.cnt; o->acc = rb.acc;
    o->golden = dg_family_acc(f, o->req);
    /* G-E: cnt == req, and ACC == golden unless the digest is degenerate (req % 128 == 0) */
    o->acc_ok = (rb.cnt == (o->req & TGEN_WALK_STATUS_CNT_MASK)) && ((o->req % 128) == 0 || rb.acc == o->golden);
    (void)tgen_walk_disarm(&G.h);
    /* the completion-time gate: a bad wait, a non-SUCCESS status, a saturated
     * cycle counter, a request/response count that does not match TIMES, or a
     * failed G-E accumulator check all mean this launch did NOT do what the
     * cell asked -- the caller must see -1 so it reaches cells_invalid and the
     * exit code, not just a gate_flags letter in the CSV. */
    if (!wait_ok || o->status != (int)TGEN_STATUS_SUCCESS || o->ovfl
        || o->req != times || o->resp != times || !o->acc_ok) {
        fprintf(stderr, "[cell %s] launch: gate %s\n", f->name,
                o->status >= 0 ? tgen_status_str((tgen_status_t)o->status) : "launch_error");
        return -1;
    }
    return 0;
}

static void dg_csv(const dg_family_t *f, const char *launch, int lap, uint32_t times, const dg_launch_t *o)
{
    char ms[256]; dg_family_masks_str(f, ms, sizeof ms);
    /* gate_flags: "ok" or ';'-joined letters of the failed gates (spec §5.3) */
    char gates[16] = ""; int st_ok = (o->status == (int)TGEN_STATUS_SUCCESS && o->ovfl == 0 && o->req == times && o->resp == times);
    if (!st_ok) strcat(gates, "B");
    if (!o->acc_ok) { if (*gates) strcat(gates, ";"); strcat(gates, "E"); }
    double t_op = times ? (double)tgen_cycles_to_ns(o->cycles) / (double)times : 0.0;
    plat_report_csv_row(G.ctx->rep,
        "%s,%d,%s,%s,%s,0x%016" PRIx64 ",%s,%u,%s,%d,%u,"
        "%s,%u,%d,%u,%u,%u,0x%016" PRIx64 ",0x%016" PRIx64 ","
        "%.2f,%s,%s,%s",
        G.run_id, G.round, G.phase, G.hint_s, f->name, f->w.base, ms, f->nlines, launch, lap, times,
        o->status >= 0 ? tgen_status_str((tgen_status_t)o->status) : "launch_error", o->cycles, o->ovfl, o->req, o->resp,
        o->cnt, o->acc, o->golden,
        t_op, "serialize", "", *gates ? gates : "ok");
}

/* Host-side hygiene before a cell (spec §4, §9 item 6/7): clflush the family's
 * lines so the miss is served from DRAM whatever the previous hint did, then
 * FLUSH_HOST so the DCOH starts the cell empty.  A plain clflush loop is not one
 * of the L0 primitives the root CLAUDE.md forbids re-writing. */
static int dg_cell_prep(const dg_family_t *f)
{
    tgen_status_t st = TGEN_STATUS_INVALID;
    for (uint32_t i = 0; i < f->nlines; i++) {
        uint64_t va = G.win_va + (dg_family_addr(f, i) - G.win_pa);
        _mm_clflush((const void *)(uintptr_t)va);
    }
    _mm_mfence();
    if (tgen_ext_flush_host(&G.h, &st) != 0 || st != TGEN_STATUS_SUCCESS) {
        fprintf(stderr, "[cell %s] FLUSH_HOST failed: %s\n", f->name, tgen_status_str(st));
        return -1;
    }
    return 0;
}

/* One cell for every phase but wayscan: cold (TIMES = nlines) + warm (TIMES = laps * nlines). */
static int dg_cell(const dg_family_t *f)
{
    dg_launch_t o; int bad = 0;
    if (dg_cell_prep(f) != 0) return -1;
    if (dg_launch(f, f->nlines, &o) != 0) bad = 1;
    dg_csv(f, "cold", 0, f->nlines, &o);
    double t_cold = f->nlines ? (double)tgen_cycles_to_ns(o.cycles) / f->nlines : 0;
    if (dg_launch(f, (uint32_t)G.laps * f->nlines, &o) != 0) bad = 1;
    dg_csv(f, "warm", 0, (uint32_t)G.laps * f->nlines, &o);
    double t_warm = (G.laps && f->nlines) ? (double)tgen_cycles_to_ns(o.cycles) / ((double)G.laps * f->nlines) : 0;
    printf("[cell] %-10s n=%-3u cold %.1f ns/op  warm %.1f ns/op%s\n", f->name, f->nlines, t_cold, t_warm, bad ? "  (launch error)" : "");
    return bad ? -1 : 0;
}

/* wayscan (spec §3.5): the counter cannot wrap at a non-power-of-two N, so each
 * lap is its own launch (start clears cnt, fpga_spec 4.13.5). Lap 1 is the cold
 * one; the analyzer takes the median of laps 2..laps. */
static int dg_cell_wayscan(const dg_family_t *f)
{
    dg_launch_t o; int bad = 0; double sum = 0;
    if (dg_cell_prep(f) != 0) return -1;
    for (int lap = 0; lap < G.laps; lap++) {
        if (dg_launch(f, f->nlines, &o) != 0) bad = 1;
        dg_csv(f, lap == 0 ? "cold" : "lap", lap, f->nlines, &o);
        if (lap > 0) sum += (double)tgen_cycles_to_ns(o.cycles) / f->nlines;
    }
    printf("[cell] %-10s N=%-3u mean warm lap %.1f ns/op%s\n", f->name, f->nlines, (G.laps && f->nlines) ? sum / (G.laps - 1) : 0, bad ? "  (launch error)" : "");
    return bad ? -1 : 0;
}

static int dg_run_all(void)
{
    int invalid = 0, way = strcmp(G.phase, "wayscan") == 0;
    for (int i = 0; i < G.nfam; i++)
        if ((way ? dg_cell_wayscan(&G.fam[i]) : dg_cell(&G.fam[i])) != 0) invalid++;
    plat_report_kv_int(G.ctx->rep, "cells", G.nfam);
    plat_report_kv_int(G.ctx->rep, "cells_invalid", invalid);
    plat_report_say(G.ctx->rep, "%s/%s/r%d: %d cells, %d with a launch error\n", G.phase, G.hint_s, G.round, G.nfam, invalid);
    return invalid ? -1 : 0;
}

int main(int argc, char **argv)
{
    memset(&G, 0, sizeof G);
    G.bdf = "0000:bd:00.1"; G.node = 1; G.phase = "calib0"; G.hint_s = "shared";
    G.round = 1; G.nlines = 8; G.laps = 64; G.wayscan_max = 16; G.seed = 20260824; G.base_offset = -1;
    G.triple_s = ""; G.kernel_s = ""; G.bucket_s = ""; G.pairs_s = ""; G.bits_s = "6-29";
    G.num_of_slices = 0; G.ps_tenants_s = "none";
    const plat_opt_t OPTS[] = {
        { "bdf",         PLAT_OPT_STR, &G.bdf,         "PCI BDF of the CXL device (default 0000:bd:00.1)" },
        { "node",        PLAT_OPT_INT, &G.node,        "DRAM node of the 1 GiB window (default 1)" },
        { "phase",       PLAT_OPT_STR, &G.phase,       "calib0|triple|bitscan|ladder|pairscan|wayscan (spec 3.3)" },
        { "hint",        PLAT_OPT_STR, &G.hint_s,      "shared|owned|nc (spec 3.6)" },
        { "round",       PLAT_OPT_INT, &G.round,       "round number 1..3; picks the BASE offset (spec 3.2)" },
        { "nlines",      PLAT_OPT_INT, &G.nlines,      "lines per bitscan/pairscan family (must be 8; anything "
          "else is REFUSED -- the 16-line form cannot separate bucket from kernel bits under LRU "
          "replacement, spec 3.4)" },
        { "laps",        PLAT_OPT_INT, &G.laps,        "warm laps per cell (default 64, 2..1024; spec 4)" },
        { "seed",        PLAT_OPT_U64, &G.seed,        "shuffle + BASE offset seed (default 20260824)" },
        { "base-offset", PLAT_OPT_U64, &G.base_offset, "override the BASE offset inside the window (bytes)" },
        { "triple",      PLAT_OPT_STR, &G.triple_s,    "T*: three kernel bits, e.g. 29,28,27 (bitscan/pairscan)" },
        { "kernel-bits", PLAT_OPT_STR, &G.kernel_s,    "K*: kernel bits, T* first, e.g. 29,28,27,26,25,24 (ladder/wayscan)" },
        { "bucket-bits", PLAT_OPT_STR, &G.bucket_s,    "bucket bits from bitscan, e.g. 6,7,8 (pairscan)" },
        { "pairs",       PLAT_OPT_STR, &G.pairs_s,     "explicit pair list 6^7,6^8 (pairscan; overrides --bucket-bits)" },
        { "bits",        PLAT_OPT_STR, &G.bits_s,      "bit range for bitscan (default 6-29)" },
        { "wayscan-max", PLAT_OPT_INT, &G.wayscan_max, "largest prefix N for wayscan (default 16)" },
        { "num-of-slices", PLAT_OPT_INT, &G.num_of_slices,
          "the CXL IP's NUM_OF_SLICES parameter (vendor user guide 763328 p.72 Table 38), RECORDED "
          "in the manifest and used nowhere -- same convention as dcoh_set_assoc's --num-of-slices. "
          "0 = unknown (default); run_geometry.sh passes it from the .ip file" },
        { "ps-tenants",  PLAT_OPT_STR, &G.ps_tenants_s,
          "G-F, manifest only: space-joined `ps -eo comm=` matches for the other rig binaries the "
          "runner saw before starting, or \"none\"" },
        { NULL, 0, NULL, NULL }
    };
    const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1, .need_bar = 1, .unfreeze_pmon = 0 };
    G.ctx = exp_init(argc, argv, "dcoh_geom_probe",
                     "DCOH host-cache geometry: bucket bits, XOR folding and ways via walker families "
                     "under SERIALIZE (spec: doc/specs/2026-08-24-dcoh-geometry-ds.zh.md)",
                     OPTS, &PRE);
    if (!G.ctx) return 1;
    int rc = 1;

    if (strcmp(G.hint_s, "shared") == 0) G.hint4 = TGEN_HINT_RD_SHARED;
    else if (strcmp(G.hint_s, "owned") == 0) G.hint4 = TGEN_HINT_RD_OWNED;
    else if (strcmp(G.hint_s, "nc") == 0) G.hint4 = TGEN_HINT_RD_NC;
    else { fprintf(stderr, "REFUSED: --hint %s\n", G.hint_s); goto out; }
    if (G.nlines != 8) { fprintf(stderr, "REFUSED: --nlines must be 8 (spec 3.4; the 16-line form cannot separate under LRU replacement)\n"); goto out; }
    if (G.round < 1 || G.round > 3) { fprintf(stderr, "REFUSED: --round must be 1..3 (spec 3.2)\n"); goto out; }
    if (G.laps < 2 || G.laps > 1024) { fprintf(stderr, "REFUSED: --laps must be 2..1024 (32-bit cycle counter at 400 MHz)\n"); goto out; }
    if (G.wayscan_max < 1 || G.wayscan_max > 16) { fprintf(stderr, "REFUSED: --wayscan-max out of range\n"); goto out; }
    G.ntriple = parse_list(G.triple_s, G.triple, 3);
    G.nkernel = parse_list(G.kernel_s, G.kernel, DG_MAX_LIST);
    G.nbucket = parse_list(G.bucket_s, G.bucket, DG_MAX_LIST);
    if (G.ntriple < 0 || G.nkernel < 0 || G.nbucket < 0 || parse_range(G.bits_s, &G.bits_lo, &G.bits_hi)) {
        fprintf(stderr, "REFUSED: bad --triple/--kernel-bits/--bucket-bits/--bits\n"); goto out;
    }
    if (G.bits_lo < DG_BIT_LO || G.bits_lo > G.bits_hi || G.bits_hi > DG_BIT_HI) {
        fprintf(stderr, "REFUSED: --bits must be lo-hi with %d <= lo <= hi <= %d\n", DG_BIT_LO, DG_BIT_HI); goto out;
    }
    if (G.ntriple == 3 && G.nkernel >= 3 && memcmp(G.triple, G.kernel, sizeof G.triple) != 0) {
        fprintf(stderr, "REFUSED: --kernel-bits must start with --triple (K*[0..2] = T*, spec 2)\n"); goto out;
    }
    /* The window PA is not known before allocation; families are enumerated
     * against a placeholder base and re-based in dg_window() once the window
     * exists.  dry-run prints them relative to offset 0. */
    G.win_pa = 0;
    G.base = (G.base_offset >= 0 ? (uint64_t)G.base_offset : dg_base_offset((uint64_t)G.seed, G.round));
    snprintf(G.run_id, sizeof G.run_id, "geom_%s_%s_r%d_%lld", G.phase, G.hint_s, G.round, (long long)time(NULL));
    plat_report_kv(G.ctx->rep, "run_id", "%s", G.run_id);
    plat_report_kv(G.ctx->rep, "base_offset", "0x%" PRIx64, G.base);
    plat_report_kv_int(G.ctx->rep, "nlines_scan", G.nlines);
    plat_report_kv_int(G.ctx->rep, "laps", G.laps);
    plat_report_kv(G.ctx->rep, "t_star", "%s", G.triple_s);
    plat_report_kv(G.ctx->rep, "k_star", "%s", G.kernel_s);
    plat_report_kv(G.ctx->rep, "witness", "serialize");
    /* num_of_slices: dump_opts() already recorded "--num-of-slices"'s raw CLI
     * value verbatim (the automatic per-option dump, step 6 of exp_init());
     * this second, underscore-named key is the one the design spec and
     * dcoh_set_assoc actually document, written only when known (> 0). */
    if (G.num_of_slices > 0) plat_report_kv_int(G.ctx->rep, "num_of_slices", G.num_of_slices);
    plat_report_kv(G.ctx->rep, "ps_tenants", "%s", G.ps_tenants_s);
    /* msr_1a4_before_run (spec §9 item 5 / §7 manifest list): under --dry-run
     * this probe never opens the device or touches an MSR, so read it only
     * off that path -- --dry-run without root would otherwise just get -1
     * back from plat_cpu_prefetch_read() anyway, but skipping the call keeps
     * the dry-run path genuinely hardware-inert, not merely "inert because
     * the read failed". */
    plat_report_kv_int(G.ctx->rep, "msr_1a4_before_run",
                        G.ctx->dry_run ? -1 : plat_cpu_prefetch_read(0));
    if (enumerate() != 0) goto out;
    plat_report_kv_int(G.ctx->rep, "families", G.nfam);
    if (G.ctx->dry_run) {
        for (int i = 0; i < G.nfam; i++) {
            char ms[256]; dg_family_masks_str(&G.fam[i], ms, sizeof ms);
            printf("[dry-run] %-10s base+0x%" PRIx64 " m=%d nlines=%u masks=%s\n",
                   G.fam[i].name, G.fam[i].w.base, G.fam[i].w.m, G.fam[i].nlines, ms);
        }
        rc = 0; goto out;
    }
    plat_report_csv_header(G.ctx->rep, DG_CSV_HEADER);
    if (dg_window() || dg_device()) goto out;
    rc = dg_run_all() == 0 ? 0 : 3;
out:
    dg_restore();
    if (G.opened) { tgen_close(&G.h); G.opened = 0; }
    if (G.win) bw_free(G.win);
    if (exp_finish(G.ctx) != 0 && rc == 0) rc = 1;
    return rc;
}
