/**
 * File: src/experiments/cha_imc_bottleneck/cha_imc_bottleneck_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec (methodology authority):
 *     doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md
 *   Execution plan (the eight judgements that turned it into code):
 *     doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md
 *   Results index: doc/opened_issues/cha_imc_bottleneck/README.md
 *
 *   THE QUESTION. A read that the in-memory global directory and the DRAM data
 *   path have to answer crosses the requester, the requester-side CHA, UPI, the
 *   home CHA, M2M, the iMC and the media. Pointing all the pressure at ONE home
 *   CHA and ONE memory controller gives the strongest knee and cannot say which
 *   of the two the waiting belongs to. So the pressure is placed four ways
 *   against the probe -- same/different home CHA x same/different controller --
 *   and the four loaded-latency curves are compared at equal ACHIEVED service
 *   rate.
 *
 *   THE CELL IS THREE WINDOWS, AND THE MIDDLE ONE IS THE MEASUREMENT:
 *
 *       matched_solo_before  ->  loaded  ->  matched_solo_after
 *
 *   The same probe, the same pool geometry and the same number of AWAKE CORES
 *   in all three; only the pressure workers' mode changes (ballast vs reads).
 *   delta_p50_ns = loaded - mean(solo), which removes the machine's slow drift
 *   and, because the solo windows run ballast rather than parking, also removes
 *   the idle-core turbo artifact that is worth ~2 ns on a 67 ns access here.
 *   G_SOLO_DRIFT is the check that the bracket held.
 *
 *   WHAT THIS BINARY WILL NOT DO. It does not time the directory's two bits.
 *   The GDIR bits and the DRAM service share one path, so a curve here locates
 *   the shared home/memory path and nothing finer (ds section 10 item 1). It
 *   also never touches the FPGA: the first version is host-only, no BAR, and
 *   nothing here may be pointed at the device HDM.
 */

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <emmintrin.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_log.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#include "src/experiments/home_interference/hi_chain.h"
#include "src/experiments/imc_pa_mapping/ipm_topo.h"

#include "gd_map.h"
#include "gd_plan.h"
#include "gd_pmon.h"
#include "gd_pool.h"
#include "gd_press.h"
#include "gd_probe.h"

/* ------------------------------------------------------------- options -- */

static const char *g_label       = "cha_imc_bottleneck";
static const char *g_map_in      =
    "log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt";
static const char *g_mapping_json =
    "log/imc_pa_mapping/20260901_040113/mapping.json";
static const char *g_reach_csv   =
    "log/imc_pa_mapping/20260901_040113/reachability.csv";
static const char *g_imc_terms   = GD_MAP_TERMS_DS;
static const char *g_rows        = "SS,SD,DS,DD";
static const char *g_rungs       = "parked,0.125,0.25,0.5,0.75,0.9,1.0,unpaced";
static const char *g_pass_s      = "base";
static const char *g_press_cpus  = "37-52";
static const char *g_ceiling_s   = NULL;   /* "SS=12.0,SD=11.0,..." in GB/s   */
static const char *g_page_s      = "1G";

static int       g_home_node   = 0;
static int       g_req_sock    = 1;
static int       g_probe_cpu   = 36;
static int       g_class_cpu   = 4;
static int       g_cha_x       = 15;
static int       g_box_m       = 2;
static int       g_box_d       = -1;   /* -1 = pick the lowest reachable != M */
static const char *g_cha_y_s   = NULL; /* narrow Y; never widen it            */
static int       g_max_y       = 0;    /* 0 = all of Y                        */

static long long g_arena_mib   = 2048;
static long long g_samples     = 256;
static long long g_hops        = 16;
static long long g_block       = 512;
static long long g_reps        = 3;
static long long g_calib_reps  = 3;
static long long g_shadow_min  = 16;
static long long g_cha_check   = 8;
static long long g_hammer_k    = 4000;
static long long g_class_ops   = 20000;
static long long g_probe_res   = 0;    /* 0 = an eighth of the (X,M) bucket   */
static long long g_press_group = 8;
static long long g_seed        = 0x5eed1234ULL;
static double    g_purity_min  = 0.95;
/* Gate thresholds. Defaults come from gd_thresh_default(); a negative value
 * here means "leave the default". They are design INPUTS -- Phase 0 freezes
 * proportional ranges from the measured ambient, and ds §5.2 forbids widening
 * them afterwards to admit a formal result. */
static double    g_thr_cold_dir  = -1.0;
static double    g_thr_cold_hit  = -1.0;
static double    g_thr_loc_cha   = -1.0;
static double    g_thr_loc_imc   = -1.0;
static double    g_thr_idle      = -1.0;
static double    g_thr_solo_ns   = -1.0;
static double    g_thr_mem_lo    = -1.0;
static double    g_thr_mem_hi    = -1.0;
static double    g_slow_margin = 8.0;  /* loaded window / solo window estimate */
/* Two knobs the first campaign (log/cha_imc_bottleneck/campaign_20260827_234207)
 * showed the ladder needs. Both default to OFF, so the ds's own matrix is what
 * runs unless a campaign asks for something else.
 *
 *   ceiling-derate  The ceiling is the median UNPACED rate (ds §4.2), but the
 *                   per-issue pacer cannot quite reach it: on that run SS's
 *                   unpaced median was 4.07 GB/s while its paced 1.00 rung
 *                   delivered 3.61, so the 0.90 and 1.00 rungs of both
 *                   `single` placements voided on G_RATE by construction.
 *                   A derate below 1 moves the whole fraction ladder down so
 *                   the top rung is reachable. It changes the OFFERED load,
 *                   never a gate threshold and never the x axis, which stays
 *                   the achieved verified rate.
 *
 *   lo-rung-boost   At the lowest rungs the pressure moves so few bytes that
 *                   the machine's own ambient DRAM traffic is comparable to
 *                   it, and G_IDLE / G_MEMORY fire on cells whose pressure was
 *                   fine (measured: SS and SD at 0.125 delivered 0.5 GB/s
 *                   against a solo-to-solo CAS disagreement of the same
 *                   order). Lengthening the window at a low rung averages the
 *                   ambient down while keeping the pressure BYTE budget -- and
 *                   therefore the pool footprint -- roughly constant. The
 *                   sample count actually used is in the CSV's probe_samples
 *                   column, so a reducer can always see which rungs were
 *                   lengthened; ds §4.5 fixes the window by sample count, and
 *                   this makes that count a function of the rung, which is a
 *                   deviation and is recorded as one. */
static double    g_ceil_derate = 1.0;
static double    g_lo_boost    = 1.0;
static int       g_no_calib    = 0;
static int       g_selftest    = 0;

