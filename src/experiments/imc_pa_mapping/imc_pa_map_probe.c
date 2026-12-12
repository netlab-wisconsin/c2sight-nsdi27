/**
 * File: src/experiments/imc_pa_mapping/imc_pa_map_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md.
 *   Results:     doc/opened_issues/imc_pa_mapping/README.md.
 *   NO MEASURED NUMBER MAY BE QUOTED FROM EITHER THIS FILE OR THE SPEC.
 *
 *   THE QUESTION. This rig already has verified `PA -> CHA` and `PA -> set`
 *   predicates, and a socket-aggregate iMC CAS reader. Neither answers "which
 *   memory controller does THIS cache line go to", so `same CHA, diff IMC` --
 *   the address pool the GDIR/DRAM bw-lat experiments are built on -- has
 *   never been shown to exist. Four questions, in order (ds §1):
 *
 *     1. is a PA's `imc_box` stable and repeatably decidable on this boot?
 *     2. how do Linux's `uncore_imc_N` compose into `imc_id`/`channel_id`?
 *     3. are `cha_id` and `imc_id` independent, partly coupled, or bound 1:1?
 *     4. are the four `same/diff CHA x same/diff IMC` pools constructible?
 *
 *   THE INSTRUMENT. One candidate line at a time, a classifier drives many
 *   DRAM reads at it and the per-box `CAS_COUNT.RD` vector says where they
 *   landed. WORK minus a matched-wall-time IDLE window, so ambient traffic is
 *   subtracted rather than assumed away; `purity` (dominant / total) is the
 *   classification confidence and an INPUT THRESHOLD, never a result. The
 *   primary classifier is the FPGA issuing `RdCurr` (non-allocating, so
 *   repeat two is not a device-cache hit, and no host core is in the loop);
 *   the host `clflush + load` arm cross-validates the LABEL only -- never the
 *   CAS count, because the two take different paths (ds §10 blind spot 5).
 *
 *   `imc_box` IS NOT `imc_id`. The box index is a Linux PMU label. The
 *   physical columns stay EMPTY unless ipm_boxmap_decide() gets two
 *   independent agreeing evidences (ds §5.2 G_BOX_MAP); everything downstream
 *   is allowed to speak in `imc_box` and nothing is allowed to speak in
 *   `IMC#k channel#j` on a guess.
 *
 *   NO EXTRAPOLATION, ANYWHERE. A PA the run did not classify is `unknown`.
 *   The in-run GF(2) model exists to CHOOSE candidates cheaply, and every line
 *   it proposes is then measured before it is written with verified = 1.
 *
 *   PHASES. A topology + signal pilot -> B CHA x IMC reachability census ->
 *   C PA-bit scan and the composition tests that keep or withdraw the XOR
 *   model -> D the four downstream pools, every line measured. A and B failing
 *   does not stop C (it is still diagnosis), but D may not be declared usable.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <immintrin.h>
#include <inttypes.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "exp.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_msr.h"
#include "platform/plat_timer.h"

#include "ipm_class.h"
#include "ipm_model.h"
#include "ipm_topo.h"
#include "ipm_vector.h"

#define GIB              (1024ULL * 1024 * 1024)
#define MAX_WIN          8
#define MAX_CHA          PLAT_CHA_MAX
#define SCHEMA_VERSION   1

/* ds §7.1 -- FROZEN. Adding a column is a schema bump, not an edit. */
#define IPM_CSV_HEADER \
    "schema_version,run_id,phase,cell_seq,rep,socket,node,page_kind,window_id," \
    "candidate_pa,offset,cha_pred,set_pred,classifier,classifier_cpu,classifier_ops," \
    "elapsed_ns,completed_ops,dominant_box,imc_id,channel_id,cas_total,cas_dominant," \
    "purity,m2m_dominant,model_name,model_pred_box,gate_flags"

/* ------------------------------------------------------------------ config -- */

static const char *g_nodes_s     = "0,1";
static const char *g_map_in      = "log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt";
static const char *g_phases      = "ABCD";
static const char *g_classifier  = "dev";
static const char *g_bdf         = "0000:bd:00.1";
static const char *g_label       = "";
static long long   g_ops         = 20000;
static long long   g_reps        = 5;
static long long   g_reps_retry  = 9;
static long long   g_windows     = 2;
static long long   g_cands_cha   = 4;
static long long   g_cha_check   = 24;
static long long   g_hammer_k    = 4000;
static long long   g_settle_us   = 200;
static long long   g_stream_mib  = 256;
static long long   g_idle_ms     = 20;
static long long   g_comp_tests  = 24;
static long long   g_pool_n      = 24;
static long long   g_pool_cha    = -1;
static long long   g_pool_cha_y  = -1;
static long long   g_pool_box    = -1;
static long long   g_host_cpu0   = 4;
static long long   g_host_cpu1   = 36;
static long long   g_seed        = 20260827;
static long long   g_bit_lo      = PLAT_ADDR_BIT_LO;
static long long   g_bit_hi      = PLAT_ADDR_BIT_HI;
static int         g_no_m2m      = 0;
static int         g_pilot_only  = 0;

static const plat_opt_t OPTS[] = {
    { "nodes",       PLAT_OPT_STR, &g_nodes_s,    "home NUMA nodes to census, comma list (default 0,1)" },
    { "map-in",      PLAT_OPT_STR, &g_map_in,     "measured PA->CHA map (plat_addr_map format)" },
    { "phases",      PLAT_OPT_STR, &g_phases,     "subset of ABCD to run (default ABCD)" },
    { "classifier",  PLAT_OPT_STR, &g_classifier, "primary classifier: dev | host (default dev)" },
    { "bdf",         PLAT_OPT_STR, &g_bdf,        "FPGA BDF for the device classifier" },
    { "label",       PLAT_OPT_STR, &g_label,      "free-text run label for the manifest" },
    { "ops",         PLAT_OPT_U64, &g_ops,        "classifier ops per WORK window (default 20000)" },
    { "reps",        PLAT_OPT_U64, &g_reps,       "reps per Phase C cell (default 5)" },
    { "reps-retry",  PLAT_OPT_U64, &g_reps_retry, "reps after a disagreeing label (default 9)" },
    { "windows",     PLAT_OPT_U64, &g_windows,    "1 GiB windows per node (default 2)" },
    { "cands-per-cha", PLAT_OPT_U64, &g_cands_cha,"Phase B candidates per (window, CHA) (default 4)" },
    { "cha-check",   PLAT_OPT_U64, &g_cha_check,  "G_CHA sample size per window (default 24)" },
    { "hammer-k",    PLAT_OPT_U64, &g_hammer_k,   "iterations per CHA hammer (default 4000)" },
    { "settle-us",   PLAT_OPT_U64, &g_settle_us,  "drain before each WORK window (default 200)" },
    { "stream-mib",  PLAT_OPT_U64, &g_stream_mib, "Phase A stream arm size, MiB (default 256)" },
    { "idle-ms",     PLAT_OPT_U64, &g_idle_ms,    "Phase A idle arm length, ms (default 20)" },
    { "comp-tests",  PLAT_OPT_U64, &g_comp_tests, "Phase C composition tests per window (default 24)" },
    { "pool-n",      PLAT_OPT_U64, &g_pool_n,     "lines per Phase D pool half (default 24)" },
    { "pool-cha",    PLAT_OPT_INT, &g_pool_cha,   "Phase D victim CHA X (default: densest from B)" },
    { "pool-cha-y",  PLAT_OPT_INT, &g_pool_cha_y, "Phase D companion CHA Y != X (default: next densest)" },
    { "pool-box",    PLAT_OPT_INT, &g_pool_box,   "Phase D victim imc_box M (default: densest from B)" },
    { "host-cpu-s0", PLAT_OPT_U64, &g_host_cpu0,  "host classifier core on socket 0 (default 4)" },
    { "host-cpu-s1", PLAT_OPT_U64, &g_host_cpu1,  "host classifier core on socket 1 (default 36)" },
    { "seed",        PLAT_OPT_U64, &g_seed,       "PRNG seed (default 20260827)" },
    { "bit-lo",      PLAT_OPT_U64, &g_bit_lo,     "Phase C lowest PA bit to flip (default 6)" },
    { "bit-hi",      PLAT_OPT_U64, &g_bit_hi,     "Phase C highest PA bit to flip (default 29)" },
    { "no-m2m",      PLAT_OPT_FLAG,&g_no_m2m,     "skip the M2M cross-check (weakens G_BOX_MAP)" },
    { "pilot-only",  PLAT_OPT_FLAG,&g_pilot_only, "run the Phase A signal pilot and stop" },
    { NULL, 0, NULL, NULL }
};

