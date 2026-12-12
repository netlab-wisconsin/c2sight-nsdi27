/**
 * File: src/experiments/dram_bwlat/dram_bwlat_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-28-dram-bwlat-ds.zh.md
 *   Execution plan: doc/specs/2026-08-28-dram-bwlat-plan.zh.md
 *   Results owner: doc/opened_issues/dram_bwlat/README.md
 *
 *   THE DRAM BANDWIDTH-LATENCY RUNNER. Four requester paths, two IMC
 *   relations, one common absolute-x ladder per home socket, three
 *   repetitions.
 *
 *   THE ONE THING THAT MOVES BETWEEN THE TWO ARMS IS THE CONTROLLER. Both
 *   `same` and `diff` draw their pressure from the SAME common home-CHA set C
 *   with the SAME uniform weight template and the SAME worker sharding; only
 *   the target imc_box differs. That is the whole reason this experiment is
 *   separate from cha_imc_bottleneck, and db_pool is where it is enforced.
 *
 *   PRESSURE IS ALWAYS HOME-LOCAL (ds §3.2). For every path -- including the
 *   two device paths -- the pressure workers are host cores on the socket
 *   whose DRAM backs the probe. That keeps the x axis a memory-side load
 *   rather than a requester-ingress ceiling, and it means one pressure
 *   implementation serves all four paths.
 *
 *   THE OTHER SOCKET'S WORKERS RUN BALLAST IN EVERY WINDOW. Idle cores raise
 *   the neighbours' turbo bin, and that is worth ~2 ns on a 67 ns access on
 *   this rig. Both pools are up, pinned and busy in all three windows of every
 *   cell; only which pool reads memory changes.
 *
 *   WHAT THIS BINARY LINKS RATHER THAN FORKS. gd_press (the absolute-GB/s
 *   token-bucket worker pool), gd_probe (the blocked-random dependent chase),
 *   gd_pmon (the two-pass CHA + iMC + M2M shutter) and gd_map (the PA ->
 *   imc_box XOR model) are linked verbatim from src/experiments/
 *   cha_imc_bottleneck/. Their APIs are already path-neutral; copying them is
 *   how the two experiments' chains, pacers and WORK-IDLE arithmetic would
 *   drift apart. Only db_plan (vocabulary/gates/schema), db_pool (the uniform
 *   pool) and db_dev (the serialized device probe) are new.
 */


#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <immintrin.h>

#include "exp.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cli.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_preflight.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#include "../cha_imc_bottleneck/gd_map.h"
#include "../cha_imc_bottleneck/gd_pmon.h"
#include "../cha_imc_bottleneck/gd_press.h"
#include "../cha_imc_bottleneck/gd_probe.h"
#include "../home_interference/hi_chain.h"
#include "../imc_pa_mapping/ipm_topo.h"

#include "db_dev.h"
#include "db_plan.h"
#include "db_pool.h"

/* ---------------------------------------------------------------- options -- */

static const char *g_label        = "dram_bwlat";
static const char *g_map_in       = "log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt";
static const char *g_mapping_json = "log/imc_pa_mapping/20260901_040113/mapping.json";
static const char *g_reach_csv    = "log/imc_pa_mapping/20260901_040113/reachability.csv";
static const char *g_imc_terms    = GD_MAP_TERMS_DS;
static const char *g_paths_s      = "IntraC,InterC,InterD,InterCD";
static const char *g_rels_s       = "same,diff";
static const char *g_rates_s      = "parked,0.10,0.25,0.50,0.70,0.85,0.95";
static const char *g_pass_s       = "base";
static const char *g_press_s0_s   = "12-27";
static const char *g_press_s1_s   = "44-59";
static const char *g_cha_set_s    = NULL;
static const char *g_ceiling_s    = NULL;
static const char *g_page_s       = "1G";
static const char *g_bdf          = "0000:bd:00.1";

static int  g_probe_cpu   = 36;
static int  g_class_cpu0  = 4;
static int  g_class_cpu1  = 40;
static int  g_box_m       = 2;
static int  g_box_d       = -1;
static int  g_max_c       = 0;

static long long g_arena_mib  = 1024;
static long long g_samples    = 256;
static long long g_hops       = 16;
static long long g_block      = 512;
static long long g_dev_samples = 128;
static long long g_reps       = 3;
static long long g_calib_reps = 3;
static long long g_shadow_min = 24;
static long long g_shadow_agree = 16;
static long long g_cha_check  = 8;
static long long g_hammer_k   = 4000;
static long long g_class_ops  = 250000;
static long long g_probe_per_cha = 0;
static long long g_press_group = 32;
static long long g_seed       = 0x5eed2828;
static long long g_warmup_ms  = 500;
static long long g_warmup_cells = 1;

static double g_purity_min  = 0.95;
static double g_slow_margin = 8.0;
static double g_dev_margin  = 2.0;
static double g_ceil_derate = 1.0;
static double g_dcoh_ratio  = 0.70;
static long long g_dcoh_k   = 32;

static double g_thr_dir     = -1.0;
static double g_thr_hit     = -1.0;
static double g_thr_imc     = -1.0;
static double g_thr_uniform = -1.0;
static double g_thr_idle    = -1.0;
static double g_thr_solo_ns = -1.0;

static double g_unpaced_size_gbps = 40.0;
static int g_freq_pin = 0;   /* --no-freq-pin; inverted after parse */
static int g_no_calib = 0;
static int g_selftest = 0;

static const plat_opt_t OPTS[] = {
    { "label",        PLAT_OPT_STR, &g_label,        "run label for the manifest" },
    { "map-in",       PLAT_OPT_STR, &g_map_in,       "measured PA->CHA map (plat_addr_map format)" },
    { "mapping-json", PLAT_OPT_STR, &g_mapping_json, "imc_pa_mapping mapping.json (epoch source)" },
    { "reach-csv",    PLAT_OPT_STR, &g_reach_csv,    "imc_pa_mapping reachability.csv" },
    { "imc-terms",    PLAT_OPT_STR, &g_imc_terms,    "PA->imc_box XOR terms, \"b1|b2\" (default the ds set)" },
    { "paths",        PLAT_OPT_STR, &g_paths_s,      "probe_path list: IntraC,InterC,InterD,InterCD" },
    { "rels",         PLAT_OPT_STR, &g_rels_s,       "imc_rel list: same,diff" },
    { "rates",        PLAT_OPT_STR, &g_rates_s,      "rate-level ladder: parked,0.10,... or unpaced" },
    { "pass",         PLAT_OPT_STR, &g_pass_s,       "counter pass: base | queue | both" },
    { "press-cpus-s0",PLAT_OPT_STR, &g_press_s0_s,   "socket-0 pressure cpus, e.g. 12-27" },
    { "press-cpus-s1",PLAT_OPT_STR, &g_press_s1_s,   "socket-1 pressure cpus, e.g. 44-59" },
    { "cha-set",      PLAT_OPT_STR, &g_cha_set_s,    "narrow the common CHA set C (must be a subset)" },
    { "ceiling-gbps", PLAT_OPT_STR, &g_ceiling_s,    "skip Phase 1: s0m=..,s0d=..,s1m=..,s1d=.. in SI GB/s" },
    { "pool-page",    PLAT_OPT_STR, &g_page_s,       "arena page size: 1G | 2M" },
    { "bdf",          PLAT_OPT_STR, &g_bdf,          "CXL device BDF (device paths only)" },
    { "probe-cpu",    PLAT_OPT_INT, &g_probe_cpu,    "the host probe's cpu, on socket 1" },
    { "class-cpu-s0", PLAT_OPT_INT, &g_class_cpu0,   "socket-0 cpu for the seed classifier and CHA hammer" },
    { "class-cpu-s1", PLAT_OPT_INT, &g_class_cpu1,   "socket-1 cpu for the seed classifier and CHA hammer" },
    { "imc-box-m",    PLAT_OPT_INT, &g_box_m,        "the probe's imc_box M" },
    { "imc-box-d",    PLAT_OPT_INT, &g_box_d,        "the alternate imc_box D (default: the one sharing the most CHAs)" },
    { "max-cha",      PLAT_OPT_INT, &g_max_c,        "keep at most this many members of C (0 = all)" },
    { "arena-mib",    PLAT_OPT_U64, &g_arena_mib,    "per-socket arena size in MiB (default 1024)" },
    { "samples",      PLAT_OPT_U64, &g_samples,      "host probe samples per window (default 256)" },
    { "hops",         PLAT_OPT_U64, &g_hops,         "dependent loads per host sample (default 16)" },
    { "chain-block",  PLAT_OPT_U64, &g_block,        "blocked-random block size in lines (default 512)" },
    { "dev-samples",  PLAT_OPT_U64, &g_dev_samples,  "device probe reads per window (default 128)" },
    { "reps",         PLAT_OPT_U64, &g_reps,         "repetitions of the whole matrix (default 3)" },
    { "calib-reps",   PLAT_OPT_U64, &g_calib_reps,   "unpaced ceiling reps per (socket, box) (default 3)" },
    { "shadow-min",   PLAT_OPT_U64, &g_shadow_min,   "shadow lines ATTEMPTED per window (ds floor: 16; default 24 so the agree floor is reachable while the machine is shared)" },
    { "shadow-agree", PLAT_OPT_U64, &g_shadow_agree, "shadow lines that must AGREE with the imc model per window (floor 16). A line that earned no label is not counted either way." },
    { "cha-check",    PLAT_OPT_U64, &g_cha_check,    "map cross-checks hammered per window" },
    { "hammer-k",     PLAT_OPT_U64, &g_hammer_k,     "plat_addr_cha_probe iterations" },
    { "class-ops",    PLAT_OPT_U64, &g_class_ops,    "host classifier ops per WORK window (default 250000; at 20k the seed/shadow purity collapsed to 0.38 under ordinary ambient traffic on this box)" },
    { "warmup-ms",    PLAT_OPT_U64, &g_warmup_ms,    "drain after the pool build and the prewalk, before the first counted window" },
    { "warmup-cells", PLAT_OPT_U64, &g_warmup_cells, "discarded parked cells before Phase 1 (written with phase=warmup, never dropped)" },
    { "probe-per-cha",PLAT_OPT_U64, &g_probe_per_cha,"probe lines per CHA (0 = an eighth of the quota)" },
    { "press-group",  PLAT_OPT_U64, &g_press_group,  "lines issued per pacing token (default 32). THE OFFERED-LOAD BURST GRANULARITY, and a first-order term near saturation: at 8 the pacer reached only 24.05 GB/s of a 30.4 GB/s target and the top rung failed G_RATE; at 32 it reached 30.26; at 64 it reached the same 30.30 but the SAME x cost +173 ns instead of +117. Freeze it for a whole ladder." },
    { "dcoh-k",       PLAT_OPT_U64, &g_dcoh_k,       "device lines re-read by the no-allocation oracle" },
    { "seed",         PLAT_OPT_U64, &g_seed,         "permutation and cell-order seed" },
    { "purity-min",   PLAT_OPT_DBL, &g_purity_min,   "classifier purity floor (ds: 0.95)" },
    { "slow-margin",  PLAT_OPT_DBL, &g_slow_margin,  "host loaded/solo window length ratio used to size the pressure slice" },
    { "dev-margin",   PLAT_OPT_DBL, &g_dev_margin,   "the same ratio for a device cell, whose window is MMIO-bound rather than latency-bound (default 2)" },
    { "ceiling-derate",PLAT_OPT_DBL,&g_ceil_derate,  "scale every offered target by this (the pacer cannot reach the unpaced ceiling)" },
    { "dcoh-ratio",   PLAT_OPT_DBL, &g_dcoh_ratio,   "a device re-read below this x the cold p50 counts as a DCOH hit" },
    { "thr-dir",      PLAT_OPT_DBL, &g_thr_dir,      "G_PATH: DIR_LOOKUP per probe op floor (default 0.80)" },
    { "thr-hit",      PLAT_OPT_DBL, &g_thr_hit,      "G_PATH: HITME_HIT per probe op ceiling (default 0.15)" },
    { "thr-imc",      PLAT_OPT_DBL, &g_thr_imc,      "G_IMC_TARGET: target box CAS share floor (default 0.90)" },
    { "thr-uniform",  PLAT_OPT_DBL, &g_thr_uniform,  "G_CHA_UNIFORM: per-CHA deviation from 1/|C| (default 0.20)" },
    { "thr-idle",     PLAT_OPT_DBL, &g_thr_idle,     "G_IDLE: solo-to-solo CAS disagreement over the loaded rate (default 0.20)" },
    { "thr-solo-ns",  PLAT_OPT_DBL, &g_thr_solo_ns,  "G_SOLO_DRIFT: host absolute p50 drift allowance in ns (default 3.0)" },
    { "unpaced-size-gbps", PLAT_OPT_DBL, &g_unpaced_size_gbps, "assumed rate when sizing an UNPACED cell's pressure slice (default 40; a starved worker voids the cell, over-taking only advances a cursor)" },
    { "no-freq-pin",  PLAT_OPT_FLAG,&g_freq_pin,     "do NOT pin the probe core's cpufreq min=max (pinned by default: the different-IMC arm's effect is ~15 ns and an unpinned core wandered 113-125 ns on 2026-08-28)" },
    { "no-calib",     PLAT_OPT_FLAG,&g_no_calib,     "skip Phase 1; every fraction rung is then refused" },
    { "selftest",     PLAT_OPT_FLAG,&g_selftest,     "run the pure self-checks and exit" },
    { NULL, 0, NULL, NULL }
};