static const plat_opt_t OPTS[] = {
    { "label",        PLAT_OPT_STR, &g_label,        "run label for the manifest" },
    { "map-in",       PLAT_OPT_STR, &g_map_in,       "measured PA->CHA map (plat_addr_map format)" },
    { "mapping-json", PLAT_OPT_STR, &g_mapping_json, "imc_pa_mapping mapping.json (epoch source)" },
    { "reach-csv",    PLAT_OPT_STR, &g_reach_csv,    "imc_pa_mapping reachability.csv" },
    { "imc-terms",    PLAT_OPT_STR, &g_imc_terms,    "PA->imc_box XOR terms, \"b1|b2\" (default the ds set)" },
    { "rows",         PLAT_OPT_STR, &g_rows,         "loc_rel list, e.g. SS,SD,DS,DD" },
    { "rungs",        PLAT_OPT_STR, &g_rungs,        "pressure_target_frac ladder" },
    { "pass",         PLAT_OPT_STR, &g_pass_s,       "counter pass: base | queue | both" },
    { "press-cpus",   PLAT_OPT_STR, &g_press_cpus,   "requester-socket pressure cpus, e.g. 37-52" },
    { "ceiling-gbps", PLAT_OPT_STR, &g_ceiling_s,    "skip calibration: SS=..,SD=..,DS=..,DD=.. in GB/s" },
    { "pool-page",    PLAT_OPT_STR, &g_page_s,       "arena page size: 1G | 2M" },
    { "home-node",    PLAT_OPT_INT, &g_home_node,    "NUMA node the pools are backed by (default 0)" },
    { "req-sock",     PLAT_OPT_INT, &g_req_sock,     "requester socket (default 1)" },
    { "probe-cpu",    PLAT_OPT_INT, &g_probe_cpu,    "the timed probe's cpu, on the requester socket" },
    { "class-cpu",    PLAT_OPT_INT, &g_class_cpu,    "home-socket cpu for the seed classifier and the CHA hammer" },
    { "cha-x",        PLAT_OPT_INT, &g_cha_x,        "victim home CHA X" },
    { "imc-box-m",    PLAT_OPT_INT, &g_box_m,        "victim imc_box M" },
    { "imc-box-d",    PLAT_OPT_INT, &g_box_d,        "alternate imc_box D (default: lowest reachable != M)" },
    { "pool-cha-y",   PLAT_OPT_STR, &g_cha_y_s,      "narrow the companion CHA set Y (must be a subset)" },
    { "max-y",        PLAT_OPT_INT, &g_max_y,        "keep at most this many companion CHAs (0 = all)" },
    { "arena-mib",    PLAT_OPT_U64, &g_arena_mib,    "pool arena size in MiB (default 2048)" },
    { "samples",      PLAT_OPT_U64, &g_samples,      "probe samples per window (default 256)" },
    { "hops",         PLAT_OPT_U64, &g_hops,         "dependent loads per sample (default 16)" },
    { "chain-block",  PLAT_OPT_U64, &g_block,        "blocked-random block size in lines (default 512)" },
    { "reps",         PLAT_OPT_U64, &g_reps,         "repetitions of the whole matrix (default 3)" },
    { "calib-reps",   PLAT_OPT_U64, &g_calib_reps,   "unpaced ceiling calibration reps per row (default 3)" },
    { "shadow-min",   PLAT_OPT_U64, &g_shadow_min,   "shadow lines classified per window (ds: >= 16)" },
    { "cha-check",    PLAT_OPT_U64, &g_cha_check,    "map cross-checks hammered per window" },
    { "hammer-k",     PLAT_OPT_U64, &g_hammer_k,     "plat_addr_cha_probe iterations" },
    { "class-ops",    PLAT_OPT_U64, &g_class_ops,    "host classifier ops per WORK window" },
    { "probe-reserve",PLAT_OPT_U64, &g_probe_res,    "lines of the (X,M) bucket kept for the probe (0 = 1/8)" },
    { "press-group",  PLAT_OPT_U64, &g_press_group,  "lines issued per pacing token (default 8)" },
    { "seed",         PLAT_OPT_U64, &g_seed,         "permutation seed" },
    { "purity-min",   PLAT_OPT_DBL, &g_purity_min,   "classifier purity floor (ds: 0.95)" },
    { "slow-margin",  PLAT_OPT_DBL, &g_slow_margin,  "loaded/solo window length ratio used to size the pressure slice (default 8; measured 4.7-5.7 on the smoke, and starving is a voided cell while over-taking only advances a cursor)" },
    { "thr-cold-dir", PLAT_OPT_DBL, &g_thr_cold_dir, "G_COLD_*: DIR_LOOKUP per op floor (default 0.80)" },
    { "thr-cold-hit", PLAT_OPT_DBL, &g_thr_cold_hit, "G_COLD_*: HITME_HIT per op ceiling (default 0.15)" },
    { "thr-loc-cha",  PLAT_OPT_DBL, &g_thr_loc_cha,  "G_LOC_CHA: single-mode target CHA share floor (default 0.95)" },
    { "thr-loc-imc",  PLAT_OPT_DBL, &g_thr_loc_imc,  "G_LOC_IMC: target box CAS share floor (default 0.90)" },
    { "thr-idle",     PLAT_OPT_DBL, &g_thr_idle,     "G_IDLE: solo-to-solo CAS disagreement over the loaded rate (default 0.20)" },
    { "thr-solo-ns",  PLAT_OPT_DBL, &g_thr_solo_ns,  "G_SOLO_DRIFT: absolute p50 drift allowance in ns (default 3.0)" },
    { "thr-mem-lo",   PLAT_OPT_DBL, &g_thr_mem_lo,   "G_MEMORY: iMC read CAS per pressure op floor (default 0.80)" },
    { "thr-mem-hi",   PLAT_OPT_DBL, &g_thr_mem_hi,   "G_MEMORY: iMC read CAS per pressure op ceiling (default 1.30)" },
    { "ceiling-derate", PLAT_OPT_DBL, &g_ceil_derate, "scale every fraction rung's target by this (default 1.0; the pacer cannot reach the unpaced ceiling, so 0.85 keeps the top rungs inside G_RATE)" },
    { "lo-rung-boost",  PLAT_OPT_DBL, &g_lo_boost,    "up to this multiple of --samples at the LOWEST rungs, so the window is long enough for the ambient to average out (default 1.0 = off)" },
    { "no-calib",     PLAT_OPT_FLAG,&g_no_calib,     "skip Phase 1; every fraction rung is then refused" },
    { "selftest",     PLAT_OPT_FLAG,&g_selftest,     "run the pure self-checks and exit" },
    { NULL, 0, NULL, NULL }
};

/* No BAR: this experiment is host-only (ds section 9). The PMON unfreeze is
 * mandatory -- a previous tool that exited with MSR 0x2ff0 set makes every CHA
 * and every perf uncore box here read 0, with no error anywhere. */
static const plat_pre_cfg_t PRE = {
    .need_root = 1, .need_msr = 1, .need_bar = 0, .bdf = NULL,
    .unfreeze_pmon = 1
};

/* ---------------------------------------------------------------- state -- */

static exp_ctx_t *g_ctx;
static char       g_run_id[128];
static char       g_epoch[192];
static char       g_map_sha[32];
static ipm_topo_t g_topo;
static gd_thresh_t g_thr;
static gd_map_t   g_imc;
static gd_cha_set_t g_y;
static unsigned   g_run_gates;

static int        g_press_cpu[PLAT_CHA_MAX];
static int        g_npress;
static double     g_ceiling_bps[GD_LOC_N];   /* per placement, from Phase 1   */

static uint8_t    g_reach[PLAT_CHA_MAX * PLAT_IMC_MAX_BOX];

static FILE      *g_vec_csv;                 /* raw/imc_vectors.csv           */
static FILE      *g_win_csv;                 /* raw/pool_windows.csv          */

/* ------------------------------------------------------------- helpers -- */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* FNV-1a over a file. The SAME function imc_pa_map_probe.c uses, so the
 * `map_sha` half of a mapping_epoch computed here is bit-identical to the one
 * the mapping run wrote -- which is the whole point of G_MAP_EPOCH. */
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

/* Pull one flat "key": "value" string out of a JSON file. Deliberately NOT a
 * JSON parser: the only thing this binary needs from mapping.json is the epoch
 * string, and a real parser would be a dependency for one field. Anything
 * structural (formula.terms, the pools) is python's job -- the runner reads it
 * and passes --imc-terms. Returns 0 on success. */
static int json_str(const char *path, const char *key, char *out, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    char line[4096];
    int rc = -1;
    while (fgets(line, sizeof(line), f)) {
        char *k = strstr(line, pat);
        if (!k) continue;
        char *c = strchr(k + strlen(pat), ':');
        if (!c) continue;
        char *q = strchr(c, '"');
        if (!q) continue;
        char *e = strchr(q + 1, '"');
        if (!e) continue;
        size_t len = (size_t)(e - q - 1);
        if (len >= n) len = n - 1;
        memcpy(out, q + 1, len);
        out[len] = 0;
        rc = 0;
        break;
    }
    fclose(f);
    return rc;
}

/* "37-52,60,62" -> a cpu list. This is argv shaping, not option parsing --
 * plat_cli already owns the latter and has no list type. Returns the count, or
 * -1 on a malformed spec. */
static int parse_cpu_list(const char *s, int *out, int max)
{
    int n = 0;
    while (*s) {
        char *e;
        long a = strtol(s, &e, 10);
        if (e == s) return -1;
        long b = a;
        if (*e == '-') {
            s = e + 1;
            b = strtol(s, &e, 10);
            if (e == s || b < a) return -1;
        }
        for (long c = a; c <= b; c++) {
            if (n >= max) return -1;
            out[n++] = (int)c;
        }
        if (*e == ',') e++;
        else if (*e) return -1;
        s = e;
    }
    return n;
}

/* Read reachability.csv into the flat reach[cha*nbox + box] table gd_plan
 * expects, admitting only rows of @sock whose mapping_epoch matches and whose
 * pool_ready is 1. Returns the number of admitted rows, or -1. */
static long read_reach(const char *path, const char *epoch, int sock,
                       uint8_t *reach, int ncha, int nbox)
{
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "REFUSED: cannot read %s\n", path); return -1; }
    char line[512];
    long n = 0, epoch_bad = 0;
    if (!fgets(line, sizeof(line), f)) { fclose(f); return -1; }
    while (fgets(line, sizeof(line), f)) {
        char ep[192];
        int s, cha, box, imc_id, cand, ver, ready;
        double pur;
        if (sscanf(line, "%191[^,],%d,%d,%d,%d,%d,%d,%lf,%d",
                   ep, &s, &cha, &box, &imc_id, &cand, &ver, &pur, &ready) != 9)
            continue;
        if (strcmp(ep, epoch) != 0) { epoch_bad++; continue; }
        if (s != sock || !ready || ver <= 0) continue;
        if (cha < 0 || cha >= ncha || box < 0 || box >= nbox) continue;
        reach[cha * nbox + box] = 1;
        n++;
    }
    fclose(f);
    if (epoch_bad)
        fprintf(stderr, "note: %ld reachability rows carried a different "
                        "mapping_epoch and were ignored\n", epoch_bad);
    return n;
}

static plat_page_t page_of(const char *s)
{
    if (!strcmp(s, "1G")) return PLAT_PAGE_1G;
    if (!strcmp(s, "2M")) return PLAT_PAGE_2M;
    return PLAT_PAGE_4K;   /* the caller refuses this */
}

static double safe_div(double a, double b) { return b > 0.0 ? a / b : NAN; }

static long gcd_l(long a, long b) { while (b) { long t = a % b; a = b; b = t; } return a; }