static const plat_pre_cfg_t PRE = {
    .need_root = 1, .need_msr = 1, .need_bar = 0, .unfreeze_pmon = 1
};

/* ------------------------------------------------------------------- state -- */

typedef struct {
    int             node;
    int             sock;
    int             id;            /* window_id, unique across the run    */
    plat_buf_t      buf;
    uint64_t        pa0;
    plat_addr_map_t map;           /* rebased onto this window            */
    int             base_cha;      /* measured; -1 when the hammer failed */
} win_t;

static win_t   g_win[MAX_WIN];
static int     g_nwin;
static int     g_node[8];
static int     g_nnode;

static ipm_topo_t   g_topo;
static ipm_boxmap_t g_bm[IPM_MAX_SOCK];
static plat_imc_t  *g_imc[IPM_MAX_SOCK];
static plat_imc_t  *g_m2m_h[IPM_MAX_SOCK];
static tgen_handle_t g_tg;
static int          g_tg_open;
static plat_cha_t  *g_cha;

static exp_ctx_t *g_ctx;
static FILE      *g_vec_csv;
static char       g_run_id[96];
static char       g_epoch[192];
static unsigned   g_run_gates;        /* run-level gate bits, ds §5.2        */
static long       g_cell_seq;
static ipm_model_t g_model[MAX_WIN];  /* one per window (PA[63:30] is pinned) */

/* Phase B census */
static int  g_reach_cnt[IPM_MAX_SOCK][MAX_CHA][IPM_MAX_BOX];
static int  g_reach_ver[IPM_MAX_SOCK][MAX_CHA][IPM_MAX_BOX];
static double g_reach_pur[IPM_MAX_SOCK][MAX_CHA][IPM_MAX_BOX];

/* addr_imc_map.csv accumulates every VERIFIED line the run classified. */
static FILE *g_map_csv;

/* ------------------------------------------------------------------- utils -- */

static uint64_t g_rng;
static void     rng_seed(uint64_t s) { g_rng = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return g_rng;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int has_phase(char p) { return strchr(g_phases, p) != NULL; }

/* FNV-1a over a file, so the manifest can name WHICH map was consumed rather
 * than only its path. Returns 0 when the file could not be read. */
static uint64_t file_hash(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint64_t h = 1469598103934665603ULL;
    int c;
    while ((c = fgetc(f)) != EOF) { h ^= (unsigned char)c; h *= 1099511628211ULL; }
    fclose(f);
    return h;
}

static const char *gate_str(unsigned g, char *buf, size_t n)
{
    snprintf(buf, n, "0x%03x", g);
    return buf;
}

/* ------------------------------------------------------------------- CSVs -- */

/* @ops is the count the cell ACTUALLY drove, which is not the nominal --ops
 * whenever the purity retry doubled it. Writing the nominal value here would
 * make `cas_dominant / classifier_ops` silently wrong on every retried cell. */
static void csv_cell(const char *phase, int rep, const win_t *w,
                     uint64_t pa, const char *classifier, int cpu, uint32_t ops,
                     const ipm_cell_t *cell, int dom_box, int imc_id, int chan_id,
                     const char *model_name, int model_pred, unsigned gates)
{
    int cha = (w && w->base_cha >= 0) ? plat_addr_cha_of(&w->map, pa) : -1;
    uint32_t set = (w && w->map.set_hi) ? plat_addr_set_of(&w->map, pa) : 0xFFFFFFFFu;
    int64_t tot = ipm_vec_total(&cell->vec);
    int64_t dom = 0;
    ipm_vec_dominant(&cell->vec, &dom, NULL);
    int box_id = (dom_box >= 0 && g_imc[w ? w->sock : 0])
                 ? plat_imc_box_id(g_imc[w ? w->sock : 0], dom_box) : -1;
    int m2m_id = cell->m2m_dom;
    if (m2m_id >= 0 && w && g_m2m_h[w->sock])
        m2m_id = plat_imc_box_id(g_m2m_h[w->sock], m2m_id);

    plat_report_csv_row(g_ctx->rep,
        "%d,%s,%s,%ld,%d,%d,%d,%s,%d,0x%" PRIx64 ",0x%" PRIx64 ",%d,%u,%s,%d,%u,"
        "%" PRIu64 ",%" PRIu64 ",%d,%d,%d,%" PRId64 ",%" PRId64 ",%.4f,%d,%s,%d,0x%03x",
        SCHEMA_VERSION, g_run_id, phase, g_cell_seq, rep,
        w ? w->sock : -1, w ? w->node : -1,
        w ? plat_page_name(w->buf.page) : "none", w ? w->id : -1,
        pa, (uint64_t)(w ? pa - w->pa0 : 0), cha, set,
        classifier, cpu, ops,
        cell->elapsed_ns, cell->completed_ops,
        box_id, imc_id, chan_id, tot, dom, ipm_vec_purity(&cell->vec),
        m2m_id, model_name, model_pred, gates);
}

static void csv_vectors(int rep, const win_t *w, const ipm_cell_t *cell)
{
    if (!g_vec_csv) return;
    int sock = w ? w->sock : 0;
    for (int b = 0; b < cell->vec.nbox; b++)
        fprintf(g_vec_csv,
                "%d,%s,%ld,%d,%d,%d,%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
                SCHEMA_VERSION, g_run_id, g_cell_seq, rep, sock,
                plat_imc_box_id(g_imc[sock], b),
                cell->vec.work[b], cell->vec.work_wr[b], cell->vec.work_rpq[b],
                cell->vec.idle[b], cell->vec.idle_wr[b]);
}

static void map_csv_row(const win_t *w, uint64_t pa, int box_id, int imc_id,
                        int chan_id, double purity, long cell_seq, int verified)
{
    if (!g_map_csv) return;
    int cha = plat_addr_cha_of(&w->map, pa);
    uint32_t set = w->map.set_hi ? plat_addr_set_of(&w->map, pa) : 0xFFFFFFFFu;
    fprintf(g_map_csv, "%s,0x%" PRIx64 ",%d,0x%" PRIx64 ",%d,%u,%d,%d,%d,%.4f,%ld,%d\n",
            g_epoch, pa, w->id, pa - w->pa0, cha, set,
            box_id, imc_id, chan_id, purity, cell_seq, verified);
}

/* ------------------------------------------------------- classify one line -- */

/* One classification, with the retry ds §5.2 G_PURITY prescribes: a cell below
 * the bar is re-run ONCE with double the ops, and if it still fails it keeps
 * its raw vector and its gate bit and gets NO target label. */
static int classify(win_t *w, uint64_t pa, volatile uint64_t *va,
                    ipm_actor_t actor, int cpu, double purity_min,
                    const char *phase, int rep,
                    const char *model_name, int model_pred,
                    ipm_cell_t *out_cell, unsigned *out_gates)
{
    ipm_class_t c = {
        .actor    = actor,
        .tg       = g_tg_open ? &g_tg : NULL,
        .dev_hint = TGEN_HINT_RD_NC,
        .ops      = (uint32_t)g_ops,
        .host_cpu = cpu,
        .imc      = g_imc[w->sock],
        .m2m      = g_m2m_h[w->sock],
        .settle_us= (int)g_settle_us,
    };

    ipm_cell_t cell;
    unsigned gates = 0;
    int box = -1;
    uint32_t used_ops = c.ops;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt == 1) c.ops = (uint32_t)(g_ops * 2);
        used_ops = c.ops;
        if (ipm_class_run(&c, va, pa, &cell) != 0) {
            memset(&cell, 0, sizeof(cell));
            gates |= IPM_G_SIGNAL;
            break;
        }
        gates = ipm_vec_gates(&cell.vec, cell.completed_ops, purity_min);
        if (!(gates & (IPM_G_SIGNAL | IPM_G_PURITY))) break;
    }

    if (!(gates & (IPM_G_SIGNAL | IPM_G_PURITY)))
        box = ipm_vec_dominant(&cell.vec, NULL, NULL);

    int imc_id = -1, chan_id = -1;
    if (box >= 0) {
        if (g_bm[w->sock].passed) {
            imc_id  = g_bm[w->sock].imc_id[box];
            chan_id = g_bm[w->sock].channel_id[box];
        } else {
            gates |= IPM_G_BOX_MAP;
        }
    }

    g_cell_seq++;
    csv_cell(phase, rep, w, pa, ipm_actor_name(actor), cpu, used_ops, &cell,
             box, imc_id, chan_id, model_name, model_pred, gates);
    csv_vectors(rep, w, &cell);

    if (out_cell)  *out_cell = cell;
    if (out_gates) *out_gates = gates;
    return box;
}