/* The device paths open the BAR; the host-only case does not need it. Set in
 * main() before exp_init, because preflight runs inside it. */
static plat_pre_cfg_t PRE = {
    .need_root = 1, .need_msr = 1, .need_bar = 0, .bdf = NULL,
    .unfreeze_pmon = 1
};

/* ------------------------------------------------------------------ state -- */

#define DB_NSOCK 2

static exp_ctx_t  *g_ctx;
static char        g_run_id[128];
static char        g_epoch[192];
static char        g_map_sha[32];
static ipm_topo_t  g_topo;
static db_thresh_t g_thr;
static gd_map_t    g_imc;
static db_cha_set_t g_cset[DB_NSOCK];
static unsigned    g_run_gates;
static long        g_cell_seq;

static uint8_t     g_reach[DB_NSOCK][PLAT_CHA_MAX * PLAT_IMC_MAX_BOX];
static int         g_press_cpu[DB_NSOCK][PLAT_CHA_MAX];
static int         g_npress[DB_NSOCK];
static double      g_ceiling_bps[DB_NSOCK][2];   /* [sock][0]=M, [1]=D       */
static double      g_ladder_bps[DB_NSOCK][DB_NRUNG];
static int         g_sock_used[DB_NSOCK];

static db_pool_t  *g_pool[DB_NSOCK];
static gd_press_t *g_press[DB_NSOCK];
static gd_pmon_t  *g_pmon[DB_NSOCK];
static db_dev_t    g_dev;
static int         g_dev_on;

static FILE       *g_vec_csv;
static FILE       *g_win_csv;
static FILE       *g_line_csv;
static FILE       *g_cha_csv;

/* ---------------------------------------------------------------- helpers -- */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* FNV-1a over a file -- the same function imc_pa_map_probe.c uses, so the
 * map_sha half of a mapping_epoch computed here is bit-identical to the one
 * the mapping run wrote. That identity is the whole point of the epoch check. */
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

/* One flat "key": "value" out of a JSON file. Deliberately NOT a parser: the
 * only field this binary needs is the epoch string, and anything structural is
 * python's job. */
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

/* "12-27,60" -> an int list. argv shaping, not option parsing. */
static int parse_int_list(const char *s, int *out, int max)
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

/* read_reach() moved to db_plan.c as db_read_reach() on 2026-09-01: the
 * successor probe hand-wrote a second, WRONG copy of this parse (it read
 * five of the nine columns). One parser, one place. */

static plat_page_t page_of(const char *s)
{
    if (!strcmp(s, "1G")) return PLAT_PAGE_1G;
    if (!strcmp(s, "2M")) return PLAT_PAGE_2M;
    return PLAT_PAGE_4K;                /* the caller refuses this            */
}

/* "s0m=4.1,s0d=4.0,s1m=..,s1d=.." in SI GB/s. */
static int parse_ceilings(const char *s, double out[DB_NSOCK][2])
{
    for (int i = 0; i < DB_NSOCK; i++) out[i][0] = out[i][1] = 0.0;
    if (!s) return 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", s);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) return -1;
        *eq = 0;
        int sock = -1, bi = -1;
        if (!strcmp(tok, "s0m")) { sock = 0; bi = 0; }
        else if (!strcmp(tok, "s0d")) { sock = 0; bi = 1; }
        else if (!strcmp(tok, "s1m")) { sock = 1; bi = 0; }
        else if (!strcmp(tok, "s1d")) { sock = 1; bi = 1; }
        else return -1;
        char *end;
        double v = strtod(eq + 1, &end);
        if (end == eq + 1 || v <= 0.0) return -1;
        out[sock][bi] = v * 1e9;
    }
    return 0;
}

/* -------------------------------------------------------------- selftest -- */

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int selftest(void)
{
    /* Vocabulary: the four paths, their sockets, and the refusal of the
     * sibling experiment's tokens. */
    db_path_t p;
    CHECK(db_path_parse("InterCD", &p) == 0 && p == DB_PATH_INTERCD, "path parse");
    CHECK(db_path_parse("SS", &p) != 0, "SS must not parse as a path");
    CHECK(db_path_home_socket(DB_PATH_INTRAC) == 1, "IntraC homes on S1");
    CHECK(db_path_home_socket(DB_PATH_INTERC) == 0, "InterC homes on S0");
    CHECK(db_path_is_device(DB_PATH_INTERD) && !db_path_is_device(DB_PATH_INTRAC),
          "device paths");

    db_imc_rel_t r;
    CHECK(db_imc_rel_parse("same", &r) == 0 && r == DB_IMC_SAME, "rel same");
    CHECK(db_imc_rel_parse("different IMC", &r) == 0 && r == DB_IMC_DIFF, "rel label");
    CHECK(db_imc_rel_parse("SD", &r) != 0, "SD must not parse as an imc_rel");
    CHECK(!strcmp(db_imc_rel_name(DB_IMC_DIFF), "different_imc"), "rel csv name");

    /* The ladder is COMMON: both arms get min(ceiling_M, ceiling_D). */
    double t[DB_NRUNG];
    CHECK(db_ladder_targets(10e9, 8e9, t) == 0, "ladder builds");
    CHECK(t[0] == 0.0, "rate level 0 is parked");
    CHECK(fabs(t[3] - 0.50 * 8e9) < 1.0, "0.50 rung is half the SMALLER ceiling");
    CHECK(db_ladder_targets(-1.0, 8e9, t) != 0, "a bad ceiling is refused");

    /* The common CHA set. Synthetic reachability in this rig's shape:
     * CHA 0-15 reach {0,2}, CHA 16-31 reach {4,6}. */
    static uint8_t reach[PLAT_CHA_MAX * PLAT_IMC_MAX_BOX];
    memset(reach, 0, sizeof(reach));
    for (int c = 0; c < 16; c++) {
        reach[c * PLAT_IMC_MAX_BOX + 0] = 1;
        reach[c * PLAT_IMC_MAX_BOX + 2] = 1;
    }
    for (int c = 16; c < 32; c++) {
        reach[c * PLAT_IMC_MAX_BOX + 4] = 1;
        reach[c * PLAT_IMC_MAX_BOX + 6] = 1;
    }
    db_cha_set_t cs;
    CHECK(db_common_cha_set(reach, 32, PLAT_IMC_MAX_BOX, 2, 0, NULL, 0, 0, &cs) == 16,
          "C(M=2,D=0) has 16 members");
    CHECK(cs.cha[0] == 0 && cs.cha[15] == 15, "C is the low half, ascending");
    CHECK(db_common_cha_set(reach, 32, PLAT_IMC_MAX_BOX, 2, 4, NULL, 0, 0, &cs) == 0,
          "C(M=2,D=4) is EMPTY -- the halves do not overlap");
    CHECK(db_pick_alt_box(reach, 32, PLAT_IMC_MAX_BOX, 2) == 0, "alt box of 2 is 0");
    CHECK(db_pick_alt_box(reach, 32, PLAT_IMC_MAX_BOX, 4) == 6, "alt box of 4 is 6");
    {
        int bad[1] = { 20 };
        CHECK(db_common_cha_set(reach, 32, PLAT_IMC_MAX_BOX, 2, 0, bad, 1, 0, &cs) < 0,
              "a CHA from the other half is an ERROR, not a silent drop");
    }

    /* The uniform template and its two distance measures. */
    db_common_cha_set(reach, 32, PLAT_IMC_MAX_BOX, 2, 0, NULL, 0, 0, &cs);
    double w[PLAT_CHA_MAX], v[PLAT_CHA_MAX];
    CHECK(db_uniform_weights(&cs, w, PLAT_CHA_MAX) == 0, "weights build");
    CHECK(fabs(w[0] - 1.0 / 16.0) < 1e-12, "weight is 1/|C|");
    memcpy(v, w, sizeof(double) * (size_t)cs.n);
    CHECK(db_cha_vector_l1(w, v, cs.n) == 0.0, "identical vectors have L1 0");
    v[3] = w[3] * 1.5;
    CHECK(fabs(db_cha_vector_maxdev(v, cs.n, 1.0 / 16.0) - 0.5) < 1e-9,
          "maxdev is the relative deviation");

    /* Rungs: the sentinels are reachable by NAME only. */
    double f;
    CHECK(db_rung_parse("parked", &f) == 0 && f == DB_RUNG_PARKED, "parked");
    CHECK(db_rung_parse("unpaced", &f) == 0 && f == DB_RUNG_UNPACED, "unpaced");
    CHECK(db_rung_parse("-2", &f) != 0, "-2 is not a rung");
    CHECK(db_rung_parse("0.50", &f) == 0 && fabs(f - 0.5) < 1e-12, "0.50");
    CHECK(db_rung_parse("1.5", &f) != 0, "a fraction above 1 is refused");

    /* Pool arithmetic: both takes round DOWN. */
    CHECK(db_round_down_mult(100, 16) == 96, "round down");
    CHECK(db_round_down_mult(8, 16) == 0, "a take below one group rounds to 0");

    /* Cell order: exactly the product, and `max` is honoured on both sides. */
    int ord[4 * 2 * 7];
    CHECK(db_order_shuffle(4, 2, 7, 0, 1, ord, 4 * 2 * 7) == 56, "order count");
    CHECK(db_order_shuffle(4, 2, 7, 0, 1, ord, 55) == -1, "one short is refused");
    {
        int seen[56];
        memset(seen, 0, sizeof(seen));
        db_order_shuffle(4, 2, 7, 0, 0x5eed2828, ord, 56);
        for (int i = 0; i < 56; i++) {
            CHECK(ord[i] >= 0 && ord[i] < 56, "order entry in range");
            seen[ord[i]]++;
        }
        int once = 1;
        for (int i = 0; i < 56; i++) if (seen[i] != 1) once = 0;
        CHECK(once, "the order is a permutation");
    }

    /* Gates: a missing witness FAILS, a clean cell is 0, and the reducer-only
     * bit is never set here. */
    {
        db_thresh_t th;
        db_thresh_default(&th);
        db_metrics_t m;
        memset(&m, 0, sizeof(m));
        m.path = DB_PATH_INTRAC;
        m.rel = DB_IMC_SAME;
        m.target_frac = 0.50;
        m.witness_pass = 1;
        m.probe_dir_per_op = 1.0;
        m.probe_hit_per_op = 0.0;
        m.probe_cas_per_op = 1.0;
        m.probe_solo_p50_ns = 100.0;
        m.ambient_dir_rate = 1.0e5; m.ambient_cas_rate = 1.0;
        m.probe_rate = 1.0e7;
        m.imc_share = 0.98; m.imc_other = 0.02;
        m.cha_n = 16; m.cha_zero_members = 0; m.cha_leak = 0.0; m.cha_maxdev = 0.05;
        m.disjoint_ok = 1;
        m.achieved_bps = 1.0e9; m.target_bps = 1.0e9;
        m.solo_before_ns = 100.0; m.solo_after_ns = 101.0;
        m.solo_cas_rd = 1.0; m.loaded_cas_rd = 1000.0;
        CHECK(db_gates(&m, &th) == 0, "a clean host cell has no gate set");

        db_metrics_t bad = m;
        bad.probe_dir_per_op = NAN;
        CHECK(db_gates(&bad, &th) & DB_G_PATH, "a NaN witness FAILS its gate");

        bad = m; bad.cha_zero_members = 1;
        CHECK(db_gates(&bad, &th) & DB_G_CHA_COVER, "an empty CHA fails cover");
        bad = m; bad.cha_maxdev = 0.5;
        CHECK(db_gates(&bad, &th) & DB_G_CHA_UNIFORM, "a skewed CHA fails uniform");
        bad = m; bad.achieved_bps = 0.5e9;
        CHECK(db_gates(&bad, &th) & DB_G_RATE, "a missed rate fails G_RATE");
        bad = m; bad.solo_after_ns = 200.0;
        CHECK(db_gates(&bad, &th) & DB_G_SOLO_DRIFT, "solo drift");
        CHECK((db_gates(&m, &th) & DB_G_CHA_MATCH) == 0,
              "G_CHA_MATCH is the reducer's, never set here");
        CHECK(db_gates(NULL, NULL) == DB_G_ALL, "a null metrics set fails everything");

        /* A parked cell has no pressure, so the placement gates are skipped
         * rather than failed on a 0/0. */
        db_metrics_t park = m;
        park.target_frac = DB_RUNG_PARKED;
        park.imc_share = 0.0; park.imc_other = 0.0;
        park.cha_zero_members = 16; park.cha_maxdev = 1.0;
        park.achieved_bps = 0.0; park.target_bps = 0.0;
        park.loaded_cas_rd = 0.0; park.solo_cas_rd = 0.0; park.parked_net_bps = 0.0;
        CHECK(db_gates(&park, &th) == 0, "a parked cell skips the pressure gates");

        /* A device cell needs its own witnesses. */
        db_metrics_t dev = m;
        dev.path = DB_PATH_INTERD;
        dev.probe_solo_p50_ns = 400.0;
        CHECK(db_gates(&dev, &th) & DB_G_DEVICE, "0 device ops fails G_DEVICE");
        dev.dev_issued = 128; dev.dev_resp = 128;
        dev.dev_dcoh_frac = 0.0; dev.dev_cleanup_ok = 1;
        CHECK((db_gates(&dev, &th) & DB_G_DEVICE) == 0, "a clean device cell");
        dev.dev_dcoh_frac = 0.5;
        CHECK(db_gates(&dev, &th) & DB_G_DEVICE, "a DCOH hit fails G_DEVICE");
    }

    /* The frozen schema: the header and a formatted row must have the same
     * field count, and a NaN must serialise as the EMPTY field. */
    {
        CHECK(db_csv_count_fields(DB_CSV_HEADER) == DB_CSV_NCOL,
              "header has %d fields, expected %d",
              db_csv_count_fields(DB_CSV_HEADER), DB_CSV_NCOL);
        db_row_t r;
        memset(&r, 0, sizeof(r));
        r.delta_latency_ns = NAN;
        char buf[4096];
        int need = db_row_fmt(&r, buf, sizeof(buf));
        CHECK(need > 0 && need < (int)sizeof(buf), "row fits");
        CHECK(db_csv_count_fields(buf) == DB_CSV_NCOL,
              "row has %d fields, expected %d", db_csv_count_fields(buf),
              DB_CSV_NCOL);
        CHECK(strstr(buf, ",,") != NULL, "a NaN is written as the EMPTY field");
    }

    /* The XOR imc model, and the 256 B interleave it implies. */
    {
        gd_map_t m;
        CHECK(gd_map_parse_terms(GD_MAP_TERMS_DS, &m) == 0, "ds terms parse");
        gd_map_set_seed(&m, 0x100000000ull, 0);
        CHECK(gd_map_box_of(&m, 0x100000000ull) == 0, "the seed reads back");
        CHECK(gd_map_box_of(&m, 0x100000000ull ^ (1ull << 14)) == 2, "PA[14] moves box bit 1");
        CHECK(gd_map_box_of(&m, 0x100000000ull ^ (1ull << 25)) == 4, "PA[25] moves box bit 2");
        CHECK(gd_map_box_of(&m, 0x100000000ull ^ (1ull << 7)) == 0, "PA[7] must NOT move the box");
    }

    printf(fails ? "selftest: %d FAILURE(S)\n" : "selftest: ok\n", fails);
    return fails ? 1 : 0;
}