/* ------------------------------------------------------ ceiling parsing -- */

static int parse_ceilings(const char *s, double *out_bps)
{
    for (int i = 0; i < GD_LOC_N; i++) out_bps[i] = 0.0;
    if (!s) return 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", s);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) return -1;
        *eq = 0;
        gd_loc_t l;
        if (gd_loc_parse(tok, &l) != 0) return -1;
        char *end;
        double v = strtod(eq + 1, &end);
        if (end == eq + 1 || v <= 0.0) return -1;
        out_bps[l] = v * 1e9;    /* the flag is SI GB/s, like the figure's x */
    }
    return 0;
}

/* -------------------------------------------------------------- a cell -- */

typedef struct {
    gd_win_t       w;
    gd_probe_res_t p;
    uint64_t       press_lines;
    uint64_t       press_ns;
    int            press_starved;
    int            press_rc;
} gd_window_run_t;

typedef struct {
    gd_pool_t   *pool;
    gd_pmon_t   *pmon;
    gd_press_t  *press;
    plat_cha_t  *cha;
    gd_pass_t    pass;
    double       ramp_floor_ns;
    long long    pf_1a4;
    int          core_khz;
} gd_env_t;

/* Run ONE window: arm the pressure, flush the probe slice, bracket the PMON,
 * walk the chain, park the pressure.
 *
 * ORDERING, and every step of it is load-bearing:
 *   1. build the chain and flush BOTH slices -- with the shutter CLOSED, so
 *      neither the writes that lay the chain nor the flush storm are counted;
 *   2. arm (workers parked, counters cleared);
 *   3. snap + open the shutter;
 *   4. release the pressure, then walk;
 *   5. drop go and wait for the park -- nothing expensive may happen between
 *      the walk's end and the park, because the workers keep issuing until go
 *      drops and every microsecond of that lands in the window;
 *   6. close the shutter + snap.
 */
static int run_window(gd_env_t *e, const gd_probe_cfg_t *pcfg,
                      const gd_slice_t *probe_s,
                      const gd_slice_t *press_per_worker,
                      const gd_slice_t *press_whole,
                      gd_press_mode_t mode, double target_bps,
                      const char *label, gd_window_run_t *out)
{
    memset(out, 0, sizeof(*out));

    volatile uint64_t *head = gd_probe_build(pcfg, probe_s);
    if (!head) { fprintf(stderr, "%s: chain build refused\n", label); return -1; }

    gd_pool_flush_slice(probe_s);
    if (mode == GD_PRESS_READ && press_whole) gd_pool_flush_slice(press_whole);

    if (gd_press_arm(e->press, press_per_worker, mode, target_bps) != 0) {
        fprintf(stderr, "%s: gd_press_arm refused\n", label);
        return -1;
    }

    gd_pmon_begin(e->pmon);
    gd_press_go(e->press);
    int rc = gd_probe_run(pcfg, head, label, &out->p);
    out->press_rc = gd_press_end(e->press);
    gd_pmon_end(e->pmon);

    gd_pmon_last(e->pmon, &out->w);
    out->press_lines   = gd_press_lines(e->press);
    out->press_ns      = gd_press_ns(e->press);
    out->press_starved = gd_press_starved(e->press);
    return rc;
}

/* The net of one CHA slot, and of one iMC slot, over the matched triple. */
static double net_cha_sum(const gd_window_run_t *L, const gd_window_run_t *A,
                          const gd_window_run_t *B, int slot)
{
    gd_win_t net;
    gd_win_net(&L->w, &A->w, &B->w, &net);
    return (double)gd_win_cha_sum(&net, slot);
}

static double net_imc_sum(const gd_window_run_t *L, const gd_window_run_t *A,
                          const gd_window_run_t *B, int slot)
{
    gd_win_t net;
    gd_win_net(&L->w, &A->w, &B->w, &net);
    return (double)gd_win_imc_sum(&net, slot);
}

static double net_m2m_sum(const gd_window_run_t *L, const gd_window_run_t *A,
                          const gd_window_run_t *B, int slot)
{
    gd_win_t net;
    gd_win_net(&L->w, &A->w, &B->w, &net);
    return (double)gd_win_m2m_sum(&net, slot);
}

/* The pressure's CHA placement witness. `single` returns the target CHA's
 * share of the net DIR_LOOKUP; `spread` returns the L1 distance between the
 * measured per-CHA share vector and the plan (uniform over Y, zero elsewhere).
 * A zero denominator yields NaN, which the gate treats as a failure -- an
 * unmeasurable witness must not read as a pass. */
static void cha_witness(const gd_win_t *net, gd_loc_t loc, int cha_x,
                        const gd_cha_set_t *y, int slot,
                        double *share, double *l1)
{
    double tot = 0.0;
    for (int c = 0; c < PLAT_CHA_MAX; c++) {
        int64_t v = gd_win_cha_at(net, c, slot);
        if (v > 0) tot += (double)v;
    }
    *share = NAN;
    *l1    = NAN;
    if (tot <= 0.0) return;

    if (gd_loc_cha_same(loc)) {
        int64_t v = gd_win_cha_at(net, cha_x, slot);
        *share = (v > 0) ? (double)v / tot : 0.0;
        return;
    }
    if (!y || y->n <= 0) return;
    double q = 1.0 / (double)y->n;
    double d = 0.0, in_y = 0.0;
    for (int c = 0; c < PLAT_CHA_MAX; c++) {
        int64_t v = gd_win_cha_at(net, c, slot);
        double p = (v > 0) ? (double)v / tot : 0.0;
        int member = 0;
        for (int i = 0; i < y->n; i++) if (y->cha[i] == c) { member = 1; break; }
        d += fabs(p - (member ? q : 0.0));
        if (member) in_y += p;
    }
    *l1 = d;
    *share = in_y;
}

/* The pressure's controller placement witness: the target box's share of the
 * net read CAS, and the summed share of every other box. */
static void imc_witness(const gd_win_t *net, int box, double *share, double *other)
{
    double tot = 0.0, hit = 0.0;
    for (int b = 0; b < net->nimc; b++) {
        int64_t v = net->imc[b][GD_IMC_B_CAS_RD];
        if (v <= 0) continue;
        tot += (double)v;
        if (net->imc_box[b] == box) hit += (double)v;
    }
    if (tot <= 0.0) { *share = NAN; *other = NAN; return; }
    *share = hit / tot;
    *other = 1.0 - *share;
}

static void write_imc_vectors(const char *cell_id, const char *pass, long seq,
                              int rep, const gd_win_t *net)
{
    if (!g_vec_csv) return;
    for (int b = 0; b < net->nimc; b++)
        fprintf(g_vec_csv,
                "%s,%s,%s,%ld,%d,%d,%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
                g_run_id, cell_id, pass, seq, rep, net->imc_box[b],
                net->imc[b][GD_IMC_B_CAS_RD], net->imc[b][GD_IMC_B_CAS_WR],
                net->imc[b][GD_IMC_B_RPQ_INS]);
}

/* -------------------------------------------------------------- the run -- */

static long g_cell_seq;

/**
 * run_cell - the three windows, the arithmetic, one CSV row.
 *
 * @target_frac: GD_RUNG_PARKED, GD_RUNG_UNPACED, or a fraction of this
 *               placement's calibrated ceiling.
 * @out_bps:     (may be NULL) receives the achieved verified DRAM read rate,
 *               which is what the calibration pass is after.
 */