/* ------------------------------------------------------------- candidates -- */

/* Every line of a 1 GiB window shares PA[63:30], so a candidate is just an
 * offset. Pick one at random, 64 B aligned, never the first or last page (the
 * probe's own touch traffic lives there). */
static uint64_t rand_off(void)
{
    uint64_t lines = (GIB - 2 * 4096) / 64;
    return 4096 + (rng_next() % lines) * 64;
}

static volatile uint64_t *va_of(const win_t *w, uint64_t pa)
{
    return (volatile uint64_t *)((char *)w->buf.base + (pa - w->pa0));
}

/* ------------------------------------------------------------ Phase A arms -- */

static void arm_idle(int sock)
{
    plat_imc_snap_t a, b;
    if (plat_imc_snap(g_imc[sock], &a) != 0) return;
    uint64_t t0 = now_ns();
    while (now_ns() - t0 < (uint64_t)g_idle_ms * 1000000ULL) _mm_pause();
    uint64_t el = now_ns() - t0;
    if (plat_imc_snap(g_imc[sock], &b) != 0) return;
    plat_imc_delta_t d;
    plat_imc_delta(&a, &b, &d);

    plat_report_say(g_ctx->rep, "  [A idle ] sock=%d %.1f ms  cas_rd/s per box:", sock,
                    el / 1e6);
    for (int i = 0; i < d.nbox; i++)
        plat_report_say(g_ctx->rep, " b%d=%.0f", plat_imc_box_id(g_imc[sock], i),
                        d.d[i][IPM_EV_CAS_RD] * 1e9 / (double)el);
    plat_report_say(g_ctx->rep, "\n");
}

/* Sequential reads over the node-local window: which boxes carry traffic at
 * all, and are they symmetric? This is the ACTIVE-BOX evidence E1 of the
 * box_map_gate consumes, so it is deliberately a different actor from the
 * per-line classifier. */
static void arm_stream(win_t *w, int *active_out)
{
    size_t bytes = (size_t)g_stream_mib * 1024 * 1024;
    if (bytes > w->buf.bytes) bytes = w->buf.bytes;
    volatile uint64_t *p = (volatile uint64_t *)w->buf.base;

    /* Flush BEFORE the shutter opens. The window was write-touched at
     * allocation, so the flush pass itself is a writeback storm -- inside the
     * measured window it would smear the read shares with the dirty-eviction
     * pattern of a different traffic class. */
    for (size_t off = 0; off < bytes; off += 64)
        _mm_clflush((const void *)((char *)w->buf.base + off));
    _mm_mfence();
    uint64_t drain = now_ns();
    while (now_ns() - drain < 20ULL * 1000000ULL) _mm_pause();

    plat_imc_snap_t a, b;
    if (plat_imc_snap(g_imc[w->sock], &a) != 0) return;
    uint64_t t0 = now_ns();
    uint64_t acc = 0;
    for (size_t i = 0; i < bytes / 8; i += 8) acc += p[i];
    uint64_t el = now_ns() - t0;
    if (plat_imc_snap(g_imc[w->sock], &b) != 0) return;
    g_rng += acc;                       /* keep the loads */

    plat_imc_delta_t d;
    plat_imc_delta(&a, &b, &d);
    int64_t tot = plat_imc_sum(&d, IPM_EV_CAS_RD);
    plat_report_say(g_ctx->rep,
                    "  [A stream] win=%d sock=%d %.0f MiB in %.1f ms, %" PRId64 " cas_rd:",
                    w->id, w->sock, bytes / 1048576.0, el / 1e6, tot);
    for (int i = 0; i < d.nbox; i++) {
        double share = tot ? (double)d.d[i][IPM_EV_CAS_RD] / (double)tot : 0.0;
        /* "Active" = carried a real share of a stream that touched every line
         * of a 1 GiB window. A channel that is not populated carries none. */
        int act = share > 0.02;
        if (active_out && act) active_out[i] = 1;
        plat_report_say(g_ctx->rep, " b%d=%.1f%%",
                        plat_imc_box_id(g_imc[w->sock], i), 100.0 * share);
    }
    plat_report_say(g_ctx->rep, "\n");
}

/* The signal pilot of ds §4: how many classifier ops does one clean label
 * cost? Reports CAS/op and purity per rung; it does not change --ops. */
static void arm_pilot(win_t *w, ipm_actor_t actor, int cpu)
{
    static const long rung[] = { 2000, 8000, 32000, 128000 };
    long save = g_ops;
    uint64_t pa = w->pa0 + rand_off();
    plat_report_say(g_ctx->rep, "  [A pilot ] win=%d actor=%s pa=0x%" PRIx64 "\n",
                    w->id, ipm_actor_name(actor), pa);
    for (unsigned r = 0; r < sizeof(rung) / sizeof(rung[0]); r++) {
        g_ops = rung[r];
        ipm_cell_t cell;
        unsigned gates = 0;
        int box = classify(w, pa, va_of(w, pa), actor, cpu, IPM_PURITY_SINGLE,
                           "A", (int)r, "none", -1, &cell, &gates);
        int64_t dom = 0;
        ipm_vec_dominant(&cell.vec, &dom, NULL);
        char gb[16];
        plat_report_say(g_ctx->rep,
            "    ops=%-7ld box=%-3d cas_dom=%-8" PRId64 " cas/op=%.3f purity=%.3f "
            "work=%" PRId64 " idle=%" PRId64 " %.2f ms gates=%s\n",
            rung[r], box >= 0 ? plat_imc_box_id(g_imc[w->sock], box) : -1, dom,
            cell.completed_ops ? (double)dom / (double)cell.completed_ops : 0.0,
            ipm_vec_purity(&cell.vec), ipm_vec_work_total(&cell.vec),
            ipm_vec_idle_total(&cell.vec), cell.elapsed_ns / 1e6,
            gate_str(gates, gb, sizeof(gb)));
    }
    g_ops = save;
}

/* ------------------------------------------------------------- Phase B ----- */

/* Fill @out with up to @want offsets from @w whose predicted CHA is @cha.
 * Random probing, not a linear scan: a stride would correlate the sample with
 * the very address bits the mapping is made of. */
static int pick_by_cha(const win_t *w, int cha, uint64_t *out, int want)
{
    int got = 0;
    for (long tries = 0; tries < 400000L && got < want; tries++) {
        uint64_t off = rand_off();
        uint64_t pa = w->pa0 + off;
        if (plat_addr_cha_of(&w->map, pa) != cha) continue;
        int dup = 0;
        for (int i = 0; i < got; i++) if (out[i] == pa) { dup = 1; break; }
        if (!dup) out[got++] = pa;
    }
    return got;
}