/* --------------------------------------------------------------- one cell -- */

typedef struct {
    gd_win_t       w;
    gd_probe_res_t p;          /* host paths                                 */
    db_dev_res_t   d;          /* device paths                               */
    uint64_t       press_lines, press_ns;
    int            press_starved, press_rc;
    double         probe_p50_ns, probe_p25_ns, probe_p75_ns;
    double         probe_p95_ns, probe_p99_ns;
    uint64_t       probe_ops;
    uint64_t       elapsed_ns;
} db_win_run_t;

typedef struct {
    db_path_t    path;
    db_imc_rel_t rel;
    int          sock;         /* home socket                                */
    int          other;        /* the socket whose pool runs ballast         */
    db_bucket_t  bk;
    int          box;          /* the arm's target box                       */
    gd_pass_t    pass;
    double       target_frac;
    double       target_bps;
    int          rate_idx;
    int          rep, order_idx;
    const char  *phase;
} db_cell_t;

static double g_ramp_floor_ns;
static long long g_pf_1a4;
static int    g_core_khz;

/*
 * ONE WINDOW. The ordering is the sibling's, and every step of it is
 * load-bearing:
 *   1. build the chain / the PA list and flush BOTH slices, with the shutter
 *      CLOSED, so neither the chain writes nor the flush storm are counted;
 *   2. arm both pressure pools (the home one READ or BALLAST, the other one
 *      always BALLAST, so the awake-core count never changes);
 *   3. snap + open the shutter;
 *   4. release the pressure, then run the probe;
 *   5. drop go and wait for the park -- NOTHING expensive may sit between the
 *      probe's end and the park, because the workers keep issuing until go
 *      drops and every microsecond of that lands in the window;
 *   6. close the shutter + snap.
 */
static int run_window(const db_cell_t *c, const gd_probe_cfg_t *pcfg,
                      const db_slice_t *probe_s, uint64_t *probe_pa,
                      const db_slice_t *press_per_worker,
                      const db_slice_t *press_whole,
                      gd_press_mode_t mode, double target_bps,
                      const char *label, db_win_run_t *out)
{
    memset(out, 0, sizeof(*out));
    const int dev = db_path_is_device(c->path);

    volatile uint64_t *head = NULL;
    if (!dev) {
        head = gd_probe_build(pcfg, probe_s);
        if (!head) {
            fprintf(stderr, "%s: chain build refused (n=%ld block=%ld)\n",
                    label, probe_s->n, pcfg->block);
            return -1;
        }
    } else {
        /* The device reads PAs, not VAs, and the list is rebuilt every window
         * because a take may have re-permuted the bucket. */
        for (long i = 0; i < probe_s->n; i++)
            probe_pa[i] = db_pool_pa_of(g_pool[c->sock], probe_s->lines[i]);
    }

    db_pool_flush_slice(probe_s);
    if (mode == GD_PRESS_READ && press_whole) db_pool_flush_slice(press_whole);

    if (gd_press_arm(g_press[c->sock], press_per_worker, mode, target_bps) != 0) {
        fprintf(stderr, "%s: gd_press_arm refused on socket %d\n", label, c->sock);
        return -1;
    }
    if (g_press[c->other] &&
        gd_press_arm(g_press[c->other], NULL, GD_PRESS_BALLAST, 0.0) != 0) {
        fprintf(stderr, "%s: ballast arm refused on socket %d\n", label, c->other);
        return -1;
    }

    if (dev && db_dev_prepare(&g_dev, NULL, 0) != 0) {
        fprintf(stderr, "%s: the device would not come ready\n", label);
        return -1;
    }

    gd_pmon_begin(g_pmon[c->sock]);
    gd_press_go(g_press[c->sock]);
    if (g_press[c->other]) gd_press_go(g_press[c->other]);

    int rc;
    if (dev) {
        rc = db_dev_run(&g_dev, probe_pa, probe_s->n, label, &out->d);
    } else {
        rc = gd_probe_run(pcfg, head, label, &out->p);
    }

    out->press_rc = gd_press_end(g_press[c->sock]);
    if (g_press[c->other]) gd_press_end(g_press[c->other]);
    gd_pmon_end(g_pmon[c->sock]);

    gd_pmon_last(g_pmon[c->sock], &out->w);
    out->press_lines   = gd_press_lines(g_press[c->sock]);
    out->press_ns      = gd_press_ns(g_press[c->sock]);
    out->press_starved = gd_press_starved(g_press[c->sock]);

    if (dev) {
        out->probe_p25_ns = out->d.p25;
        out->probe_p50_ns = out->d.p50;
        out->probe_p75_ns = out->d.p75;
        out->probe_p95_ns = out->d.p95;
        out->probe_p99_ns = out->d.p99;
        out->probe_ops    = (uint64_t)out->d.n;
        out->elapsed_ns   = out->d.elapsed_ns;
    } else {
        out->probe_p25_ns = out->p.p25;
        out->probe_p50_ns = out->p.p50;
        out->probe_p75_ns = out->p.p75;
        out->probe_p95_ns = out->p.p95;
        out->probe_p99_ns = out->p.p99;
        out->probe_ops    = out->p.hops_done;
        out->elapsed_ns   = out->p.elapsed_ns;
    }
    return rc;
}

/*
 * THE AMBIENT BRACKET. One window of the same shape as a solo window, with the
 * same pressure pools in BALLAST, in which the probe does NOT run.
 *
 * WHY IT EXISTS. G_PATH asks whether the probe is a cold DRAM service: about
 * one directory lookup and about one read CAS per op. On a quiet machine the
 * two solo windows answer that directly. This machine is not quiet -- it is
 * shared, and on 2026-08-28 the traffic that was not ours ran at roughly 60 %
 * of the probe's own request rate on the common CHA set, which put the raw
 * ratio anywhere between 1.09 and 2.22 for a probe that owes exactly 1. That
 * is not a reason to widen the band: it is a term to measure and remove.
 *
 * WALL-SCALING IS CORRECT HERE, and it is the opposite case from gd_win_net().
 * There the baseline windows contain the probe, whose counter contribution is
 * fixed per window rather than per second, so scaling it by a duration ratio
 * over-subtracts. Here the bracket contains NO probe at all: everything in it
 * is a rate, and a rate is exactly what may be scaled.
 */
static int run_ambient_window(const db_cell_t *c, uint64_t dur_ns,
                              const char *label, db_win_run_t *out)
{
    memset(out, 0, sizeof(*out));

    if (gd_press_arm(g_press[c->sock], NULL, GD_PRESS_BALLAST, 0.0) != 0 ||
        (g_press[c->other] &&
         gd_press_arm(g_press[c->other], NULL, GD_PRESS_BALLAST, 0.0) != 0)) {
        fprintf(stderr, "%s: ballast arm refused\n", label);
        return -1;
    }

    gd_pmon_begin(g_pmon[c->sock]);
    gd_press_go(g_press[c->sock]);
    if (g_press[c->other]) gd_press_go(g_press[c->other]);

    const uint64_t t0 = now_ns();
    while (now_ns() - t0 < dur_ns) _mm_pause();

    (void)gd_press_end(g_press[c->sock]);
    if (g_press[c->other]) gd_press_end(g_press[c->other]);
    gd_pmon_end(g_pmon[c->sock]);
    gd_pmon_last(g_pmon[c->sock], &out->w);
    out->elapsed_ns = out->w.wall_ns;
    return 0;
}

/* Sum one CHA slot over the common set C of the cell's home socket. That is
 * the census the ds asks for -- NOT the socket-wide sum, which puts the other
 * half of the slices' ambient into a numerator whose denominator is only a few
 * thousand probe ops. */
static double cha_set_sum(const db_cell_t *c, const gd_win_t *w, int slot)
{
    return (double)gd_win_cha_set(w, g_cset[c->sock].cha, g_cset[c->sock].n, slot);
}

/* Format one '|'-separated vector into @buf. */
static void fmt_vec_d(char *buf, size_t n, const double *v, int cnt)
{
    size_t off = 0;
    buf[0] = 0;
    for (int i = 0; i < cnt && off + 12 < n; i++)
        off += (size_t)snprintf(buf + off, n - off, "%s%.4f", i ? "|" : "", v[i]);
}

static void fmt_vec_i(char *buf, size_t n, const int *v, int cnt)
{
    size_t off = 0;
    buf[0] = 0;
    for (int i = 0; i < cnt && off + 6 < n; i++)
        off += (size_t)snprintf(buf + off, n - off, "%s%d", i ? "|" : "", v[i]);
}

/*
 * ONE CELL: solo_before -> loaded -> solo_after, then the gates and the row.
 *
 * The three windows take THREE DIFFERENT probe slices, so no line is timed
 * twice inside one cell. The pressure slice is sized from the FIRST window's
 * measured elapsed time, because that is the only estimate of the window
 * length that exists before the loaded window runs.
 */