static int run_cell(gd_env_t *e, gd_loc_t loc, double target_frac, int rep,
                    int order_idx, const char *phase, double *out_bps)
{
    char cell_id[192], rungbuf[32];
    gd_rung_name(target_frac, rungbuf, sizeof(rungbuf));
    /* The PHASE is part of the id. Without it the Phase 1 calibration reps of
     * one row all collapse onto the same logical_cell_id as each other (and,
     * for the unpaced rung, onto the ladder's), and the reducer's G_PASS_MATCH
     * -- which exists to join the `base` and `queue` passes of ONE cell --
     * instead compares three independent calibration reps to each other and
     * fails them for disagreeing by more than the cross-pass tolerance
     * (measured: campaign3_20260827_234613, six G_PASS_MATCH failures, all of
     * them Phase 1 cells). */
    snprintf(cell_id, sizeof(cell_id), "%s.%s.%s.rep%d",
             phase, gd_loc_name(loc), rungbuf, rep);

    const int parked  = (target_frac == GD_RUNG_PARKED);
    const int unpaced = (target_frac == GD_RUNG_UNPACED);

    double ceiling = g_ceiling_bps[loc];
    double target_bps;
    if (parked)       target_bps = 0.0;
    else if (unpaced) target_bps = -1.0;
    else {
        if (ceiling <= 0.0) {
            fprintf(stderr, "%s: no ceiling for %s; run Phase 1 or pass "
                            "--ceiling-gbps\n", cell_id, gd_loc_name(loc));
            return -1;
        }
        target_bps = target_frac * ceiling * g_ceil_derate;
    }

    /* Window length: --samples at the top of the ladder, up to
     * --lo-rung-boost x that at the bottom, so that (rate x window) -- the
     * pressure's byte budget and hence its pool footprint -- stays roughly
     * flat while a low rung gets long enough to average its ambient out. */
    long samples = (long)g_samples;
    if (g_lo_boost > 1.0 && !parked && !unpaced && target_frac > 0.0) {
        double boost = 1.0 / target_frac;
        if (boost > g_lo_boost) boost = g_lo_boost;
        samples = (long)((double)g_samples * boost);
        /* The chain is BLOCKED, and gd_probe_build refuses a slice the block
         * does not divide. samples x hops is the slice length, so the boosted
         * sample count has to be rounded up to keep it a whole number of
         * blocks -- otherwise a 0.75 rung asks for 341 x 16 = 5456 lines
         * against a 512-line block and every window of that rung is refused
         * (measured: campaign2_20260827_234506 lost all of 0.75 and 0.9 that
         * way before this rounding existed). */
        long q = (long)g_block / gcd_l((long)g_block, (long)g_hops);
        if (q > 0 && samples % q) samples += q - (samples % q);
    }

    gd_probe_cfg_t pcfg = {
        .hops = (unsigned)g_hops, .samples = samples,
        .block = (long)g_block, .seed = g_seed ^ (uint64_t)g_cell_seq,
        .ramp_floor_ns = e->ramp_floor_ns,
        .freq_floor_ns = g_thr.freq_floor_ns
    };
    const long probe_want = samples * (long)g_hops;

    /* ---- window 1: matched solo, workers on ballast ---------------------- */
    gd_slice_t ps_a, ps_l, ps_b;
    if (gd_pool_take_probe(e->pool, probe_want, &ps_a) != 0 ||
        gd_pool_take_probe(e->pool, probe_want, &ps_l) != 0 ||
        gd_pool_take_probe(e->pool, probe_want, &ps_b) != 0) {
        fprintf(stderr, "%s: probe pool too small for %ld lines x 3\n",
                cell_id, probe_want);
        return -1;
    }

    gd_window_run_t A, L, B;
    char lab[256];
    snprintf(lab, sizeof(lab), "%s.%s.solo_before", cell_id, phase);
    if (run_window(e, &pcfg, &ps_a, NULL, NULL, GD_PRESS_BALLAST, 0.0, lab, &A) != 0)
        return -1;

    /* ---- size the pressure slice from what window 1 just measured -------- */
    double solo_s = (double)A.p.elapsed_ns / 1e9;
    double est_s  = solo_s * (parked ? 1.0 : g_slow_margin);
    double rate_for_sizing = unpaced ? (ceiling > 0.0 ? ceiling : 0.0) : target_bps;
    long press_want = 0;
    gd_slice_t pw[PLAT_CHA_MAX], pwhole;
    memset(&pwhole, 0, sizeof(pwhole));
    int press_clamped = 0;

    if (!parked) {
        long avail = gd_pool_list_lines(e->pool, loc);
        /* Size generously on purpose. Taking more lines than the window turns
         * out to need only advances a cursor (and, at worst, brings the next
         * generation forward); taking too few STARVES a worker, which drops it
         * to ballast, collapses the achieved rate and voids the cell through
         * G_NO_REUSE. The two errors are not symmetric, so the headroom is. */
        if (rate_for_sizing > 0.0)
            press_want = (long)ceil(rate_for_sizing * est_s * 1.25 / 64.0);
        else
            press_want = avail;                 /* unpaced with no ceiling yet */
        if (press_want < g_npress * (long)g_press_group)
            press_want = g_npress * (long)g_press_group;
        if (press_want > avail) { press_want = avail; press_clamped = 1; }
        if (gd_pool_take_press(e->pool, loc, press_want, g_npress, pw, &pwhole) != 0) {
            fprintf(stderr, "%s: pressure pool refused %ld lines (have %ld)\n",
                    cell_id, press_want, avail);
            return -1;
        }
    }

    /* ---- window 2: loaded ------------------------------------------------ */
    snprintf(lab, sizeof(lab), "%s.%s.loaded", cell_id, phase);
    if (run_window(e, &pcfg, &ps_l, parked ? NULL : pw,
                   parked ? NULL : &pwhole,
                   parked ? GD_PRESS_BALLAST : GD_PRESS_READ,
                   parked ? 0.0 : target_bps, lab, &L) != 0)
        return -1;

    /* ---- window 3: matched solo again ------------------------------------ */
    snprintf(lab, sizeof(lab), "%s.%s.solo_after", cell_id, phase);
    if (run_window(e, &pcfg, &ps_b, NULL, NULL, GD_PRESS_BALLAST, 0.0, lab, &B) != 0)
        return -1;

    /* ---- arithmetic ------------------------------------------------------ */
    gd_win_t net;
    gd_win_net(&L.w, &A.w, &B.w, &net);

    /* THE PASS DECIDES WHICH COUNTERS EXIST. `base` programs HITME/DIR on the
     * CHA and CAS/RPQ on the iMC; `queue` programs TOR/RxC and the RPQ/WPQ
     * pair instead. Reading a `queue` window through the `base` slot enums
     * does not fail -- it silently returns a different physical quantity, and
     * an RPQ OCCUPANCY in uncore cycles divided by a window length reads as a
     * plausible bandwidth (measured: 130 GB/s on a DD cell in
     * campaign4_20260827_234739). Every base-only figure below is therefore
     * NaN on the queue pass, which the CSV writes as an EMPTY field, and the
     * five gates that need those counters are not judged there. The reducer's
     * G_PASS_MATCH joins the two passes of one logical_cell_id, which is where
     * the queue pass's y gets its x from (ds §7.4). */
    const int qpass = (e->pass == GD_PASS_QUEUE);

    const double loaded_s = (double)L.p.elapsed_ns / 1e9;
    const double press_s  = L.press_ns > 0 ? (double)L.press_ns / 1e9 : loaded_s;
    const uint64_t pops   = L.press_lines;

    const double cas_rd_net = qpass ? NAN : net_imc_sum(&L, &A, &B, GD_IMC_B_CAS_RD);
    const double dir_net    = qpass ? NAN : net_cha_sum(&L, &A, &B, GD_CHA_B_DIR_LOOKUP);
    const double lk_net     = qpass ? NAN : net_cha_sum(&L, &A, &B, GD_CHA_B_HITME_LOOKUP);
    const double hit_net    = qpass ? NAN : net_cha_sum(&L, &A, &B, GD_CHA_B_HITME_HIT);
    /* M2M is programmed identically in BOTH passes, so it survives. */
    const double m2m_rd_net = gd_pmon_no_m2m(e->pmon)
                            ? NAN : net_m2m_sum(&L, &A, &B, GD_M2M_IMC_READS);
    const double m2m_dl_net = gd_pmon_no_m2m(e->pmon)
                            ? NAN : net_m2m_sum(&L, &A, &B, GD_M2M_DIR_LOOKUP);

    const double dram_gbps   = qpass ? NAN : (parked ? 0.0
                             : safe_div(cas_rd_net * 64.0, press_s) / 1e9);
    const double gdir_mops   = qpass ? NAN : (parked ? 0.0
                             : safe_div(dir_net, press_s) / 1e6);
    const double press_mops  = parked ? 0.0 : safe_div((double)pops, press_s) / 1e6;
    const double achieved_bps = parked ? 0.0
                              : safe_div((double)pops * 64.0, press_s);

    /* The probe's own path identity comes from the SOLO windows -- in the
     * loaded window the counters carry the pressure too, and dividing that by
     * the probe's hops would read as a wildly impure probe.
     *
     * AND IT IS READ AT CHA X, NOT SOCKET-WIDE. Every probe line is a (CHA X,
     * IMC M) line by construction, so all of the probe's home-CHA work lands
     * on that one slice. A socket-wide sum puts 31 other slices' ambient into
     * a numerator whose denominator is only a few thousand hops, and on the
     * 2026-08-27 smoke that alone tripped G_COLD_PROBE on a cell whose probe
     * was perfectly cold. */
    const double solo_hops = (double)(A.p.hops_done + B.p.hops_done);
    const double probe_dir = qpass ? NAN : safe_div(
        (double)(gd_win_cha_at(&A.w, g_cha_x, GD_CHA_B_DIR_LOOKUP) +
                 gd_win_cha_at(&B.w, g_cha_x, GD_CHA_B_DIR_LOOKUP)), solo_hops);
    const double probe_hit = qpass ? NAN : safe_div(
        (double)(gd_win_cha_at(&A.w, g_cha_x, GD_CHA_B_HITME_HIT) +
                 gd_win_cha_at(&B.w, g_cha_x, GD_CHA_B_HITME_HIT)), solo_hops);

    /* The CHA placement witness exists in BOTH passes -- DIR_LOOKUP in `base`,
     * TOR_INSERTS.IA in `queue` -- because both count one event per request
     * arriving at the home slice, and the gate reads a SHARE, not a rate. The
     * IMC witness has no `queue` equivalent (that pass has no CAS at all). */
    double cha_share, cha_l1, imc_share = NAN, imc_other = NAN;
    cha_witness(&net, loc, g_cha_x, &g_y,
                qpass ? GD_CHA_Q_TOR_INS : GD_CHA_B_DIR_LOOKUP,
                &cha_share, &cha_l1);
    if (!qpass)
        imc_witness(&net, gd_loc_imc_same(loc) ? g_box_m : g_box_d,
                    &imc_share, &imc_other);

    /* G_IDLE: the two solo windows bracket the loaded one, so how much they
     * DISAGREE with each other, measured against the loaded window's own
     * signal, is the foreign traffic that moved during the cell. Comparing a
     * solo window's absolute rate against the loaded one would instead flag
     * every low rung, because the probe itself reads DRAM in all three. */
    const double solo_a_rate = qpass ? NAN : safe_div(
        (double)gd_win_imc_sum(&A.w, GD_IMC_B_CAS_RD), (double)A.w.wall_ns / 1e9);
    const double solo_b_rate = qpass ? NAN : safe_div(
        (double)gd_win_imc_sum(&B.w, GD_IMC_B_CAS_RD), (double)B.w.wall_ns / 1e9);
    const double loaded_rate = qpass ? NAN : safe_div(
        (double)gd_win_imc_sum(&L.w, GD_IMC_B_CAS_RD), (double)L.w.wall_ns / 1e9);

    const double solo_p50 = 0.5 * (A.p.p50 + B.p.p50);

    gd_metrics_t m = {
        .loc = loc, .target_frac = target_frac,
        .probe_hit_per_op = probe_hit, .probe_dir_per_op = probe_dir,
        .press_hit_per_op = safe_div(hit_net, (double)pops),
        .press_dir_per_op = safe_div(dir_net, (double)pops),
        .cha_share = cha_share, .cha_l1 = cha_l1,
        .imc_share = imc_share, .imc_other = imc_other,
        .witness_pass = !qpass,
        .cas_per_op = safe_div(cas_rd_net, (double)pops),
        .m2m_per_op = gd_pmon_no_m2m(e->pmon)
                    ? NAN : safe_div(m2m_rd_net, (double)pops),
        .achieved_bps = achieved_bps, .target_bps = target_bps,
        /* press_clamped is deliberately NOT here. It says the pool was
         * smaller than the GENEROUS pre-window estimate (slow_margin x 1.25),
         * which is a planning approximation; gd_press_starved() says a worker
         * actually ran off the end of its slice, which is the measurement.
         * Gating on the estimate voided cells whose workers never starved --
         * measured 2026-08-27 on the SS/SD unpaced rungs, where the estimate
         * asked for 260 k lines and the window consumed 94 k. The clamp is
         * still reported, in report.txt and in the run's own log. */
        .press_starved = L.press_starved || L.press_rc != 0,
        .probe_starved = A.p.wrapped || L.p.wrapped || B.p.wrapped,
        .disjoint_ok = parked ? 1
                     : (gd_slice_disjoint(&ps_l, &pwhole) &&
                        gd_slice_disjoint(&ps_a, &pwhole) &&
                        gd_slice_disjoint(&ps_b, &pwhole)),
        .solo_before_p50 = A.p.p50, .solo_after_p50 = B.p.p50,
        .ramp_floor_ns = e->ramp_floor_ns,
        .solo_cas_rd = fabs(solo_a_rate - solo_b_rate),
        .loaded_cas_rd = loaded_rate,
        /* Only the bits that mean "the pool you are USING is invalid" are
         * inherited. A window that failed its seed/shadow verification was
         * DROPPED and contributed no line, so tainting every cell with its
         * gate bit would mark a whole run bad for the verification having
         * worked. The drop is auditable instead: pool_windows_kept/seen and
         * pool_window_drop_gates in the manifest, one row per window in
         * raw/pool_windows.csv. */
        .inherited = g_run_gates | (gd_pool_gate_flags(e->pool) & GD_G_DISJOINT)
    };
    unsigned gates = gd_gates(&m, &g_thr);

    gd_row_t r = {
        .run_id = g_run_id, .git_sha = "", .host_id = g_topo.cpu_model,
        .boot_id = g_topo.boot_id,
        .logical_cell_id = cell_id, .pass_id = gd_pass_name(e->pass),
        .cell_seq = g_cell_seq, .rep = rep, .order_idx = order_idx,
        .mapping_epoch = g_epoch, .map_sha = g_map_sha,
        .imc_model_id = gd_map_terms_id(&g_imc),
        .home_socket = g_topo.node_sock[g_home_node] >= 0
                     ? g_topo.node_sock[g_home_node] : g_home_node,
        .requester_socket = g_req_sock, .probe_cpu = g_probe_cpu,
        .loc = loc, .cha_x = g_cha_x,
        .pressure_cha_id = gd_loc_cha_same(loc) ? g_cha_x : -1,
        .cha_weight_id = gd_loc_cha_same(loc) ? 0 : g_y.weight_id,
        .imc_box_m = g_box_m,
        .pressure_imc_box = gd_loc_imc_same(loc) ? g_box_m : g_box_d,
        .pool_window_set_id = gd_pool_window_set_id(e->pool),
        .probe_pool_id = ps_l.id, .pressure_pool_id = parked ? 0 : pwhole.id,
        .pressure_target_frac = target_frac,
        .pressure_target_gbps = (target_bps > 0.0) ? target_bps / 1e9 : NAN,
        .pressure_target_mops = (target_bps > 0.0) ? target_bps / 64.0 / 1e6 : NAN,
        .pressure_completed_ops = pops,
        .pressure_achieved_mops = press_mops,
        .pressure_lookup_per_op = safe_div(lk_net, (double)pops),
        .pressure_hit_per_op    = safe_div(hit_net, (double)pops),
        .pressure_dir_per_op    = safe_div(dir_net, (double)pops),
        .pressure_gdir_mops     = gdir_mops,
        .pressure_dram_gbps     = dram_gbps,
        .probe_samples = L.p.n, .probe_completed_ops = L.p.hops_done,
        .solo_before_p50_ns = A.p.p50, .solo_after_p50_ns = B.p.p50,
        .matched_solo_p50_ns = solo_p50,
        .loaded_p25_ns = L.p.p25, .loaded_p50_ns = L.p.p50,
        .loaded_p75_ns = L.p.p75, .loaded_p95_ns = L.p.p95,
        .loaded_p99_ns = L.p.p99,
        .delta_p50_ns = L.p.p50 - solo_p50,
        .cha_tor_inserts   = qpass ? net_cha_sum(&L, &A, &B, GD_CHA_Q_TOR_INS) : NAN,
        .cha_tor_occupancy = qpass ? net_cha_sum(&L, &A, &B, GD_CHA_Q_TOR_OCC) : NAN,
        .cha_ingress_inserts = qpass ? net_cha_sum(&L, &A, &B, GD_CHA_Q_RXC_INS) : NAN,
        .cha_ingress_rejects = qpass ? net_cha_sum(&L, &A, &B, GD_CHA_Q_RXC_REJ) : NAN,
        .m2m_dir_lookup = m2m_dl_net, .m2m_imc_reads = m2m_rd_net,
        .imc_cas_rd = qpass ? NAN : cas_rd_net,
        .imc_cas_wr = qpass ? NAN : net_imc_sum(&L, &A, &B, GD_IMC_B_CAS_WR),
        .imc_rpq_inserts = qpass ? net_imc_sum(&L, &A, &B, GD_IMC_Q_RPQ_INS)
                                 : net_imc_sum(&L, &A, &B, GD_IMC_B_RPQ_INS),
        .imc_rpq_occupancy = qpass
            ? net_imc_sum(&L, &A, &B, GD_IMC_Q_RPQ_OCC0) +
              net_imc_sum(&L, &A, &B, GD_IMC_Q_RPQ_OCC1) : NAN,
        .probe_core_khz = (double)e->core_khz,
        .pf_0x1a4 = e->pf_1a4,
        .gate_flags = gates
    };

    char rowbuf[2048];
    int need = gd_row_fmt(&r, rowbuf, sizeof(rowbuf));
    if (need >= (int)sizeof(rowbuf)) {
        fprintf(stderr, "%s: CSV row overflow (%d bytes)\n", cell_id, need);
        return -1;
    }
    plat_report_csv_row(g_ctx->rep, "%s", rowbuf);
    if (!qpass) write_imc_vectors(cell_id, gd_pass_name(e->pass), g_cell_seq, rep, &net);

    plat_report_say(g_ctx->rep,
        "  %-22s %-7s solo %7.1f/%7.1f  loaded %7.1f  delta %+7.2f ns  "
        "x %6.2f GB/s  gdir %6.2f Mop/s  gates 0x%04x\n",
        cell_id, gd_pass_name(e->pass), A.p.p50, B.p.p50, L.p.p50,
        L.p.p50 - solo_p50, dram_gbps, gdir_mops, gates);

    if (press_clamped)
        plat_report_say(g_ctx->rep,
            "      note: pressure slice CLAMPED to the whole %s list (%ld lines); "
            "not a gate, but a longer window on this rung needs a bigger arena\n",
            gd_loc_name(loc), press_want);

    if (out_bps) *out_bps = achieved_bps;
    g_cell_seq++;
    return 0;
}