static void phase_b(ipm_actor_t actor, const int *cpu_of_sock)
{
    plat_report_say(g_ctx->rep,
        "== Phase B: CHA x IMC reachability census (%lld candidates per window per CHA)\n",
        g_cands_cha);

    for (int wi = 0; wi < g_nwin; wi++) {
        win_t *w = &g_win[wi];
        if (w->base_cha < 0) {
            plat_report_say(g_ctx->rep,
                "  win=%d SKIPPED: no measured base_cha, every cha_pred would be a guess\n",
                w->id);
            continue;
        }
        int nsl = w->map.nslice > 0 ? w->map.nslice : 32;

        /* Seeded permutation of the CHA order (ds §4 Phase B): temperature and
         * background traffic drift with wall time, and a monotone CHA order
         * would alias that drift straight onto the CHA axis. */
        int order[MAX_CHA];
        for (int i = 0; i < nsl; i++) order[i] = i;
        for (int i = nsl - 1; i > 0; i--) {
            int j = (int)(rng_next() % (uint64_t)(i + 1));
            int t = order[i]; order[i] = order[j]; order[j] = t;
        }

        for (int oi = 0; oi < nsl; oi++) {
            int cha = order[oi];
            uint64_t cand[64];
            int want = (int)g_cands_cha;
            if (want > 64) want = 64;
            int n = pick_by_cha(w, cha, cand, want);
            for (int i = 0; i < n; i++) {
                ipm_cell_t cell;
                unsigned gates = 0;
                int box = classify(w, cand[i], va_of(w, cand[i]), actor,
                                   cpu_of_sock[w->sock], IPM_PURITY_SINGLE,
                                   "B", 0, "none", -1, &cell, &gates);
                if (box < 0) continue;
                int box_id = plat_imc_box_id(g_imc[w->sock], box);
                g_reach_cnt[w->sock][cha][box_id]++;
                g_reach_ver[w->sock][cha][box_id]++;
                g_reach_pur[w->sock][cha][box_id] += ipm_vec_purity(&cell.vec);
                map_csv_row(w, cand[i], box_id,
                            g_bm[w->sock].passed ? g_bm[w->sock].imc_id[box] : -1,
                            g_bm[w->sock].passed ? g_bm[w->sock].channel_id[box] : -1,
                            ipm_vec_purity(&cell.vec), g_cell_seq, 1);
            }
        }
        plat_report_say(g_ctx->rep, "  win=%d done (%ld cells so far)\n", w->id, g_cell_seq);
    }

    /* The count[cha][box] table -- the answer to ds question 3. */
    for (int s = 0; s < IPM_MAX_SOCK; s++) {
        int any = 0;
        for (int c = 0; c < MAX_CHA && !any; c++)
            for (int b = 0; b < IPM_MAX_BOX; b++) if (g_reach_cnt[s][c][b]) { any = 1; break; }
        if (!any) continue;
        plat_report_say(g_ctx->rep, "  count[cha][imc_box] sock=%d\n", s);
        plat_report_say(g_ctx->rep, "    cha ");
        for (int b = 0; b < IPM_MAX_BOX; b++) {
            int col = 0;
            for (int c = 0; c < MAX_CHA; c++) col += g_reach_cnt[s][c][b];
            if (col) plat_report_say(g_ctx->rep, "%5d", b);
        }
        plat_report_say(g_ctx->rep, "\n");
        for (int c = 0; c < MAX_CHA; c++) {
            int row = 0;
            for (int b = 0; b < IPM_MAX_BOX; b++) row += g_reach_cnt[s][c][b];
            if (!row) continue;
            plat_report_say(g_ctx->rep, "    %3d ", c);
            for (int b = 0; b < IPM_MAX_BOX; b++) {
                int col = 0;
                for (int cc = 0; cc < MAX_CHA; cc++) col += g_reach_cnt[s][cc][b];
                if (col) plat_report_say(g_ctx->rep, "%5d", g_reach_cnt[s][c][b]);
            }
            plat_report_say(g_ctx->rep, "\n");
        }
    }
}

/* ------------------------------------------------------------- Phase C ----- */

/* One stable label for @pa: @reps classifications that must all agree.
 * Returns the box SLOT, or -1 when they disagreed (G_STABLE) or no rep earned
 * a label at all. */
static int stable_box(win_t *w, uint64_t pa, ipm_actor_t actor, int cpu,
                      int reps, const char *phase,
                      const char *model_name, int model_pred, double *pur_out)
{
    int lab[16];
    for (int i = 0; i < 16; i++) lab[i] = -1;
    double pur = 0.0;
    int npur = 0;
    if (reps > 16) reps = 16;
    for (int r = 0; r < reps; r++) {
        ipm_cell_t cell;
        unsigned gates = 0;
        lab[r] = classify(w, pa, va_of(w, pa), actor, cpu, IPM_PURITY_SINGLE,
                          phase, r, model_name, model_pred, &cell, &gates);
        if (lab[r] >= 0) { pur += ipm_vec_purity(&cell.vec); npur++; }
    }
    int nvalid = 0;
    int box = ipm_label_agree(lab, reps, &nvalid);
    if (pur_out) *pur_out = npur ? pur / npur : 0.0;
    return box;
}

static void phase_c(ipm_actor_t actor, const int *cpu_of_sock)
{
    plat_report_say(g_ctx->rep,
        "== Phase C: PA-bit scan, bits [%lld,%lld], %lld reps per cell\n",
        g_bit_lo, g_bit_hi, g_reps);

    for (int wi = 0; wi < g_nwin; wi++) {
        win_t *w = &g_win[wi];
        int cpu = cpu_of_sock[w->sock];
        ipm_model_t *M = &g_model[wi];
        ipm_model_init(M);

        /* The base line. Everything in this window is measured relative to it,
         * so it gets the same stability bar as a flip. */
        uint64_t base = w->pa0 + rand_off();
        double bp = 0.0;
        int bb = stable_box(w, base, actor, cpu, (int)g_reps, "C", "none", -1, &bp);
        if (bb < 0) {
            bb = stable_box(w, base, actor, cpu, (int)g_reps_retry, "C", "none", -1, &bp);
        }
        if (bb < 0) {
            plat_report_say(g_ctx->rep,
                "  win=%d base 0x%" PRIx64 " has NO stable box -- M1 fails here, "
                "no model for this window\n", w->id, base);
            g_run_gates |= IPM_G_STABLE;
            continue;
        }
        M->base_pa  = base;
        M->base_box = plat_imc_box_id(g_imc[w->sock], bb);
        map_csv_row(w, base, M->base_box,
                    g_bm[w->sock].passed ? g_bm[w->sock].imc_id[bb] : -1,
                    g_bm[w->sock].passed ? g_bm[w->sock].channel_id[bb] : -1,
                    bp, g_cell_seq, 1);
        plat_report_say(g_ctx->rep, "  win=%d base=0x%" PRIx64 " box=%d purity=%.3f\n",
                        w->id, base, M->base_box, bp);

        /* The single-bit deltas. base -> flip -> base ordering comes for free
         * from stable_box's rep loop being re-entered per bit; the matched
         * IDLE window inside every cell is the "idle" of the ds sequence. */
        for (long b = g_bit_lo; b <= g_bit_hi; b++) {
            uint64_t pa = base ^ (1ULL << b);
            if (pa < w->pa0 || pa >= w->pa0 + w->buf.bytes) continue;
            double pp = 0.0;
            int fb = stable_box(w, pa, actor, cpu, (int)g_reps, "C", "none", -1, &pp);
            if (fb < 0) {
                g_run_gates |= IPM_G_STABLE;
                fb = stable_box(w, pa, actor, cpu, (int)g_reps_retry, "C", "none", -1, &pp);
            }
            if (fb < 0) {
                plat_report_say(g_ctx->rep, "    bit %2ld  UNSTABLE -- delta withheld\n", b);
                continue;
            }
            int fid = plat_imc_box_id(g_imc[w->sock], fb);
            M->delta[b] = fid ^ M->base_box;
            map_csv_row(w, pa, fid,
                        g_bm[w->sock].passed ? g_bm[w->sock].imc_id[fb] : -1,
                        g_bm[w->sock].passed ? g_bm[w->sock].channel_id[fb] : -1,
                        pp, g_cell_seq, 1);
            plat_report_say(g_ctx->rep, "    bit %2ld  box=%d  delta=%d\n", b, fid, M->delta[b]);
        }

        /* Composition (ds §3.5 step 3): does the XOR form actually compose?
         * Random multi-bit offsets, measured then compared. A single
         * disagreement withdraws the model -- it does not degrade it. */
        uint64_t bitmask = 0;
        for (long b = g_bit_lo; b <= g_bit_hi; b++)
            if (M->delta[b] >= 0) bitmask |= (1ULL << b);
        for (long t = 0; t < g_comp_tests; t++) {
            uint64_t pa = M->base_pa ^ (rng_next() & bitmask);
            if (pa == M->base_pa) continue;
            if (pa < w->pa0 || pa >= w->pa0 + w->buf.bytes) continue;
            int pred = ipm_model_box_of(M, pa);
            double pp = 0.0;
            int cb = stable_box(w, pa, actor, cpu, (int)g_reps, "C", "xor_win", pred, &pp);
            if (cb < 0) continue;
            int cid = plat_imc_box_id(g_imc[w->sock], cb);
            int agree = ipm_model_check(M, pa, cid);
            map_csv_row(w, pa, cid,
                        g_bm[w->sock].passed ? g_bm[w->sock].imc_id[cb] : -1,
                        g_bm[w->sock].passed ? g_bm[w->sock].channel_id[cb] : -1,
                        pp, g_cell_seq, 1);
            if (agree == 0)
                plat_report_say(g_ctx->rep,
                    "    composition MISMATCH pa=0x%" PRIx64 " pred=%d meas=%d\n",
                    pa, pred, cid);
        }
        ipm_model_settle(M, (int)(g_comp_tests / 2));
        plat_report_say(g_ctx->rep,
            "  win=%d model: linear=%d (%d/%d compositions matched)\n",
            w->id, M->linear, M->lin_ok, M->lin_tested);
    }
}