static int run_cell(const db_cell_t *cin, double *out_achieved_bps)
{
    db_cell_t c = *cin;
    const int dev = db_path_is_device(c.path);
    const int nc  = g_cset[c.sock].n;
    const int nw  = g_npress[c.sock];
    char rung[32], cell_id[128], pass_id[160];

    db_rung_name(c.target_frac, rung, sizeof(rung));
    db_cell_id(c.path, c.rel, rung, c.rep, cell_id, sizeof(cell_id));
    /* The PHASE is part of the id on purpose: without it the Phase-1
     * calibration reps of one arm collapse onto one logical cell and the
     * reducer's cross-pass join compares three independent reps to each
     * other. */
    snprintf(pass_id, sizeof(pass_id), "%s.%s", c.phase, gd_pass_name(c.pass));

    /* ---- the probe slices ------------------------------------------------ */
    long probe_lines;
    if (dev) {
        probe_lines = db_round_down_mult((long)g_dev_samples, nc);
        if (probe_lines <= 0) probe_lines = nc;
    } else {
        /* samples*hops lines, and the chain builder refuses a slice its block
         * does not divide -- so round UP to a multiple of block/gcd(block,hops)
         * before rounding the take down to a multiple of |C|. Both constraints
         * hold when block is a multiple of |C|, which it is by default
         * (512 = 32 * 16). */
        probe_lines = (long)g_samples * (long)g_hops;
    }

    db_slice_t ps[3];
    for (int i = 0; i < 3; i++) {
        if (db_pool_take_probe(g_pool[c.sock], probe_lines, &ps[i]) != 0) {
            fprintf(stderr, "%s: probe take of %ld lines refused (list %ld)\n",
                    cell_id, probe_lines,
                    db_pool_list_lines(g_pool[c.sock], DB_BK_PROBE));
            return -1;
        }
    }

    gd_probe_cfg_t pcfg = {
        .hops = (unsigned)g_hops, .samples = (long)g_samples,
        .block = (long)g_block, .seed = (uint64_t)g_seed ^ (uint64_t)g_cell_seq,
        .ramp_floor_ns = g_ramp_floor_ns, .freq_floor_ns = 0.0
    };
    if (!dev) {
        /* The take rounded down to a multiple of |C|; hand the probe the
         * sample count that actually fits the slice it got. */
        pcfg.samples = ps[0].n / (long)g_hops;
        if (pcfg.samples <= 0) {
            fprintf(stderr, "%s: probe slice too short for %lld hops\n",
                    cell_id, g_hops);
            return -1;
        }
    }

    uint64_t *probe_pa = NULL;
    if (dev) {
        probe_pa = calloc((size_t)ps[0].n, sizeof(*probe_pa));
        if (!probe_pa) return -1;
    }

    /* ---- window A: matched solo ------------------------------------------ */
    db_win_run_t A, L, B;
    char lab[512];
    snprintf(lab, sizeof(lab), "%s.%s.solo_before", cell_id, pass_id);
    if (run_window(&c, &pcfg, &ps[0], probe_pa, NULL, NULL,
                   GD_PRESS_BALLAST, 0.0, lab, &A) != 0) { free(probe_pa); return -1; }

    /* ---- window Z1: the first ambient bracket ---------------------------- */
    db_win_run_t Z1, Z2;
    snprintf(lab, sizeof(lab), "%s.%s.ambient_before", cell_id, pass_id);
    if (run_ambient_window(&c, A.elapsed_ns > 0 ? A.elapsed_ns : 250000ull,
                           lab, &Z1) != 0) { free(probe_pa); return -1; }

    /* ---- the pressure slice ---------------------------------------------- */
    const int parked = (c.target_frac == DB_RUNG_PARKED);
    double rate_for_sizing = c.target_bps;
    if (c.target_frac == DB_RUNG_UNPACED) {
        /* No target to size from. The measured 16-CHA ceiling on this box is
         * ~32 GB/s (log/dram_bwlat/smoke6_20260828_053307), and an unpaced
         * cell's LOADED window is the long one -- 5.6x the solo window at the
         * ceiling -- so the estimate has to cover both. 20 GB/s did not: two
         * of nine cells starved a worker and voided. */
        rate_for_sizing = g_unpaced_size_gbps * 1e9;
    }
    const double solo_s = A.elapsed_ns > 0 ? (double)A.elapsed_ns / 1e9 : 1e-3;
    /* A HOST window ends on a sample count, so under load it stretches by the
     * latency ratio -- 5.6x at the ceiling, which is what --slow-margin
     * covers. A DEVICE window is MMIO-bound: 128 tasks at ~40 us of host round
     * trip each dominate the ~400 ns the device itself spends, so the loaded
     * window is barely longer than the solo one and the same margin would ask
     * for 30 M lines the pool does not have. */
    const double est_s  = parked ? solo_s
                        : solo_s * (dev ? g_dev_margin : g_slow_margin);
    long press_want = (long)((rate_for_sizing * est_s * 1.25) / 64.0) + 1;
    const long press_floor = (long)nw * (long)g_press_group * (long)nc;
    if (press_want < press_floor) press_want = press_floor;
    const long press_have = db_pool_list_lines(g_pool[c.sock], c.bk);
    int press_clamped = 0;
    if (press_want > press_have) { press_want = press_have; press_clamped = 1; }

    db_slice_t pw[PLAT_CHA_MAX], pwhole;
    memset(&pwhole, 0, sizeof(pwhole));
    if (!parked) {
        if (db_pool_take_press(g_pool[c.sock], c.bk, press_want, nw, pw, &pwhole) != 0) {
            fprintf(stderr, "%s: pressure take of %ld lines refused (list %ld)\n",
                    cell_id, press_want, press_have);
            free(probe_pa);
            return -1;
        }
    }

    /* ---- window L: loaded ------------------------------------------------- */
    snprintf(lab, sizeof(lab), "%s.%s.loaded", cell_id, pass_id);
    if (run_window(&c, &pcfg, &ps[1], probe_pa,
                   parked ? NULL : pw, parked ? NULL : &pwhole,
                   parked ? GD_PRESS_BALLAST : GD_PRESS_READ,
                   parked ? 0.0 : (c.target_frac == DB_RUNG_UNPACED ? -1.0
                                                                    : c.target_bps),
                   lab, &L) != 0) { free(probe_pa); return -1; }

    /* ---- window B: matched solo ------------------------------------------ */
    snprintf(lab, sizeof(lab), "%s.%s.solo_after", cell_id, pass_id);
    if (run_window(&c, &pcfg, &ps[2], probe_pa, NULL, NULL,
                   GD_PRESS_BALLAST, 0.0, lab, &B) != 0) { free(probe_pa); return -1; }

    /* ---- window Z2: the second ambient bracket ---------------------------
     * TWO brackets, one on each side, for the same reason the probe gets two
     * solo windows: ambient is not stationary. On 2026-08-28 a single bracket
     * left 28 of 168 ladder cells failing G_PATH, with corrected dir/op
     * excursions to 4.40 and -15.8 on cells whose instrument was otherwise
     * perfect -- the bracket had simply caught a different minute than the
     * windows it was correcting. */
    snprintf(lab, sizeof(lab), "%s.%s.ambient_after", cell_id, pass_id);
    if (run_ambient_window(&c, B.elapsed_ns > 0 ? B.elapsed_ns : 250000ull,
                           lab, &Z2) != 0) { free(probe_pa); return -1; }

    /* ---- the device's no-allocation oracle and cleanup, OUTSIDE the window */
    double dcoh_frac = 0.0;
    uint64_t dcoh_ops = 0;
    int cleanup_ok = 1;
    if (dev) {
        /* THE BASELINE IS THE UNLOADED COLD p50, NOT THE LOADED ONE. The
         * oracle re-reads with the pressure already stopped, so a re-read that
         * is genuinely cold comes back at the SOLO latency. Comparing it
         * against the loaded p50 (980 ns under 32 GB/s of same-IMC pressure)
         * makes every cold re-read look like a device-cache hit: measured on
         * 2026-08-28, both `same`+`unpaced` device cells reported
         * device_dcoh = 1.000 with a perfect BSTAT and a clean cleanup. */
        const double cold_base = 0.5 * (A.probe_p50_ns + B.probe_p50_ns);
        if (db_dev_dcoh_probe(&g_dev, probe_pa, ps[1].n, (long)g_dcoh_k,
                              cold_base, g_dcoh_ratio,
                              &dcoh_frac, &dcoh_ops) != 0) {
            dcoh_frac = 1.0;      /* an oracle that could not run FAILS       */
            cleanup_ok = 0;
        }
        if (db_dev_flush_host_cache(&g_dev) != 0) cleanup_ok = 0;
    }

    /* ---- the arithmetic --------------------------------------------------- */
    gd_win_t net;
    gd_win_net(&L.w, &A.w, &B.w, &net);
    const int qpass = (c.pass != GD_PASS_BASE);

    const double loaded_s = L.w.wall_ns > 0 ? (double)L.w.wall_ns / 1e9 : 0.0;
    const double press_s  = L.press_ns > 0 ? (double)L.press_ns / 1e9 : loaded_s;

    /* THE X AXIS IS VERIFIED DRAM BANDWIDTH (ds §2): the NET read CAS on the
     * arm's target controller, times 64 B, over the window. Not the pacer's
     * byte count, which is what was OFFERED. */
    int box_ok = 0;
    const double net_cas_target = qpass ? NAN
        : (double)gd_win_imc_box(&net, c.box, GD_IMC_B_CAS_RD, &box_ok);
    const double dram_bps = (qpass || !box_ok || press_s <= 0.0) ? NAN
                          : net_cas_target * 64.0 / press_s;
    const double press_mops = press_s > 0.0
                            ? (double)L.press_lines / press_s / 1e6 : NAN;
    /* The pacer's own achieved rate is what G_RATE judges: it is the offered
     * load, and the target was an offered load too. Comparing a verified
     * memory-side rate against an offered target would fail every cell by the
     * amount the two differ, which is a property of the machine, not of the
     * cell. */
    const double offered_bps = press_s > 0.0
                             ? (double)L.press_lines * 64.0 / press_s : 0.0;

    /* Placement: the target box's share of net read CAS over every box. */
    double imc_share = NAN, imc_other = NAN;
    if (!qpass) {
        const double all = (double)gd_win_imc_sum(&net, GD_IMC_B_CAS_RD);
        if (all > 0.0 && box_ok) {
            imc_share = net_cas_target / all;
            imc_other = 1.0 - imc_share;
        }
    }

    /* The MEASURED CHA vector: net DIR_LOOKUP per member of C. This is the
     * witness the gates judge; the pool's round-robin layout is the PLAN. */
    double cvec[PLAT_CHA_MAX];
    double cha_leak = NAN, cha_maxdev = NAN;
    int    cha_zero = 0;
    memset(cvec, 0, sizeof(cvec));
    if (!qpass) {
        double in_c = 0.0;
        for (int i = 0; i < nc; i++) {
            const double v = (double)gd_win_cha_at(&net, g_cset[c.sock].cha[i],
                                                  GD_CHA_B_DIR_LOOKUP);
            cvec[i] = v > 0.0 ? v : 0.0;
            in_c += cvec[i];
        }
        const double all = (double)gd_win_cha_sum(&net, GD_CHA_B_DIR_LOOKUP);
        if (in_c > 0.0) {
            for (int i = 0; i < nc; i++) {
                if (cvec[i] <= 0.0) cha_zero++;
                cvec[i] /= in_c;
            }
            cha_maxdev = db_cha_vector_maxdev(cvec, nc, 1.0 / (double)nc);
            cha_leak = all > 0.0 ? (all - in_c) / all : 0.0;
            if (cha_leak < 0.0) cha_leak = 0.0;
        } else if (!parked) {
            cha_zero = nc;
            cha_leak = 1.0;
            cha_maxdev = 1.0;
        }
    }

    /* The PROBE's own identity, from the two SOLO windows. In the loaded
     * window these counters carry the pressure too, and the pressure is two
     * orders of magnitude more traffic than the probe. */
    const double solo_ops = (double)A.probe_ops + (double)B.probe_ops;
    const double solo_ns   = (double)A.w.wall_ns + (double)B.w.wall_ns;
    const double amb_ns    = (double)Z1.w.wall_ns + (double)Z2.w.wall_ns;
    double amb_dir_s = NAN, amb_hit_s = NAN, amb_cas_s = NAN;
    double probe_dir = NAN, probe_hit = NAN, probe_cas = NAN;
    double pvec[PLAT_CHA_MAX];
    memset(pvec, 0, sizeof(pvec));
    if (!qpass && amb_ns > 0.0) {
        amb_dir_s = (cha_set_sum(&c, &Z1.w, GD_CHA_B_DIR_LOOKUP) +
                     cha_set_sum(&c, &Z2.w, GD_CHA_B_DIR_LOOKUP)) / amb_ns * 1e9;
        amb_hit_s = (cha_set_sum(&c, &Z1.w, GD_CHA_B_HITME_HIT) +
                     cha_set_sum(&c, &Z2.w, GD_CHA_B_HITME_HIT)) / amb_ns * 1e9;
        int ok1 = 0, ok2 = 0;
        const double c1 = (double)gd_win_imc_box(&Z1.w, g_box_m, GD_IMC_B_CAS_RD, &ok1);
        const double c2 = (double)gd_win_imc_box(&Z2.w, g_box_m, GD_IMC_B_CAS_RD, &ok2);
        if (ok1 && ok2) amb_cas_s = (c1 + c2) / amb_ns * 1e9;
    }
    if (!qpass && solo_ops > 0.0 && solo_ns > 0.0) {
        probe_dir = (cha_set_sum(&c, &A.w, GD_CHA_B_DIR_LOOKUP) +
                     cha_set_sum(&c, &B.w, GD_CHA_B_DIR_LOOKUP)
                     - amb_dir_s * solo_ns / 1e9) / solo_ops;
        probe_hit = (cha_set_sum(&c, &A.w, GD_CHA_B_HITME_HIT) +
                     cha_set_sum(&c, &B.w, GD_CHA_B_HITME_HIT)
                     - amb_hit_s * solo_ns / 1e9) / solo_ops;
        int ok_a = 0, ok_b = 0;
        const double ca = (double)gd_win_imc_box(&A.w, g_box_m, GD_IMC_B_CAS_RD, &ok_a);
        const double cb = (double)gd_win_imc_box(&B.w, g_box_m, GD_IMC_B_CAS_RD, &ok_b);
        if (ok_a && ok_b)
            probe_cas = (ca + cb - amb_cas_s * solo_ns / 1e9) / solo_ops;

        double tot = 0.0;
        for (int i = 0; i < nc; i++) {
            const double v =
                (double)gd_win_cha_at(&A.w, g_cset[c.sock].cha[i], GD_CHA_B_DIR_LOOKUP) +
                (double)gd_win_cha_at(&B.w, g_cset[c.sock].cha[i], GD_CHA_B_DIR_LOOKUP);
            pvec[i] = v > 0.0 ? v : 0.0;
            tot += pvec[i];
        }
        if (tot > 0.0) for (int i = 0; i < nc; i++) pvec[i] /= tot;
    }

    /* G_IDLE: how far the two SOLO windows disagree with EACH OTHER, over the
     * loaded window's own rate. Not a solo-vs-loaded absolute comparison --
     * the probe reads DRAM in all three windows, so that would flag every low
     * rung. */
    double solo_dis = NAN, loaded_rate = NAN;
    if (!qpass) {
        const double ra = A.w.wall_ns > 0
            ? (double)gd_win_imc_sum(&A.w, GD_IMC_B_CAS_RD) / ((double)A.w.wall_ns / 1e9) : NAN;
        const double rb = B.w.wall_ns > 0
            ? (double)gd_win_imc_sum(&B.w, GD_IMC_B_CAS_RD) / ((double)B.w.wall_ns / 1e9) : NAN;
        loaded_rate = loaded_s > 0.0
            ? (double)gd_win_imc_sum(&L.w, GD_IMC_B_CAS_RD) / loaded_s : NAN;
        solo_dis = fabs(ra - rb);
    }

    const double solo_interp = 0.5 * (A.probe_p50_ns + B.probe_p50_ns);
    const double delta_ns    = L.probe_p50_ns - solo_interp;

    /* ---- the gates -------------------------------------------------------- */
    db_metrics_t m;
    memset(&m, 0, sizeof(m));
    m.path = c.path;
    m.rel  = c.rel;
    m.target_frac = c.target_frac;
    m.probe_dir_per_op = probe_dir;
    m.probe_hit_per_op = probe_hit;
    m.probe_cas_per_op = probe_cas;
    m.probe_solo_p50_ns = 0.5 * (A.probe_p50_ns + B.probe_p50_ns);
    m.imc_share = imc_share;
    m.imc_other = imc_other;
    m.cha_n = nc;
    m.cha_zero_members = cha_zero;
    m.cha_leak = cha_leak;
    m.cha_maxdev = cha_maxdev;
    m.disjoint_ok = !parked
        ? (db_slice_disjoint(&ps[0], &pwhole) && db_slice_disjoint(&ps[1], &pwhole) &&
           db_slice_disjoint(&ps[2], &pwhole))
        : 1;
    m.achieved_bps = offered_bps;
    m.target_bps   = c.target_bps;
    m.solo_before_ns = A.probe_p50_ns;
    m.solo_after_ns  = B.probe_p50_ns;
    m.dev_issued = dev ? L.d.issued : 0;
    m.dev_resp   = dev ? L.d.bstat_ar_fire : 0;
    m.dev_dcoh_frac = dev ? dcoh_frac : 0.0;
    m.dev_cleanup_ok = dev ? (cleanup_ok && L.d.identities_ok &&
                              L.d.status_bad == 0 && L.d.cycles_ovfl == 0) : 1;
    m.solo_cas_rd = solo_dis;
    m.loaded_cas_rd = loaded_rate;
    m.parked_net_bps = (parked && !qpass && press_s > 0.0 && box_ok)
                     ? net_cas_target * 64.0 / press_s : 0.0;
    m.ambient_dir_rate = amb_dir_s;
    m.ambient_cas_rate = amb_cas_s;
    m.probe_rate = solo_ns > 0.0 ? solo_ops / solo_ns * 1e9 : 0.0;
    m.witness_pass = !qpass;
    m.inherited = 0;

    /* A starved worker or a park timeout is a measurement-validity failure of
     * the RATE the cell claims, so it lands on G_RATE. Over-taking only
     * advances a cursor; starving collapses the achieved rate. */
    unsigned gates = db_gates(&m, &g_thr);
    if (L.press_starved || L.press_rc != 0) gates |= DB_G_RATE;
    if (db_pool_gate_flags(g_pool[c.sock]) & DB_G_DISJOINT) gates |= DB_G_DISJOINT;
    if (!dev && (L.p.wrapped || A.p.wrapped || B.p.wrapped)) gates |= DB_G_PATH;

    /* ---- the row ---------------------------------------------------------- */
    char cset_s[256], pvec_s[512], cvec_s[512];
    fmt_vec_i(cset_s, sizeof(cset_s), g_cset[c.sock].cha, nc);
    fmt_vec_d(pvec_s, sizeof(pvec_s), pvec, nc);
    fmt_vec_d(cvec_s, sizeof(cvec_s), cvec, nc);

    db_row_t r;
    memset(&r, 0, sizeof(r));
    r.run_id = g_run_id;
    r.logical_cell_id = cell_id;
    r.rep = c.rep;
    r.path = c.path;
    r.requester_socket = db_path_requester_socket(c.path);
    r.home_socket = c.sock;
    r.rel = c.rel;
    r.imc_box_m = g_box_m;
    r.pressure_imc_box = c.box;
    r.common_cha_set = cset_s;
    r.probe_cha_vector = pvec_s;
    r.pressure_cha_vector = cvec_s;
    r.rate_level = rung;
    r.target_dram_gbps = parked ? 0.0 : c.target_bps / 1e9;
    r.pressure_dram_gbps = dram_bps / 1e9;
    r.pressure_completed_ops = L.press_lines;
    r.phase_time_ns = (double)L.w.wall_ns;
    r.net_dir_lookup = qpass ? NAN : cha_set_sum(&c, &net, GD_CHA_B_DIR_LOOKUP);
    r.net_hitme_hit  = qpass ? NAN : cha_set_sum(&c, &net, GD_CHA_B_HITME_HIT);
    r.net_imc_cas_rd = net_cas_target;
    r.net_m2m_reads  = gd_pmon_no_m2m(g_pmon[c.sock]) ? NAN
                     : (double)gd_win_m2m_sum(&net, GD_M2M_IMC_READS);
    r.solo_before_ns = A.probe_p50_ns;
    r.loaded_latency_ns = L.probe_p50_ns;
    r.solo_after_ns = B.probe_p50_ns;
    r.solo_interp_ns = solo_interp;
    r.delta_latency_ns = delta_ns;
    r.device_cmds = dev ? L.d.issued : 0;
    r.device_bstat = dev ? L.d.bstat_ar_fire : 0;
    r.device_dcoh = dev ? dcoh_frac : NAN;
    r.gate_mask = gates;
    r.admitted = (gates == 0);
    r.reject_reason = db_reject_reason(gates);
    r.git_sha = "";
    r.host_id = g_topo.cpu_model;
    r.boot_id = g_topo.boot_id;
    r.mapping_epoch = g_epoch;
    r.map_sha = g_map_sha;
    r.imc_model_id = gd_map_terms_id(&g_imc);
    r.pass_id = pass_id;
    r.cell_seq = g_cell_seq;
    r.order_idx = c.order_idx;
    r.probe_cpu = dev ? -1 : g_probe_cpu;
    r.pressure_cpu_n = nw;
    r.imc_box_d = g_box_d;
    r.cha_set_id = g_cset[c.sock].set_id;
    r.cha_weight_id = g_cset[c.sock].set_id;
    r.probe_pool_id = ps[1].id;
    r.pressure_pool_id = parked ? 0 : pwhole.id;
    r.pool_window_set_id = db_pool_window_set_id(g_pool[c.sock]);
    r.rate_level_idx = c.rate_idx;
    r.pressure_target_frac = c.target_frac;
    r.pressure_achieved_mops = press_mops;
    r.pressure_cha_leak = cha_leak;
    r.pressure_cha_maxdev = cha_maxdev;
    r.pressure_cha_zero_members = cha_zero;
    r.imc_target_share = imc_share;
    r.imc_other_share = imc_other;
    r.probe_samples = (long)L.probe_ops;
    r.probe_dir_per_op = probe_dir;
    r.probe_hit_per_op = probe_hit;
    r.probe_cas_per_op = probe_cas;
    r.ambient_ns = amb_ns;
    r.ambient_dir_per_s = amb_dir_s;
    r.ambient_hit_per_s = amb_hit_s;
    r.ambient_cas_per_s = amb_cas_s;
    r.witness_blind = !(m.probe_rate > 0.0) ||
                      (amb_dir_s / m.probe_rate > g_thr.witness_ambient_frac);
    r.parked_net_gbps = parked ? m.parked_net_bps / 1e9 : NAN;
    r.loaded_p25_ns = L.probe_p25_ns;
    r.loaded_p50_ns = L.probe_p50_ns;
    r.loaded_p75_ns = L.probe_p75_ns;
    r.loaded_p95_ns = L.probe_p95_ns;
    r.loaded_p99_ns = L.probe_p99_ns;
    r.solo_before_p25_ns = A.probe_p25_ns;
    r.solo_before_p75_ns = A.probe_p75_ns;
    r.solo_after_p25_ns = B.probe_p25_ns;
    r.solo_after_p75_ns = B.probe_p75_ns;
    r.net_imc_cas_wr = qpass ? NAN
                     : (double)gd_win_imc_box(&net, c.box, GD_IMC_B_CAS_WR, NULL);
    r.net_imc_rpq_inserts = qpass
        ? (double)gd_win_imc_box(&net, c.box, GD_IMC_Q_RPQ_INS, NULL)
        : (double)gd_win_imc_box(&net, c.box, GD_IMC_B_RPQ_INS, NULL);
    r.net_imc_rpq_occupancy = qpass
        ? (double)(gd_win_imc_box(&net, c.box, GD_IMC_Q_RPQ_OCC0, NULL) +
                   gd_win_imc_box(&net, c.box, GD_IMC_Q_RPQ_OCC1, NULL))
        : NAN;
    r.cha_tor_inserts   = qpass ? cha_set_sum(&c, &net, GD_CHA_Q_TOR_INS) : NAN;
    r.cha_tor_occupancy = qpass ? cha_set_sum(&c, &net, GD_CHA_Q_TOR_OCC) : NAN;
    r.device_resp = dev ? L.d.bstat_ops_done : 0;
    r.device_cleanup_ok = m.dev_cleanup_ok;
    r.probe_core_khz = g_core_khz > 0 ? (double)g_core_khz : NAN;
    r.pf_0x1a4 = g_pf_1a4;
    r.witness_pass = !qpass;

    char rowbuf[4096];
    int need = db_row_fmt(&r, rowbuf, sizeof(rowbuf));
    if (need < 0 || need >= (int)sizeof(rowbuf)) {
        fprintf(stderr, "%s: CSV row did not fit (%d bytes)\n", cell_id, need);
        free(probe_pa);
        return -1;
    }
    plat_report_csv_row(g_ctx->rep, "%s", rowbuf);

    /* Raw: the per-box iMC vector and the per-CHA census, base pass only. */
    if (g_vec_csv && !qpass) {
        for (int b = 0; b < net.nimc; b++)
            fprintf(g_vec_csv, "%s,%s,%s,%ld,%d,%d,%lld,%lld,%lld\n",
                    g_run_id, cell_id, pass_id, g_cell_seq, c.rep, net.imc_box[b],
                    (long long)net.imc[b][GD_IMC_B_CAS_RD],
                    (long long)net.imc[b][GD_IMC_B_CAS_WR],
                    (long long)net.imc[b][GD_IMC_B_RPQ_INS]);
    }
    if (g_cha_csv && !qpass) {
        for (int i = 0; i < nc; i++)
            fprintf(g_cha_csv, "%s,%s,%s,%ld,%d,%d,%lld,%lld,%.6f\n",
                    g_run_id, cell_id, pass_id, g_cell_seq, c.rep,
                    g_cset[c.sock].cha[i],
                    (long long)gd_win_cha_at(&net, g_cset[c.sock].cha[i],
                                             GD_CHA_B_DIR_LOOKUP),
                    (long long)gd_win_cha_at(&net, g_cset[c.sock].cha[i],
                                             GD_CHA_B_HITME_HIT),
                    cvec[i]);
    }

    plat_report_say(g_ctx->rep,
        "  %-26s %-14s solo %8.1f/%8.1f  loaded %8.1f  delta %+8.2f ns  "
        "x %6.2f GB/s (offered %6.2f)  dir/op %5.2f  amb %5.1f M/s  "
        "gates 0x%03x%s\n",
        cell_id, pass_id, A.probe_p50_ns, B.probe_p50_ns, L.probe_p50_ns,
        delta_ns, dram_bps / 1e9, offered_bps / 1e9, probe_dir,
        amb_dir_s / 1e6, gates,
        press_clamped ? "  [press clamped]" : "");

    if (out_achieved_bps) *out_achieved_bps = offered_bps;
    g_cell_seq++;
    free(probe_pa);
    return 0;
}