/* ------------------------------------------------------------ selftest -- */

static int selftest(void)
{
    int bad = 0;
    gd_map_t a, b;
    gd_map_init_ds(&a);
    if (gd_map_parse_terms(GD_MAP_TERMS_DS, &b) != 0) { printf("FAIL parse\n"); bad++; }
    else if (!gd_map_terms_equal(&a, &b))              { printf("FAIL terms\n"); bad++; }
    if (gd_map_parse_terms("8,14,22", &b) == 0)        { printf("FAIL 1field\n"); bad++; }
    if (gd_map_parse_terms("1|2|3", &b) == 0)          { printf("FAIL 3field\n"); bad++; }

    gd_map_init_ds(&a);
    if (gd_map_set_seed(&a, 0x480000000ULL, 4) != 0)   { printf("FAIL seed\n"); bad++; }
    if (gd_map_box_of(&a, 0x480000000ULL) != 4)        { printf("FAIL self\n"); bad++; }
    /* flipping PA[14] alone toggles box bit 1 (value 2) and nothing else */
    if (gd_map_box_of(&a, 0x480000000ULL ^ (1ull << 14)) != 6) { printf("FAIL b1\n"); bad++; }
    /* flipping PA[25] alone toggles box bit 2 (value 4) */
    if (gd_map_box_of(&a, 0x480000000ULL ^ (1ull << 25)) != 0) { printf("FAIL b2\n"); bad++; }
    /* PA[7] and PA[6] must never move the target: 256 B interleave */
    if (gd_map_box_of(&a, 0x480000000ULL ^ (1ull << 7)) != 4)  { printf("FAIL p7\n"); bad++; }

    char hdr[4096];
    snprintf(hdr, sizeof(hdr), "%s", GD_CSV_HEADER);
    if (gd_csv_count_fields(hdr) != GD_CSV_NCOL) {
        printf("FAIL header has %d fields, want %d\n",
               gd_csv_count_fields(hdr), GD_CSV_NCOL);
        bad++;
    }
    gd_row_t r;
    memset(&r, 0, sizeof(r));
    r.run_id = "x"; r.pass_id = "base"; r.logical_cell_id = "c";
    char row[2048];
    gd_row_fmt(&r, row, sizeof(row));
    if (gd_csv_count_fields(row) != GD_CSV_NCOL) {
        printf("FAIL row has %d fields, want %d\n",
               gd_csv_count_fields(row), GD_CSV_NCOL);
        bad++;
    }
    printf(bad ? "selftest: %d FAILURE(S)\n" : "selftest: ok\n", bad);
    return bad ? 1 : 0;
}