/* ------------------------------------------------------------- Phase D ----- */

#define IPM_NCLASS 4
static const char *CLASS_NAME[IPM_NCLASS] = { "SS", "SD", "DS", "DD" };

typedef struct {
    uint64_t probe[256];
    uint64_t press[256];
    int      nprobe, npress;
    int      want;
    int      short_by;
} pool_t;

static pool_t g_pool[IPM_NCLASS];
static int    g_pool_win = -1;

/* Collect @want*2 VERIFIED lines whose CHA is @cha and whose box is (or is
 * not) @box_id. Every line is measured; the model is only ever used to CHOOSE
 * which line to measure next, never to fill a slot (ds §4 Phase D). */
static void fill_pool(win_t *w, pool_t *p, int cha, int box_id, int want_same,
                      ipm_actor_t actor, int cpu, const ipm_model_t *M,
                      const char *cls)
{
    int need = p->want * 2;
    const char *mname = (M && M->linear) ? "xor_win" : "none";

    for (long tries = 0; tries < 200000L && (p->nprobe + p->npress) < need; tries++) {
        uint64_t pa = w->pa0 + rand_off();
        if (plat_addr_cha_of(&w->map, pa) != cha) continue;

        int pred = (M && M->linear) ? ipm_model_box_of(M, pa) : -1;
        if (pred >= 0) {
            int same = (pred == box_id);
            if (same != want_same) continue;      /* skip cheaply, do not lie */
        }
        /* No duplicate PA may enter a nominal pool -- ds §4 Phase D. */
        int dup = 0;
        for (int i = 0; i < p->nprobe && !dup; i++) if (p->probe[i] == pa) dup = 1;
        for (int i = 0; i < p->npress && !dup; i++) if (p->press[i] == pa) dup = 1;
        if (dup) continue;

        ipm_cell_t cell;
        unsigned gates = 0;
        int box = classify(w, pa, va_of(w, pa), actor, cpu, IPM_PURITY_SINGLE,
                           "D", 0, mname, pred, &cell, &gates);
        if (box < 0) continue;
        int bid = plat_imc_box_id(g_imc[w->sock], box);
        int same = (bid == box_id);
        if (same != want_same) continue;

        map_csv_row(w, pa, bid,
                    g_bm[w->sock].passed ? g_bm[w->sock].imc_id[box] : -1,
                    g_bm[w->sock].passed ? g_bm[w->sock].channel_id[box] : -1,
                    ipm_vec_purity(&cell.vec), g_cell_seq, 1);

        if (p->nprobe < p->want)      p->probe[p->nprobe++] = pa;
        else if (p->npress < p->want) p->press[p->npress++] = pa;
    }
    p->short_by = need - (p->nprobe + p->npress);
    plat_report_say(g_ctx->rep,
        "  pool %s: cha=%d box%s%d  probe=%d press=%d%s\n",
        cls, cha, want_same ? "==" : "!=", box_id, p->nprobe, p->npress,
        p->short_by > 0 ? "  UNREACHABLE (short)" : "");
}

static void phase_d(ipm_actor_t actor, const int *cpu_of_sock)
{
    /* Choose the victim from the Phase B census unless the caller named one.
     * "Densest" = the (cha, box) pair with the most verified candidates, which
     * is the pair a downstream pool can actually be built around. */
    int sock = g_win[0].sock, X = (int)g_pool_cha, Mbox = (int)g_pool_box;
    if (X < 0 || Mbox < 0) {
        int best = -1;
        for (int s = 0; s < IPM_MAX_SOCK; s++)
            for (int c = 0; c < MAX_CHA; c++)
                for (int b = 0; b < IPM_MAX_BOX; b++)
                    if (g_reach_cnt[s][c][b] > best) {
                        best = g_reach_cnt[s][c][b]; sock = s; X = c; Mbox = b;
                    }
        if (best <= 0) {
            plat_report_say(g_ctx->rep,
                "== Phase D SKIPPED: Phase B produced no (cha, box) census to pick a victim from\n");
            g_run_gates |= IPM_G_POOL;
            return;
        }
    }
    int Y = (int)g_pool_cha_y;
    if (Y < 0) {
        /* A companion CHA that is reachable on BOTH the victim box and some
         * other box -- otherwise DS or DD is unconstructible for a reason that
         * has nothing to do with the mapping. */
        for (int c = 0; c < MAX_CHA && Y < 0; c++) {
            if (c == X) continue;
            int on_m = g_reach_cnt[sock][c][Mbox], off_m = 0;
            for (int b = 0; b < IPM_MAX_BOX; b++) if (b != Mbox) off_m += g_reach_cnt[sock][c][b];
            if (on_m > 0 && off_m > 0) Y = c;
        }
        if (Y < 0) Y = (X + 1) % 32;
    }

    win_t *w = NULL;
    for (int i = 0; i < g_nwin; i++)
        if (g_win[i].sock == sock && g_win[i].base_cha >= 0) { w = &g_win[i]; break; }
    if (!w) {
        plat_report_say(g_ctx->rep, "== Phase D SKIPPED: no usable window on socket %d\n", sock);
        g_run_gates |= IPM_G_POOL;
        return;
    }
    g_pool_win = w->id;
    const ipm_model_t *M = &g_model[w - g_win];

    plat_report_say(g_ctx->rep,
        "== Phase D: pools around sock=%d CHA X=%d Y=%d imc_box M=%d "
        "(win=%d, model linear=%d), %lld lines per half\n",
        sock, X, Y, Mbox, w->id, M->linear, g_pool_n);

    for (int i = 0; i < IPM_NCLASS; i++) g_pool[i].want = (int)g_pool_n;
    fill_pool(w, &g_pool[0], X, Mbox, 1, actor, cpu_of_sock[sock], M, CLASS_NAME[0]);
    fill_pool(w, &g_pool[1], X, Mbox, 0, actor, cpu_of_sock[sock], M, CLASS_NAME[1]);
    fill_pool(w, &g_pool[2], Y, Mbox, 1, actor, cpu_of_sock[sock], M, CLASS_NAME[2]);
    fill_pool(w, &g_pool[3], Y, Mbox, 0, actor, cpu_of_sock[sock], M, CLASS_NAME[3]);

    /* G_POOL_DISJOINT: no PA may appear twice, anywhere across the eight
     * lists, and no class may be short. */
    int bad = 0;
    for (int i = 0; i < IPM_NCLASS; i++) {
        if (g_pool[i].short_by > 0) bad = 1;
        if (ipm_pool_has_dup(g_pool[i].probe, g_pool[i].nprobe) ||
            ipm_pool_has_dup(g_pool[i].press, g_pool[i].npress) ||
            ipm_pool_overlap(g_pool[i].probe, g_pool[i].nprobe,
                             g_pool[i].press, g_pool[i].npress)) bad = 1;
        for (int j = i + 1; j < IPM_NCLASS; j++) {
            if (ipm_pool_overlap(g_pool[i].probe, g_pool[i].nprobe,
                                 g_pool[j].probe, g_pool[j].nprobe) ||
                ipm_pool_overlap(g_pool[i].probe, g_pool[i].nprobe,
                                 g_pool[j].press, g_pool[j].npress) ||
                ipm_pool_overlap(g_pool[i].press, g_pool[i].npress,
                                 g_pool[j].probe, g_pool[j].nprobe) ||
                ipm_pool_overlap(g_pool[i].press, g_pool[i].npress,
                                 g_pool[j].press, g_pool[j].npress)) bad = 1;
        }
    }
    if (bad) g_run_gates |= IPM_G_POOL;
    plat_report_say(g_ctx->rep, "  G_POOL_DISJOINT: %s\n", bad ? "FAILED" : "passed");

    g_pool_cha = X; g_pool_cha_y = Y; g_pool_box = Mbox;
}