/* ------------------------------------------------------------------ main -- */

int main(int argc, char **argv)
{
    /* --selftest is answered by a raw argv scan BEFORE exp_init, so `make
     * check` can run the pure checks with no root and no msr module. */
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--selftest")) return selftest();

    /* Whether the BAR is needed is a function of --paths, and preflight runs
     * inside exp_init, so the decision has to be made from raw argv first. */
    {
        const char *paths = g_paths_s;
        for (int i = 1; i + 1 < argc; i++)
            if (!strcmp(argv[i], "--paths")) paths = argv[i + 1];
        if (strstr(paths, "InterD") || strstr(paths, "InterCD")) {
            PRE.need_bar = 1;
            PRE.bdf = g_bdf;
            for (int i = 1; i + 1 < argc; i++)
                if (!strcmp(argv[i], "--bdf")) PRE.bdf = argv[i + 1];
        }
    }

    g_ctx = exp_init(argc, argv, "dram_bwlat_probe",
                     "DRAM bandwidth-latency for four requester paths, same vs "
                     "different IMC (ds 2026-08-28-dram-bwlat)", OPTS, &PRE);
    if (!g_ctx) return 1;

    if (g_ctx->out_dir) {
        const char *b = strrchr(g_ctx->out_dir, '/');
        snprintf(g_run_id, sizeof(g_run_id), "%s", b ? b + 1 : g_ctx->out_dir);
    } else {
        snprintf(g_run_id, sizeof(g_run_id), "%s", "no-out-dir");
    }

    /* ---- axis parsing ---------------------------------------------------- */
    db_path_t paths[DB_PATH_N];
    int npath = 0;
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", g_paths_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (npath >= DB_PATH_N || db_path_parse(t, &paths[npath]) != 0) {
                fprintf(stderr, "REFUSED: --paths token \"%s\" is not one of "
                                "IntraC,InterC,InterD,InterCD\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            npath++;
        }
    }
    db_imc_rel_t rels[DB_IMC_REL_N];
    int nrel = 0;
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", g_rels_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (nrel >= DB_IMC_REL_N || db_imc_rel_parse(t, &rels[nrel]) != 0) {
                fprintf(stderr, "REFUSED: --rels token \"%s\" is not same or diff "
                                "(SS/SD/DS/DD belong to cha_imc_bottleneck)\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            nrel++;
        }
    }
    double rates[16];
    int nrate = 0;
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", g_rates_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (nrate >= 16 || db_rung_parse(t, &rates[nrate]) != 0) {
                fprintf(stderr, "REFUSED: --rates token \"%s\" is not parked, "
                                "unpaced or a fraction in (0,1]\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            nrate++;
        }
    }
    gd_pass_t passes[GD_PASS_N];
    int npass = 0;
    if (!strcmp(g_pass_s, "both")) { passes[0] = GD_PASS_BASE; passes[1] = GD_PASS_QUEUE; npass = 2; }
    else if (gd_pass_parse(g_pass_s, &passes[0]) == 0) npass = 1;
    else {
        fprintf(stderr, "REFUSED: --pass must be base, queue or both\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }

    const plat_page_t page = page_of(g_page_s);
    if (page == PLAT_PAGE_4K) {
        fprintf(stderr, "REFUSED: --pool-page must be 1G or 2M; 4K pages cannot "
                        "carry a 1 GiB map window\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }
    if (gd_map_parse_terms(g_imc_terms, &g_imc) != 0) {
        fprintf(stderr, "REFUSED: --imc-terms \"%s\" is malformed\n", g_imc_terms);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    {
        gd_map_t ref;
        gd_map_init_ds(&ref);
        if (!gd_map_terms_equal(&g_imc, &ref)) {
            fprintf(stderr, "REFUSED: --imc-terms disagrees with the ds term "
                            "set; the pool would be built on an unverified "
                            "PA->imc_box model\n");
            return exp_finish(g_ctx) ? 1 : 1;
        }
    }

    /* --no-freq-pin is a FLAG, so plat_cli sets it to 1 when present; the
     * variable it writes is the negation of what the run wants. */
    g_freq_pin = !g_freq_pin;

    db_thresh_default(&g_thr);
    if (g_thr_dir     >= 0.0) g_thr.path_dir_lo   = g_thr_dir;
    if (g_thr_hit     >= 0.0) g_thr.path_hit_max  = g_thr_hit;
    if (g_thr_imc     >= 0.0) g_thr.imc_share_min = g_thr_imc;
    if (g_thr_uniform >= 0.0) g_thr.cha_maxdev    = g_thr_uniform;
    if (g_thr_idle    >= 0.0) g_thr.idle_frac_max = g_thr_idle;
    if (g_thr_solo_ns >= 0.0) g_thr.solo_drift_ns = g_thr_solo_ns;

    for (int i = 0; i < npath; i++) g_sock_used[db_path_home_socket(paths[i])] = 1;

    g_npress[0] = parse_int_list(g_press_s0_s, g_press_cpu[0], PLAT_CHA_MAX);
    g_npress[1] = parse_int_list(g_press_s1_s, g_press_cpu[1], PLAT_CHA_MAX);
    if (g_npress[0] <= 0 || g_npress[1] <= 0) {
        fprintf(stderr, "REFUSED: --press-cpus-s0/--press-cpus-s1 malformed\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }
    if (g_npress[0] != g_npress[1]) {
        /* ds §3.2: all rows use the same worker count. Two different counts
         * would put a different number of awake cores behind the S0-home rows
         * and the S1-home rows, which is a second axis nobody asked for. */
        fprintf(stderr, "REFUSED: the two pressure pools have %d and %d workers; "
                        "ds §3.2 requires the same count on every row\n",
                g_npress[0], g_npress[1]);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    for (int i = 0; i < g_npress[1]; i++)
        if (g_press_cpu[1][i] == g_probe_cpu) {
            fprintf(stderr, "REFUSED: --probe-cpu %d is also a socket-1 pressure "
                            "worker; IntraC would time a core that is issuing "
                            "the load it is measuring\n", g_probe_cpu);
            return exp_finish(g_ctx) ? 1 : 1;
        }

    /* ---- topology, epoch, reachability ----------------------------------- */
    /* The offline fixture models the two 32-core sockets used for the sweep.
     * A live run always uses the local census and checks this boot's epoch. */
    char art_epoch[192] = "";
    int epoch_rc = json_str(g_mapping_json, "mapping_epoch", art_epoch, sizeof(art_epoch));
    int offline = g_ctx->dry_run && epoch_rc == 0 && !strcmp(art_epoch, "offline-fixture");
    if (!offline && ipm_topo_read(&g_topo) != 0) {
        fprintf(stderr, "REFUSED: could not read the machine topology\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }
    snprintf(g_map_sha, sizeof(g_map_sha), "%016" PRIx64, file_hash(g_map_in));
    snprintf(g_epoch, sizeof(g_epoch), "%.8s-%s-map%s",
             g_topo.boot_id, g_topo.snc_mode, g_map_sha);
    if (offline)
        snprintf(g_epoch, sizeof(g_epoch), "%s", art_epoch);
    if (epoch_rc != 0 ||
        strcmp(art_epoch, g_epoch) != 0) {
        fprintf(stderr, "REFUSED: mapping epoch mismatch\n  this boot: %s\n"
                        "  artifact: %s (%s)\n"
                        "  re-run imc_pa_mapping before this experiment\n",
                g_epoch, art_epoch[0] ? art_epoch : "(not found)", g_mapping_json);
        g_run_gates = 1;
    }

    for (int s = 0; s < DB_NSOCK; s++) {
        if (!g_sock_used[s]) continue;
        if (db_read_reach(g_reach_csv, g_epoch, s, g_reach[s], PLAT_CHA_MAX,
                          PLAT_IMC_MAX_BOX) <= 0) {
            fprintf(stderr, "REFUSED: no usable reachability rows for socket %d "
                            "in %s\n", s, g_reach_csv);
            g_run_gates = 1;
        }
    }

    if (g_box_d < 0 && !g_run_gates) {
        const int s = g_sock_used[0] ? 0 : 1;
        g_box_d = db_pick_alt_box(g_reach[s], PLAT_CHA_MAX, PLAT_IMC_MAX_BOX, g_box_m);
    }
    if (g_box_d < 0 && !g_run_gates) {
        fprintf(stderr, "REFUSED: no alternate controller shares a home CHA with "
                        "box %d; the `different IMC` arm is unbuildable in "
                        "principle on this topology\n", g_box_m);
        return exp_finish(g_ctx) ? 1 : 1;
    }

    int csr[PLAT_CHA_MAX], ncsr = 0;
    if (g_cha_set_s) {
        ncsr = parse_int_list(g_cha_set_s, csr, PLAT_CHA_MAX);
        if (ncsr <= 0) {
            fprintf(stderr, "REFUSED: --cha-set %s is malformed\n", g_cha_set_s);
            return exp_finish(g_ctx) ? 1 : 1;
        }
    }
    if (!g_run_gates) {
        for (int s = 0; s < DB_NSOCK; s++) {
            if (!g_sock_used[s]) continue;
            int n = db_common_cha_set(g_reach[s], PLAT_CHA_MAX, PLAT_IMC_MAX_BOX,
                                      g_box_m, g_box_d, ncsr ? csr : NULL, ncsr,
                                      g_max_c, &g_cset[s]);
            if (n <= 1) {
                fprintf(stderr, "REFUSED: socket %d's common CHA set C has %d "
                                "member(s) for (M=%d, D=%d). This experiment "
                                "forbids single-CHA concentration -- that is "
                                "cha_imc_bottleneck's construction, not this "
                                "one.\n", s, n, g_box_m, g_box_d);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            if ((long)g_block % (long)n != 0)
                fprintf(stderr, "WARNING: --chain-block %lld is not a multiple of "
                                "|C| = %d; the probe's per-block CHA census will "
                                "not be exactly uniform\n", g_block, n);
        }
    }

    if (parse_ceilings(g_ceiling_s, g_ceiling_bps) != 0) {
        fprintf(stderr, "REFUSED: --ceiling-gbps must look like "
                        "s0m=4.1,s0d=4.0,s1m=..,s1d=..\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }

    /* ---- the manifest ---------------------------------------------------- */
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
    plat_report_kv(g_ctx->rep, "paths", "%s", g_paths_s);
    plat_report_kv(g_ctx->rep, "imc_rels", "%s", g_rels_s);
    plat_report_kv(g_ctx->rep, "rate_levels", "%s", g_rates_s);
    plat_report_kv(g_ctx->rep, "required_pass_set", "%s", g_pass_s);
    plat_report_kv_int(g_ctx->rep, "imc_box_m", g_box_m);
    plat_report_kv_int(g_ctx->rep, "imc_box_d_resolved", g_box_d);
    plat_report_kv_int(g_ctx->rep, "press_worker_n", g_npress[0]);
    plat_report_kv_int(g_ctx->rep, "probe_cpu", g_probe_cpu);
    plat_report_kv_int(g_ctx->rep, "schema_version", DB_SCHEMA_VERSION);
    plat_report_kv_int(g_ctx->rep, "reps", (long long)g_reps);
    plat_report_kv_dbl(g_ctx->rep, "thr_path_dir_lo", g_thr.path_dir_lo);
    plat_report_kv_dbl(g_ctx->rep, "thr_path_hit_max", g_thr.path_hit_max);
    plat_report_kv_dbl(g_ctx->rep, "thr_imc_share_min", g_thr.imc_share_min);
    plat_report_kv_dbl(g_ctx->rep, "thr_cha_leak_max", g_thr.cha_leak_max);
    plat_report_kv_dbl(g_ctx->rep, "thr_cha_maxdev", g_thr.cha_maxdev);
    plat_report_kv_dbl(g_ctx->rep, "thr_cha_match_l1", g_thr.cha_match_l1);
    plat_report_kv_dbl(g_ctx->rep, "thr_rate_lo", g_thr.rate_lo);
    plat_report_kv_dbl(g_ctx->rep, "thr_rate_hi", g_thr.rate_hi);
    plat_report_kv_dbl(g_ctx->rep, "thr_solo_drift_ns", g_thr.solo_drift_ns);
    plat_report_kv_dbl(g_ctx->rep, "thr_solo_drift_dev_ns", g_thr.solo_drift_dev_ns);
    plat_report_kv_dbl(g_ctx->rep, "thr_idle_frac_max", g_thr.idle_frac_max);
    plat_report_kv_dbl(g_ctx->rep, "thr_dev_dcoh_max", g_thr.dev_dcoh_max);
    plat_report_kv_dbl(g_ctx->rep, "thr_dev_path_floor_ns", g_thr.dev_path_floor_ns);
    plat_report_kv_dbl(g_ctx->rep, "thr_host_path_floor_ns", g_thr.host_path_floor_ns);
    plat_report_kv_dbl(g_ctx->rep, "thr_idle_ambient_frac", g_thr.idle_ambient_frac);
    plat_report_kv_dbl(g_ctx->rep, "thr_witness_ambient_frac", g_thr.witness_ambient_frac);
    plat_report_kv_dbl(g_ctx->rep, "thr_idle_parked_gbps", g_thr.idle_parked_gbps);
    plat_report_kv_dbl(g_ctx->rep, "ceiling_derate", g_ceil_derate);
    plat_report_kv_dbl(g_ctx->rep, "dcoh_ratio", g_dcoh_ratio);
    for (int s = 0; s < DB_NSOCK; s++) {
        if (!g_sock_used[s]) continue;
        char key[64], vec[512];
        fmt_vec_i(vec, sizeof(vec), g_cset[s].cha, g_cset[s].n);
        snprintf(key, sizeof(key), "common_cha_set_s%d", s);
        plat_report_kv(g_ctx->rep, key, "%s", vec);
        snprintf(key, sizeof(key), "common_cha_n_s%d", s);
        plat_report_kv_int(g_ctx->rep, key, g_cset[s].n);
        snprintf(key, sizeof(key), "cha_set_id_s%d", s);
        plat_report_kv(g_ctx->rep, key, "0x%016" PRIx64, g_cset[s].set_id);
    }
    plat_report_csv_header(g_ctx->rep, DB_CSV_HEADER);

    plat_report_say(g_ctx->rep,
        "dram_bwlat: paths=%s rels=%s rates=%s pass=%s\n"
        "  IMC M=%d D=%d, |C|=%d/%d (s0/s1), probe cpu %d, %d pressure cores per socket\n"
        "  arena %lld MiB of %s pages per socket, host samples=%lld x hops=%lld, "
        "device samples=%lld, reps=%lld\n",
        g_paths_s, g_rels_s, g_rates_s, g_pass_s, g_box_m, g_box_d,
        g_cset[0].n, g_cset[1].n, g_probe_cpu, g_npress[0],
        g_arena_mib, g_page_s, g_samples, g_hops, g_dev_samples, g_reps);

    if (g_ctx->dry_run) {
        plat_report_say(g_ctx->rep,
            "dry run: %d paths x %d rels x %d rates x %lld reps x %d pass(es) = "
            "%lld cells, no allocation, no counters, no device.\n",
            npath, nrel, nrate, g_reps, npass,
            (long long)npath * nrel * nrate * g_reps * npass);
        return exp_finish(g_ctx) ? 1 : 0;
    }

    if (g_run_gates) {
        fprintf(stderr, "REFUSED: a run-level precondition failed; the pools "
                        "would be built on an artifact that does not describe "
                        "this boot\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }

    /* ---- raw files -------------------------------------------------------- */
    if (g_ctx->out_dir) {
        g_vec_csv = plat_report_raw(g_ctx->rep, "imc_vectors.csv");
        if (g_vec_csv)
            fprintf(g_vec_csv, "run_id,logical_cell_id,pass_id,cell_seq,rep,"
                               "imc_box,cas_rd,cas_wr,rpq_inserts\n");
        g_cha_csv = plat_report_raw(g_ctx->rep, "cha_census.csv");
        if (g_cha_csv)
            fprintf(g_cha_csv, "run_id,logical_cell_id,pass_id,cell_seq,rep,"
                               "cha_id,net_dir_lookup,net_hitme_hit,share\n");
        g_win_csv = plat_report_raw(g_ctx->rep, "pool_windows.csv");
        g_line_csv = plat_report_raw(g_ctx->rep, "pool_lines.csv");
    }

    /* ---- the machine ------------------------------------------------------ */
    hi_flush_init();

    plat_addr_map_t ref;
    plat_addr_map_init(&ref);
    if (plat_addr_map_load(&ref, g_map_in) != 0 || !ref.linear) {
        fprintf(stderr, "REFUSED: --map-in %s could not be read, or is not "
                        "linear; enumeration would be a guess\n", g_map_in);
        return exp_finish(g_ctx) ? 1 : 1;
    }

    plat_cha_t *cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!cha) {
        fprintf(stderr, "REFUSED: plat_cha_open failed (root? msr module?)\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }
    /* Before ANYTHING is timed: TOR occupancy, RPQ occupancy and every
     * CLOCKTICKS-derived figure here are in uncore cycles, and DVFS alone can
     * invert a near-vs-far comparison. */
    plat_cha_uncore_pin(cha, 0x17);

    int rc = 1;
    const int class_cpu[DB_NSOCK] = { g_class_cpu0, g_class_cpu1 };

    for (int s = 0; s < DB_NSOCK; s++) {
        if (!g_sock_used[s]) continue;
        db_pool_cfg_t pc = {
            .home_node = s, .home_sock = s, .page = page,
            .arena_bytes = (uint64_t)g_arena_mib << 20,
            .box_m = g_box_m, .box_d = g_box_d, .c = &g_cset[s],
            .seed = (uint64_t)g_seed ^ ((uint64_t)s << 40),
            .shadow_min = (long)g_shadow_min,
            .shadow_agree_min = (long)g_shadow_agree,
            .cha_check = (int)g_cha_check,
            .hammer_k = (int)g_hammer_k, .purity_min = g_purity_min,
            .class_ops = (uint32_t)g_class_ops, .class_cpu = class_cpu[s],
            .probe_per_cha = (long)g_probe_per_cha,
            .map_ref = &ref, .imc = g_imc
        };
        char why[256] = "";
        const uint64_t t0 = now_ns();
        g_pool[s] = db_pool_build(&pc, cha, g_win_csv, g_line_csv, why, sizeof(why));
        if (!g_pool[s]) {
            fprintf(stderr, "REFUSED: socket-%d pool build failed: %s\n", s, why);
            goto out_cha;
        }
        plat_report_say(g_ctx->rep,
            "pool s%d: %d/%d windows kept in %.1f s, probe %ld / same %ld / "
            "diff %ld lines (%ld per CHA), skipped cha=%ld imc=%ld, "
            "drop 0x%02x, gates 0x%03x\n",
            s, db_pool_nwindows(g_pool[s]), db_pool_nwindows_seen(g_pool[s]),
            (double)(now_ns() - t0) / 1e9,
            db_pool_list_lines(g_pool[s], DB_BK_PROBE),
            db_pool_list_lines(g_pool[s], DB_BK_PRESS_SAME),
            db_pool_list_lines(g_pool[s], DB_BK_PRESS_DIFF),
            db_pool_per_cha(g_pool[s], DB_BK_PRESS_DIFF),
            db_pool_skipped_cha(g_pool[s]), db_pool_skipped_imc(g_pool[s]),
            db_pool_window_drop_reasons(g_pool[s]),
            db_pool_gate_flags(g_pool[s]));
        {
            const db_window_t *w0 = db_pool_window(g_pool[s], 0);
            if (w0)
                plat_report_say(g_ctx->rep,
                    "  window 0: base_cha %d, seed box %d purity %.4f, shadows "
                    "%d attempted / %d labelled / %d agree / %d disagree, "
                    "map cross-checks %d/%d bad\n",
                    w0->base_cha, w0->seed_box, w0->seed_purity, w0->shadow_n,
                    w0->shadow_labelled, w0->shadow_agree, w0->shadow_bad,
                    w0->cha_check_bad, w0->cha_check_n);
        }
        char key[64];
        snprintf(key, sizeof(key), "pool_lines_probe_s%d", s);
        plat_report_kv_int(g_ctx->rep, key, db_pool_list_lines(g_pool[s], DB_BK_PROBE));
        snprintf(key, sizeof(key), "pool_lines_same_s%d", s);
        plat_report_kv_int(g_ctx->rep, key, db_pool_list_lines(g_pool[s], DB_BK_PRESS_SAME));
        snprintf(key, sizeof(key), "pool_lines_diff_s%d", s);
        plat_report_kv_int(g_ctx->rep, key, db_pool_list_lines(g_pool[s], DB_BK_PRESS_DIFF));
        snprintf(key, sizeof(key), "pool_window_set_id_s%d", s);
        plat_report_kv(g_ctx->rep, key, "0x%016" PRIx64,
                       db_pool_window_set_id(g_pool[s]));
        snprintf(key, sizeof(key), "pool_window_drop_reasons_s%d", s);
        plat_report_kv_int(g_ctx->rep, key, db_pool_window_drop_reasons(g_pool[s]));
    }

    /* ---- the probe core --------------------------------------------------- */
    g_pf_1a4 = plat_cpu_prefetch_read(g_probe_cpu);
    plat_report_kv_int(g_ctx->rep, "msr_1a4_before_run", g_pf_1a4);

    {
        uint64_t floor_ticks = plat_cpu_pin_and_ramp(g_probe_cpu);
        if (floor_ticks == 0) {
            fprintf(stderr, "REFUSED: could not pin the probe to cpu %d\n", g_probe_cpu);
            goto out_pool;
        }
        plat_cpu_prefetch_off(g_probe_cpu);
        /* PIN THE PROBE CORE'S CLOCK. The `different IMC` arm's whole effect
         * is ~15 ns on a ~120 ns access, and an unpinned core wandered between
         * 113 and 125 ns across one nine-cell smoke
         * (log/dram_bwlat/smoke6_20260828_053307) -- a 10 % swing, which is
         * most of the effect being measured. plat_cpu_freq_pin() mutates
         * system-wide governor limits for THIS cpu only, and its restore is
         * wired into atexit AND SIGINT/SIGTERM. */
        if (g_freq_pin) plat_cpu_freq_pin(g_probe_cpu);
        plat_report_kv_bool(g_ctx->rep, "probe_freq_pinned", g_freq_pin);
        g_ramp_floor_ns = (double)host_tsc_to_ns(floor_ticks);
        plat_report_kv_dbl(g_ctx->rep, "probe_ramp_floor_ns", g_ramp_floor_ns);
        if (g_ramp_floor_ns > PLAT_CPU_TURBO_FLOOR_NS)
            fprintf(stderr, "WARNING: the probe's ramp floor is %.1f ns, above "
                            "the turbo floor %.1f -- the host rows were timed "
                            "on a downclocked core\n",
                    g_ramp_floor_ns, (double)PLAT_CPU_TURBO_FLOOR_NS);
        char pth[128], buf[64];
        snprintf(pth, sizeof(pth),
                 "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", g_probe_cpu);
        FILE *ff = fopen(pth, "r");
        if (ff) {
            if (fgets(buf, sizeof(buf), ff)) g_core_khz = (int)strtol(buf, NULL, 10);
            fclose(ff);
        }
        plat_report_kv_int(g_ctx->rep, "probe_core_khz", g_core_khz);
    }

    /* BOTH pools start, even when only one socket is a home: the other one
     * runs ballast in every window so the awake-core count never changes. */
    for (int s = 0; s < DB_NSOCK; s++) {
        gd_press_cfg_t pr = {
            .nworker = g_npress[s], .cpus = g_press_cpu[s],
            .group = (int)g_press_group, .pin_freq = 1, .prefetch_off = 1
        };
        if (gd_press_start(&g_press[s], &pr) != 0) {
            fprintf(stderr, "REFUSED: socket-%d pressure pool would not start\n", s);
            goto out_press;
        }
    }

    for (int s = 0; s < DB_NSOCK; s++)
        if (g_pool[s]) db_pool_prewalk(g_pool[s]);

    /* THE DRAIN. plat_buf_alloc write-touches every page of a 1 GiB arena, so
     * the build leaves a gigabyte of dirty lines on their way to memory, and
     * the prewalk adds a full TLB walk on top. Measured on the first smoke
     * (log/dram_bwlat/smoke0_20260828_044724): the FIRST cell's two solo
     * windows read 7.7 directory lookups per probe op where every later cell
     * read 1.09, and it failed G_PATH for it. This is not a gate to relax --
     * it is a transient to wait out. */
    if (g_warmup_ms > 0) {
        const uint64_t t0 = now_ns();
        while (now_ns() - t0 < (uint64_t)g_warmup_ms * 1000000ull) {
            struct timespec ts = { 0, 5000000L };
            nanosleep(&ts, NULL);
        }
    }

    /* ---- the device -------------------------------------------------------- */
    for (int i = 0; i < npath; i++) {
        if (!db_path_is_device(paths[i])) continue;
        char why[256] = "";
        if (db_dev_open(&g_dev, g_bdf, why, sizeof(why)) != 0) {
            fprintf(stderr, "REFUSED: %s\n", why);
            goto out_press;
        }
        g_dev_on = 1;
        plat_report_kv(g_ctx->rep, "device_bdf", "%s", g_bdf);
        plat_report_kv(g_ctx->rep, "hdm_pa_range", "0x%" PRIx64 "-0x%" PRIx64,
                       g_dev.hdm_lo, g_dev.hdm_hi);
        break;
    }

    /* ---- the ladder, one physical pass at a time --------------------------- */
    rc = 0;
    for (int pi = 0; pi < npass && rc == 0; pi++) {
        const gd_pass_t pass = passes[pi];
        for (int s = 0; s < DB_NSOCK; s++) {
            if (!g_sock_used[s]) continue;
            g_pmon[s] = gd_pmon_open(cha, s, pass);
            if (!g_pmon[s]) {
                fprintf(stderr, "REFUSED: gd_pmon_open(socket %d, %s) failed\n",
                        s, gd_pass_name(pass));
                rc = 1;
            }
        }
        if (rc) break;
        if (pi == 0) {
            const int s0 = g_sock_used[0] ? 0 : 1;
            plat_report_kv_int(g_ctx->rep, "pmon_unavailable",
                               gd_pmon_unavailable(g_pmon[s0]));
            plat_report_kv_bool(g_ctx->rep, "pmon_no_m2m",
                                gd_pmon_no_m2m(g_pmon[s0]));
            if (g_ctx->out_dir) {
                FILE *ef = plat_report_raw(g_ctx->rep, "pmon_events.txt");
                if (ef) {
                    for (int p = 0; p < GD_PASS_N; p++) gd_pmon_dump_events(p, ef);
                    fflush(ef);
                }
            }
        }

        /* The warm-up cells. Their rows ARE written -- with phase = "warmup",
         * so the reducer excludes them by name rather than by a rule nobody
         * can see. A discarded cell that leaves no trace is a silent sample
         * filter; a labelled one is evidence. */
        for (int k = 0; k < (int)g_warmup_cells && rc == 0; k++) {
            const db_path_t wp = paths[0];
            const int ws = db_path_home_socket(wp);
            db_cell_t c = {
                .path = wp, .rel = rels[0], .sock = ws, .other = 1 - ws,
                .bk = db_press_bucket(rels[0]),
                .box = (rels[0] == DB_IMC_SAME) ? g_box_m : g_box_d,
                .pass = pass, .target_frac = DB_RUNG_PARKED, .target_bps = 0.0,
                .rate_idx = -1, .rep = k, .order_idx = k, .phase = "warmup"
            };
            if (run_cell(&c, NULL) != 0) rc = 1;
        }

        /* Phase 1: the unpaced ceiling of each controller on each home socket,
         * measured with the same window shape the ladder uses. The ladder is
         * then COMMON to both arms: min(ceiling_M, ceiling_D). */
        if (!g_no_calib) {
            plat_report_say(g_ctx->rep, "== phase 1: controller ceilings (%s) ==\n",
                            gd_pass_name(pass));
            for (int s = 0; s < DB_NSOCK && rc == 0; s++) {
                if (!g_sock_used[s]) continue;
                /* Any selected path with this home socket will do -- the
                 * ceiling is a property of the pressure, not of the probe. */
                db_path_t cp = DB_PATH_N;
                for (int i = 0; i < npath; i++)
                    if (db_path_home_socket(paths[i]) == s &&
                        !db_path_is_device(paths[i])) { cp = paths[i]; break; }
                if (cp == DB_PATH_N)
                    for (int i = 0; i < npath; i++)
                        if (db_path_home_socket(paths[i]) == s) { cp = paths[i]; break; }
                if (cp == DB_PATH_N) continue;

                for (int bi = 0; bi < 2 && rc == 0; bi++) {
                    if (g_ceiling_bps[s][bi] > 0.0) continue;
                    double v[16];
                    int nv = 0;
                    for (int k = 0; k < (int)g_calib_reps && nv < 16; k++) {
                        db_cell_t c = {
                            .path = cp, .rel = bi ? DB_IMC_DIFF : DB_IMC_SAME,
                            .sock = s, .other = 1 - s,
                            .bk = bi ? DB_BK_PRESS_DIFF : DB_BK_PRESS_SAME,
                            .box = bi ? g_box_d : g_box_m,
                            .pass = pass, .target_frac = DB_RUNG_UNPACED,
                            .target_bps = 0.0, .rate_idx = -1,
                            .rep = k, .order_idx = k, .phase = "calib"
                        };
                        double bps = 0.0;
                        if (run_cell(&c, &bps) == 0 && bps > 0.0) v[nv++] = bps;
                    }
                    if (nv == 0) {
                        fprintf(stderr, "REFUSED: socket %d box %d produced no "
                                        "unpaced rate\n", s, bi ? g_box_d : g_box_m);
                        rc = 1;
                        break;
                    }
                    plat_dist_t d;
                    plat_dist_dbl(v, (size_t)nv, &d);
                    g_ceiling_bps[s][bi] = d.p50;
                }
            }
        }

        for (int s = 0; s < DB_NSOCK && rc == 0; s++) {
            if (!g_sock_used[s]) continue;
            if (db_ladder_targets(g_ceiling_bps[s][0], g_ceiling_bps[s][1],
                                  g_ladder_bps[s]) != 0) {
                int need_frac = 0;
                for (int i = 0; i < nrate; i++)
                    if (rates[i] != DB_RUNG_PARKED && rates[i] != DB_RUNG_UNPACED)
                        need_frac = 1;
                if (need_frac) {
                    fprintf(stderr, "REFUSED: socket %d has no ceiling, so a "
                                    "fraction rung has no absolute target "
                                    "(--no-calib without --ceiling-gbps)\n", s);
                    rc = 1;
                }
                continue;
            }
            char key[64];
            snprintf(key, sizeof(key), "ceiling_gbps_s%d_m", s);
            plat_report_kv_dbl(g_ctx->rep, key, g_ceiling_bps[s][0] / 1e9);
            snprintf(key, sizeof(key), "ceiling_gbps_s%d_d", s);
            plat_report_kv_dbl(g_ctx->rep, key, g_ceiling_bps[s][1] / 1e9);
            plat_report_say(g_ctx->rep,
                "  socket %d ceilings: M(box %d) %.2f  D(box %d) %.2f GB/s  "
                "-> common ladder from %.2f GB/s\n",
                s, g_box_m, g_ceiling_bps[s][0] / 1e9, g_box_d,
                g_ceiling_bps[s][1] / 1e9,
                (g_ceiling_bps[s][0] < g_ceiling_bps[s][1] ? g_ceiling_bps[s][0]
                                                          : g_ceiling_bps[s][1]) / 1e9);
        }
        if (rc) { for (int s = 0; s < DB_NSOCK; s++) { gd_pmon_close(g_pmon[s]); g_pmon[s] = NULL; } break; }

        /* Phase 2. rep is OUTERMOST: a whole matrix is swept, then the next
         * repetition starts, so a slow drift shows up between reps instead of
         * hiding inside one arm. */
        plat_report_say(g_ctx->rep, "== phase 2: the ladder (%s) ==\n",
                        gd_pass_name(pass));
        for (int rep = 0; rep < (int)g_reps && rc == 0; rep++) {
            int order[DB_PATH_N * DB_IMC_REL_N * 16];
            int n = db_order_shuffle(npath, nrel, nrate, rep, (uint64_t)g_seed,
                                     order, (int)(sizeof(order) / sizeof(order[0])));
            if (n < 0) { rc = 1; break; }
            for (int k = 0; k < n; k++) {
                const int pi2 = order[k] / (nrel * nrate);
                const int ri  = (order[k] / nrate) % nrel;
                const int ti  = order[k] % nrate;
                const db_path_t    path = paths[pi2];
                const db_imc_rel_t rel  = rels[ri];
                const int s = db_path_home_socket(path);

                double tgt = 0.0;
                if (rates[ti] != DB_RUNG_PARKED && rates[ti] != DB_RUNG_UNPACED) {
                    int li = -1;
                    for (int j = 0; j < DB_NRUNG; j++)
                        if (DB_RUNGS[j] == rates[ti]) { li = j; break; }
                    tgt = (li >= 0) ? g_ladder_bps[s][li]
                        : rates[ti] * (g_ceiling_bps[s][0] < g_ceiling_bps[s][1]
                                       ? g_ceiling_bps[s][0] : g_ceiling_bps[s][1]);
                    tgt *= g_ceil_derate;
                }
                db_cell_t c = {
                    .path = path, .rel = rel, .sock = s, .other = 1 - s,
                    .bk = db_press_bucket(rel),
                    .box = (rel == DB_IMC_SAME) ? g_box_m : g_box_d,
                    .pass = pass, .target_frac = rates[ti], .target_bps = tgt,
                    .rate_idx = ti, .rep = rep, .order_idx = k, .phase = "ladder"
                };
                if (run_cell(&c, NULL) != 0) rc = 1;
            }
        }

        for (int s = 0; s < DB_NSOCK; s++) {
            if (g_pmon[s]) { gd_pmon_close(g_pmon[s]); g_pmon[s] = NULL; }
        }
    }

out_press:
    for (int s = 0; s < DB_NSOCK; s++) if (g_press[s]) gd_press_quit(g_press[s]);
    if (g_dev_on) db_dev_close(&g_dev);
out_pool:
    /* AT THE END, after the last take: a ring only wraps once cells have taken
     * from it, so sampling these next to the pool build always writes false. */
    for (int s = 0; s < DB_NSOCK; s++) {
        if (!g_pool[s]) continue;
        char key[64];
        snprintf(key, sizeof(key), "pool_pa_recycled_s%d", s);
        plat_report_kv_bool(g_ctx->rep, key, db_pool_recycled(g_pool[s]));
        snprintf(key, sizeof(key), "pool_generation_s%d", s);
        plat_report_kv_int(g_ctx->rep, key, db_pool_generation(g_pool[s]));
        db_pool_free(g_pool[s]);
        g_pool[s] = NULL;
    }
out_cha:
    plat_cha_close(cha);
    plat_report_say(g_ctx->rep, "done: %ld cells, run gates 0x%03x\n",
                    g_cell_seq, g_run_gates);
    return exp_finish(g_ctx) ? 1 : rc;
}