/* ---------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    /* --selftest is answered BEFORE exp_init, and that is deliberate: the
     * checks below are pure arithmetic, and `make check` has to be able to run
     * them on a laptop with no root and no MSR module. exp_init's preflight
     * (need_root, need_msr) would fail first and the gate would never run. */
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--selftest")) return selftest();

    g_ctx = exp_init(argc, argv, "cha_imc_bottleneck_probe",
                     "GDIR/DRAM loaded-latency, home CHA vs memory-side target "
                     "(ds 2026-08-28-cha-imc-bottleneck)", OPTS, &PRE);
    if (!g_ctx) return 1;

    if (g_ctx->out_dir) {
        const char *b = strrchr(g_ctx->out_dir, '/');
        snprintf(g_run_id, sizeof(g_run_id), "%s", b ? b + 1 : g_ctx->out_dir);
    } else {
        snprintf(g_run_id, sizeof(g_run_id), "stdout");
    }

    gd_thresh_default(&g_thr);
    if (g_thr_cold_dir >= 0.0) g_thr.cold_dir_min      = g_thr_cold_dir;
    if (g_thr_cold_hit >= 0.0) g_thr.cold_hit_max      = g_thr_cold_hit;
    if (g_thr_loc_cha  >= 0.0) g_thr.loc_cha_min       = g_thr_loc_cha;
    if (g_thr_loc_imc  >= 0.0) { g_thr.loc_imc_min     = g_thr_loc_imc;
                                 g_thr.loc_imc_other_max = 1.0 - g_thr_loc_imc; }
    if (g_thr_idle     >= 0.0) g_thr.idle_frac_max     = g_thr_idle;
    if (g_thr_solo_ns  >= 0.0) g_thr.solo_drift_ns     = g_thr_solo_ns;
    if (g_thr_mem_lo   >= 0.0) g_thr.mem_cas_lo        = g_thr_mem_lo;
    if (g_thr_mem_hi   >= 0.0) g_thr.mem_cas_hi        = g_thr_mem_hi;

    /* ---- the epoch, before anything is allocated ------------------------- */
    /* The offline fixture models the two 32-core sockets used for the sweep.
     * A live run always uses the local census and checks this boot's epoch. */
    char art_epoch[192] = "";
    int epoch_rc = json_str(g_mapping_json, "mapping_epoch", art_epoch, sizeof(art_epoch));
    int offline = g_ctx->dry_run && epoch_rc == 0 && !strcmp(art_epoch, "offline-fixture");
    if (!offline && ipm_topo_read(&g_topo) != 0)
        fprintf(stderr, "note: topology census incomplete\n");
    uint64_t msha = file_hash(g_map_in);
    snprintf(g_map_sha, sizeof(g_map_sha), "%016" PRIx64, msha);
    snprintf(g_epoch, sizeof(g_epoch), "%.8s-%s-map%016" PRIx64,
             g_topo.boot_id, g_topo.snc_mode, msha);

    if (offline)
        snprintf(g_epoch, sizeof(g_epoch), "%s", art_epoch);
    if (epoch_rc != 0) {
        fprintf(stderr, "REFUSED: cannot read mapping_epoch from %s\n", g_mapping_json);
        g_run_gates |= GD_G_MAP_EPOCH;
    } else if (strcmp(art_epoch, g_epoch) != 0) {
        fprintf(stderr, "REFUSED: mapping_epoch mismatch\n  artifact: %s\n"
                        "  this run: %s\n", art_epoch, g_epoch);
        g_run_gates |= GD_G_MAP_EPOCH;
    }

    if (gd_map_parse_terms(g_imc_terms, &g_imc) != 0) {
        fprintf(stderr, "REFUSED: --imc-terms %s is malformed\n", g_imc_terms);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    {
        gd_map_t ds;
        gd_map_init_ds(&ds);
        if (!gd_map_terms_equal(&ds, &g_imc)) {
            fprintf(stderr, "REFUSED: --imc-terms disagrees with the design "
                            "spec's term set; revise the ds and bump the schema "
                            "before running with a different model\n");
            g_run_gates |= GD_G_IMC_MODEL;
        }
    }

    plat_page_t page = page_of(g_page_s);
    if (page == PLAT_PAGE_4K) {
        fprintf(stderr, "REFUSED: --pool-page must be 1G or 2M "
                        "(a 4 KiB arena has one physical window per page and "
                        "the ds's per-window seed verification does not scale "
                        "to millions of them)\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }

    g_npress = parse_cpu_list(g_press_cpus, g_press_cpu, PLAT_CHA_MAX);
    if (g_npress <= 0) {
        fprintf(stderr, "REFUSED: --press-cpus %s is malformed\n", g_press_cpus);
        return exp_finish(g_ctx) ? 1 : 1;
    }

    if (parse_ceilings(g_ceiling_s, g_ceiling_bps) != 0) {
        fprintf(stderr, "REFUSED: --ceiling-gbps %s is malformed\n", g_ceiling_s);
        return exp_finish(g_ctx) ? 1 : 1;
    }

    gd_pass_t passes[GD_PASS_N];
    int npass = 0;
    if (!strcmp(g_pass_s, "both")) {
        passes[npass++] = GD_PASS_BASE;
        passes[npass++] = GD_PASS_QUEUE;
    } else {
        if (gd_pass_parse(g_pass_s, &passes[0]) != 0) {
            fprintf(stderr, "REFUSED: --pass must be base | queue | both\n");
            return exp_finish(g_ctx) ? 1 : 1;
        }
        npass = 1;
    }

    /* rows and rungs */
    gd_loc_t rows[GD_LOC_N];
    int nrow = 0;
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", g_rows);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (nrow >= GD_LOC_N || gd_loc_parse(t, &rows[nrow]) != 0) {
                fprintf(stderr, "REFUSED: --rows %s\n", g_rows);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            nrow++;
        }
    }
    double rungs[32];
    int nrung = 0;
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", g_rungs);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (nrung >= 32 || gd_rung_parse(t, &rungs[nrung]) != 0) {
                fprintf(stderr, "REFUSED: --rungs %s\n", g_rungs);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            nrung++;
        }
    }

    /* ---- reachability, D and Y ------------------------------------------ */
    const int home_sock = (g_topo.node_sock[g_home_node] >= 0)
                        ? g_topo.node_sock[g_home_node] : g_home_node;
    memset(g_reach, 0, sizeof(g_reach));
    long nreach = read_reach(g_reach_csv, g_epoch, home_sock, g_reach,
                             PLAT_CHA_MAX, PLAT_IMC_MAX_BOX);
    if (nreach <= 0) {
        fprintf(stderr, "REFUSED: no usable rows in %s for socket %d\n",
                g_reach_csv, home_sock);
        g_run_gates |= GD_G_MAP_EPOCH;
    }

    if (g_box_d < 0)
        g_box_d = gd_pick_alt_box(g_reach, PLAT_CHA_MAX, PLAT_IMC_MAX_BOX,
                                  g_cha_x, g_box_m);
    if (g_box_d < 0) {
        fprintf(stderr, "REFUSED: CHA %d reaches only box %d; SD and DD are "
                        "unbuildable in principle on this topology\n",
                g_cha_x, g_box_m);
        return exp_finish(g_ctx) ? 1 : 1;
    }

    int yr[PLAT_CHA_MAX], nyr = 0;
    if (g_cha_y_s) {
        nyr = parse_cpu_list(g_cha_y_s, yr, PLAT_CHA_MAX);
        if (nyr <= 0) {
            fprintf(stderr, "REFUSED: --pool-cha-y %s is malformed\n", g_cha_y_s);
            return exp_finish(g_ctx) ? 1 : 1;
        }
    }
    if (gd_pick_companions(g_reach, PLAT_CHA_MAX, PLAT_IMC_MAX_BOX,
                           g_cha_x, g_box_m, g_box_d,
                           nyr ? yr : NULL, nyr, g_max_y, &g_y) <= 0) {
        fprintf(stderr, "REFUSED: companion CHA set Y is empty or the "
                        "restriction left it (a Y from the other half of the "
                        "CHA space cannot reach box %d)\n", g_box_m);
        return exp_finish(g_ctx) ? 1 : 1;
    }

    /* ---- manifest -------------------------------------------------------- */
    char termbuf[128];
    plat_report_kv(g_ctx->rep, "label", "%s", g_label);
    plat_report_kv(g_ctx->rep, "mapping_epoch", "%s", g_epoch);
    plat_report_kv(g_ctx->rep, "mapping_epoch_artifact", "%s", art_epoch);
    plat_report_kv(g_ctx->rep, "addr_map_sha", "%s", g_map_sha);
    plat_report_kv(g_ctx->rep, "boot_id", "%s", g_topo.boot_id);
    plat_report_kv(g_ctx->rep, "kernel_id", "%s", g_topo.kernel);
    plat_report_kv(g_ctx->rep, "cpu_model", "%s", g_topo.cpu_model);
    plat_report_kv(g_ctx->rep, "snc_mode", "%s", g_topo.snc_mode);
    plat_report_kv(g_ctx->rep, "imc_terms_used", "%s",
                   gd_map_terms_str(&g_imc, termbuf, sizeof(termbuf)));
    plat_report_kv(g_ctx->rep, "imc_model_id", "0x%016" PRIx64,
                   gd_map_terms_id(&g_imc));
    plat_report_kv_int(g_ctx->rep, "home_socket", home_sock);
    plat_report_kv_int(g_ctx->rep, "imc_box_d_resolved", g_box_d);
    plat_report_kv_int(g_ctx->rep, "companion_cha_n", g_y.n);
    plat_report_kv(g_ctx->rep, "cha_weight_id", "0x%016" PRIx64, g_y.weight_id);
    plat_report_kv_int(g_ctx->rep, "press_worker_n", g_npress);
    plat_report_kv_int(g_ctx->rep, "schema_version", GD_SCHEMA_VERSION);
    plat_report_kv(g_ctx->rep, "required_pass_set", "%s", g_pass_s);
    plat_report_kv_dbl(g_ctx->rep, "thr_cold_dir_min", g_thr.cold_dir_min);
    plat_report_kv_dbl(g_ctx->rep, "thr_cold_hit_max", g_thr.cold_hit_max);
    plat_report_kv_dbl(g_ctx->rep, "thr_loc_cha_min", g_thr.loc_cha_min);
    plat_report_kv_dbl(g_ctx->rep, "thr_loc_imc_min", g_thr.loc_imc_min);
    plat_report_kv_dbl(g_ctx->rep, "thr_rate_lo", g_thr.rate_lo);
    plat_report_kv_dbl(g_ctx->rep, "thr_rate_hi", g_thr.rate_hi);
    plat_report_kv_dbl(g_ctx->rep, "thr_solo_drift_ns", g_thr.solo_drift_ns);
    plat_report_kv_dbl(g_ctx->rep, "thr_loc_imc_other_max", g_thr.loc_imc_other_max);
    plat_report_kv_dbl(g_ctx->rep, "thr_idle_frac_max", g_thr.idle_frac_max);
    plat_report_kv_dbl(g_ctx->rep, "thr_mem_cas_lo", g_thr.mem_cas_lo);
    plat_report_kv_dbl(g_ctx->rep, "thr_mem_cas_hi", g_thr.mem_cas_hi);
    plat_report_kv_dbl(g_ctx->rep, "thr_freq_floor_ns", g_thr.freq_floor_ns);
    plat_report_kv_dbl(g_ctx->rep, "ceiling_derate", g_ceil_derate);
    plat_report_kv_dbl(g_ctx->rep, "lo_rung_boost", g_lo_boost);
    {
        char ybuf[512];
        int off = 0;
        for (int i = 0; i < g_y.n && off < (int)sizeof(ybuf) - 8; i++)
            off += snprintf(ybuf + off, sizeof(ybuf) - (size_t)off,
                            "%s%d", i ? "," : "", g_y.cha[i]);
        ybuf[off] = 0;
        plat_report_kv(g_ctx->rep, "companion_cha_set", "%s", ybuf);
    }
    plat_report_csv_header(g_ctx->rep, GD_CSV_HEADER);

    plat_report_say(g_ctx->rep,
        "cha_imc_bottleneck: home node %d (socket %d), requester socket %d, "
        "probe cpu %d\n"
        "  CHA X=%d  IMC M=%d  D=%d  companion Y=%d CHAs  pressure cores=%d\n"
        "  arena %lld MiB of %s pages, samples=%lld x hops=%lld, reps=%lld\n"
        "  rows=%s rungs=%s pass=%s\n",
        g_home_node, home_sock, g_req_sock, g_probe_cpu,
        g_cha_x, g_box_m, g_box_d, g_y.n, g_npress,
        g_arena_mib, g_page_s, g_samples, g_hops, g_reps,
        g_rows, g_rungs, g_pass_s);

    if (g_ctx->dry_run) {
        plat_report_say(g_ctx->rep,
            "dry run: %d rows x %d rungs x %lld reps x %d pass(es) = %lld cells, "
            "no allocation, no counters, no device.\n",
            nrow, nrung, g_reps, npass,
            (long long)nrow * nrung * g_reps * npass);
        return exp_finish(g_ctx) ? 1 : 0;
    }

    if (g_run_gates & (GD_G_MAP_EPOCH | GD_G_IMC_MODEL)) {
        fprintf(stderr, "REFUSED: a run-level gate failed (0x%04x); the pool "
                        "would be built on an artifact that does not describe "
                        "this boot\n", g_run_gates);
        return exp_finish(g_ctx) ? 1 : 1;
    }

    /* ---- raw files ------------------------------------------------------- */
    if (g_ctx->out_dir) {
        g_vec_csv = plat_report_raw(g_ctx->rep, "imc_vectors.csv");
        if (g_vec_csv)
            fprintf(g_vec_csv, "run_id,logical_cell_id,pass_id,cell_seq,rep,"
                               "imc_box,cas_rd,cas_wr,rpq_inserts\n");
        g_win_csv = plat_report_raw(g_ctx->rep, "pool_windows.csv");
    }

    /* ---- the machine ----------------------------------------------------- */
    hi_flush_init();

    plat_addr_map_t ref;
    plat_addr_map_init(&ref);
    if (plat_addr_map_load(&ref, g_map_in) != 0) {
        fprintf(stderr, "REFUSED: --map-in %s could not be read\n", g_map_in);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    if (!ref.linear) {
        fprintf(stderr, "REFUSED: the archived PA->CHA map is not linear; "
                        "enumeration would be a guess\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }

    plat_cha_t *cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!cha) {
        fprintf(stderr, "REFUSED: plat_cha_open failed (root? msr module?)\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }
    /* Pin the uncore before anything is timed: TOR occupancy and every
     * CLOCKTICKS-derived figure here are in uncore cycles, and DVFS alone can
     * invert a near-vs-far comparison. */
    plat_cha_uncore_pin(cha, 0x17);

    int rc = 1;
    gd_pool_cfg_t pcfg = {
        .home_node = g_home_node, .home_sock = home_sock, .page = page,
        .arena_bytes = (uint64_t)g_arena_mib << 20,
        .cha_x = g_cha_x, .box_m = g_box_m, .box_d = g_box_d, .y = &g_y,
        .seed = (uint64_t)g_seed, .shadow_min = (long)g_shadow_min,
        .cha_check = (int)g_cha_check, .hammer_k = (int)g_hammer_k,
        .purity_min = g_purity_min, .class_ops = (uint32_t)g_class_ops,
        .class_cpu = g_class_cpu, .probe_reserve = (long)g_probe_res,
        .map_ref = &ref, .imc = g_imc
    };
    char why[256] = "";
    uint64_t t_pool = now_ns();
    gd_pool_t *pool = gd_pool_build(&pcfg, cha, g_win_csv, why, sizeof(why));
    if (!pool) {
        fprintf(stderr, "REFUSED: pool build failed: %s\n", why);
        goto out_cha;
    }
    plat_report_say(g_ctx->rep,
        "pool: %d/%d windows kept, %.1f s, probe %ld / SS %ld / SD %ld / "
        "DS %ld / DD %ld lines, skipped cha=%ld imc=%ld, gates 0x%04x\n",
        gd_pool_nwindows(pool), gd_pool_nwindows_seen(pool),
        (double)(now_ns() - t_pool) / 1e9,
        gd_pool_list_lines(pool, GD_LOC_N),
        gd_pool_list_lines(pool, GD_SS), gd_pool_list_lines(pool, GD_SD),
        gd_pool_list_lines(pool, GD_DS), gd_pool_list_lines(pool, GD_DD),
        gd_pool_skipped_cha(pool), gd_pool_skipped_imc(pool),
        gd_pool_gate_flags(pool));
    plat_report_kv_int(g_ctx->rep, "pool_windows_kept", gd_pool_nwindows(pool));
    plat_report_kv_int(g_ctx->rep, "pool_windows_seen", gd_pool_nwindows_seen(pool));
    plat_report_kv_int(g_ctx->rep, "pool_lines_probe", (long long)gd_pool_list_lines(pool, GD_LOC_N));
    plat_report_kv_int(g_ctx->rep, "pool_lines_SS", (long long)gd_pool_list_lines(pool, GD_SS));
    plat_report_kv_int(g_ctx->rep, "pool_lines_SD", (long long)gd_pool_list_lines(pool, GD_SD));
    plat_report_kv_int(g_ctx->rep, "pool_lines_DS", (long long)gd_pool_list_lines(pool, GD_DS));
    plat_report_kv_int(g_ctx->rep, "pool_lines_DD", (long long)gd_pool_list_lines(pool, GD_DD));
    plat_report_kv(g_ctx->rep, "pool_window_set_id", "0x%016" PRIx64,
                   gd_pool_window_set_id(pool));
    plat_report_kv_int(g_ctx->rep, "pool_window_drop_gates",
                       (long long)gd_pool_gate_flags(pool));

    for (int i = 0; i < nrow; i++) {
        if (gd_pool_list_lines(pool, rows[i]) <= 0) {
            fprintf(stderr, "REFUSED: row %s has no lines; it is a topology "
                            "limitation, so the figure leaves it BLANK rather "
                            "than drawing a zero\n", gd_loc_name(rows[i]));
            goto out_pool;
        }
    }

    /* ---- the probe's own core ------------------------------------------- */
    gd_env_t env;
    memset(&env, 0, sizeof(env));
    env.pool = pool;
    env.cha  = cha;
    env.pf_1a4 = plat_cpu_prefetch_read(g_probe_cpu);
    plat_report_kv_int(g_ctx->rep, "msr_1a4_before_run", env.pf_1a4);

    uint64_t floor_ticks = plat_cpu_pin_and_ramp(g_probe_cpu);
    if (floor_ticks == 0) {
        fprintf(stderr, "REFUSED: could not pin the probe to cpu %d\n", g_probe_cpu);
        goto out_pool;
    }
    plat_cpu_prefetch_off(g_probe_cpu);
    env.ramp_floor_ns = (double)host_tsc_to_ns(floor_ticks);
    plat_report_kv_dbl(g_ctx->rep, "probe_ramp_floor_ns", env.ramp_floor_ns);
    if (env.ramp_floor_ns > g_thr.freq_floor_ns)
        fprintf(stderr, "WARNING: probe ramp floor %.1f ns is above the turbo "
                        "floor %.1f -- every cell will carry G_FREQ\n",
                env.ramp_floor_ns, g_thr.freq_floor_ns);
    /* The probe core's clock, read AFTER the ramp. plat_cpu_freq_khz() only
     * answers for a cpu that went through plat_cpu_freq_pin(), and this probe
     * deliberately does not pin cpufreq (it ramps instead), so that path
     * returns "" and the column would be a constant 0 -- which is what
     * campaign8_20260827_235409 recorded before this read existed, leaving the
     * reducer's run-level G_FREQ drift check with no signal at all. */
    {
        char pth[128], buf[64];
        snprintf(pth, sizeof(pth),
                 "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq",
                 g_probe_cpu);
        FILE *ff = fopen(pth, "r");
        if (ff) {
            if (fgets(buf, sizeof(buf), ff)) env.core_khz = (int)strtol(buf, NULL, 10);
            fclose(ff);
        }
    }

    gd_press_cfg_t prcfg = {
        .nworker = g_npress, .cpus = g_press_cpu,
        .group = (int)g_press_group, .pin_freq = 1, .prefetch_off = 1
    };
    if (gd_press_start(&env.press, &prcfg) != 0) {
        fprintf(stderr, "REFUSED: pressure pool would not start\n");
        goto out_pool;
    }

    gd_pool_prewalk(pool);

    /* ---- the ladder, one physical pass at a time ------------------------- */
    rc = 0;
    for (int pi = 0; pi < npass; pi++) {
        env.pass = passes[pi];
        env.pmon = gd_pmon_open(cha, home_sock, env.pass);
        if (!env.pmon) {
            fprintf(stderr, "REFUSED: gd_pmon_open(%s) failed\n",
                    gd_pass_name(env.pass));
            rc = 1;
            break;
        }
        if (pi == 0) {
            plat_report_kv_int(g_ctx->rep, "pmon_unavailable",
                               gd_pmon_unavailable(env.pmon));
            plat_report_kv_bool(g_ctx->rep, "pmon_no_m2m",
                                gd_pmon_no_m2m(env.pmon));
            if (g_ctx->out_dir) {
                FILE *ef = plat_report_raw(g_ctx->rep, "pmon_events.txt");
                if (ef) { for (int p = 0; p < GD_PASS_N; p++) gd_pmon_dump_events(p, ef); fflush(ef); }
            }
        }

        /* Phase 1: one unpaced pass per row defines that row's ceiling. It is
         * measured HERE and not carried from a flag, because a ceiling is a
         * property of the placement AND of this pool's geometry. */
        if (!g_no_calib) {
            plat_report_say(g_ctx->rep, "== phase 1: ceiling calibration (%s) ==\n",
                            gd_pass_name(env.pass));
            for (int i = 0; i < nrow; i++) {
                if (g_ceiling_bps[rows[i]] > 0.0) continue;
                double v[16];
                int nv = 0;
                for (int k = 0; k < (int)g_calib_reps && nv < 16; k++) {
                    double bps = 0.0;
                    if (run_cell(&env, rows[i], GD_RUNG_UNPACED, k, k,
                                 "calib", &bps) == 0 && bps > 0.0)
                        v[nv++] = bps;
                }
                if (nv == 0) {
                    fprintf(stderr, "REFUSED: %s produced no unpaced rate\n",
                            gd_loc_name(rows[i]));
                    rc = 1;
                    break;
                }
                plat_dist_t d;
                plat_dist_dbl(v, (size_t)nv, &d);
                g_ceiling_bps[rows[i]] = d.p50;
                plat_report_say(g_ctx->rep, "  ceiling %s = %.2f GB/s (n=%d)\n",
                                gd_loc_name(rows[i]), d.p50 / 1e9, nv);
                char key[64];
                snprintf(key, sizeof(key), "ceiling_gbps_%s", gd_loc_name(rows[i]));
                plat_report_kv_dbl(g_ctx->rep, key, d.p50 / 1e9);
            }
            if (rc) { gd_pmon_close(env.pmon); break; }
        }

        plat_report_say(g_ctx->rep, "== phase 2: the ladder (%s) ==\n",
                        gd_pass_name(env.pass));
        for (int rep = 0; rep < (int)g_reps; rep++) {
            int order[GD_LOC_N * 32];
            int n = gd_order_shuffle(nrow, nrung, rep, (uint64_t)g_seed,
                                     order, (int)(sizeof(order) / sizeof(order[0])));
            if (n < 0) { rc = 1; break; }
            for (int k = 0; k < n; k++) {
                int li = order[k] / nrung, ri = order[k] % nrung;
                if (run_cell(&env, rows[li], rungs[ri], rep, k, "ladder", NULL) != 0)
                    rc = 1;
            }
        }
        gd_pmon_close(env.pmon);
        env.pmon = NULL;
        if (rc) break;
    }

    gd_press_quit(env.press);

out_pool:
    /* AT THE END, not at the start. A ring only wraps once cells have taken
     * from it, so sampling these next to the pool build always wrote
     * "false"/0 no matter what the run did -- and the results doc then quoted
     * that false as evidence the pools stayed fresh (found by review,
     * 2026-08-28). They belong here, after the last take. */
    if (pool) {
        plat_report_kv_bool(g_ctx->rep, "pool_pa_recycled", gd_pool_recycled(pool));
        plat_report_kv_int(g_ctx->rep, "pool_generation", gd_pool_generation(pool));
        plat_report_say(g_ctx->rep, "pool: generation %d at the end, PA recycled %s\n",
                        gd_pool_generation(pool),
                        gd_pool_recycled(pool) ? "YES" : "no");
    }
    gd_pool_free(pool);
out_cha:
    plat_cha_close(cha);
    plat_report_say(g_ctx->rep, "done: %ld cells, run gates 0x%04x\n",
                    g_cell_seq, g_run_gates);
    return exp_finish(g_ctx) ? 1 : rc;
}