/* ---------------------------------------------------------- artifacts ------ */

static FILE *open_out(const char *name)
{
    if (!g_ctx->out_dir) return NULL;
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", g_ctx->out_dir, name);
    FILE *f = fopen(p, "w");
    if (!f) fprintf(stderr, "WARN: cannot write %s: %s\n", p, strerror(errno));
    return f;
}

static void write_reachability(void)
{
    FILE *f = open_out("reachability.csv");
    if (!f) return;
    fprintf(f, "mapping_epoch,socket,cha_id,imc_box,imc_id,candidate_count,"
               "verified_count,median_purity,pool_ready\n");
    for (int s = 0; s < IPM_MAX_SOCK; s++)
        for (int c = 0; c < MAX_CHA; c++)
            for (int b = 0; b < IPM_MAX_BOX; b++) {
                int n = g_reach_cnt[s][c][b];
                if (!n) continue;
                int imc_id = g_bm[s].passed ? g_bm[s].imc_id[b] : -1;
                /* "median" over a per-cell purity list would need every cell
                 * kept; the census stores the running mean, so the column
                 * carries the MEAN and says so here rather than mislabelling
                 * a number. The per-cell values are all in result.csv. */
                double pur = g_reach_ver[s][c][b] ? g_reach_pur[s][c][b] / g_reach_ver[s][c][b] : 0.0;
                fprintf(f, "%s,%d,%d,%d,%d,%d,%d,%.4f,%d\n",
                        g_epoch, s, c, b, imc_id, n, g_reach_ver[s][c][b], pur,
                        g_reach_ver[s][c][b] > 0);
            }
    fclose(f);
}

static void json_pool(FILE *f, const char *name, const pool_t *p)
{
    fprintf(f, "    \"%s\": { \"want\": %d, \"short_by\": %d, \"probe\": [",
            name, p->want, p->short_by);
    for (int i = 0; i < p->nprobe; i++)
        fprintf(f, "%s\"0x%" PRIx64 "\"", i ? ", " : "", p->probe[i]);
    fprintf(f, "], \"pressure\": [");
    for (int i = 0; i < p->npress; i++)
        fprintf(f, "%s\"0x%" PRIx64 "\"", i ? ", " : "", p->press[i]);
    fprintf(f, "] }");
}

static void write_mapping_json(void)
{
    FILE *f = open_out("mapping.json");
    if (!f) return;
    fprintf(f, "{\n");
    fprintf(f, "  \"schema_version\": %d,\n", SCHEMA_VERSION);
    fprintf(f, "  \"run_id\": \"%s\",\n", g_run_id);
    fprintf(f, "  \"mapping_epoch\": \"%s\",\n", g_epoch);
    fprintf(f, "  \"boot_id\": \"%s\",\n", g_topo.boot_id);
    fprintf(f, "  \"kernel\": \"%s\",\n", g_topo.kernel);
    fprintf(f, "  \"snc_mode\": \"%s\",\n", g_topo.snc_mode);
    fprintf(f, "  \"run_gate_flags\": %u,\n", g_run_gates);

    fprintf(f, "  \"box_map\": {\n");
    for (int s = 0; s < IPM_MAX_SOCK; s++) {
        if (!g_imc[s]) continue;
        fprintf(f, "    \"%d\": { \"passed\": %s, \"why\": \"%s\", \"boxes\": [",
                s, g_bm[s].passed ? "true" : "false", g_bm[s].why);
        for (int b = 0; b < g_bm[s].nbox; b++)
            fprintf(f, "%s{ \"imc_box\": %d, \"active\": %d, \"m2m\": %d, "
                       "\"imc_id\": %d, \"channel_id\": %d }",
                    b ? ", " : "", g_bm[s].box_id[b], g_bm[s].active[b],
                    g_bm[s].m2m_of[b], g_bm[s].imc_id[b], g_bm[s].channel_id[b]);
        fprintf(f, "] }%s\n", (s + 1 < IPM_MAX_SOCK && g_imc[s + 1]) ? "," : "");
    }
    fprintf(f, "  },\n");

    fprintf(f, "  \"windows\": [\n");
    for (int i = 0; i < g_nwin; i++) {
        const ipm_model_t *M = &g_model[i];
        fprintf(f, "    { \"window_id\": %d, \"node\": %d, \"socket\": %d, "
                   "\"page_kind\": \"%s\", \"base_pa\": \"0x%" PRIx64 "\", "
                   "\"base_cha\": %d, \"model\": { \"name\": \"xor_win\", "
                   "\"base_pa\": \"0x%" PRIx64 "\", \"base_box\": %d, "
                   "\"linear\": %d, \"lin_ok\": %d, \"lin_tested\": %d, \"delta\": {",
                g_win[i].id, g_win[i].node, g_win[i].sock,
                plat_page_name(g_win[i].buf.page), g_win[i].pa0, g_win[i].base_cha,
                M->base_pa, M->base_box, M->linear, M->lin_ok, M->lin_tested);
        int first = 1;
        for (int b = 0; b < 64; b++) {
            if (M->delta[b] < 0) continue;
            fprintf(f, "%s\"%d\": %d", first ? "" : ", ", b, M->delta[b]);
            first = 0;
        }
        fprintf(f, "} } }%s\n", i + 1 < g_nwin ? "," : "");
    }
    fprintf(f, "  ],\n");

    fprintf(f, "  \"pools\": {\n");
    fprintf(f, "    \"window_id\": %d, \"cha_x\": %lld, \"cha_y\": %lld, \"imc_box_m\": %lld,\n",
            g_pool_win, g_pool_cha, g_pool_cha_y, g_pool_box);
    for (int i = 0; i < IPM_NCLASS; i++) {
        json_pool(f, CLASS_NAME[i], &g_pool[i]);
        fprintf(f, "%s\n", i + 1 < IPM_NCLASS ? "," : "");
    }
    fprintf(f, "  }\n}\n");
    fclose(f);
}

/* ------------------------------------------------------------------- main -- */

static int parse_nodes(const char *s)
{
    g_nnode = 0;
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s", s);
    for (char *t = strtok(tmp, ","); t && g_nnode < 8; t = strtok(NULL, ","))
        g_node[g_nnode++] = atoi(t);
    return g_nnode;
}

int main(int argc, char **argv)
{
    g_ctx = exp_init(argc, argv, "imc_pa_map_probe",
                     "PA -> memory-controller mapping census "
                     "(ds 2026-08-27-imc-pa-mapping)", OPTS, &PRE);
    if (!g_ctx) return 1;

    rng_seed((uint64_t)g_seed);
    parse_nodes(g_nodes_s);
    ipm_actor_t actor = (strcmp(g_classifier, "host") == 0) ? IPM_ACT_HOST : IPM_ACT_DEV;
    int cpu_of_sock[IPM_MAX_SOCK] = { (int)g_host_cpu0, (int)g_host_cpu1 };

    /* run_id = the out-dir basename, so a CSV row names the directory it is in. */
    if (g_ctx->out_dir) {
        const char *b = strrchr(g_ctx->out_dir, '/');
        snprintf(g_run_id, sizeof(g_run_id), "%s", b ? b + 1 : g_ctx->out_dir);
    } else {
        snprintf(g_run_id, sizeof(g_run_id), "stdout");
    }

    if (ipm_topo_read(&g_topo) != 0) {
        fprintf(stderr, "REFUSED: cannot read the uncore PMU census.\n");
        return exp_finish(g_ctx) ? 1 : 2;
    }
    uint64_t map_sha = file_hash(g_map_in);
    snprintf(g_epoch, sizeof(g_epoch), "%.8s-%s-map%016" PRIx64,
             g_topo.boot_id, g_topo.snc_mode, map_sha);

    plat_report_kv(g_ctx->rep, "label", "%s", g_label);
    plat_report_kv(g_ctx->rep, "mapping_epoch", "%s", g_epoch);
    plat_report_kv(g_ctx->rep, "boot_id", "%s", g_topo.boot_id);
    plat_report_kv(g_ctx->rep, "cpu_model", "%s", g_topo.cpu_model);
    plat_report_kv(g_ctx->rep, "snc_mode", "%s", g_topo.snc_mode);
    plat_report_kv(g_ctx->rep, "addr_map_path", "%s", g_map_in);
    plat_report_kv(g_ctx->rep, "addr_map_sha", "%016" PRIx64, map_sha);
    plat_report_kv_int(g_ctx->rep, "n_imc_box", g_topo.n_imc_box);
    plat_report_kv_int(g_ctx->rep, "n_m2m_box", g_topo.n_m2m_box);
    plat_report_kv_int(g_ctx->rep, "n_edac_mc", g_topo.n_mc);
    plat_report_kv_int(g_ctx->rep, "numa_nodes_per_socket", g_topo.nodes_per_sock);
    plat_report_csv_header(g_ctx->rep, IPM_CSV_HEADER);

    if (g_ctx->out_dir) {
        FILE *tf = plat_report_raw(g_ctx->rep, "topology.txt");
        if (tf) { ipm_topo_dump(&g_topo, tf); fflush(tf); }
        g_vec_csv = plat_report_raw(g_ctx->rep, "cas_vectors.csv");
        if (g_vec_csv)
            fprintf(g_vec_csv, "schema_version,run_id,cell_seq,rep,socket,imc_box,"
                               "cas_rd,cas_wr,rpq_inserts,idle_cas_rd,idle_cas_wr\n");
        g_map_csv = open_out("addr_imc_map.csv");
        if (g_map_csv)
            fprintf(g_map_csv, "mapping_epoch,pa,window_id,offset,cha_id,set_id,"
                               "imc_box,imc_id,channel_id,purity,source_cell,verified\n");
    }
    ipm_topo_dump(&g_topo, stdout);

    plat_report_say(g_ctx->rep,
        "imc_pa_map_probe: nodes=%s phases=%s classifier=%s ops=%lld windows=%lld\n",
        g_nodes_s, g_phases, g_classifier, g_ops, g_windows);

    if (g_ctx->dry_run) {
        plat_report_say(g_ctx->rep, "dry run: no allocation, no counters, no device.\n");
        return exp_finish(g_ctx) ? 1 : 0;
    }

    /* ---- hygiene ------------------------------------------------------- */
    int hdm_node = -1;
    int have_hdm = (hdm_discover(&hdm_node) == 0);
    for (int i = 0; i < g_nnode; i++)
        if (have_hdm && g_node[i] == hdm_node) {
            fprintf(stderr, "REFUSED: node %d is the HDM node; this probe only "
                    "classifies host DRAM and never sets target_hdm.\n", g_node[i]);
            return exp_finish(g_ctx) ? 1 : 2;
        }

    for (int s = 0; s < IPM_MAX_SOCK; s++) {
        int cpu = cpu_of_sock[s];
        plat_report_kv_int(g_ctx->rep,
                           s == 0 ? "msr_1a4_before_run" : "msr_1a4_before_run_s1",
                           plat_cpu_prefetch_read(cpu));
        plat_cpu_prefetch_off(cpu);
    }

    /* ---- windows ------------------------------------------------------- */
    int rc = 2;
    for (int n = 0; n < g_nnode; n++)
        for (int k = 0; k < g_windows && g_nwin < MAX_WIN; k++) {
            win_t *w = &g_win[g_nwin];
            if (plat_buf_alloc(&w->buf, GIB, g_node[n], PLAT_PAGE_1G) != 0) {
                fprintf(stderr, "REFUSED: no 1 GiB hugetlb page #%d on node %d.\n",
                        (int)k, g_node[n]);
                goto out_free;
            }
            w->node = g_node[n];
            w->sock = numa_node_of_cpu(-1) == 0 ? 0 : 0;  /* replaced below */
            w->sock = (g_topo.node_sock[g_node[n]] >= 0) ? g_topo.node_sock[g_node[n]] : g_node[n];
            w->id = g_nwin;
            w->pa0 = w->buf.chunks[0].phys;
            w->base_cha = -1;
            g_nwin++;
        }
    plat_report_kv_int(g_ctx->rep, "windows_allocated", g_nwin);

    /* ---- the address map, one hammer per window ------------------------ */
    plat_addr_map_t ref;
    plat_addr_map_init(&ref);
    if (plat_addr_map_load(&ref, g_map_in) != 0) {
        fprintf(stderr, "REFUSED: --map-in %s could not be read.\n", g_map_in);
        goto out_free;
    }
    g_cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!g_cha) { fprintf(stderr, "plat_cha_open failed\n"); goto out_free; }
    {
        const plat_cha_evt_t EVT[2] = {
            { "req_rd", CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS, 0 },
            { "tor_ia", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
              (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
        };
        if (plat_cha_program(g_cha, EVT, 2) < 0) {
            fprintf(stderr, "plat_cha_program failed\n");
            goto out_cha;
        }
    }

    int cha_ok = 0, cha_tot = 0;
    for (int i = 0; i < g_nwin; i++) {
        win_t *w = &g_win[i];
        w->map = ref;
        w->map.base_pa  = w->pa0;
        w->map.base_cha = -1;
        plat_cpu_pin_and_ramp(cpu_of_sock[w->sock]);

        /* Touch the window sparsely and let it drain: a hammer that runs
         * inside a 1 GiB writeback storm reads noise, not a slice. */
        for (uint64_t off = 0; off < w->buf.bytes; off += 2ULL * 1024 * 1024)
            *(volatile uint64_t *)((char *)w->buf.base + off) = off;
        _mm_mfence();
        uint64_t t0 = now_ns();
        while (now_ns() - t0 < 5000000ULL) _mm_pause();

        int64_t hit = 0, run = 0;
        for (int a = 0; a < 3 && w->base_cha < 0; a++)
            w->base_cha = plat_addr_cha_probe(g_cha, w->sock, 0,
                                              (volatile uint64_t *)w->buf.base,
                                              (int)g_hammer_k, &hit, &run);
        w->map.base_cha = w->base_cha;
        plat_report_say(g_ctx->rep,
            "  win=%d node=%d sock=%d pa0=0x%" PRIx64 " base_cha=%d (hit=%" PRId64
            " runner=%" PRId64 ")\n",
            w->id, w->node, w->sock, w->pa0, w->base_cha, hit, run);
        if (w->base_cha < 0) continue;

        /* G_CHA: does the map's prediction survive measurement in THIS window? */
        for (int k = 0; k < g_cha_check; k++) {
            uint64_t pa = w->pa0 + rand_off();
            int pred = plat_addr_cha_of(&w->map, pa);
            int meas = plat_addr_cha_probe(g_cha, w->sock, 0, va_of(w, pa),
                                           (int)g_hammer_k, NULL, NULL);
            if (meas < 0) continue;
            cha_tot++;
            if (meas == pred) cha_ok++;
        }
    }
    plat_cha_close(g_cha);
    g_cha = NULL;
    {
        double agree = cha_tot ? (double)cha_ok / cha_tot : 0.0;
        plat_report_kv_int(g_ctx->rep, "cha_check_n", cha_tot);
        plat_report_kv_dbl(g_ctx->rep, "cha_check_agree", agree);
        plat_report_say(g_ctx->rep, "  G_CHA: %d/%d agree (%.3f)\n", cha_ok, cha_tot, agree);
        if (cha_tot == 0 || agree < 0.99) g_run_gates |= IPM_G_CHA;
    }

    /* ---- the counters -------------------------------------------------- */
    {
        int nimc = 0, nm2m = 0;
        const plat_imc_evt_t *ie = ipm_imc_evt(&nimc);
        const plat_imc_evt_t *me = ipm_m2m_evt(&nm2m);
        for (int i = 0; i < g_nwin; i++) {
            int s = g_win[i].sock;
            if (!g_imc[s]) {
                g_imc[s] = plat_imc_open(s, ie, nimc);
                if (!g_imc[s]) {
                    fprintf(stderr, "REFUSED: no per-box uncore_imc counters on socket %d "
                            "(perf_event_paranoid? MSR 0x2ff0 frozen?).\n", s);
                    goto out_free;
                }
                if (plat_imc_unavailable(g_imc[s])) {
                    /* ds §9: a dead per-box fd is never a zero. */
                    fprintf(stderr, "REFUSED: %d uncore_imc (box,event) fds on socket %d "
                            "would read as unavailable.\n",
                            plat_imc_unavailable(g_imc[s]), s);
                    g_run_gates |= IPM_G_TOPOLOGY;
                    goto out_free;
                }
                if (!g_no_m2m) g_m2m_h[s] = plat_m2m_open(s, me, nm2m);
                g_bm[s].nbox = plat_imc_nbox(g_imc[s]);
                for (int b = 0; b < g_bm[s].nbox; b++) {
                    g_bm[s].box_id[b] = plat_imc_box_id(g_imc[s], b);
                    g_bm[s].m2m_of[b] = -1;
                    g_bm[s].imc_id[b] = -1;
                    g_bm[s].channel_id[b] = -1;
                }
                plat_report_say(g_ctx->rep,
                    "  sock=%d imc boxes=%d  m2m boxes=%d\n", s,
                    plat_imc_nbox(g_imc[s]), g_m2m_h[s] ? plat_imc_nbox(g_m2m_h[s]) : 0);
            }
        }
    }

    /* ---- the device ---------------------------------------------------- */
    if (actor == IPM_ACT_DEV) {
        if (tgen_open(&g_tg, g_bdf) != 0) {
            fprintf(stderr, "REFUSED: tgen_open(%s) failed -- is the BAR enabled "
                    "(setpci -s %s COMMAND=0x006)?\n", g_bdf, g_bdf);
            goto out_free;
        }
        g_tg_open = 1;
        tgen_reset(&g_tg);
    }

    /* =================== Phase A ======================================== */
    if (has_phase('A')) {
        plat_report_say(g_ctx->rep, "== Phase A: topology, ambient, stream, pilot\n");
        int active[IPM_MAX_SOCK][IPM_MAX_BOX];
        memset(active, 0, sizeof(active));
        for (int s = 0; s < IPM_MAX_SOCK; s++) if (g_imc[s]) arm_idle(s);
        for (int i = 0; i < g_nwin; i++) {
            plat_cpu_pin_and_ramp(cpu_of_sock[g_win[i].sock]);
            arm_stream(&g_win[i], active[g_win[i].sock]);
        }
        for (int s = 0; s < IPM_MAX_SOCK; s++)
            for (int b = 0; b < g_bm[s].nbox; b++) g_bm[s].active[b] = active[s][b];

        /* The M2M pairing evidence: one stable classification per active box
         * is enough, so walk candidates until every active box has named one. */
        for (int i = 0; i < g_nwin; i++) {
            win_t *w = &g_win[i];
            if (w->base_cha < 0 || !g_m2m_h[w->sock]) continue;
            int need = 0;
            for (int b = 0; b < g_bm[w->sock].nbox; b++)
                if (g_bm[w->sock].active[b] && g_bm[w->sock].m2m_of[b] < 0) need++;
            plat_cpu_pin_and_ramp(cpu_of_sock[w->sock]);
            for (long t = 0; t < 200 && need > 0; t++) {
                uint64_t pa = w->pa0 + rand_off();
                ipm_cell_t cell;
                unsigned gates = 0;
                int box = classify(w, pa, va_of(w, pa), actor, cpu_of_sock[w->sock],
                                   IPM_PURITY_SINGLE, "A", 0, "none", -1, &cell, &gates);
                if (box < 0 || cell.m2m_dom < 0) continue;
                if (g_bm[w->sock].m2m_of[box] < 0) {
                    g_bm[w->sock].m2m_of[box] = plat_imc_box_id(g_m2m_h[w->sock], cell.m2m_dom);
                    need--;
                }
            }
        }
        for (int s = 0; s < IPM_MAX_SOCK; s++) {
            if (!g_imc[s]) continue;
            ipm_boxmap_decide(&g_bm[s], &g_topo, s);
            plat_report_say(g_ctx->rep, "  G_BOX_MAP sock=%d: %s -- %s\n",
                            s, g_bm[s].passed ? "passed" : "FAILED", g_bm[s].why);
            for (int b = 0; b < g_bm[s].nbox; b++)
                plat_report_say(g_ctx->rep,
                    "    imc_box %d  active=%d  m2m=%d  imc_id=%d  channel_id=%d\n",
                    g_bm[s].box_id[b], g_bm[s].active[b], g_bm[s].m2m_of[b],
                    g_bm[s].imc_id[b], g_bm[s].channel_id[b]);
            if (!g_bm[s].passed) g_run_gates |= IPM_G_BOX_MAP;
        }
        for (int i = 0; i < g_nwin && i < 2; i++) {
            plat_cpu_pin_and_ramp(cpu_of_sock[g_win[i].sock]);
            arm_pilot(&g_win[i], actor, cpu_of_sock[g_win[i].sock]);
        }
        if (actor == IPM_ACT_DEV && g_nwin > 0) {
            /* The host cross-check of ds §3.4: the LABEL must agree, and the
             * CAS counts must NOT be compared. */
            win_t *w = &g_win[0];
            uint64_t pa = w->pa0 + rand_off();
            plat_cpu_pin_and_ramp(cpu_of_sock[w->sock]);
            double p1 = 0, p2 = 0;
            int bd = stable_box(w, pa, IPM_ACT_DEV, cpu_of_sock[w->sock], 3, "A", "none", -1, &p1);
            int bh = stable_box(w, pa, IPM_ACT_HOST, cpu_of_sock[w->sock], 3, "A", "none", -1, &p2);
            plat_report_say(g_ctx->rep,
                "  host cross-check pa=0x%" PRIx64 ": dev box=%d, host box=%d -- %s\n",
                pa, bd >= 0 ? plat_imc_box_id(g_imc[w->sock], bd) : -1,
                bh >= 0 ? plat_imc_box_id(g_imc[w->sock], bh) : -1,
                (bd >= 0 && bd == bh) ? "AGREE" : "DISAGREE");
            plat_report_kv_bool(g_ctx->rep, "host_cross_check_agree", bd >= 0 && bd == bh);
        }
    }

    if (g_pilot_only) { rc = 0; goto out_dev; }

    if (has_phase('B')) phase_b(actor, cpu_of_sock);
    if (has_phase('C')) phase_c(actor, cpu_of_sock);
    if (has_phase('D')) phase_d(actor, cpu_of_sock);

    rc = 0;

out_dev:
    write_reachability();
    write_mapping_json();
    {
        char gb[16];
        plat_report_kv_int(g_ctx->rep, "run_gate_flags", g_run_gates);
        plat_report_kv_int(g_ctx->rep, "cells", g_cell_seq);
        plat_report_say(g_ctx->rep, "== run gates %s, %ld cells\n",
                        gate_str(g_run_gates, gb, sizeof(gb)), g_cell_seq);
    }
    if (g_tg_open) { tgen_close(&g_tg); g_tg_open = 0; }
out_cha:
    if (g_cha) plat_cha_close(g_cha);
out_free:
    for (int s = 0; s < IPM_MAX_SOCK; s++) {
        if (g_m2m_h[s]) plat_imc_close(g_m2m_h[s]);
        if (g_imc[s])   plat_imc_close(g_imc[s]);
    }
    if (g_map_csv) fclose(g_map_csv);
    for (int i = 0; i < g_nwin; i++) plat_buf_free(&g_win[i].buf);
    return exp_finish(g_ctx) ? 1 : rc;
}
