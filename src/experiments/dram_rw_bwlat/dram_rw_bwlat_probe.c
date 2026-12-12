/**
 * File: src/experiments/dram_rw_bwlat/dram_rw_bwlat_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md
 *   Execution plan: doc/specs/2026-08-31-dram-bwlat-path2-path4-plan.zh.md
 *
 *   COLD-READ LATENCY AGAINST VERIFIED DRAM READ **OR WRITE** BANDWIDTH, for
 *   the four requester paths, same vs different IMC. Two figures of four lines
 *   each (ds §3.1):
 *
 *       path2 (home S1): IntraC-same  IntraC-diff  InterD-same  InterD-diff
 *       path4 (home S0): InterC-same  InterC-diff  InterCD-same InterCD-diff
 *
 *   THIS IS dram_bwlat PLUS ONE AXIS, and it is built that way on purpose.
 *   db_pool (the uniform (CHA, IMC) arena), db_dev (the port-1 serialized
 *   RdCurr probe), db_plan (the vocabulary, the eleven gates, the 89-column
 *   row), gd_probe (the dependent chase), gd_pmon (the three-box shutter) and
 *   gd_map (the PA -> imc_box XOR model) are all LINKED from their own
 *   directories, not copied -- see module.mk. What is new here is the
 *   traffic_dir axis, the figure grouping, the direction-aware arithmetic and
 *   the two gates that guard it, plus the write half of the pressure pool.
 *
 *   ONLY TWO ACTORS (ds §3.2). A low-injection cold-read probe, and a
 *   home-local host pressure pool. No holder, no pin pool, no device pressure,
 *   no second TGEN port, no HDM row. Path2's pressure is S1 cores and Path4's
 *   is S0 cores, in every cell, and RW_G_TOPOLOGY judges that against the cpu
 *   list the run actually used rather than against the intent.
 *
 *   THE PROBE IS A COLD READ IN BOTH PANELS. `traffic_dir` names what the
 *   PRESSURE does. The write panel's y is still added cold-read latency: a
 *   host NT store's retirement is not a media-commit instant, and drawing it
 *   as a latency would invent a quantity (ds §10 blind spot 1).
 *
 *   THREE PLACES ARE DIRECTION-AWARE AND NO OTHERS (ds §5.3), because getting
 *   this wrong is silent: G_IMC_TARGET's share and the x axis follow the
 *   selected direction; G_PATH's probe_cas_per_op stays on CAS_RD because the
 *   probe is a read in both panels; G_IDLE's denominator follows the selected
 *   direction because the load a write cell is measuring is a write.
 */

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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
#include "../cha_imc_bottleneck/gd_probe.h"
#include "../home_interference/hi_chain.h"
#include "../imc_pa_mapping/ipm_topo.h"

#include "../dram_bwlat/db_dev.h"
#include "../dram_bwlat/db_plan.h"
#include "../dram_bwlat/db_pool.h"

#include "rw_plan.h"
#include "rw_pressure.h"
#include "rw_wprobe.h"

/* ---------------------------------------------------------------- options -- */

static const char *g_label        = "dram_rw_bwlat";
static const char *g_map_in       = "log/addr_map/nail_mnode3_final_20260822_034525/addr_map.txt";
static const char *g_mapping_json = "log/imc_pa_mapping/20260901_040113/mapping.json";
static const char *g_reach_csv    = "log/imc_pa_mapping/20260901_040113/reachability.csv";
static const char *g_imc_terms    = GD_MAP_TERMS_DS;
static const char *g_figs_s       = "path2,path4";
/* TWO DIRECTION AXES, TWO FLAGS. rev 1's `--traffic-dirs` is gone rather than
 * aliased: it meant "the pressure's direction" and it would now be a coin flip
 * which of the two a reader thought it set. A script that passes it gets a
 * hard "unknown option" instead of a silently halved matrix. */
static const char *g_pdirs_s      = "read,write";   /* --probe-dirs           */
static const char *g_sdirs_s      = "read,write";   /* --pressure-dirs        */
static const char *g_passes_s     = "base";
static const char *g_deep_rungs_s = "parked,0.50,0.85";
static const char *g_opcode_obs_s = NULL;
static const char *g_paths_s      = "IntraC,InterC,InterD,InterCD";
static const char *g_rels_s       = "same,diff";
static const char *g_rates_s      = "parked,0.10,0.25,0.50,0.70,0.85,0.95";
static const char *g_press_s0_s   = "12-27";
static const char *g_press_s1_s   = "44-59";
static const char *g_cha_set_s    = NULL;
static const char *g_ceiling_s    = NULL;
static const char *g_page_s       = "1G";
static const char *g_bdf          = "0000:bd:00.1";

static int  g_probe_cpu   = 36;
static int  g_wprobe_resident_k = 32;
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
/* THE HOST WRITE SLICE IS SMALL ON PURPOSE, and frozen per campaign. Every one
 * of these lines has to still hold its dirty private copy when the timed
 * CLFLUSH reaches it; the longer the slice, the more of it the pressure's
 * LLC/SF churn back-invalidates first, and a flush of an already-evicted line
 * measures nothing. Phase 0 picks the value and the manifest records it
 * (ds §2.2.3). */
static long long g_wprobe_lines = 256;
static long long g_reps       = 3;
static long long g_calib_reps = 3;
static long long g_shadow_min = 24;
static long long g_shadow_agree = 16;
static long long g_cha_check  = 8;
static long long g_hammer_k   = 4000;
static long long g_class_ops  = 250000;
static long long g_probe_per_cha = 0;
static long long g_press_group = 32;
static long long g_seed       = 0x5eed0901;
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
static double g_wprobe_resident_ns = 40.0;
static int g_freq_pin = 0;   /* --no-freq-pin; inverted after parse */
static int g_no_calib = 0;
static int g_selftest = 0;

static const plat_opt_t OPTS[] = {
    { "label",        PLAT_OPT_STR, &g_label,        "run label" },
    { "map-in",       PLAT_OPT_STR, &g_map_in,       "archived PA->CHA table" },
    { "mapping-json", PLAT_OPT_STR, &g_mapping_json, "imc_pa_mapping manifest" },
    { "reach-csv",    PLAT_OPT_STR, &g_reach_csv,    "imc_pa_mapping reachability" },
    { "imc-terms",    PLAT_OPT_STR, &g_imc_terms,    "PA->imc_box XOR terms" },
    { "figures",      PLAT_OPT_STR, &g_figs_s,       "path2,path4" },
    { "probe-dirs",   PLAT_OPT_STR, &g_pdirs_s,      "read,write -- the TIMED access" },
    { "pressure-dirs",PLAT_OPT_STR, &g_sdirs_s,      "read,write -- the BACKGROUND traffic" },
    { "passes",       PLAT_OPT_STR, &g_passes_s,     "base,queue_read,queue_write,deep" },
    { "deep-rungs",   PLAT_OPT_STR, &g_deep_rungs_s, "rungs the deep pass runs on" },
    { "opcode-observed", PLAT_OPT_STR, &g_opcode_obs_s,
      "hostread=..,hostwrite=..,devread=..,devwrite=.. from the Phase-0 capture" },
    { "probe-paths",  PLAT_OPT_STR, &g_paths_s,      "IntraC,InterC,InterD,InterCD" },
    { "imc-rels",     PLAT_OPT_STR, &g_rels_s,       "same,diff" },
    { "rates",        PLAT_OPT_STR, &g_rates_s,      "parked,unpaced or fractions" },
    { "press-cpus-s0",PLAT_OPT_STR, &g_press_s0_s,   "socket-0 pressure cpus" },
    { "press-cpus-s1",PLAT_OPT_STR, &g_press_s1_s,   "socket-1 pressure cpus" },
    { "cha-set",      PLAT_OPT_STR, &g_cha_set_s,    "narrow the common set C" },
    { "ceiling-gbps", PLAT_OPT_STR, &g_ceiling_s,    "s1read_m=..,s1read_d=..,... skips calibration" },
    { "pool-page",    PLAT_OPT_STR, &g_page_s,       "1G | 2M" },
    { "bdf",          PLAT_OPT_STR, &g_bdf,          "CXL device BDF" },

    { "probe-cpu",    PLAT_OPT_INT, &g_probe_cpu,    "host probe cpu" },
    { "class-cpu-s0", PLAT_OPT_INT, &g_class_cpu0,   "socket-0 classifier cpu" },
    { "class-cpu-s1", PLAT_OPT_INT, &g_class_cpu1,   "socket-1 classifier cpu" },
    { "imc-box-m",    PLAT_OPT_INT, &g_box_m,        "the probe's controller" },
    { "imc-box-d",    PLAT_OPT_INT, &g_box_d,        "alternate controller (-1 = auto)" },
    { "max-cha",      PLAT_OPT_INT, &g_max_c,        "cap |C| (0 = all)" },
    { "wprobe-resident-k", PLAT_OPT_INT, &g_wprobe_resident_k,
      "lines sampled for the host write probe's dirty-state check" },

    { "arena-mib",    PLAT_OPT_U64, &g_arena_mib,    "pool arena per socket, MiB" },
    { "samples",      PLAT_OPT_U64, &g_samples,      "host probe samples per window" },
    { "hops",         PLAT_OPT_U64, &g_hops,         "dependent loads per sample" },
    { "chain-block",  PLAT_OPT_U64, &g_block,        "chain block size, entries" },
    { "dev-samples",  PLAT_OPT_U64, &g_dev_samples,  "device probe ops per window" },
    { "wprobe-lines", PLAT_OPT_U64, &g_wprobe_lines,
      "host write probe lines per window (small: they must stay dirty)" },
    { "reps",         PLAT_OPT_U64, &g_reps,         "formal repetitions" },
    { "calib-reps",   PLAT_OPT_U64, &g_calib_reps,   "ceiling repetitions" },
    { "shadow-min",   PLAT_OPT_U64, &g_shadow_min,   "shadow lines attempted per window" },
    { "shadow-agree", PLAT_OPT_U64, &g_shadow_agree, "shadow lines that must agree" },
    { "cha-check",    PLAT_OPT_U64, &g_cha_check,    "map cross-checks per window" },
    { "hammer-k",     PLAT_OPT_U64, &g_hammer_k,     "iterations per CHA hammer" },
    { "class-ops",    PLAT_OPT_U64, &g_class_ops,    "classifier ops per WORK window" },
    { "probe-per-cha",PLAT_OPT_U64, &g_probe_per_cha,"probe lines per CHA (0 = quota/8)" },
    { "press-group",  PLAT_OPT_U64, &g_press_group,  "lines per pacing token" },
    { "seed",         PLAT_OPT_U64, &g_seed,         "permutation / order seed" },
    { "warmup-ms",    PLAT_OPT_U64, &g_warmup_ms,    "dirty-line drain after the pool build" },
    { "warmup-cells", PLAT_OPT_U64, &g_warmup_cells, "discarded (but recorded) parked cells" },
    { "dcoh-k",       PLAT_OPT_U64, &g_dcoh_k,       "device no-allocation oracle burst" },

    { "purity-min",   PLAT_OPT_DBL, &g_purity_min,   "classifier purity bar" },
    { "slow-margin",  PLAT_OPT_DBL, &g_slow_margin,  "host loaded/solo window stretch" },
    { "dev-margin",   PLAT_OPT_DBL, &g_dev_margin,   "device loaded/solo window stretch" },
    { "ceiling-derate",PLAT_OPT_DBL,&g_ceil_derate,  "scale every ladder target" },
    { "dcoh-ratio",   PLAT_OPT_DBL, &g_dcoh_ratio,   "device hit-oracle latency ratio" },
    { "wprobe-resident-ns", PLAT_OPT_DBL, &g_wprobe_resident_ns,
      "a load at or under this many ns counts as a private-cache hit" },
    { "unpaced-size-gbps", PLAT_OPT_DBL, &g_unpaced_size_gbps,
                                                     "rate used to size an unpaced take" },
    { "thr-dir",      PLAT_OPT_DBL, &g_thr_dir,      "G_PATH dir/op floor" },
    { "thr-hit",      PLAT_OPT_DBL, &g_thr_hit,      "G_PATH HitMe/op ceiling" },
    { "thr-imc",      PLAT_OPT_DBL, &g_thr_imc,      "G_IMC_TARGET share floor" },
    { "thr-uniform",  PLAT_OPT_DBL, &g_thr_uniform,  "G_CHA_UNIFORM max deviation" },
    { "thr-idle",     PLAT_OPT_DBL, &g_thr_idle,     "G_IDLE solo-drift fraction" },
    { "thr-solo-ns",  PLAT_OPT_DBL, &g_thr_solo_ns,  "G_SOLO_DRIFT absolute ns" },

    { "no-freq-pin",  PLAT_OPT_FLAG, &g_freq_pin,    "do not pin the probe core clock" },
    { "no-calib",     PLAT_OPT_FLAG, &g_no_calib,    "skip phase 1" },
    { "selftest",     PLAT_OPT_FLAG, &g_selftest,    "pure self-checks, no hardware" },
    { NULL, 0, NULL, NULL }
};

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
static int         g_cpu_sock[PLAT_CHA_MAX * 8];   /* cpu -> socket, from topo */
static int         g_ncpu;

/* [socket][traffic_dir][0 = M, 1 = D] */
static double      g_ceiling_bps[DB_NSOCK][RW_DIR_N][2];
static double      g_ladder_bps[DB_NSOCK][RW_DIR_N][DB_NRUNG];
static int         g_sock_used[DB_NSOCK];

static db_pool_t  *g_pool[DB_NSOCK];
static rw_press_t *g_press[DB_NSOCK];
static gd_pmon_t  *g_pmon[DB_NSOCK];
static db_dev_t    g_dev;
static int         g_dev_on;

/* THE OBSERVED OPCODE TABLE, indexed [probe_dir][is_device].
 *
 * Filled by Phase 0's capture (--opcode-observed, or the capture pass itself)
 * and by nothing else. NULL means "never captured", and G_PROBE_OPCODE FAILS
 * on NULL rather than passing: an opcode nobody watched go out on the wire may
 * not be named in a figure (ds §5.9). It is emphatically NOT initialised from
 * rw_probe_opcode() -- that would make the gate compare a string to itself and
 * always pass, which is the one way this check can be useless. */
static const char *g_opcode_obs[RW_DIR_N][2];

/* Long-form raw sinks (ds §7). Opened per run, NULL when there is no
 * --out-dir. */
static FILE *g_pmw_csv;      /* raw/pmon_windows.csv                          */
static FILE *g_pmn_csv;      /* raw/pmon_net.csv                              */
static FILE *g_upi_csv;      /* raw/upi_boxes.csv                             */
static FILE *g_bst_csv;      /* raw/device_bstat.csv                          */
static FILE *g_smp_csv;      /* raw/probe_samples.csv                         */

static FILE       *g_vec_csv;
static FILE       *g_win_csv;
static FILE       *g_line_csv;
static FILE       *g_cha_csv;

static double g_ramp_floor_ns;
static long long g_pf_1a4;
static int    g_core_khz;

/* ---------------------------------------------------------------- helpers -- */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*
 * The addr_map digest that goes into mapping_epoch.
 *
 * THE BASIS IS DELIBERATELY NOT FNV-1a's. 1469598103934665603 is
 * 14695981039346656037 with a digit missing -- a typo that has been in
 * imc_pa_map_probe.c since the mapping artifact was first written, and is
 * copied verbatim in dram_bwlat_probe.c and cha_imc_bottleneck_probe.c. The
 * digest is only ever COMPARED against the string those programs wrote into
 * log/imc_pa_mapping/<run>/mapping.json, so "correct FNV" is the wrong
 * property: bit-identical to the producer is the only one that matters.
 * Fixing the constant here made this probe refuse every existing artifact with
 * "mapping epoch mismatch" on a machine whose map file had not changed.
 * (The pools' slice ids are a different hash and do use the real basis --
 * db_pool.c's FNV_BASIS.)
 */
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

/* One "key": "value" out of a flat JSON object. Enough for mapping_epoch. */
static int json_str(const char *path, const char *key, char *out, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char line[1024];
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    int got = -1;
    while (fgets(line, sizeof(line), f)) {
        char *k = strstr(line, pat);
        if (!k) continue;
        char *c = strchr(k + strlen(pat), ':');
        if (!c) continue;
        char *q1 = strchr(c, '"');
        if (!q1) continue;
        char *q2 = strchr(q1 + 1, '"');
        if (!q2) continue;
        size_t len = (size_t)(q2 - q1 - 1);
        if (len >= n) len = n - 1;
        memcpy(out, q1 + 1, len);
        out[len] = 0;
        got = 0;
        break;
    }
    fclose(f);
    return got;
}

/* "12-27,40,42" -> a list of ints. Returns the count, or -1. */
static int parse_int_list(const char *s, int *out, int max)
{
    if (!s) return -1;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", s);
    int n = 0;
    char *save = NULL;
    for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        char *dash = strchr(t, '-');
        if (dash) {
            *dash = 0;
            const long a = strtol(t, NULL, 10), b = strtol(dash + 1, NULL, 10);
            if (b < a) return -1;
            for (long v = a; v <= b && n < max; v++) out[n++] = (int)v;
        } else {
            if (n >= max) return -1;
            out[n++] = (int)strtol(t, NULL, 10);
        }
    }
    return n ? n : -1;
}

/* The reachability table is parsed by db_plan.c's db_read_reach(). This file
 * used to carry its own five-column scanf, which read `imc_id` where it
 * meant `verified_count`, dropped every imc_box 0 row and left the common
 * CHA set empty on a machine where CHA 0-15 reach exactly {0, 2}. */

static plat_page_t page_of(const char *s)
{
    if (!s) return PLAT_PAGE_1G;
    if (!strcasecmp(s, "1g") || !strcasecmp(s, "1G")) return PLAT_PAGE_1G;
    if (!strcasecmp(s, "2m") || !strcasecmp(s, "2M")) return PLAT_PAGE_2M;
    return PLAT_PAGE_4K;
}

/* --ceiling-gbps s1read_m=24.1,s1read_d=23.8,s1write_m=..,s0read_m=..,... */
static int parse_ceilings(const char *s, double out[DB_NSOCK][RW_DIR_N][2])
{
    if (!s || !*s) return 0;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", s);
    char *save = NULL;
    for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) return -1;
        *eq = 0;
        const double v = strtod(eq + 1, NULL);
        if (!(v > 0.0)) return -1;
        int sock = -1, di = -1, bi = -1;
        if (t[0] != 's') return -1;
        if (t[1] == '0') sock = 0;
        else if (t[1] == '1') sock = 1;
        else return -1;
        if (!strncmp(t + 2, "read_", 5))       { di = RW_DIR_READ;  t += 7; }
        else if (!strncmp(t + 2, "write_", 6)) { di = RW_DIR_WRITE; t += 8; }
        else return -1;
        if (*t == 'm') bi = 0;
        else if (*t == 'd') bi = 1;
        else return -1;
        out[sock][di][bi] = v * 1e9;
    }
    return 0;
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

/* --------------------------------------------------------------- selftest -- */

static int fails;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("  FAIL %s:%d  ", __func__, __LINE__);                      \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

static int selftest(void)
{
    fails = 0;
    printf("dram_rw_bwlat_probe --selftest\n");

    /* The two axes this experiment adds. */
    {
        rw_dir_t d;
        CHECK(rw_dir_parse("read", &d) == 0 && d == RW_DIR_READ, "read parses");
        CHECK(rw_dir_parse("WRITE", &d) == 0 && d == RW_DIR_WRITE, "write parses");
        CHECK(rw_dir_parse("nt_store", &d) != 0, "an opcode is not a direction");
        CHECK(!strcmp(rw_press_opcode(RW_DIR_WRITE), "nt_store"), "write opcode");
        CHECK(!strcmp(rw_x_witness(RW_DIR_WRITE), "imc_cas_wr"), "write x witness");
        CHECK(!strcmp(rw_x_witness(RW_DIR_READ), "imc_cas_rd"), "read x witness");
        CHECK(!strcmp(rw_cha_witness(RW_DIR_READ), "measured"), "read CHA witness");
        CHECK(!strcmp(rw_cha_witness(RW_DIR_WRITE), "planned"), "write CHA witness");

        rw_fig_t f;
        CHECK(rw_fig_parse("path2", &f) == 0 && f == RW_FIG_PATH2, "path2 parses");
        CHECK(rw_fig_parse("path3", &f) != 0, "there is no path3");
        CHECK(rw_fig_home_socket(RW_FIG_PATH2) == 1, "path2 homes on S1");
        CHECK(rw_fig_home_socket(RW_FIG_PATH4) == 0, "path4 homes on S0");
    }

    /* Four lines per figure, and the figure is the home socket. */
    {
        db_path_t p[RW_PATHS_PER_FIG];
        CHECK(rw_fig_paths(RW_FIG_PATH2, p, RW_PATHS_PER_FIG) == RW_PATHS_PER_FIG,
              "path2 has %d paths", RW_PATHS_PER_FIG);
        CHECK(p[0] == DB_PATH_INTRAC && p[1] == DB_PATH_INTERD, "path2 = IntraC,InterD");
        CHECK(rw_fig_paths(RW_FIG_PATH4, p, RW_PATHS_PER_FIG) == RW_PATHS_PER_FIG,
              "path4 has %d paths", RW_PATHS_PER_FIG);
        CHECK(p[0] == DB_PATH_INTERC && p[1] == DB_PATH_INTERCD, "path4 = InterC,InterCD");
        CHECK(RW_LINES_PER_FIG == 4, "a figure has exactly four lines");

        for (int i = 0; i < DB_PATH_N; i++) {
            const db_path_t q = (db_path_t)i;
            const rw_fig_t fg = rw_fig_of_path(q);
            CHECK(fg == RW_FIG_PATH2 || fg == RW_FIG_PATH4, "%s has no figure",
                  db_path_name(q));
            CHECK(rw_fig_home_socket(fg) == db_path_home_socket(q),
                  "%s figure/home socket disagree", db_path_name(q));
            int n = 0;
            for (int g = 0; g < RW_FIG_N; g++) if (rw_path_in_fig((rw_fig_t)g, q)) n++;
            CHECK(n == 1, "%s appears in %d figures, want 1", db_path_name(q), n);
        }
        CHECK(!rw_path_in_fig(RW_FIG_PATH4, DB_PATH_INTRAC), "IntraC leaked into path4");
        /* The probe requester never moves between the figures: only the memory
         * side does (ds §3.1). */
        for (int i = 0; i < DB_PATH_N; i++)
            CHECK(db_path_requester_socket((db_path_t)i) == 1,
                  "%s requester moved off S1", db_path_name((db_path_t)i));
    }

    /* Line and cell identity. */
    {
        char b[64];
        CHECK(!strcmp(rw_line_id(DB_PATH_INTRAC, DB_IMC_SAME, b, sizeof b), "IntraC-same"),
              "line id was %s", b);
        CHECK(!strcmp(rw_line_id(DB_PATH_INTERCD, DB_IMC_DIFF, b, sizeof b), "InterCD-diff"),
              "line id was %s", b);
        char c[192];
        rw_cell_id(RW_FIG_PATH4, RW_DIR_WRITE, RW_DIR_READ, DB_PATH_INTERCD,
                   DB_IMC_DIFF, "0.70", 2, c, sizeof c);
        CHECK(!strcmp(c, "path4.probe_write.pressure_read.InterCD.diff.0.70.r2"),
              "cell id was %s", c);
        /* THE TWO AXES ARE NOT INTERCHANGEABLE, and the id has to show it. */
        char c2[192];
        rw_cell_id(RW_FIG_PATH4, RW_DIR_READ, RW_DIR_WRITE, DB_PATH_INTERCD,
                   DB_IMC_DIFF, "0.70", 2, c2, sizeof c2);
        CHECK(strcmp(c, c2) != 0, "swapping probe_dir and pressure_dir gave one id");

        char pn[96];
        CHECK(!strcmp(rw_panel_id(RW_FIG_PATH2, RW_DIR_WRITE, RW_DIR_READ,
                                  pn, sizeof pn),
                      "path2_probe_write_pressure_read"), "panel id was %s", pn);
        /* Exactly eight panels, all distinct. */
        {
            char seen[RW_PANEL_N][96];
            int k = 0;
            for (int f = 0; f < RW_FIG_N; f++)
                for (int pd = 0; pd < RW_DIR_N; pd++)
                    for (int sd = 0; sd < RW_DIR_N; sd++)
                        rw_panel_id((rw_fig_t)f, (rw_dir_t)pd, (rw_dir_t)sd,
                                    seen[k++], 96);
            CHECK(k == RW_PANEL_N && k == 8, "built %d panels", k);
            for (int i = 0; i < k; i++)
                for (int j = i + 1; j < k; j++)
                    CHECK(strcmp(seen[i], seen[j]) != 0,
                          "panels %d and %d share a name", i, j);
        }
    }

    /* The four probes, and the one name that must never appear. */
    {
        CHECK(!strcmp(rw_probe_opcode(RW_DIR_READ,  DB_PATH_INTRAC), "load"), "host read opcode");
        CHECK(!strcmp(rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC), "clflush_writeback"), "host write opcode");
        CHECK(!strcmp(rw_probe_opcode(RW_DIR_READ,  DB_PATH_INTERD), "RdCurr"), "dev read opcode");
        CHECK(!strcmp(rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTERD), "WOWrInvF"), "dev write opcode");
        CHECK(!strcmp(rw_probe_completion(RW_DIR_WRITE, DB_PATH_INTERD), "wowrinvf_barrier"), "dev write completion");
        CHECK(!strcmp(rw_probe_completion(RW_DIR_WRITE, DB_PATH_INTRAC), "clflush_mfence"), "host write completion");
        CHECK(!strcmp(rw_probe_seed_state(RW_DIR_WRITE, DB_PATH_INTRAC), "dirty_private"), "host write seed state");
        CHECK(!strcmp(rw_probe_seed_state(RW_DIR_WRITE, DB_PATH_INTERD), "cold"), "dev write seed state");
        /* `WrCur` IS A CXL 3.0 OPCODE AND THIS IS A CXL 1.1/2.0 IP. It cannot
         * appear on the wire, so it must not appear in any string this
         * experiment can emit -- see rw_plan.h. */
        for (int d = 0; d < RW_DIR_N; d++)
            for (int i = 0; i < DB_PATH_N; i++) {
                CHECK(strstr(rw_probe_opcode((rw_dir_t)d, (db_path_t)i), "WrCur") == NULL,
                      "rw_probe_opcode named WrCur");
                CHECK(strstr(rw_probe_completion((rw_dir_t)d, (db_path_t)i), "WrCur") == NULL,
                      "rw_probe_completion named WrCur");
            }
        CHECK(strstr(RW_CSV_HEADER, "WrCur") == NULL, "the header names WrCur");
        CHECK(strstr(RW_CSV_HEADER, "traffic_dir") == NULL,
              "the header still carries the ambiguous rev-1 column name");
        CHECK(!strcmp(rw_pass_name(GD_PASS_QUEUE), "queue_read"),
              "this experiment's read-side pass must say which queue");
        CHECK(!strcmp(rw_pass_name(GD_PASS_QUEUE_WR), "queue_write"), "queue_write");
        CHECK(!strcmp(rw_pass_name(GD_PASS_DEEP), "deep"), "deep");
    }

    /* The order shuffle is a permutation over all four axes, and decodes. */
    {
        enum { NPD = 2, NSD = 2, NP = 2, NR = 2, NT = 7 };
        enum { NTOT = NPD * NSD * NP * NR * NT };
        int o[NTOT];
        const int n = rw_order_shuffle(NPD, NSD, NP, NR, NT, 0, 0x1234, o,
                                       (int)(sizeof o / sizeof o[0]));
        CHECK(n == NTOT, "shuffle wrote %d", n);
        int seen[NTOT];
        memset(seen, 0, sizeof(seen));
        for (int i = 0; i < n; i++) {
            CHECK(o[i] >= 0 && o[i] < n, "code %d out of range", o[i]);
            if (o[i] >= 0 && o[i] < n) seen[o[i]]++;
        }
        for (int i = 0; i < n; i++) CHECK(seen[i] == 1, "code %d seen %d times", i, seen[i]);
        int pd = -1, sd = -1, p = -1, r = -1, t = -1;
        rw_order_decode(((((1 * NSD + 0) * NP + 1) * NR + 0) * NT) + 5,
                        NSD, NP, NR, NT, &pd, &sd, &p, &r, &t);
        CHECK(pd == 1 && sd == 0 && p == 1 && r == 0 && t == 5,
              "decode gave %d %d %d %d %d", pd, sd, p, r, t);
        /* Round-trip every code, so a mis-ordered divisor cannot pass by
         * getting one hand-picked case right. */
        for (int code = 0; code < NTOT; code++) {
            int a = -1, b2 = -1, cc = -1, d2 = -1, e = -1;
            rw_order_decode(code, NSD, NP, NR, NT, &a, &b2, &cc, &d2, &e);
            const int back = ((((a * NSD + b2) * NP + cc) * NR + d2) * NT) + e;
            CHECK(back == code, "decode(%d) did not round-trip (%d)", code, back);
        }
        int o2[NTOT];
        rw_order_shuffle(NPD, NSD, NP, NR, NT, 1, 0x1234, o2, n);
        int same = 1;
        for (int i = 0; i < n; i++) if (o[i] != o2[i]) { same = 0; break; }
        CHECK(!same, "two reps drew the same order");
        CHECK(rw_order_shuffle(NPD, NSD, NP, NR, NT, 0, 1, o, 3) < 0,
              "a short buffer is refused");
    }

    /* The gates this experiment adds. Every fixture ds §5.10 lists. */
    {
        rw_meas_t m;
        memset(&m, 0, sizeof(m));
        m.fig = RW_FIG_PATH2; m.path = DB_PATH_INTRAC;
        m.pressure_socket = 1; m.probe_cpu_in_press = 0;
        m.pressure_dir = RW_DIR_READ; m.probe_dir = RW_DIR_READ;
        m.net_cas_sel = 1e6; m.net_cas_opp = 1e4;
        m.net_cas_sel_raw = 1.01e6; m.probe_own_cas_sel = 1e4;
        m.x_from_sel = 1; m.x_probe_subtracted = 1;
        m.parked = 0; m.witness_pass = 1;
        m.ran_completion   = rw_probe_completion(RW_DIR_READ, DB_PATH_INTRAC);
        m.opcode_requested = rw_probe_opcode(RW_DIR_READ, DB_PATH_INTRAC);
        m.opcode_observed  = rw_probe_opcode(RW_DIR_READ, DB_PATH_INTRAC);
        m.probe_cas_rd_per_op = 1.02; m.probe_cas_wr_per_op = 0.01;
        m.probe_media_blind = 0;
        m.state_ok = m.data_ok = m.complete_ok = 1;
        m.pmon_unavail = 0;
        CHECK(rw_extra_gates(&m) == 0, "a clean cell is 0x%x", rw_extra_gates(&m));

        rw_meas_t b = m; b.pressure_socket = 0;
        CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "S0 pressure on a path2 cell passed");
        b = m; b.path = DB_PATH_INTERC;
        CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "InterC in path2 passed");
        b = m; b.probe_cpu_in_press = 1;
        CHECK(rw_extra_gates(&b) & RW_G_TOPOLOGY, "the probe core was also a worker");
        b = m; b.x_from_sel = 0;
        CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR, "x came from the wrong counter");
        b = m; b.net_cas_sel = 0.0;
        CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR, "a loaded cell with no media passed");

        /* ds §5.5: x must have the probe's own CAS taken out whenever the two
         * directions coincide. Both failure shapes: the flag never set, and a
         * subtraction that ran but changed nothing. */
        b = m; b.x_probe_subtracted = 0;
        CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR,
              "x kept the probe's own CAS on a same-direction cell");
        b = m; b.net_cas_sel_raw = b.net_cas_sel; b.probe_own_cas_sel = 1e4;
        CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR,
              "a subtraction that changed nothing was admitted");
        /* On a CROSS-direction cell the probe writes to the other counter, so
         * there is nothing to take out and the flag is not demanded. */
        b = m; b.probe_dir = RW_DIR_WRITE; b.x_probe_subtracted = 0;
        b.ran_completion   = rw_probe_completion(RW_DIR_WRITE, DB_PATH_INTRAC);
        b.opcode_requested = rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC);
        b.opcode_observed  = b.opcode_requested;
        b.probe_cas_rd_per_op = 0.01; b.probe_cas_wr_per_op = 1.02;
        CHECK(!(rw_extra_gates(&b) & RW_G_MEDIA_DIR),
              "a cross-direction cell was asked to subtract");

        /* The one that stops a write panel from being drawn out of reads. */
        b = m; b.pressure_dir = RW_DIR_WRITE; b.net_cas_sel = 1e6; b.net_cas_opp = 1e4;
        b.net_cas_sel_raw = 1.01e6;
        CHECK(rw_extra_gates(&b) == 0, "a real write-pressure cell was rejected");
        b.net_cas_sel = 1e4; b.net_cas_opp = 1e6;
        CHECK(rw_extra_gates(&b) & RW_G_MEDIA_DIR,
              "a write cell carrying mostly READ CAS was admitted");
        b.net_cas_sel = 0.0; b.parked = 1;
        CHECK(!(rw_extra_gates(&b) & RW_G_MEDIA_DIR), "a parked cell owes no media");

        /* --- the seven probe gates ---------------------------------------- */
        b = m; b.ran_completion = "dependent_load"; b.probe_dir = RW_DIR_WRITE;
        b.opcode_requested = rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC);
        b.opcode_observed  = b.opcode_requested;
        b.probe_cas_rd_per_op = 0.01; b.probe_cas_wr_per_op = 1.02;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_DIR,
              "a write cell that ran the READ branch was admitted");
        b = m; b.ran_completion = NULL;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_DIR, "no completion string is a failure");

        b = m; b.opcode_observed = NULL;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_OPCODE,
              "an opcode nobody captured must not be named");
        b = m; b.opcode_observed = "RdShared";
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_OPCODE, "requested != observed passed");
        b = m; b.opcode_observed = "WrCur"; b.opcode_requested = "WrCur";
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_OPCODE,
              "WrCur is unreachable on this IP and must never be admitted");

        b = m; b.probe_cas_rd_per_op = 0.02;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_MEDIA, "a read probe owing no read CAS passed");
        b = m; b.probe_dir = RW_DIR_WRITE;
        b.ran_completion   = rw_probe_completion(RW_DIR_WRITE, DB_PATH_INTRAC);
        b.opcode_requested = rw_probe_opcode(RW_DIR_WRITE, DB_PATH_INTRAC);
        b.opcode_observed  = b.opcode_requested;
        b.probe_cas_wr_per_op = 0.02; b.probe_cas_rd_per_op = 1.01;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_MEDIA,
              "a write probe that only READ was admitted");
        /* A device row is not judged on per-op ratios at all (ds §5.7). */
        b = m; b.path = DB_PATH_INTERD; b.fig = RW_FIG_PATH2;
        b.ran_completion   = rw_probe_completion(RW_DIR_READ, DB_PATH_INTERD);
        b.opcode_requested = rw_probe_opcode(RW_DIR_READ, DB_PATH_INTERD);
        b.opcode_observed  = b.opcode_requested;
        b.probe_cas_rd_per_op = -0.3; b.probe_cas_wr_per_op = -0.2;
        CHECK(!(rw_extra_gates(&b) & RW_G_PROBE_MEDIA),
              "a device row must not be judged on a per-op CAS ratio");
        /* Nor is a blind host row. */
        b = m; b.probe_media_blind = 1; b.probe_cas_rd_per_op = 0.0;
        CHECK(!(rw_extra_gates(&b) & RW_G_PROBE_MEDIA), "a blind row must not be judged");

        b = m; b.state_ok = 0;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_STATE, "no dirty-state evidence passed");
        b = m; b.data_ok = 0;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_DATA, "a bad payload readback passed");
        b = m; b.complete_ok = 0;
        CHECK(rw_extra_gates(&b) & RW_G_PROBE_COMPLETE, "a failed completion passed");
        b = m; b.pmon_unavail = 3;
        CHECK(rw_extra_gates(&b) & RW_G_PMON_AVAIL, "a dead counter passed");
        /* AND IT MUST NOT KILL THE CURVE. */
        CHECK((rw_extra_gates(&b) & RW_G_CURVE) == 0,
              "a dead queue counter rejected the latency point too");

        CHECK(rw_extra_gates(NULL) == (RW_G_C_SIDE & ~DB_G_ALL),
              "a NULL measurement must fail every gate this function owns");
    }

    /* Gate names, and that the two new bits sit outside db_plan's range. */
    {
        CHECK((RW_G_TOPOLOGY & DB_G_ALL) == 0, "G_TOPOLOGY collides with db_plan");
        CHECK((RW_G_MEDIA_DIR & DB_G_ALL) == 0, "G_MEDIA_DIR collides with db_plan");
        /* Every rw bit is outside db_plan's range and no two share a value. */
        {
            const unsigned bits[] = {
                RW_G_TOPOLOGY, RW_G_MEDIA_DIR, RW_G_PROBE_DIR, RW_G_PROBE_OPCODE,
                RW_G_PROBE_MEDIA, RW_G_PROBE_STATE, RW_G_PROBE_DATA,
                RW_G_PROBE_COMPLETE, RW_G_PMON_AVAIL, RW_G_QUEUE_CLASS,
                RW_G_PMON_PASS_MATCH };
            const int nb = (int)(sizeof bits / sizeof bits[0]);
            unsigned acc = 0;
            for (int i = 0; i < nb; i++) {
                CHECK((bits[i] & DB_G_ALL) == 0, "bit 0x%x collides with db_plan", bits[i]);
                CHECK((bits[i] & acc) == 0, "bit 0x%x is a duplicate", bits[i]);
                CHECK((bits[i] & (bits[i] - 1)) == 0, "0x%x is not one bit", bits[i]);
                acc |= bits[i];
            }
            CHECK(RW_G_ALL == (DB_G_ALL | acc), "G_ALL is not the union");
            /* The reducer-only bits must not be reachable from the C side.
             * db_plan's two are checked in tests/unit/rw_plan_test.c, which is
             * where they belong: naming them HERE would trip the source scan
             * in tests/unit/test_dram_rw_bwlat_csv_schema.py, whose whole job
             * is to prove this file never touches them. */
            CHECK((RW_G_C_SIDE & RW_G_QUEUE_CLASS) == 0, "C side can set G_QUEUE_CLASS");
            CHECK((RW_G_C_SIDE & RW_G_PMON_PASS_MATCH) == 0, "C side can set PASS_MATCH");
            CHECK((RW_G_CURVE & RW_G_PMON_AVAIL) == 0,
                  "a dead queue counter must not gate the curve");
        }
        char b[256];
        CHECK(!strcmp(rw_gate_names(DB_G_PATH | RW_G_MEDIA_DIR, b, sizeof b),
                      "G_PATH|G_MEDIA_DIR"), "names read %s", b);
        CHECK(!strcmp(rw_gate_names(0, b, sizeof b), ""), "no bits, no names");
        CHECK(!strcmp(rw_reject_reason(RW_G_TOPOLOGY | RW_G_MEDIA_DIR), "G_TOPOLOGY"),
              "reject_reason takes the first bit");
        CHECK(!strcmp(rw_reject_reason(0), ""), "a clean cell has no reason");
        unsigned seen = 0;
        for (unsigned bit = 1; bit && bit <= RW_G_ALL; bit <<= 1) {
            if (!(RW_G_ALL & bit)) continue;
            CHECK(strcmp(rw_gate_name(bit), "?") != 0, "bit 0x%x has no name", bit);
            seen |= bit;
        }
        CHECK(seen == RW_G_ALL, "the named bits 0x%x do not cover G_ALL 0x%x",
              seen, RW_G_ALL);
    }

    /* The frozen schema. */
    {
        CHECK(rw_csv_count_fields(RW_CSV_HEADER) == RW_CSV_NCOL,
              "header has %d fields, expected %d",
              rw_csv_count_fields(RW_CSV_HEADER), RW_CSV_NCOL);
        {
            static const char idblk[] =
                "experiment,rw_schema_version,panel,figure,probe_dir,"
                "pressure_dir,line_id,";
            CHECK(!strncmp(RW_CSV_HEADER, idblk, sizeof(idblk) - 1),
                  "the identity block must open the header");
        }
        const char *must[] = {
            "panel", "probe_dir", "pressure_dir",
            "probe_opcode_requested", "probe_opcode_observed",
            "probe_completion", "probe_seed_state",
            "probe_requester_kind", "pressure_requester_socket", "pressure_opcode",
            "x_witness", "cha_witness", "pressure_cha_planned",
            "opposite_gbps", "net_imc_cas_opp", "press_group",
            "press_starved", "press_wraps", "pressure_dram_gbps",
            "delta_latency_ns", "gate_mask", "admitted", "reject_reason",
            "net_imc_cas_sel_raw", "probe_own_cas_sel", "probe_own_cas_opp",
            "probe_state_ok", "probe_data_ok", "probe_complete_ok",
            "dev_bstat_aw_fire", "dev_barrier_bad",
            "curve_admitted", "pmon_admitted",
        };
        for (size_t i = 0; i < sizeof must / sizeof must[0]; i++)
            CHECK(strstr(RW_CSV_HEADER, must[i]) != NULL, "column %s is missing", must[i]);
        /* The withdrawn design's vocabulary must not reappear (ds §11), and
         * neither may rev 1's one ambiguous name. `WOWrInvF` is deliberately
         * NOT on this list any more: since 2026-09-01 it is the device write
         * probe's real, captured opcode (ds §2.1). `WrCur` stays, because this
         * CXL 1.1/2.0 IP cannot emit it at all. */
        const char *never[] = { "LH-HDM", "RH-HDM", "d_hdm_hb", "imc_placement",
                                "mixed", "soft_ops", "WrCur", "traffic_dir" };
        for (size_t i = 0; i < sizeof never / sizeof never[0]; i++)
            CHECK(strstr(RW_CSV_HEADER, never[i]) == NULL,
                  "the withdrawn design's %s is in the header", never[i]);

        rw_row_t r;
        rw_row_init(&r);
        CHECK(isnan(r.db.delta_latency_ns), "an unfilled double must be NaN");
        CHECK(isnan(r.opposite_gbps), "opposite_gbps starts NaN");
        char buf[8192];
        int need = rw_row_fmt(&r, buf, sizeof buf);
        CHECK(need > 0 && need < (int)sizeof buf, "an empty row fits (%d)", need);
        CHECK(rw_csv_count_fields(buf) == RW_CSV_NCOL,
              "an empty row has %d fields, expected %d",
              rw_csv_count_fields(buf), RW_CSV_NCOL);
        CHECK(strstr(buf, "nan") == NULL && strstr(buf, "NaN") == NULL,
              "a NaN leaked into the row as text");
        CHECK(strstr(buf, RW_EXPERIMENT_ID) == buf, "the row opens with the experiment id");

        r.fig = RW_FIG_PATH4;
        r.probe_dir = RW_DIR_WRITE; r.pressure_dir = RW_DIR_WRITE;
        r.db.path = DB_PATH_INTERCD; r.db.rel = DB_IMC_DIFF;
        r.db.pressure_dram_gbps = 12.25; r.db.delta_latency_ns = -0.5;
        r.opposite_gbps = 3.5; r.pressure_requester_socket = 0;
        r.press_group = 32;
        need = rw_row_fmt(&r, buf, sizeof buf);
        CHECK(need > 0 && need < (int)sizeof buf, "a populated row fits");
        CHECK(rw_csv_count_fields(buf) == RW_CSV_NCOL, "populated row width");
        CHECK(strstr(buf, "path4_probe_write_pressure_write,path4,write,write,"
                          "InterCD-diff,") != NULL,
              "identity block: %.100s", buf);
        CHECK(strstr(buf, "WOWrInvF") != NULL, "the device write opcode");
        CHECK(strstr(buf, "wowrinvf_barrier") != NULL, "the device write completion");
        CHECK(strstr(buf, "nt_store") != NULL, "the write pressure opcode");
        CHECK(strstr(buf, "imc_cas_wr") != NULL, "the write x witness");
        CHECK(strstr(buf, "planned") != NULL, "the write CHA witness");
        CHECK(strstr(buf, "12.25") != NULL && strstr(buf, "-0.5") != NULL, "values");
        CHECK(strstr(buf, "WrCur") == NULL, "a row named WrCur");
        CHECK(rw_row_fmt(&r, buf, 8) == need, "a short buffer still reports the need");

        /* THE TWO AXES MUST BE INDEPENDENT IN THE ROW, NOT ONLY IN THE STRUCT.
         * A write probe under READ pressure has to say `scatter_read` and
         * `imc_cas_rd` -- if the pressure columns followed probe_dir, all four
         * cross-direction panels would be mislabelled and nothing would
         * complain. */
        r.pressure_dir = RW_DIR_READ;
        need = rw_row_fmt(&r, buf, sizeof buf);
        CHECK(need > 0, "the cross-direction row fits");
        CHECK(strstr(buf, "path4_probe_write_pressure_read,") != NULL,
              "cross panel id: %.100s", buf);
        CHECK(strstr(buf, "scatter_read") != NULL,
              "the pressure opcode followed probe_dir instead of pressure_dir");
        CHECK(strstr(buf, "imc_cas_rd") != NULL,
              "the x witness followed probe_dir instead of pressure_dir");
        CHECK(strstr(buf, "measured") != NULL,
              "the CHA witness followed probe_dir instead of pressure_dir");
        CHECK(strstr(buf, "WOWrInvF") != NULL,
              "the probe opcode stopped following probe_dir");
    }

    /* The ladder is db_plan's, and both arms share it. */
    {
        double t1[DB_NRUNG], t2[DB_NRUNG];
        CHECK(db_ladder_targets(20e9, 40e9, t1) == 0, "ladder builds");
        CHECK(db_ladder_targets(40e9, 20e9, t2) == 0, "ladder builds either way");
        for (int i = 0; i < DB_NRUNG; i++)
            CHECK(t1[i] == t2[i], "rung %d differs: %.3g vs %.3g", i, t1[i], t2[i]);
        CHECK(t1[0] == 0.0, "rung 0 is parked");
        CHECK(fabs(t1[3] - 0.50 * 20e9) < 1.0, "the 0.50 rung is half the SMALLER ceiling");
    }

    printf(fails ? "selftest: %d FAILURE(S)\n" : "selftest: ok\n", fails);
    return fails ? 1 : 0;
}

/* --------------------------------------------------------------- one cell -- */

typedef struct {
    gd_win_t        w;
    gd_probe_res_t  p;          /* host READ path                             */
    rw_wprobe_res_t wp;         /* host WRITE path (CLFLUSH writeback)        */
    db_dev_res_t    d;          /* device paths, read and write               */
    uint64_t        press_lines, press_ns, press_wraps;
    int             press_starved, press_rc;
    double          probe_p50_ns, probe_p25_ns, probe_p75_ns;
    double          probe_p95_ns, probe_p99_ns;
    uint64_t        probe_ops;
    uint64_t        elapsed_ns;
    /* Which of the four probes actually ran, as the string the gate compares
     * against rw_probe_completion(cell). Filled by the branch that executed,
     * never by the plan -- that is the whole point of G_PROBE_DIR. */
    const char     *ran_completion;
    /* Write-probe evidence, collected around the window (never inside it). */
    int             state_ok;
    int             data_ok;
    int             complete_ok;
    long            resident_checked, resident_hits;
    long            verify_checked, verify_bad;
} rw_win_run_t;

typedef struct {
    rw_fig_t     fig;
    /* TWO DIRECTIONS, AND THEY ARE NOT INTERCHANGEABLE (ds §5.4). `pdir` is
     * the direction of the ONE access being timed; `sdir` is the direction of
     * the background media traffic that makes the x axis. rev 1 had a single
     * field called `dir`; it is deliberately not spelled that way any more, so
     * that every use site has to say which axis it means. */
    rw_dir_t     pdir;          /* probe_dir                                  */
    rw_dir_t     sdir;          /* pressure_dir                               */
    db_path_t    path;
    db_imc_rel_t rel;
    int          sock;         /* home socket == pressure socket             */
    int          other;        /* the socket whose pool runs ballast         */
    db_bucket_t  bk;
    int          box;          /* the arm's target box                       */
    gd_pass_t    pass;
    double       target_frac;
    double       target_bps;
    int          rate_idx;
    int          rep, order_idx;
    const char  *phase;
} rw_cell_t;

/*
 * ONE WINDOW. The ordering is dram_bwlat's, verbatim, and every step of it is
 * load-bearing:
 *   1. build the chain / the PA list and flush BOTH slices, with the shutter
 *      CLOSED, so neither the chain writes nor the flush storm are counted;
 *   2. arm both pressure pools (the home one READ / WRITE_NT or BALLAST, the
 *      other one always BALLAST, so the awake-core count never changes);
 *   3. snap + open the shutter;
 *   4. release the pressure, then run the probe;
 *   5. drop go and wait for the park -- NOTHING expensive may sit between the
 *      probe's end and the park, because the workers keep issuing until go
 *      drops and every microsecond of that lands in the window;
 *   6. close the shutter + snap.
 *
 * THE PRESSURE SLICE IS FLUSHED FOR THE WRITE ARM TOO, and that is not
 * symmetry for its own sake (ds §3.4): an NT store to a line that is dirty in
 * some cache does not bypass coherence, it forces a writeback -- READ traffic
 * inside a window whose entire x axis is a direction.
 */
static int run_window(const rw_cell_t *c, const gd_probe_cfg_t *pcfg,
                      const db_slice_t *probe_s, uint64_t *probe_pa,
                      const db_slice_t *press_per_worker,
                      const db_slice_t *press_whole,
                      rw_press_mode_t mode, double target_bps,
                      uint64_t pat_base, const char *label, rw_win_run_t *out)
{
    memset(out, 0, sizeof(*out));
    const int dev  = db_path_is_device(c->path);
    const int wr   = rw_probe_is_write(c->pdir);
    /* The three evidence bits START at 1 for the arms where the question does
     * not arise -- a read probe has no payload to verify and no dirty line to
     * survive -- and are cleared by the checks that DO run. That is the same
     * idiom db_gates() uses for dev_issued on a host row. */
    out->state_ok = out->data_ok = out->complete_ok = 1;

    volatile uint64_t *head = NULL;
    if (!dev && !wr) {
        head = gd_probe_build(pcfg, probe_s);
        if (!head) {
            fprintf(stderr, "%s: chain build refused (n=%ld block=%ld)\n",
                    label, probe_s->n, pcfg->block);
            return -1;
        }
    } else if (dev) {
        /* The device reads PAs, not VAs, and the list is rebuilt every window
         * because a take may have re-permuted the bucket. */
        for (long i = 0; i < probe_s->n; i++)
            probe_pa[i] = db_pool_pa_of(g_pool[c->sock], probe_s->lines[i]);
    }
    /* THE HOST WRITE PROBE BUILDS NO CHAIN. Its samples are independent
     * flushes, and a chain would overwrite offset 0 of every line with a
     * pointer -- destroying the payload the readback then has to verify. */

    db_pool_flush_slice(probe_s);
    if (mode != RW_PRESS_BALLAST && press_whole) db_pool_flush_slice(press_whole);

    if (rw_press_arm(g_press[c->sock], press_per_worker, mode, target_bps) != 0) {
        /* A REFUSED ARM DOES NOT NEUTRALISE THE POOL: every early return in
         * rw_press_arm() happens before a worker field is written, so the
         * workers still hold the PREVIOUS window's mode and lines. Re-arming
         * ballast here is what stops that from becoming a loaded window with
         * the wrong load in it. */
        fprintf(stderr, "%s: rw_press_arm(%s) refused on socket %d\n",
                label, rw_press_mode_name(mode), c->sock);
        (void)rw_press_arm(g_press[c->sock], NULL, RW_PRESS_BALLAST, 0.0);
        return -1;
    }
    if (g_press[c->other] &&
        rw_press_arm(g_press[c->other], NULL, RW_PRESS_BALLAST, 0.0) != 0) {
        fprintf(stderr, "%s: ballast arm refused on socket %d\n", label, c->other);
        return -1;
    }

    if (dev && db_dev_prepare(&g_dev, NULL, 0) != 0) {
        fprintf(stderr, "%s: the device would not come ready\n", label);
        return -1;
    }

    /* ---- the host write probe's SEED, with the shutter still CLOSED -------
     * ds §9 item 15: dirtying a line inside the window puts the seeding
     * stores' RFO traffic into an x axis whose entire meaning is a direction.
     * The ordering is a construction discipline; no gate can repair it after
     * the fact. The residency check goes here too, for the same reason. */
    rw_wprobe_cfg_t wcfg;
    if (!dev && wr) {
        rw_wprobe_cfg_default(&wcfg);
        wcfg.samples       = probe_s->n;
        wcfg.ramp_floor_ns = g_ramp_floor_ns;
        wcfg.resident_k    = (long)g_wprobe_resident_k;
        wcfg.resident_ns   = g_wprobe_resident_ns;
        if (rw_wprobe_seed(probe_s, pat_base) != 0) {
            fprintf(stderr, "%s: write-probe seed refused\n", label);
            return -1;
        }
        if (rw_wprobe_resident(&wcfg, probe_s, &out->wp) != 0) {
            fprintf(stderr, "%s: write-probe residency check refused\n", label);
            return -1;
        }
        out->resident_checked = out->wp.resident_checked;
        out->resident_hits    = out->wp.resident_hits;
        out->state_ok         = out->wp.state_ok;
    }

    gd_pmon_begin(g_pmon[c->sock]);
    rw_press_go(g_press[c->sock]);
    if (g_press[c->other]) rw_press_go(g_press[c->other]);

    int rc;
    if (dev && wr) {
        rc = db_dev_run_write(&g_dev, probe_pa, probe_s->n, pat_base, label,
                              &out->d);
        out->ran_completion = "wowrinvf_barrier";
    } else if (dev) {
        rc = db_dev_run(&g_dev, probe_pa, probe_s->n, label, &out->d);
        out->ran_completion = "rdcurr_data";
    } else if (wr) {
        rc = rw_wprobe_run(&wcfg, probe_s, label, &out->wp);
        out->ran_completion = "clflush_mfence";
    } else {
        rc = gd_probe_run(pcfg, head, label, &out->p);
        out->ran_completion = "dependent_load";
    }

    out->press_rc = rw_press_end(g_press[c->sock]);
    if (g_press[c->other]) rw_press_end(g_press[c->other]);
    gd_pmon_end(g_pmon[c->sock]);

    gd_pmon_last(g_pmon[c->sock], &out->w);
    out->press_lines   = rw_press_lines(g_press[c->sock]);
    out->press_ns      = rw_press_ns(g_press[c->sock]);
    out->press_starved = rw_press_starved(g_press[c->sock]);
    out->press_wraps   = rw_press_wraps(g_press[c->sock]);

    if (dev) {
        out->probe_p25_ns = out->d.p25;
        out->probe_p50_ns = out->d.p50;
        out->probe_p75_ns = out->d.p75;
        out->probe_p95_ns = out->d.p95;
        out->probe_p99_ns = out->d.p99;
        out->probe_ops    = (uint64_t)out->d.n;
        out->elapsed_ns   = out->d.elapsed_ns;
        if (wr) {
            /* G_PROBE_COMPLETE for the device write arm: every barrier
             * ext-op returned SUCCESS, and the channel counts are self
             * consistent. A write whose barrier failed reached the DCOH but
             * was never shown to have drained, which is precisely the
             * boundary this probe claims to time. */
            out->complete_ok = (out->d.barrier_bad == 0) &&
                               out->d.identities_ok &&
                               (out->d.bstat_b_fire > 0);
        }
    } else if (wr) {
        out->probe_p25_ns = out->wp.p25;
        out->probe_p50_ns = out->wp.p50;
        out->probe_p75_ns = out->wp.p75;
        out->probe_p95_ns = out->wp.p95;
        out->probe_p99_ns = out->wp.p99;
        /* ONE SAMPLE IS ONE FLUSHED LINE -- no hop divisor and no hop
         * multiplier. Using hops_done's convention here would inflate
         * probe_ops by 16 and quietly divide every per-op witness by 16. */
        out->probe_ops    = (uint64_t)out->wp.n;
        out->elapsed_ns   = out->wp.elapsed_ns;
    } else {
        out->probe_p25_ns = out->p.p25;
        out->probe_p50_ns = out->p.p50;
        out->probe_p75_ns = out->p.p75;
        out->probe_p95_ns = out->p.p95;
        out->probe_p99_ns = out->p.p99;
        out->probe_ops    = out->p.hops_done;
        out->elapsed_ns   = out->p.elapsed_ns;
    }

    /* ---- the payload readback, with the shutter CLOSED again -------------
     * gd_pmon_end() shut it above, so these cold re-reads are outside the
     * counted window. A fresh pattern per sample (pat_base + i) is what makes
     * this prove anything: with a constant payload "the write landed" and
     * "the line already held this" are the same observation. */
    if (wr) {
        if (dev) {
            long bad = 0, checked = 0;
            for (long i = 0; i < probe_s->n; i++) {
                volatile uint64_t *v = probe_s->lines[i];
                _mm_clflush((const void *)v);
                _mm_mfence();
                checked++;
                if (v[0] != pat_base + (uint64_t)i) bad++;
            }
            out->verify_checked = checked;
            out->verify_bad     = bad;
            out->data_ok        = (checked > 0) && (bad == 0);
        } else {
            if (rw_wprobe_verify(probe_s, pat_base, &out->wp) == 0) {
                out->verify_checked = out->wp.verify_checked;
                out->verify_bad     = out->wp.verify_bad;
                out->data_ok        = out->wp.data_ok;
            } else {
                out->data_ok = 0;
            }
        }
    }
    return rc;
}

/*
 * THE AMBIENT BRACKET. One window of the same shape as a solo window, with the
 * same pressure pools in BALLAST, in which the probe does NOT run. Everything
 * in it is a RATE, and a rate is exactly what may be scaled by a duration
 * ratio -- the opposite case from gd_win_net(), whose baseline windows contain
 * the probe and therefore a per-window fixed contribution.
 */
static int run_ambient_window(const rw_cell_t *c, uint64_t dur_ns,
                              const char *label, rw_win_run_t *out)
{
    memset(out, 0, sizeof(*out));

    if (rw_press_arm(g_press[c->sock], NULL, RW_PRESS_BALLAST, 0.0) != 0 ||
        (g_press[c->other] &&
         rw_press_arm(g_press[c->other], NULL, RW_PRESS_BALLAST, 0.0) != 0)) {
        fprintf(stderr, "%s: ballast arm refused\n", label);
        return -1;
    }

    gd_pmon_begin(g_pmon[c->sock]);
    rw_press_go(g_press[c->sock]);
    if (g_press[c->other]) rw_press_go(g_press[c->other]);

    const uint64_t t0 = now_ns();
    while (now_ns() - t0 < dur_ns) _mm_pause();

    (void)rw_press_end(g_press[c->sock]);
    if (g_press[c->other]) rw_press_end(g_press[c->other]);
    gd_pmon_end(g_pmon[c->sock]);
    gd_pmon_last(g_pmon[c->sock], &out->w);
    out->elapsed_ns = out->w.wall_ns;
    return 0;
}

/* Sum one CHA slot over the common set C of the cell's home socket -- NOT the
 * socket-wide sum, whose numerator would carry the other half of the slices'
 * ambient against a denominator of a few thousand probe ops. */
static double cha_set_sum(const rw_cell_t *c, const gd_win_t *w, int slot)
{
    return (double)gd_win_cha_set(w, g_cset[c->sock].cha, g_cset[c->sock].n, slot);
}

/* The socket EVERY worker of pool @s actually sits on, or -1 when they are not
 * all on one. This is what RW_G_TOPOLOGY judges -- the cpu list the run was
 * given, resolved through the machine's own topology, never the pool index. */
static int press_pool_socket(int s)
{
    if (s < 0 || s >= DB_NSOCK || g_npress[s] <= 0) return -1;
    int sock = -1;
    for (int i = 0; i < g_npress[s]; i++) {
        const int cpu = g_press_cpu[s][i];
        if (cpu < 0 || cpu >= g_ncpu) return -1;
        if (sock < 0) sock = g_cpu_sock[cpu];
        else if (g_cpu_sock[cpu] != sock) return -1;
    }
    return sock;
}

/* The iMC slot the cell's traffic_dir selects, and the other one. */
static int slot_sel(rw_dir_t d) { return d == RW_DIR_WRITE ? GD_IMC_B_CAS_WR : GD_IMC_B_CAS_RD; }
static int slot_opp(rw_dir_t d) { return d == RW_DIR_WRITE ? GD_IMC_B_CAS_RD : GD_IMC_B_CAS_WR; }

/* ---------------------------------------------------------- raw writers -- */

/*
 * THE LONG-FORM PMON DUMP: one row per (cell, pass, window, box, event).
 *
 * WHY LONG FORM. A wide table needs one column per event, and the four passes
 * program four different tables over three kinds of box on two sockets -- so a
 * wide file would either have a few hundred mostly-empty columns or would
 * silently drop whichever pass it was not shaped for. Long form costs rows,
 * which are cheap, and makes "which counter, on which box, in which window"
 * answerable without knowing the schema in advance.
 *
 * @avail = 0 rows carry EMPTY raw counts and a reason in `notes`. A counter
 * whose fd never opened reads back 0, and 0 is a legal measured value, so the
 * distinction cannot be carried by the number.
 */
static void raw_pmon_window(const char *cell_id, const char *pass_id,
                            gd_pass_t pass, rw_dir_t pdir, rw_dir_t sdir,
                            int home_sock, const char *window,
                            const gd_win_t *w)
{
    if (!g_pmw_csv || !w) return;

    const double dur = (double)w->wall_ns;

    for (int slot = 0; slot < PLAT_CHA_SLOTS; slot++) {
        const char *nm = gd_pmon_evt_name(pass, 0, slot);
        if (!nm) continue;
        for (int ch = 0; ch < PLAT_CHA_MAX; ch++) {
            const int64_t v = w->cha[ch][slot];
            /* Every CHA of the common set, plus any CHA outside it that
             * actually counted something -- the same rule cha_census.csv
             * follows, and for the same reason: a leak is only diagnosable if
             * the rows outside C exist. */
            int in_c = 0;
            for (int i = 0; i < g_cset[home_sock].n; i++)
                if (g_cset[home_sock].cha[i] == ch) in_c = 1;
            if (!in_c && v == 0) continue;
            fprintf(g_pmw_csv,
                    "%s,%s,%s,%s,%s,%s,cha,%d,%d,cha,%d,%s,,,,"
                    ",,%lld,%.0f,1,gd_pmon,%s\n",
                    g_run_id, cell_id, rw_dir_name(pdir), rw_dir_name(sdir),
                    pass_id, window, home_sock, ch, ch, nm,
                    (long long)v, dur, in_c ? "in_c" : "outside_c");
        }
    }
    for (int slot = 0; slot < PLAT_IMC_SLOTS; slot++) {
        const char *nm = gd_pmon_evt_name(pass, 1, slot);
        if (!nm) continue;
        for (int b = 0; b < w->nimc; b++)
            fprintf(g_pmw_csv,
                    "%s,%s,%s,%s,%s,%s,imc,%d,%d,uncore_imc,%d,%s,,,,"
                    ",,%lld,%.0f,1,gd_pmon,\n",
                    g_run_id, cell_id, rw_dir_name(pdir), rw_dir_name(sdir),
                    pass_id, window, home_sock, w->imc_box[b], w->imc_box[b],
                    nm, (long long)w->imc[b][slot], dur);
    }
    for (int slot = 0; slot < PLAT_IMC_SLOTS; slot++) {
        const char *nm = gd_pmon_evt_name(pass, 2, slot);
        if (!nm) continue;
        for (int b = 0; b < w->nm2m; b++)
            fprintf(g_pmw_csv,
                    "%s,%s,%s,%s,%s,%s,m2m,%d,%d,uncore_m2m,%d,%s,,,,"
                    ",,%lld,%.0f,1,gd_pmon,\n",
                    g_run_id, cell_id, rw_dir_name(pdir), rw_dir_name(sdir),
                    pass_id, window, home_sock, w->m2m_box[b], w->m2m_box[b],
                    nm, (long long)w->m2m[b][slot], dur);
    }
    /* UPI: PER (SOCKET, LINK), NEVER AGGREGATED. One socket's Tx and the
     * peer's Rx are two views of one flow, and summing them is exactly the
     * mistake the per-link vector exists to prevent (ds §6.2). `base` programs
     * no UPI at all, in which case gd_pmon_evt_name returns NULL and this loop
     * writes nothing -- which is the honest record of "no link witness here". */
    for (int slot = 0; slot < PLAT_IMC_SLOTS; slot++) {
        const char *nm = gd_pmon_evt_name(pass, 3, slot);
        if (!nm) continue;
        for (int sk = 0; sk < GD_UPI_SOCKS; sk++) {
            if (w->nupi[sk] == 0) {
                fprintf(g_pmw_csv,
                        "%s,%s,%s,%s,%s,%s,upi,-1,%d,uncore_upi,-1,%s,,,,"
                        ",,,%.0f,0,gd_pmon,package %d opened no UPI box\n",
                        g_run_id, cell_id, rw_dir_name(pdir), rw_dir_name(sdir),
                        pass_id, window, sk, nm, dur, sk);
                continue;
            }
            for (int b = 0; b < w->nupi[sk]; b++)
                fprintf(g_pmw_csv,
                        "%s,%s,%s,%s,%s,%s,upi,%d,%d,uncore_upi,%d,%s,,,,"
                        ",,%lld,%.0f,1,gd_pmon,\n",
                        g_run_id, cell_id, rw_dir_name(pdir), rw_dir_name(sdir),
                        pass_id, window, sk, w->upi_link[sk][b],
                        w->upi_link[sk][b], nm,
                        (long long)w->upi[sk][b][slot], dur);
        }
    }
}

/* The per-link UPI vector in its own file too, wide enough to read by eye.
 * Same numbers as the long-form rows; this one exists because "which link
 * carried it" is the question a path4 row is most often asked, and answering
 * it should not require a pivot. */
static void raw_upi(const char *cell_id, const char *pass_id, gd_pass_t pass,
                    const char *window, const gd_win_t *w)
{
    if (!g_upi_csv || !w) return;
    for (int sk = 0; sk < GD_UPI_SOCKS; sk++)
        for (int b = 0; b < w->nupi[sk]; b++) {
            fprintf(g_upi_csv, "%s,%s,%s,%s,%d,%d,%.0f",
                    g_run_id, cell_id, pass_id, window, sk, w->upi_link[sk][b],
                    (double)w->wall_ns);
            for (int slot = 0; slot < PLAT_IMC_SLOTS; slot++) {
                const char *nm = gd_pmon_evt_name(pass, 3, slot);
                if (nm) fprintf(g_upi_csv, ",%lld", (long long)w->upi[sk][b][slot]);
                else    fprintf(g_upi_csv, ",");
            }
            fputc('\n', g_upi_csv);
        }
}

/*
 * pmon_events.json: the exact table programmed, per pass, with the manual page
 * it came from.
 *
 * The .txt dump next to it is the same information in gd_pmon's own format;
 * this one exists because the reducer and the plot-time tests need to READ it,
 * and because a published queue number whose encoding cannot be traced back to
 * a page number is not evidence. The counter-index constraints are spelled out
 * rather than implied: slot 0 of three of the four passes is occupied by a
 * counter-0-only event, and that is the reason those passes exist separately.
 */
static void write_pmon_events_json(const gd_pass_t *passes, int npass)
{
    FILE *f = plat_report_raw(g_ctx->rep, "pmon_events.json");
    if (!f) return;
    fprintf(f, "{\n  \"run_id\": \"%s\",\n", g_run_id);
    fprintf(f, "  \"source\": \"doc/manuals/uncore_performance_monitor_guide.pdf"
               " (CHA p79-130, iMC p131-163, UPI p192-208, M2M p209); "
               "verified 2026-09-01\",\n");
    fprintf(f, "  \"multiplexing\": false,\n");
    fprintf(f, "  \"counter_index_constraints\": ["
               "\"CHA TOR_OCCUPANCY 0x36 is counter-0 only\", "
               "\"CHA RxC_OCCUPANCY 0x11 is counter-0 only\", "
               "\"iMC RPQ/WPQ occupancy have no combined PCH umask; sum PCH0+PCH1\", "
               "\"UPI TxL/RxL_FLITS.ALL_DATA can add 0..3 per flit; not a byte count\""
               "],\n");
    fprintf(f, "  \"passes\": {\n");
    for (int q = 0; q < npass; q++) {
        fprintf(f, "    \"%s\": {\n", rw_pass_name(passes[q]));
        static const char *dom[4] = { "cha", "imc", "m2m", "upi" };
        for (int d = 0; d < 4; d++) {
            fprintf(f, "      \"%s\": [", dom[d]);
            int first = 1;
            for (int slot = 0; slot < PLAT_IMC_SLOTS; slot++) {
                const char *nm = gd_pmon_evt_name(passes[q], d, slot);
                if (!nm) continue;
                fprintf(f, "%s{\"slot\": %d, \"name\": \"%s\"}",
                        first ? "" : ", ", slot, nm);
                first = 0;
            }
            fprintf(f, "]%s\n", d < 3 ? "," : "");
        }
        fprintf(f, "    }%s\n", q + 1 < npass ? "," : "");
    }
    fprintf(f, "  }\n}\n");
    fflush(f);
}

/*
 * raw/pmon_net.csv: the SIGNED corrected values and every term that made them.
 *
 * The plan asks for the formula version, the denominator and the derived
 * residency to be stored beside the result, not just the result -- so that a
 * residency of "17.4 cycles per insert" can be re-derived, and a residency
 * whose denominator was three inserts can be recognised as noise rather than
 * quoted. Denominators at or below `min_den` produce an EMPTY ratio and a
 * reason, never a clamp to zero.
 */
static void raw_pmon_net(const char *cell_id, const char *pass_id,
                         gd_pass_t pass, int box, const gd_win_t *net,
                         double press_ops)
{
    if (!g_pmn_csv || !net) return;

    /* Below this an occupancy/inserts ratio is arithmetic on noise. */
    const double min_den = 100.0;

    if (pass == GD_PASS_QUEUE) {
        int ok = 0;
        const double occ = (double)gd_win_imc_box(net, box, GD_IMC_Q_RPQ_OCC0, &ok)
                         + (double)gd_win_imc_box(net, box, GD_IMC_Q_RPQ_OCC1, NULL);
        const double ins = (double)gd_win_imc_box(net, box, GD_IMC_Q_RPQ_INS, NULL);
        fprintf(g_pmn_csv, "%s,%s,%s,imc,%d,rpq_residency_cycles_per_insert,"
                           "%.6g,%.6g,", g_run_id, cell_id, pass_id, box, occ, ins);
        if (ok && ins > min_den) fprintf(g_pmn_csv, "%.6g", occ / ins);
        fprintf(g_pmn_csv, ",%.6g,v1_occ_over_inserts,%s\n", press_ops,
                (!ok) ? "box absent"
                      : (ins > min_den ? "" : "denominator too small"));
    } else if (pass == GD_PASS_QUEUE_WR) {
        int ok = 0;
        const double occ = (double)gd_win_imc_box(net, box, GD_IMC_W_WPQ_OCC0, &ok)
                         + (double)gd_win_imc_box(net, box, GD_IMC_W_WPQ_OCC1, NULL);
        const double ins = (double)gd_win_imc_box(net, box, GD_IMC_W_WPQ_INS, NULL);
        fprintf(g_pmn_csv, "%s,%s,%s,imc,%d,wpq_residency_cycles_per_insert,"
                           "%.6g,%.6g,", g_run_id, cell_id, pass_id, box, occ, ins);
        if (ok && ins > min_den) fprintf(g_pmn_csv, "%.6g", occ / ins);
        /* A WPQ residency is how DEEP the write queue ran, not how long a
         * write took: a write completes for the rest of the system when it
         * POSTS (uncore guide p.160). The note travels with the number. */
        fprintf(g_pmn_csv, ",%.6g,v1_occ_over_inserts,%s\n", press_ops,
                (!ok) ? "box absent"
                      : (ins > min_den ? "posted-write queue depth, NOT write latency"
                                       : "denominator too small"));
    }
}

/* The device's own account of a write window, one row per timed window. */
static void raw_bstat(const char *cell_id, const char *pass_id,
                      const char *window, const db_dev_res_t *d)
{
    if (!g_bst_csv || !d) return;
    fprintf(g_bst_csv, "%s,%s,%s,%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
                       "%ld,%d,%d,%d,%llu,%s\n",
            g_run_id, cell_id, pass_id, window,
            (unsigned long long)d->issued,
            (unsigned long long)d->bstat_ar_fire,
            (unsigned long long)d->bstat_aw_fire,
            (unsigned long long)d->bstat_w_fire,
            (unsigned long long)d->bstat_b_fire,
            (unsigned long long)d->bstat_aw_stall,
            (unsigned long long)d->bstat_w_stall,
            d->n, d->status_bad, d->cycles_ovfl, d->identities_ok,
            (unsigned long long)d->barrier_bad, d->why);
}

/* The pass currently programmed into the open gd_pmon handles. */
static gd_pass_t g_pass_now = GD_PASS_BASE;

/*
 * REPROGRAM EVERY OPEN gd_pmon HANDLE TO @pass.
 *
 * gd_pmon_open() programs the CHA MSRs and opens the perf boxes together, and
 * there is no reprogram entry point -- so a pass switch is a close and a
 * reopen. That is fine between cells and would be a disaster inside one: the
 * CHA program touches BOTH sockets, so switching while another socket's window
 * is open would silently change what that window is counting.
 *
 * Returns 0, or -1 with the handles left CLOSED -- a NULL g_pmon is a hard
 * failure at the next gd_pmon_begin(), which is what should happen; carrying
 * on with a stale table would publish one pass's counters under another
 * pass's name.
 */
static int switch_pass(plat_cha_t *cha, gd_pass_t pass)
{
    if (pass == g_pass_now) {
        int any = 0;
        for (int s = 0; s < DB_NSOCK; s++) if (g_pmon[s]) any = 1;
        if (any) return 0;
    }
    for (int s = 0; s < DB_NSOCK; s++)
        if (g_pmon[s]) { gd_pmon_close(g_pmon[s]); g_pmon[s] = NULL; }
    for (int s = 0; s < DB_NSOCK; s++) {
        if (!g_sock_used[s]) continue;
        g_pmon[s] = gd_pmon_open(cha, s, pass);
        if (!g_pmon[s]) {
            fprintf(stderr, "REFUSED: gd_pmon_open(socket %d, %s) failed\n",
                    s, rw_pass_name(pass));
            return -1;
        }
    }
    /* The uncore ratio is a property of the machine, not of the handle, and
     * plat_cha_program does not touch it -- but a pass switch is the one place
     * a future edit could lose it, and every occupancy figure below is in
     * uncore cycles. Re-pinning is idempotent and costs nothing. */
    plat_cha_uncore_pin(cha, 0x17);
    g_pass_now = pass;
    return 0;
}

/*
 * ONE CELL: solo_before -> ambient_before -> loaded -> solo_after ->
 * ambient_after, then the gates and the row.
 *
 * The three probe windows take THREE DIFFERENT probe slices, so no line is
 * timed twice inside one cell. The pressure slice is sized from the FIRST
 * window's measured elapsed time, because that is the only estimate of the
 * window length that exists before the loaded window runs.
 */
static int run_cell(const rw_cell_t *cin, double *out_achieved_bps)
{
    rw_cell_t c = *cin;
    const int dev = db_path_is_device(c.path);
    const int nc  = g_cset[c.sock].n;
    const int nw  = g_npress[c.sock];
    char rung[32], cell_id[192], pass_id[160];

    db_rung_name(c.target_frac, rung, sizeof(rung));
    rw_cell_id(c.fig, c.pdir, c.sdir, c.path, c.rel, rung, c.rep,
               cell_id, sizeof(cell_id));
    /* The PHASE is part of the pass id on purpose: without it the Phase-1
     * calibration reps of one arm collapse onto one logical cell and the
     * reducer's cross-pass join compares three independent reps. */
    /* rw_pass_name(), not gd_pass_name(): this experiment publishes a
     * `queue_write` beside gd_pmon's `queue`, so the read-side pass has to say
     * `queue_read` in every row it writes. */
    snprintf(pass_id, sizeof(pass_id), "%s.%s", c.phase, rw_pass_name(c.pass));

    /* ---- the probe slices ------------------------------------------------ */
    const int wr = rw_probe_is_write(c.pdir);
    long probe_lines;
    if (dev) {
        probe_lines = db_round_down_mult((long)g_dev_samples, nc);
        if (probe_lines <= 0) probe_lines = nc;
    } else if (wr) {
        /* THE HOST WRITE SLICE IS SMALL AND FROZEN PER CAMPAIGN. Every line
         * must still hold its dirty private copy when the timed CLFLUSH
         * arrives; the longer the slice, the more of it the pressure's LLC/SF
         * churn back-invalidates before the flush gets there, and a flush of an
         * already-evicted line measures nothing. Rounded to |C| so the slice is
         * exactly uniform over the common set, as the read slice is. */
        probe_lines = db_round_down_mult((long)g_wprobe_lines, nc);
        if (probe_lines <= 0) probe_lines = nc;
    } else {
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
    if (!dev && !wr) {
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
    rw_win_run_t A, L, B, Z1, Z2;
    char lab[640];
    /* A DIFFERENT PAYLOAD IN EVERY WINDOW OF EVERY CELL. Derived from the
     * physical execution counter, so no two windows in a run can seed the same
     * value and a stale line can never pass the readback. */
    const uint64_t pat0 = 0x9E3779B97F4A7C15ull * (uint64_t)(g_cell_seq + 1);
    snprintf(lab, sizeof(lab), "%s.%s.solo_before", cell_id, pass_id);
    if (run_window(&c, &pcfg, &ps[0], probe_pa, NULL, NULL,
                   RW_PRESS_BALLAST, 0.0, pat0 + 1, lab, &A) != 0) { free(probe_pa); return -1; }

    /* ---- window Z1: the first ambient bracket ---------------------------- */
    snprintf(lab, sizeof(lab), "%s.%s.ambient_before", cell_id, pass_id);
    if (run_ambient_window(&c, A.elapsed_ns > 0 ? A.elapsed_ns : 250000ull,
                           lab, &Z1) != 0) { free(probe_pa); return -1; }

    /* ---- the pressure slice ---------------------------------------------- */
    const int parked = (c.target_frac == DB_RUNG_PARKED);
    double rate_for_sizing = c.target_bps;
    if (c.target_frac == DB_RUNG_UNPACED) rate_for_sizing = g_unpaced_size_gbps * 1e9;
    const double solo_s = A.elapsed_ns > 0 ? (double)A.elapsed_ns / 1e9 : 1e-3;
    /* A HOST window ends on a sample count, so under load it stretches by the
     * latency ratio. A DEVICE window is MMIO-bound: each of its reads is its
     * own ~10 us host round trip, which dominates the ~400 ns the device
     * itself spends, so the loaded window is barely longer than the solo one
     * and the host margin would ask for lines the pool does not have. */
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

    /* THE PLANNED CHA VECTOR: the pool's exact per-CHA line count of the slice
     * it just handed out. It is what the WRITE arm's placement gates judge,
     * because a full-line NT store reads no in-memory directory and therefore
     * leaves no per-CHA traffic witness at all (rw_cha_witness()). Computed for
     * both arms so the two are always comparable. */
    double plan_vec[PLAT_CHA_MAX];
    double plan_leak = NAN, plan_maxdev = NAN;
    int    plan_zero = 0;
    memset(plan_vec, 0, sizeof(plan_vec));
    if (!parked) {
        long hist[PLAT_CHA_MAX];
        const long outside = db_pool_slice_cha_hist(g_pool[c.sock], &pwhole,
                                                    hist, PLAT_CHA_MAX);
        if (outside >= 0) {
            double tot = 0.0;
            for (int i = 0; i < nc; i++) tot += (double)hist[i];
            if (tot > 0.0) {
                for (int i = 0; i < nc; i++) {
                    if (hist[i] <= 0) plan_zero++;
                    plan_vec[i] = (double)hist[i] / tot;
                }
                plan_maxdev = db_cha_vector_maxdev(plan_vec, nc, 1.0 / (double)nc);
                plan_leak = (double)outside / (tot + (double)outside);
            } else {
                plan_zero = nc;
                plan_leak = 1.0;
                plan_maxdev = 1.0;
            }
        }
    }

    /* ---- window L: loaded ------------------------------------------------- */
    /* THE PRESSURE MODE FOLLOWS THE PRESSURE DIRECTION. Reading c.pdir here
     * would make every write-probe cell generate write pressure regardless of
     * which panel it belongs to, and four of the eight panels would silently
     * become duplicates of the other four. */
    const rw_press_mode_t lmode = parked ? RW_PRESS_BALLAST
                                : (c.sdir == RW_DIR_WRITE ? RW_PRESS_WRITE_NT
                                                          : RW_PRESS_READ);
    snprintf(lab, sizeof(lab), "%s.%s.loaded", cell_id, pass_id);
    if (run_window(&c, &pcfg, &ps[1], probe_pa,
                   parked ? NULL : pw, parked ? NULL : &pwhole,
                   lmode,
                   parked ? 0.0 : (c.target_frac == DB_RUNG_UNPACED ? -1.0
                                                                    : c.target_bps),
                   pat0 + 2, lab, &L) != 0) { free(probe_pa); return -1; }

    /* ---- window B: matched solo ------------------------------------------ */
    snprintf(lab, sizeof(lab), "%s.%s.solo_after", cell_id, pass_id);
    if (run_window(&c, &pcfg, &ps[2], probe_pa, NULL, NULL,
                   RW_PRESS_BALLAST, 0.0, pat0 + 3, lab, &B) != 0) { free(probe_pa); return -1; }

    /* ---- window Z2: the second ambient bracket ---------------------------
     * TWO brackets, one on each side, for the same reason the probe gets two
     * solo windows: ambient is not stationary, and a single bracket catches a
     * different minute than the windows it is correcting. */
    snprintf(lab, sizeof(lab), "%s.%s.ambient_after", cell_id, pass_id);
    if (run_ambient_window(&c, B.elapsed_ns > 0 ? B.elapsed_ns : 250000ull,
                           lab, &Z2) != 0) { free(probe_pa); return -1; }

    /* ---- the device's no-allocation oracle and cleanup, OUTSIDE the window */
    double dcoh_frac = 0.0;
    uint64_t dcoh_ops = 0;
    int cleanup_ok = 1;
    /* THE ORACLE IS A RE-READ, so it can only be run on a READ arm. On the
     * write arm a re-read would install a copy the write never left, and its
     * latency would say nothing about whether `WOWrInvF` allocated. The write
     * arm's no-allocation evidence is different and weaker, and it is stated
     * as such: the opcode is non-allocating by construction (fpga_spec §4.7),
     * the BSTAT identities hold, and the between-cell tgen_ext_flush_host()
     * still runs. */
    if (dev && !wr) {
        /* THE BASELINE IS THE UNLOADED COLD p50, NOT THE LOADED ONE. The
         * oracle re-reads with the pressure already stopped, so a genuinely
         * cold re-read comes back at the SOLO latency; comparing it against a
         * loaded p50 makes every cold re-read look like a device-cache hit. */
        const double cold_base = 0.5 * (A.probe_p50_ns + B.probe_p50_ns);
        if (db_dev_dcoh_probe(&g_dev, probe_pa, ps[1].n, (long)g_dcoh_k,
                              cold_base, g_dcoh_ratio,
                              &dcoh_frac, &dcoh_ops) != 0) {
            dcoh_frac = 1.0;      /* an oracle that could not run FAILS       */
            cleanup_ok = 0;
        }
        if (db_dev_flush_host_cache(&g_dev) != 0) cleanup_ok = 0;
    } else if (dev) {
        /* Write arm: no oracle to run, but the cache still gets flushed
         * between cells. dcoh_frac stays 0.0, which is what db_gates() reads
         * as "not applicable" -- and device_dcoh is written EMPTY in the row
         * so nobody mistakes it for a measured zero. */
        if (db_dev_flush_host_cache(&g_dev) != 0) cleanup_ok = 0;
    }

    /* ---- the arithmetic --------------------------------------------------- */
    gd_win_t net;
    gd_win_net(&L.w, &A.w, &B.w, &net);
    const int qpass = (c.pass != GD_PASS_BASE);
    /* ds §5.4: the x axis and everything that guards it follow the PRESSURE
     * direction. The probe's own direction selects a different pair, below. */
    const int ssel = slot_sel(c.sdir), sopp = slot_opp(c.sdir);
    const int psel = slot_sel(c.pdir);

    const double loaded_s = L.w.wall_ns > 0 ? (double)L.w.wall_ns / 1e9 : 0.0;
    const double press_s  = L.press_ns > 0 ? (double)L.press_ns / 1e9 : loaded_s;

    /* THE X AXIS IS VERIFIED DRAM BANDWIDTH IN THE SELECTED DIRECTION
     * (ds §2): the net CAS of that direction on the arm's target controller,
     * times 64 B, over the window. Not the pacer's byte count, which is what
     * was OFFERED. The opposite direction is published from the SAME window --
     * both CAS umasks are programmed together, so no second pass is needed. */
    int box_ok = 0, box_ok_opp = 0;
    const double net_cas_sel_raw = qpass ? NAN
        : (double)gd_win_imc_box(&net, c.box, ssel, &box_ok);
    const double net_cas_opp_raw = qpass ? NAN
        : (double)gd_win_imc_box(&net, c.box, sopp, &box_ok_opp);

    /* ---- ds §5.5: TAKE THE PROBE'S OWN CAS OUT OF THE X AXIS -------------
     *
     * gd_win_net() already subtracts the mean of the two solo windows from the
     * loaded one, and the solo windows contain the probe -- so for a fixed
     * per-window probe contribution the probe cancels exactly. That is the
     * whole reason the subtraction is UNSCALED (gd_pmon.h).
     *
     * It cancels only if the probe issued the same number of ops in all three
     * windows. Under load a host window stretches (it ends on a sample count,
     * not a clock), and a DEVICE window's op count is fixed but its duration
     * is not. Worse, rev 2 introduces a probe that writes a whole line per
     * sample: on the four panels where probe_dir == pressure_dir, whatever
     * does not cancel lands directly on the counter that IS the x axis.
     *
     * So the residual is computed explicitly: the probe's measured per-op cost
     * in the SELECTED direction (from the solo windows, where no pressure
     * exists) times the OP COUNT DIFFERENCE between the loaded window and the
     * solo baseline. When the op counts match this is exactly zero and nothing
     * changes; when they do not, this is the part gd_win_net() could not
     * cancel.
     *
     * Published both ways: `net_imc_cas_sel_raw` is the uncorrected numerator
     * and `probe_own_cas_sel` is what came off it, so any reader can undo the
     * correction instead of having to trust it. */
    double probe_own_sel = 0.0, probe_own_opp = 0.0;
    int    x_subtracted  = 0;
    if (!qpass) {
        const double solo_ops_mean = 0.5 * ((double)A.probe_ops + (double)B.probe_ops);
        const double dops = (double)L.probe_ops - solo_ops_mean;
        int oka = 0, okb = 0;
        const double sa = (double)gd_win_imc_box(&A.w, c.box, ssel, &oka);
        const double sb = (double)gd_win_imc_box(&B.w, c.box, ssel, &okb);
        int okc = 0, okd = 0;
        const double oa = (double)gd_win_imc_box(&A.w, c.box, sopp, &okc);
        const double ob = (double)gd_win_imc_box(&B.w, c.box, sopp, &okd);
        if (oka && okb && solo_ops_mean > 0.0) {
            /* Per-op cost of the probe on the target box, ambient included --
             * and that is correct here: the ambient is the same rate in the
             * loaded window, so what we want removed is the whole per-op
             * solo-window contribution scaled by the op-count difference. */
            probe_own_sel = 0.5 * (sa + sb) / solo_ops_mean * dops;
            x_subtracted = 1;
        }
        if (okc && okd && solo_ops_mean > 0.0)
            probe_own_opp = 0.5 * (oa + ob) / solo_ops_mean * dops;
    }

    const double net_cas_sel = qpass ? NAN : net_cas_sel_raw - probe_own_sel;
    const double net_cas_opp = qpass ? NAN : net_cas_opp_raw - probe_own_opp;
    const double dram_bps = (qpass || !box_ok || press_s <= 0.0) ? NAN
                          : net_cas_sel * 64.0 / press_s;
    const double opp_bps  = (qpass || !box_ok_opp || press_s <= 0.0) ? NAN
                          : net_cas_opp * 64.0 / press_s;
    const double press_mops = press_s > 0.0
                            ? (double)L.press_lines / press_s / 1e6 : NAN;
    /* The pacer's own achieved rate is what G_RATE judges: it is the offered
     * load, and the target was an offered load too. */
    const double offered_bps = press_s > 0.0
                             ? (double)L.press_lines * 64.0 / press_s : 0.0;

    /* Placement: the target box's share of net SELECTED-direction CAS. */
    double imc_share = NAN, imc_other = NAN;
    if (!qpass) {
        /* THE SHARE USES THE RAW NUMERATOR ON PURPOSE. It asks "of all the
         * selected-direction CAS this window saw, what fraction landed on the
         * arm's target box" -- a question about placement, over the same
         * population in numerator and denominator. Subtracting the probe from
         * the numerator only (the denominator is a socket-wide sum) would bias
         * the share downward by exactly the probe's share of the box. */
        const double all = (double)gd_win_imc_sum(&net, ssel);
        if (all > 0.0 && box_ok) {
            imc_share = net_cas_sel_raw / all;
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
     * orders of magnitude more traffic than the probe.
     *
     * probe_cas is scored on CAS_RD on box M IN BOTH PANELS (ds §5.3): the
     * probe is a cold read whichever direction the pressure runs, and it reads
     * out of the (C, M) bucket. This is the one place that must NOT follow
     * traffic_dir. */
    const double solo_ops = (double)A.probe_ops + (double)B.probe_ops;
    const double solo_ns   = (double)A.w.wall_ns + (double)B.w.wall_ns;
    const double amb_ns    = (double)Z1.w.wall_ns + (double)Z2.w.wall_ns;
    double amb_dir_s = NAN, amb_hit_s = NAN, amb_casrd_s = NAN, amb_sel_s = NAN;
    double amb_casopp_s = NAN;
    double probe_dir = NAN, probe_hit = NAN, probe_cas = NAN;
    /* The probe's per-op CAS in the direction it did NOT claim, so
     * G_PROBE_MEDIA can catch a "write" that was really a read-modify-write. */
    double probe_cas_opp = NAN;
    double pvec[PLAT_CHA_MAX];
    memset(pvec, 0, sizeof(pvec));
    if (!qpass && amb_ns > 0.0) {
        amb_dir_s = (cha_set_sum(&c, &Z1.w, GD_CHA_B_DIR_LOOKUP) +
                     cha_set_sum(&c, &Z2.w, GD_CHA_B_DIR_LOOKUP)) / amb_ns * 1e9;
        amb_hit_s = (cha_set_sum(&c, &Z1.w, GD_CHA_B_HITME_HIT) +
                     cha_set_sum(&c, &Z2.w, GD_CHA_B_HITME_HIT)) / amb_ns * 1e9;
        /* The ambient rate subtracted from probe_cas must be in the SAME
         * direction probe_cas is scored in, or a write probe's ~1 write CAS
         * per op gets corrected by somebody else's read rate. */
        int ok1 = 0, ok2 = 0;
        const double c1 = (double)gd_win_imc_box(&Z1.w, g_box_m, psel, &ok1);
        const double c2 = (double)gd_win_imc_box(&Z2.w, g_box_m, psel, &ok2);
        if (ok1 && ok2) amb_casrd_s = (c1 + c2) / amb_ns * 1e9;
        /* The SAME ambient, in the direction the probe did NOT claim. Both
         * per-op ratios have to be net before they are compared to each
         * other -- see the note at probe_cas_opp. */
        int ok5 = 0, ok6 = 0;
        const int popp0 = slot_opp(c.pdir);
        const double o1 = (double)gd_win_imc_box(&Z1.w, g_box_m, popp0, &ok5);
        const double o2 = (double)gd_win_imc_box(&Z2.w, g_box_m, popp0, &ok6);
        if (ok5 && ok6) amb_casopp_s = (o1 + o2) / amb_ns * 1e9;
        /* G_IDLE's numerator: the ambient in the direction and on the box this
         * cell's x is made of. */
        int ok3 = 0, ok4 = 0;
        const double s1 = (double)gd_win_imc_box(&Z1.w, c.box, ssel, &ok3);
        const double s2 = (double)gd_win_imc_box(&Z2.w, c.box, ssel, &ok4);
        if (ok3 && ok4) amb_sel_s = (s1 + s2) / amb_ns * 1e9;
    }
    if (!qpass && solo_ops > 0.0 && solo_ns > 0.0) {
        probe_dir = (cha_set_sum(&c, &A.w, GD_CHA_B_DIR_LOOKUP) +
                     cha_set_sum(&c, &B.w, GD_CHA_B_DIR_LOOKUP)
                     - amb_dir_s * solo_ns / 1e9) / solo_ops;
        probe_hit = (cha_set_sum(&c, &A.w, GD_CHA_B_HITME_HIT) +
                     cha_set_sum(&c, &B.w, GD_CHA_B_HITME_HIT)
                     - amb_hit_s * solo_ns / 1e9) / solo_ops;
        /* THE PROBE'S OWN MEDIA DEBT FOLLOWS THE PROBE'S DIRECTION (ds §5.4).
         * This is the ONE rule that inverted between rev 1 and rev 2: rev 1's
         * probe was always a cold read, so `probe_cas_per_op` was always
         * scored on CAS_RD and the code said so in a comment. Now a cold read
         * owes one read CAS and a CLFLUSH of a dirty line owes one WRITE CAS,
         * and scoring the wrong one makes a perfectly good write probe look
         * like it never touched memory. Both directions are measured and
         * published; `psel` picks which one the gate judges. */
        int ok_a = 0, ok_b = 0;
        const double ca = (double)gd_win_imc_box(&A.w, g_box_m, psel, &ok_a);
        const double cb = (double)gd_win_imc_box(&B.w, g_box_m, psel, &ok_b);
        if (ok_a && ok_b)
            probe_cas = (ca + cb - amb_casrd_s * solo_ns / 1e9) / solo_ops;
        /* THE CROSS-DIRECTION TERM NEEDS THE SAME AMBIENT SUBTRACTION, and
         * leaving it out is not a small error -- it is a comparison between a
         * corrected number and an uncorrected one.
         *
         * MEASURED 2026-09-01 (formal_20260901_200210_rev2, the first full
         * campaign): 73 of 672 base cells failed G_PROBE_MEDIA, 72 of them
         * InterC READ probes whose own read CAS per op was 0.99-1.04 -- dead
         * centre of the band. What tripped them was the cross-check
         * `other > own`, because `other` still carried socket 0's whole
         * ambient WRITE rate on box M while `own` had had socket 0's ambient
         * READ rate taken out. InterC and InterCD are the two paths homed on
         * socket 0, which is the busier socket on this shared machine, and
         * that is exactly why they were the ones that failed.
         *
         * So the opposite direction gets its own ambient rate from the same
         * two ambient windows, and the two per-op ratios are then both net. */
        int ok_c = 0, ok_d = 0;
        const int popp = slot_opp(c.pdir);
        const double cc = (double)gd_win_imc_box(&A.w, g_box_m, popp, &ok_c);
        const double cd = (double)gd_win_imc_box(&B.w, g_box_m, popp, &ok_d);
        if (ok_c && ok_d && isfinite(amb_casopp_s))
            probe_cas_opp = (cc + cd - amb_casopp_s * solo_ns / 1e9) / solo_ops;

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

    /* G_IDLE inputs. The DENOMINATOR follows traffic_dir (ds §5.3): what a
     * write cell is measuring is a write load, and scaling foreign traffic
     * against the loaded window's READ rate would compare it to the probe plus
     * the ambient and reject every healthy write cell. The solo-vs-solo
     * numerator stays on CAS_RD -- the solo windows carry no pressure at all,
     * so their disagreement IS foreign read traffic moving. */
    double solo_dis = NAN, loaded_rate = NAN;
    if (!qpass) {
        const double ra = A.w.wall_ns > 0
            ? (double)gd_win_imc_sum(&A.w, GD_IMC_B_CAS_RD) / ((double)A.w.wall_ns / 1e9) : NAN;
        const double rb = B.w.wall_ns > 0
            ? (double)gd_win_imc_sum(&B.w, GD_IMC_B_CAS_RD) / ((double)B.w.wall_ns / 1e9) : NAN;
        loaded_rate = loaded_s > 0.0
            ? (double)gd_win_imc_sum(&L.w, ssel) / loaded_s : NAN;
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
    /* THE DEVICE PATH'S HITME RATIO IS RECORDED, NOT JUDGED, and 0.0 is how
     * db_gates() is told so -- the same idiom it already uses for dev_issued
     * on a host path. db_gates applies its dir and CAS bands to host paths
     * only, for a reason it states plainly (a serialized device probe issues
     * ~25 kop/s against an ambient of 10^5, so a per-op ratio has an ambient
     * term ten to a hundred times its signal); the HitMe ceiling is the one
     * per-op band it still applies to both, and it should not be. MEASURED ON
     * 2026-09-01 across the two Phase-0 smokes, on device cells whose 397-450
     * ns solo latency says plainly that no cache answered them: HitMe per op
     * came back 4.68, 1.12, 1.11, 0.89, 0.75, 0.57, 0.51, 0.44, 0.38, 0.34,
     * 0.32, 0.15, and -0.25, -0.29, -0.30, -0.44. A NEGATIVE count per op is
     * not a small effect measured imprecisely; it is a quantity whose ambient
     * subtraction is larger than the quantity. What still gates the device
     * path is what it can actually prove: the 200 ns latency floor, the
     * no-allocation oracle, the BSTAT identities and the command count. The
     * real ratio goes in probe_hit_per_op in the row, every time. */
    m.probe_hit_per_op = dev ? 0.0 : probe_hit;
    m.probe_cas_per_op = probe_cas;
    /* db_gates()'s PER-OP BANDS WERE CALIBRATED ON A COLD READ, and a
     * CLFLUSH-triggered writeback matches neither of them: it reads no
     * in-memory directory (0.00-0.12 lookups per op, measured on the
     * 2026-09-01 smoke -- the same mechanism that makes a full-line NT store
     * read none, ds §5.6) and its media debt is a WRITE CAS, which
     * `probe_cas_per_op` is not scored on.
     *
     * There is no in-band sentinel for "do not ask": below()/above() are
     * written so a 0.0 or a NaN FAILS. So the caller says so explicitly, and
     * G_PATH then judges the latency floor and nothing else. What defends the
     * write arm's media debt is RW_G_PROBE_MEDIA, which scores the direction
     * this probe actually owes and checks the other one for contamination. */
    m.perop_na = wr;
    m.probe_solo_p50_ns = solo_interp;
    m.imc_share = imc_share;
    m.imc_other = imc_other;
    m.cha_n = nc;
    /* ds §5.3 / rw_cha_witness(): the read arm is judged on the MEASURED
     * per-CHA directory census (it owes ~1.00 lookups per pressure op, so the
     * census is the traffic); the write arm is judged on the PLANNED one,
     * because a full-line NT store owes ~0.001-0.066 and the measured vector
     * is then a census of somebody else's traffic. `cha_witness` says which,
     * in every row. */
    /* The CHA witness follows the PRESSURE direction: the question it answers
     * is whether the PRESSURE's per-CHA distribution has a witness at all, and
     * a full-line NT store reads no in-memory directory. What the probe did is
     * irrelevant to it. */
    const int use_planned = (c.sdir == RW_DIR_WRITE);
    m.cha_zero_members = use_planned ? plan_zero   : cha_zero;
    m.cha_leak         = use_planned ? plan_leak   : cha_leak;
    m.cha_maxdev       = use_planned ? plan_maxdev : cha_maxdev;
    m.disjoint_ok = !parked
        ? (db_slice_disjoint(&ps[0], &pwhole) && db_slice_disjoint(&ps[1], &pwhole) &&
           db_slice_disjoint(&ps[2], &pwhole))
        : 1;
    m.achieved_bps = offered_bps;
    m.target_bps   = c.target_bps;
    m.solo_before_ns = A.probe_p50_ns;
    m.solo_after_ns  = B.probe_p50_ns;
    m.dev_issued = dev ? L.d.issued : 0;
    /* G_DEVICE compares `issued` against the channel that actually carried the
     * request, and on a write window that channel is AW -- AR never fires, so
     * keeping AR here would fail every device write cell at 100 % error.
     *
     * THE FACTOR OF TWO IS THE BARRIER. One sample of the device write probe
     * is TWO AW-driving tasks: the WOWrInvF itself and the Write-Barrier
     * ext-op behind it (db_dev.h). `issued` counts samples, AW counts tasks.
     * Phase 0 must confirm bstat_aw_fire == 2 * issued on a parked write cell
     * before the formal run; if the ext-op turns out not to drive AW on this
     * bitstream, this divisor is wrong and the gate would then be comparing
     * n against 2n. The raw counts go out untouched in dev_bstat_aw_fire so
     * the ratio is checkable from the CSV without rerunning anything. */
    m.dev_resp   = dev ? (wr ? (L.d.bstat_aw_fire / 2) : L.d.bstat_ar_fire) : 0;
    m.dev_dcoh_frac = dev ? dcoh_frac : 0.0;
    m.dev_cleanup_ok = dev ? (cleanup_ok && L.d.identities_ok &&
                              L.d.status_bad == 0 && L.d.cycles_ovfl == 0) : 1;
    m.solo_cas_rd = solo_dis;
    m.loaded_cas_rd = loaded_rate;
    m.parked_net_bps = (parked && !qpass && press_s > 0.0 && box_ok)
                     ? net_cas_sel * 64.0 / press_s : 0.0;
    /* THE BLIND TEST MUST COVER EVERY WITNESS IT PROTECTS. db_gates() forms
     * `blind` from m.ambient_dir_rate / m.probe_rate, and then declines to
     * judge the DIR, CAS *and* HITME per-op ratios when it is set. But the
     * HitMe ratio has its OWN ambient, and on 2026-09-01 it was the larger of
     * the two by up to 60x: six Phase-0 cells came back not-blind on a DIR
     * ambient of 0.6-5 kop/s while their HITME ambient ran at 12-118 kop/s
     * against a 128-sample device probe, and G_PATH fired on a HitMe ratio of
     * 0.32-4.68 for probes whose 397-450 ns solo latency says plainly that no
     * cache answered them. Feeding the LARGER of the two rates in is what
     * makes "the ambient is too big for these ratios to mean anything" true of
     * all three. The published ambient_dir_per_s / ambient_hit_per_s columns
     * are untouched -- they are the two rates, separately, for the record. */
    m.ambient_dir_rate = (isfinite(amb_hit_s) && amb_hit_s > amb_dir_s)
                       ? amb_hit_s : amb_dir_s;
    m.ambient_cas_rate = amb_sel_s;
    m.probe_rate = solo_ns > 0.0 ? solo_ops / solo_ns * 1e9 : 0.0;
    m.witness_pass = !qpass;
    m.inherited = 0;

    rw_meas_t rm;
    memset(&rm, 0, sizeof(rm));
    rm.fig  = c.fig;
    rm.path = c.path;
    rm.pressure_socket = press_pool_socket(c.sock);
    rm.probe_cpu_in_press = 0;
    for (int i = 0; i < nw; i++)
        if (g_press_cpu[c.sock][i] == g_probe_cpu) rm.probe_cpu_in_press = 1;
    rm.pressure_dir = c.sdir;
    rm.probe_dir    = c.pdir;
    rm.net_cas_sel     = net_cas_sel;
    rm.net_cas_opp     = net_cas_opp;
    rm.net_cas_sel_raw = net_cas_sel_raw;
    rm.probe_own_cas_sel = probe_own_sel;
    rm.x_from_sel  = 1;      /* dram_bps was built from ssel, above           */
    rm.x_probe_subtracted = x_subtracted;
    rm.parked      = parked;
    rm.witness_pass = !qpass;

    /* G_PROBE_DIR: the string the branch that ACTUALLY ran produced. */
    rm.ran_completion = L.ran_completion;
    /* G_PROBE_OPCODE: what we asked for, and what the Phase-0 capture saw on
     * the wire for this (probe_dir, path). A NULL observed FAILS -- an opcode
     * nobody captured may not be named in a figure. */
    rm.opcode_requested = rw_probe_opcode(c.pdir, c.path);
    rm.opcode_observed  = g_opcode_obs[c.pdir][dev ? 1 : 0];
    /* G_PROBE_MEDIA: both directions, so the gate can check that a write probe
     * wrote more than it read. */
    rm.probe_cas_rd_per_op = (c.pdir == RW_DIR_READ) ? probe_cas : probe_cas_opp;
    rm.probe_cas_wr_per_op = (c.pdir == RW_DIR_WRITE) ? probe_cas : probe_cas_opp;
    rm.probe_media_blind   = !(m.probe_rate > 0.0) ||
                             (m.ambient_dir_rate / m.probe_rate >
                              g_thr.witness_ambient_frac);
    rm.state_ok    = L.state_ok && A.state_ok && B.state_ok;
    rm.data_ok     = L.data_ok  && A.data_ok  && B.data_ok;
    rm.complete_ok = L.complete_ok && A.complete_ok && B.complete_ok;
    rm.pmon_unavail = gd_pmon_unavailable(g_pmon[c.sock]);

    /* A starved worker or a park timeout is a measurement-validity failure of
     * the RATE the cell claims. A WRAP is worse and must never happen: the
     * pool runs with no_wrap = 1, so a non-zero count means the contract
     * itself broke. */
    unsigned gates = rw_gates(&m, &rm, &g_thr);
    if (L.press_starved || L.press_rc != 0 || L.press_wraps) gates |= DB_G_RATE;
    if (db_pool_gate_flags(g_pool[c.sock]) & DB_G_DISJOINT) gates |= DB_G_DISJOINT;
    if (!dev && (L.p.wrapped || A.p.wrapped || B.p.wrapped)) gates |= DB_G_PATH;

    /* ---- the row ---------------------------------------------------------- */
    char cset_s[256], pvec_s[512], cvec_s[512], plan_s[512];
    fmt_vec_i(cset_s, sizeof(cset_s), g_cset[c.sock].cha, nc);
    fmt_vec_d(pvec_s, sizeof(pvec_s), pvec, nc);
    fmt_vec_d(cvec_s, sizeof(cvec_s), cvec, nc);
    fmt_vec_d(plan_s, sizeof(plan_s), plan_vec, nc);

    rw_row_t r;
    rw_row_init(&r);
    r.fig = c.fig;
    r.probe_dir    = c.pdir;
    r.pressure_dir = c.sdir;
    /* EMPTY when nothing was captured, never the requested name. */
    r.probe_opcode_observed = rm.opcode_observed ? rm.opcode_observed : "";
    r.pressure_requester_kind   = "host_core";
    r.pressure_requester_socket = rm.pressure_socket;

    r.db.run_id = g_run_id;
    r.db.logical_cell_id = cell_id;
    r.db.rep = c.rep;
    r.db.path = c.path;
    r.db.requester_socket = db_path_requester_socket(c.path);
    r.db.home_socket = c.sock;
    r.db.rel = c.rel;
    r.db.imc_box_m = g_box_m;
    r.db.pressure_imc_box = c.box;
    r.db.common_cha_set = cset_s;
    r.db.probe_cha_vector = pvec_s;
    r.db.pressure_cha_vector = cvec_s;
    r.db.rate_level = rung;
    r.db.target_dram_gbps = parked ? 0.0 : c.target_bps / 1e9;
    r.db.pressure_dram_gbps = dram_bps / 1e9;
    r.db.pressure_completed_ops = L.press_lines;
    r.db.phase_time_ns = (double)L.w.wall_ns;
    r.db.net_dir_lookup = qpass ? NAN : cha_set_sum(&c, &net, GD_CHA_B_DIR_LOOKUP);
    r.db.net_hitme_hit  = qpass ? NAN : cha_set_sum(&c, &net, GD_CHA_B_HITME_HIT);
    r.db.net_imc_cas_rd = qpass ? NAN
                        : (double)gd_win_imc_box(&net, c.box, GD_IMC_B_CAS_RD, NULL);
    r.db.net_m2m_reads  = gd_pmon_no_m2m(g_pmon[c.sock]) ? NAN
                        : (double)gd_win_m2m_sum(&net, GD_M2M_IMC_READS);
    r.db.solo_before_ns = A.probe_p50_ns;
    r.db.loaded_latency_ns = L.probe_p50_ns;
    r.db.solo_after_ns = B.probe_p50_ns;
    r.db.solo_interp_ns = solo_interp;
    r.db.delta_latency_ns = delta_ns;
    r.db.device_cmds = dev ? L.d.issued : 0;
    /* AR fires on a read window, AW on a write one. Publishing AR for a write
     * arm would print a hard 0 next to a device that issued thousands of
     * writes. */
    r.db.device_bstat = dev ? (wr ? L.d.bstat_aw_fire : L.d.bstat_ar_fire) : 0;
    /* EMPTY on the write arm: the oracle is a re-read and cannot be run there
     * (see above). A 0 would read as "measured, and nothing allocated". */
    r.db.device_dcoh = (dev && !wr) ? dcoh_frac : NAN;
    r.db.gate_mask = gates;
    r.db.admitted = (gates == 0);
    r.db.reject_reason = rw_reject_reason(gates);
    r.db.git_sha = "";
    r.db.host_id = g_topo.cpu_model;
    r.db.boot_id = g_topo.boot_id;
    r.db.mapping_epoch = g_epoch;
    r.db.map_sha = g_map_sha;
    r.db.imc_model_id = gd_map_terms_id(&g_imc);
    r.db.pass_id = pass_id;
    r.db.cell_seq = g_cell_seq;
    r.db.order_idx = c.order_idx;
    r.db.probe_cpu = dev ? -1 : g_probe_cpu;
    r.db.pressure_cpu_n = nw;
    r.db.imc_box_d = g_box_d;
    r.db.cha_set_id = g_cset[c.sock].set_id;
    r.db.cha_weight_id = g_cset[c.sock].set_id;
    r.db.probe_pool_id = ps[1].id;
    r.db.pressure_pool_id = parked ? 0 : pwhole.id;
    r.db.pool_window_set_id = db_pool_window_set_id(g_pool[c.sock]);
    r.db.rate_level_idx = c.rate_idx;
    r.db.pressure_target_frac = c.target_frac;
    r.db.pressure_achieved_mops = press_mops;
    /* THE THREE SCALARS ARE THE ONES THE GATES JUDGED, so they always agree
     * with `cha_witness` and with gate_mask. The vectors carry both readings
     * side by side: `pressure_cha_vector` is always the measured directory
     * census, `pressure_cha_planned` always the pool's line count, and
     * raw/cha_census.csv has the per-CHA detail including the CHAs outside C. */
    r.db.pressure_cha_leak = m.cha_leak;
    r.db.pressure_cha_maxdev = m.cha_maxdev;
    r.db.pressure_cha_zero_members = m.cha_zero_members;
    r.db.imc_target_share = imc_share;
    r.db.imc_other_share = imc_other;
    r.db.probe_samples = (long)L.probe_ops;
    r.db.probe_dir_per_op = probe_dir;
    r.db.probe_hit_per_op = probe_hit;
    r.db.probe_cas_per_op = probe_cas;
    r.db.ambient_ns = amb_ns;
    r.db.ambient_dir_per_s = amb_dir_s;
    r.db.ambient_hit_per_s = amb_hit_s;
    r.db.ambient_cas_per_s = amb_sel_s;
    r.db.witness_blind = !(m.probe_rate > 0.0) ||
                         (m.ambient_dir_rate / m.probe_rate >
                          g_thr.witness_ambient_frac);
    r.db.parked_net_gbps = parked ? m.parked_net_bps / 1e9 : NAN;
    r.db.loaded_p25_ns = L.probe_p25_ns;
    r.db.loaded_p50_ns = L.probe_p50_ns;
    r.db.loaded_p75_ns = L.probe_p75_ns;
    r.db.loaded_p95_ns = L.probe_p95_ns;
    r.db.loaded_p99_ns = L.probe_p99_ns;
    r.db.solo_before_p25_ns = A.probe_p25_ns;
    r.db.solo_before_p75_ns = A.probe_p75_ns;
    r.db.solo_after_p25_ns = B.probe_p25_ns;
    r.db.solo_after_p75_ns = B.probe_p75_ns;
    r.db.net_imc_cas_wr = qpass ? NAN
                        : (double)gd_win_imc_box(&net, c.box, GD_IMC_B_CAS_WR, NULL);
    r.db.net_imc_rpq_inserts = (double)gd_win_imc_box(&net, c.box, GD_IMC_B_RPQ_INS, NULL);
    r.db.net_imc_rpq_occupancy = NAN;
    r.db.cha_tor_inserts   = NAN;
    r.db.cha_tor_occupancy = NAN;
    r.db.device_resp = dev ? L.d.bstat_ops_done : 0;
    r.db.device_cleanup_ok = m.dev_cleanup_ok;
    r.db.probe_core_khz = g_core_khz > 0 ? (double)g_core_khz : NAN;
    r.db.pf_0x1a4 = g_pf_1a4;
    r.db.witness_pass = !qpass;

    r.pressure_cha_planned = plan_s;
    r.opposite_gbps   = opp_bps / 1e9;
    r.net_imc_cas_opp = net_cas_opp;
    r.press_group     = (int)g_press_group;
    r.press_starved   = L.press_starved;
    r.press_wraps     = L.press_wraps;
    r.net_imc_cas_sel_raw = net_cas_sel_raw;
    r.probe_own_cas_sel   = qpass ? NAN : probe_own_sel;
    r.probe_own_cas_opp   = qpass ? NAN : probe_own_opp;
    r.probe_state_ok      = rm.state_ok;
    r.probe_data_ok       = rm.data_ok;
    r.probe_complete_ok   = rm.complete_ok;
    if (dev && wr) {
        r.dev_bstat_aw_fire = L.d.bstat_aw_fire;
        r.dev_bstat_w_fire  = L.d.bstat_w_fire;
        r.dev_bstat_b_fire  = L.d.bstat_b_fire;
        r.dev_barrier_bad   = L.d.barrier_bad;
    }
    /* TWO ADMISSIONS. A queue counter that never opened kills the queue
     * attribution and NOT the latency point, so RW_G_PMON_AVAIL is outside
     * RW_G_CURVE. The reducer owns the cross-pass half of pmon_admitted and
     * can only clear this, never set it. */
    r.curve_admitted = ((gates & RW_G_CURVE) == 0);
    r.pmon_admitted  = ((gates & (RW_G_CURVE | RW_G_PMON_AVAIL)) == 0);

    char rowbuf[8192];
    int need = rw_row_fmt(&r, rowbuf, sizeof(rowbuf));
    if (need < 0 || need >= (int)sizeof(rowbuf)) {
        fprintf(stderr, "%s: CSV row did not fit (%d bytes)\n", cell_id, need);
        free(probe_pa);
        return -1;
    }
    plat_report_csv_row(g_ctx->rep, "%s", rowbuf);

    /* ---- the long-form raw dump, EVERY pass and EVERY window ------------
     * The wide raw files below stay base-pass-only (they are the placement
     * evidence, and only `base` carries CAS). These do not: the queue passes
     * are the whole point of rev 2, and a queue counter that is never written
     * out cannot be matched, corrected or argued with. */
    {
        const struct { const char *nm; const rw_win_run_t *r; } wins[5] = {
            { "solo_before",    &A  }, { "ambient_before", &Z1 },
            { "loaded",         &L  }, { "solo_after",     &B  },
            { "ambient_after",  &Z2 },
        };
        for (int i = 0; i < 5; i++) {
            raw_pmon_window(cell_id, pass_id, c.pass, c.pdir, c.sdir, c.sock,
                            wins[i].nm, &wins[i].r->w);
            raw_upi(cell_id, pass_id, c.pass, wins[i].nm, &wins[i].r->w);
        }
        raw_pmon_net(cell_id, pass_id, c.pass, c.box, &net,
                     (double)L.press_lines);
        if (dev) raw_bstat(cell_id, pass_id, "loaded", &L.d);
        if (g_smp_csv) {
            /* One row per timed window, carrying the sample count, the
             * distribution and the write-probe evidence -- the per-sample
             * detail the plan asks for, at the granularity this probe
             * actually keeps (plat_samples owns the individual samples and
             * writes them under its own label). */
            for (int i = 0; i < 5; i += 2) {
                const rw_win_run_t *r = wins[i].r;
                if (r->probe_ops == 0) continue;
                fprintf(g_smp_csv,
                        "%s,%s,%s,%s,%s,%s,%s,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,"
                        "%ld,%ld,%ld,%ld,%d,%d,%d,%s\n",
                        g_run_id, cell_id, pass_id, wins[i].nm,
                        rw_dir_name(c.pdir), rw_dir_name(c.sdir),
                        rw_probe_completion(c.pdir, c.path),
                        (unsigned long long)r->probe_ops,
                        r->probe_p25_ns, r->probe_p50_ns, r->probe_p75_ns,
                        r->probe_p95_ns, r->probe_p99_ns,
                        r->resident_checked, r->resident_hits,
                        r->verify_checked, r->verify_bad,
                        r->state_ok, r->data_ok, r->complete_ok,
                        r->ran_completion ? r->ran_completion : "");
            }
        }
    }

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
        int idx_in_c[PLAT_CHA_MAX];
        for (int i = 0; i < PLAT_CHA_MAX; i++) idx_in_c[i] = -1;
        for (int i = 0; i < nc; i++) idx_in_c[g_cset[c.sock].cha[i]] = i;
        for (int ch = 0; ch < PLAT_CHA_MAX; ch++) {
            const long long dl = (long long)gd_win_cha_at(&net, ch, GD_CHA_B_DIR_LOOKUP);
            const long long hh = (long long)gd_win_cha_at(&net, ch, GD_CHA_B_HITME_HIT);
            const int k = idx_in_c[ch];
            if (k < 0 && dl == 0 && hh == 0) continue;
            fprintf(g_cha_csv, "%s,%s,%s,%ld,%d,%d,%d,%lld,%lld,%.6f\n",
                    g_run_id, cell_id, pass_id, g_cell_seq, c.rep, ch,
                    k >= 0 ? 1 : 0, dl, hh, k >= 0 ? cvec[k] : 0.0);
        }
    }

    plat_report_say(g_ctx->rep,
        "  %-40s %-14s solo %8.1f/%8.1f  loaded %8.1f  delta %+8.2f ns  "
        "x %6.2f %s (opp %6.2f, offered %6.2f)  dir/op %5.2f  cha %s leak %5.3f"
        "  gates 0x%06x%s\n",
        cell_id, pass_id, A.probe_p50_ns, B.probe_p50_ns, L.probe_p50_ns,
        delta_ns, dram_bps / 1e9, rw_x_witness(c.sdir), opp_bps / 1e9,
        offered_bps / 1e9, probe_dir, rw_cha_witness(c.sdir), m.cha_leak, gates,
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

    /* Whether the BAR is needed is a function of --probe-paths, and preflight
     * runs inside exp_init, so the decision comes from raw argv first. */
    {
        const char *paths = g_paths_s;
        for (int i = 1; i + 1 < argc; i++)
            if (!strcmp(argv[i], "--probe-paths")) paths = argv[i + 1];
        if (strstr(paths, "InterD") || strstr(paths, "InterCD")) {
            PRE.need_bar = 1;
            PRE.bdf = g_bdf;
            for (int i = 1; i + 1 < argc; i++)
                if (!strcmp(argv[i], "--bdf")) PRE.bdf = argv[i + 1];
        }
    }

    g_ctx = exp_init(argc, argv, "dram_rw_bwlat_probe",
                     "cold-read latency against verified DRAM read OR write "
                     "bandwidth, four paths x same/different IMC "
                     "(ds 2026-08-31-dram-bwlat-path2-path4)", OPTS, &PRE);
    if (!g_ctx) return 1;

    if (g_ctx->out_dir) {
        const char *b = strrchr(g_ctx->out_dir, '/');
        snprintf(g_run_id, sizeof(g_run_id), "%s", b ? b + 1 : g_ctx->out_dir);
    } else {
        snprintf(g_run_id, sizeof(g_run_id), "%s", "no-out-dir");
    }

    /* ---- axis parsing ---------------------------------------------------- */
    rw_fig_t figs[RW_FIG_N];
    int nfig = 0;
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", g_figs_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (nfig >= RW_FIG_N || rw_fig_parse(t, &figs[nfig]) != 0) {
                fprintf(stderr, "REFUSED: --figures token \"%s\" is not path2 or "
                                "path4\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            nfig++;
        }
    }
    /* TWO INDEPENDENT DIRECTION AXES (ds §2). Parsed separately and never
     * folded: --probe-dirs read --pressure-dirs write is a legal, and the most
     * interesting, quarter of the matrix. */
    rw_dir_t pdirs[RW_DIR_N];
    int npdir = 0;
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", g_pdirs_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (npdir >= RW_DIR_N || rw_dir_parse(t, &pdirs[npdir]) != 0) {
                fprintf(stderr, "REFUSED: --probe-dirs token \"%s\" is not read "
                                "or write\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            npdir++;
        }
    }
    rw_dir_t sdirs[RW_DIR_N];
    int nsdir = 0;
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", g_sdirs_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (nsdir >= RW_DIR_N || rw_dir_parse(t, &sdirs[nsdir]) != 0) {
                fprintf(stderr, "REFUSED: --pressure-dirs token \"%s\" is not read "
                                "or write\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            nsdir++;
        }
    }
    /* The physical PMON passes to run for each logical cell (ds §5.2). */
    gd_pass_t passes[GD_PASS_N];
    int npass = 0;
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", g_passes_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (npass >= GD_PASS_N || gd_pass_parse(t, &passes[npass]) != 0) {
                fprintf(stderr, "REFUSED: --passes token \"%s\" is not base, "
                                "queue_read, queue_write or deep\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            npass++;
        }
        int has_base = 0;
        for (int i = 0; i < npass; i++) if (passes[i] == GD_PASS_BASE) has_base = 1;
        if (!has_base) {
            /* Without `base` there is no CAS, so no x axis and no curve -- the
             * queue numbers would have nothing to be matched against. */
            fprintf(stderr, "REFUSED: --passes must include base; the queue "
                            "passes carry no latency curve and nothing to "
                            "match their anchors to\n");
            return exp_finish(g_ctx) ? 1 : 1;
        }
    }
    /* The rungs `deep` runs on. It is the only pass that is not run at every
     * rung, so its rung list is explicit and pre-registered rather than
     * derived. */
    double deep_rungs[16];
    int ndeep = 0;
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", g_deep_rungs_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (ndeep >= 16 || db_rung_parse(t, &deep_rungs[ndeep]) != 0) {
                fprintf(stderr, "REFUSED: --deep-rungs token \"%s\" is not a "
                                "rung name\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            ndeep++;
        }
    }
    /* The Phase-0 capture's answer, one string per (probe_dir, requester).
     * NOT defaulted to the requested opcode: that would make G_PROBE_OPCODE
     * compare a string with itself and pass unconditionally, which is the one
     * way this gate can be worse than useless. Absent means absent. */
    if (g_opcode_obs_s) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s", g_opcode_obs_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            char *eq = strchr(t, '=');
            if (!eq) continue;
            *eq = 0;
            const char *v = strdup(eq + 1);
            if (!strcmp(t, "hostread"))       g_opcode_obs[RW_DIR_READ][0]  = v;
            else if (!strcmp(t, "hostwrite")) g_opcode_obs[RW_DIR_WRITE][0] = v;
            else if (!strcmp(t, "devread"))   g_opcode_obs[RW_DIR_READ][1]  = v;
            else if (!strcmp(t, "devwrite"))  g_opcode_obs[RW_DIR_WRITE][1] = v;
            else {
                fprintf(stderr, "REFUSED: --opcode-observed key \"%s\" is not "
                                "hostread/hostwrite/devread/devwrite\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            if (strstr(v, "WrCur")) {
                /* ds §2.1 / §9 item 16. It is not reachable on this IP, so a
                 * capture claiming it is a mislabelled capture. */
                fprintf(stderr, "REFUSED: --opcode-observed says WrCur, which is "
                                "a CXL 3.0 opcode this CXL 1.1/2.0 IP cannot "
                                "emit (doc/fpga_spec.md §4.7). The full-line "
                                "non-allocating device write is WOWrInvF.\n");
                return exp_finish(g_ctx) ? 1 : 1;
            }
        }
    }
    db_path_t paths[DB_PATH_N];
    int npath = 0;
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", g_paths_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (npath >= DB_PATH_N || db_path_parse(t, &paths[npath]) != 0) {
                fprintf(stderr, "REFUSED: --probe-paths token \"%s\" is not one of "
                                "IntraC,InterC,InterD,InterCD\n", t);
                return exp_finish(g_ctx) ? 1 : 1;
            }
            npath++;
        }
    }
    /* A path that belongs to no selected figure would be run and then have no
     * figure to be drawn in. Drop it by name, loudly. */
    {
        db_path_t keep[DB_PATH_N];
        int nk = 0;
        for (int i = 0; i < npath; i++) {
            int in = 0;
            for (int f = 0; f < nfig; f++) if (rw_path_in_fig(figs[f], paths[i])) in = 1;
            if (in) keep[nk++] = paths[i];
            else fprintf(stderr, "NOTE: --probe-paths %s belongs to figure %s, "
                                 "which --figures did not select; dropped\n",
                         db_path_name(paths[i]),
                         rw_fig_name(rw_fig_of_path(paths[i])));
        }
        if (nk == 0) {
            fprintf(stderr, "REFUSED: no selected probe path belongs to a "
                            "selected figure\n");
            return exp_finish(g_ctx) ? 1 : 1;
        }
        memcpy(paths, keep, sizeof(keep[0]) * (size_t)nk);
        npath = nk;
    }
    db_imc_rel_t rels[DB_IMC_REL_N];
    int nrel = 0;
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s", g_rels_s);
        char *save = NULL;
        for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            if (nrel >= DB_IMC_REL_N || db_imc_rel_parse(t, &rels[nrel]) != 0) {
                fprintf(stderr, "REFUSED: --imc-rels token \"%s\" is not same or "
                                "diff (SS/SD/DS/DD belong to cha_imc_bottleneck, "
                                "and there is no `mixed` arm in this design)\n", t);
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
            fprintf(stderr, "REFUSED: --imc-terms disagrees with the ds term set; "
                            "the pool would be built on an unverified "
                            "PA->imc_box model\n");
            return exp_finish(g_ctx) ? 1 : 1;
        }
    }
    if (g_press_group <= 0) {
        fprintf(stderr, "REFUSED: --press-group must be positive\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }
    if (g_press_group > RW_PRESS_GROUP_WR_MAX) {
        /* Both panels must be paced with ONE token size, or the read/write
         * knee comparison compares the pacer (ds §4 Phase 0). */
        fprintf(stderr, "REFUSED: --press-group %lld exceeds the write token "
                        "ceiling %d, and the two panels must share one token "
                        "size\n", g_press_group, RW_PRESS_GROUP_WR_MAX);
        return exp_finish(g_ctx) ? 1 : 1;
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
        fprintf(stderr, "REFUSED: the two pressure pools have %d and %d workers; "
                        "path2 and path4 must put the same number of awake cores "
                        "behind their cells\n", g_npress[0], g_npress[1]);
        return exp_finish(g_ctx) ? 1 : 1;
    }
    for (int s = 0; s < DB_NSOCK; s++)
        for (int i = 0; i < g_npress[s]; i++)
            if (g_press_cpu[s][i] == g_probe_cpu) {
                fprintf(stderr, "REFUSED: --probe-cpu %d is also a socket-%d "
                                "pressure worker; the probe would time a core "
                                "that is issuing the load it is measuring\n",
                        g_probe_cpu, s);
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
    /* G_TOPOLOGY judges the cpus the run USED, so the cpu -> socket map has to
     * come from the machine (plat_cpu_pkg reads
     * /sys/devices/system/cpu/cpuN/topology/physical_package_id), not from the
     * flag's name. */
    g_ncpu = offline ? 128 : (int)sysconf(_SC_NPROCESSORS_CONF);
    if (g_ncpu < 0) g_ncpu = 0;
    if (g_ncpu > (int)(sizeof(g_cpu_sock) / sizeof(g_cpu_sock[0])))
        g_ncpu = (int)(sizeof(g_cpu_sock) / sizeof(g_cpu_sock[0]));
    for (int i = 0; i < g_ncpu; i++) g_cpu_sock[i] = offline ? (i / 32) % 2 : plat_cpu_pkg(i);
    for (int s = 0; s < DB_NSOCK; s++) {
        int bad = -1;
        for (int i = 0; i < g_npress[s]; i++) {
            const int cpu = g_press_cpu[s][i];
            if (cpu < 0 || cpu >= g_ncpu || g_cpu_sock[cpu] != s) { bad = cpu; break; }
        }
        if (bad >= 0) {
            fprintf(stderr, "REFUSED: --press-cpus-s%d names cpu %d, which this "
                            "machine puts on socket %d; the pressure must be "
                            "home-local in every cell (ds §3.1)\n",
                    s, bad, (bad >= 0 && bad < g_ncpu) ? g_cpu_sock[bad] : -1);
            return exp_finish(g_ctx) ? 1 : 1;
        }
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
                        "box %d; the `diff` arm is unbuildable in principle on "
                        "this topology\n", g_box_m);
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
                        "s1read_m=24.1,s1read_d=23.8,s1write_m=..,...\n");
        return exp_finish(g_ctx) ? 1 : 1;
    }

    /* ---- the manifest ---------------------------------------------------- */
    char termbuf[128];
    plat_report_kv(g_ctx->rep, "label", "%s", g_label);
    plat_report_kv(g_ctx->rep, "experiment_id", "%s", RW_EXPERIMENT_ID);
    plat_report_kv_int(g_ctx->rep, "rw_schema_version", RW_SCHEMA_VERSION);
    plat_report_kv_int(g_ctx->rep, "db_schema_version", DB_SCHEMA_VERSION);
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
    plat_report_kv(g_ctx->rep, "figures", "%s", g_figs_s);
    plat_report_kv(g_ctx->rep, "probe_dirs", "%s", g_pdirs_s);
    plat_report_kv(g_ctx->rep, "pressure_dirs", "%s", g_sdirs_s);
    plat_report_kv(g_ctx->rep, "pmon_passes", "%s", g_passes_s);
    plat_report_kv(g_ctx->rep, "deep_rungs", "%s", g_deep_rungs_s);
    plat_report_kv_int(g_ctx->rep, "host_write_probe_slice_lines",
                       (long long)g_wprobe_lines);
    plat_report_kv(g_ctx->rep, "host_write_probe_fence", "%s", "sfence");
    plat_report_kv_int(g_ctx->rep, "wprobe_resident_k", g_wprobe_resident_k);
    plat_report_kv_dbl(g_ctx->rep, "wprobe_resident_ns", g_wprobe_resident_ns);
    /* The four requested opcodes, and what the Phase-0 capture actually saw.
     * A blank `observed` is the honest record of "never captured", and
     * G_PROBE_OPCODE fails every cell of that arm until it is filled. */
    {
        static const char *k[RW_DIR_N][2] = {
            { "hostread", "devread" }, { "hostwrite", "devwrite" } };
        static const db_path_t rep_path[2] = { DB_PATH_INTRAC, DB_PATH_INTERD };
        for (int d = 0; d < RW_DIR_N; d++)
            for (int i = 0; i < 2; i++) {
                char key[96];
                snprintf(key, sizeof(key), "probe_opcode_requested_%s", k[d][i]);
                plat_report_kv(g_ctx->rep, key, "%s",
                               rw_probe_opcode((rw_dir_t)d, rep_path[i]));
                snprintf(key, sizeof(key), "probe_opcode_observed_%s", k[d][i]);
                plat_report_kv(g_ctx->rep, key, "%s",
                               g_opcode_obs[d][i] ? g_opcode_obs[d][i] : "");
                snprintf(key, sizeof(key), "probe_completion_%s", k[d][i]);
                plat_report_kv(g_ctx->rep, key, "%s",
                               rw_probe_completion((rw_dir_t)d, rep_path[i]));
            }
    }
    plat_report_kv(g_ctx->rep, "probe_paths", "%s", g_paths_s);
    plat_report_kv(g_ctx->rep, "imc_rels", "%s", g_rels_s);
    plat_report_kv(g_ctx->rep, "rate_levels", "%s", g_rates_s);
    plat_report_kv(g_ctx->rep, "press_cpus_s0", "%s", g_press_s0_s);
    plat_report_kv(g_ctx->rep, "press_cpus_s1", "%s", g_press_s1_s);
    plat_report_kv_int(g_ctx->rep, "imc_box_m", g_box_m);
    plat_report_kv_int(g_ctx->rep, "imc_box_d_resolved", g_box_d);
    plat_report_kv_int(g_ctx->rep, "press_worker_n", g_npress[0]);
    plat_report_kv_int(g_ctx->rep, "press_group", (long long)g_press_group);
    plat_report_kv_int(g_ctx->rep, "probe_cpu", g_probe_cpu);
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
    plat_report_csv_header(g_ctx->rep, RW_CSV_HEADER);

    plat_report_say(g_ctx->rep,
        "dram_rw_bwlat: figures=%s probe_dirs=%s pressure_dirs=%s paths=%s "
        "rels=%s rates=%s\n"
        "  passes=%s (deep on %s)\n"
        "  IMC M=%d D=%d, |C|=%d/%d (s0/s1), probe cpu %d, %d pressure cores "
        "per socket, token %lld lines\n"
        "  arena %lld MiB of %s pages per socket, host read samples=%lld x "
        "hops=%lld, host write lines=%lld, device samples=%lld, reps=%lld\n",
        g_figs_s, g_pdirs_s, g_sdirs_s, g_paths_s, g_rels_s, g_rates_s,
        g_passes_s, g_deep_rungs_s, g_box_m, g_box_d,
        g_cset[0].n, g_cset[1].n, g_probe_cpu, g_npress[0], g_press_group,
        g_arena_mib, g_page_s, g_samples, g_hops, g_wprobe_lines,
        g_dev_samples, g_reps);

    if (g_ctx->dry_run) {
        plat_report_say(g_ctx->rep,
            "dry run: %d probe_dirs x %d pressure_dirs x %d paths x %d rels x "
            "%d rates x %lld reps = %lld base cells (x %d passes), "
            "no allocation, no counters, no device.\n",
            npdir, nsdir, npath, nrel, nrate, g_reps,
            (long long)npdir * nsdir * npath * nrel * nrate * g_reps, npass);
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
        /* EVERY CHA, not only C's members. `cha_leak` says how much of the
         * directory traffic landed outside the common set; without the
         * out-of-C rows nobody can ask WHICH CHAs it landed on, and a leak
         * that sits at the 5 % gate is exactly the case where that is the
         * question. */
        if (g_cha_csv)
            fprintf(g_cha_csv, "run_id,logical_cell_id,pass_id,cell_seq,rep,"
                               "cha_id,in_c,net_dir_lookup,net_hitme_hit,"
                               "share_in_c\n");
        g_win_csv = plat_report_raw(g_ctx->rep, "pool_windows.csv");
        g_line_csv = plat_report_raw(g_ctx->rep, "pool_lines.csv");

        /* ds §7: the long-form PMON dump. The column list is frozen there and
         * mirrored by the reducer, so adding a column is a schema bump. */
        g_pmw_csv = plat_report_raw(g_ctx->rep, "pmon_windows.csv");
        if (g_pmw_csv)
            fprintf(g_pmw_csv,
                    "run_id,logical_cell_id,probe_dir,pressure_dir,pass_id,"
                    "window,domain,socket,box,unit,cha_or_link,"
                    "event_name,event,umask,ext,"
                    "raw_start,raw_end,raw_delta,duration_ns,"
                    "available,source,notes\n");
        g_pmn_csv = plat_report_raw(g_ctx->rep, "pmon_net.csv");
        if (g_pmn_csv)
            fprintf(g_pmn_csv,
                    "run_id,logical_cell_id,pass_id,domain,box,metric,"
                    "numerator,denominator,value,pressure_ops,"
                    "formula_version,notes\n");
        g_upi_csv = plat_report_raw(g_ctx->rep, "upi_boxes.csv");
        if (g_upi_csv)
            fprintf(g_upi_csv,
                    "run_id,logical_cell_id,pass_id,window,socket,link,"
                    "duration_ns,slot0,slot1,slot2,slot3\n");
        g_bst_csv = plat_report_raw(g_ctx->rep, "device_bstat.csv");
        if (g_bst_csv)
            fprintf(g_bst_csv,
                    "run_id,logical_cell_id,pass_id,window,issued,"
                    "ar_fire,aw_fire,w_fire,b_fire,aw_stall,w_stall,"
                    "samples,status_bad,cycles_ovfl,identities_ok,"
                    "barrier_bad,why\n");
        g_smp_csv = plat_report_raw(g_ctx->rep, "probe_samples.csv");
        if (g_smp_csv)
            fprintf(g_smp_csv,
                    "run_id,logical_cell_id,pass_id,window,probe_dir,"
                    "pressure_dir,probe_completion,probe_ops,"
                    "p25_ns,p50_ns,p75_ns,p95_ns,p99_ns,"
                    "resident_checked,resident_hits,verify_checked,verify_bad,"
                    "state_ok,data_ok,complete_ok,ran_completion\n");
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
    /* Before ANYTHING is timed: every CLOCKTICKS-derived figure here is in
     * uncore cycles, and DVFS alone can invert a near-vs-far comparison. */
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
        /* PIN THE PROBE CORE'S CLOCK. The `diff` arm's whole effect is ~15 ns
         * on a ~120 ns access, and an unpinned core wandered 113-125 ns across
         * one nine-cell smoke -- most of the effect being measured. */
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
     * runs ballast in every window so the awake-core count never changes.
     *
     * no_wrap = 1 (ds §3.4): at most one touch per line. A second touch is a
     * hit in the worker's own cache on the read arm and a desynchronised byte
     * account on the write arm, and both inflate the offered rate G_RATE
     * judges. Running out is starvation, which voids the cell. */
    for (int s = 0; s < DB_NSOCK; s++) {
        rw_press_cfg_t pr = {
            .nworker = g_npress[s], .cpus = g_press_cpu[s],
            .group = (int)g_press_group, .pin_freq = 1, .prefetch_off = 1,
            .wr_pattern = 0xA5A5A5A5A5A5A5A5ull, .no_wrap = 1
        };
        if (rw_press_start(&g_press[s], &pr) != 0) {
            fprintf(stderr, "REFUSED: socket-%d pressure pool would not start\n", s);
            goto out_press;
        }
    }

    for (int s = 0; s < DB_NSOCK; s++)
        if (g_pool[s]) db_pool_prewalk(g_pool[s]);

    /* THE DRAIN. plat_buf_alloc write-touches every page of the arena, so the
     * build leaves a gigabyte of dirty lines on their way to memory and the
     * prewalk adds a full TLB walk on top. Without it the FIRST cell's solo
     * windows read 7.7 directory lookups per probe op where every later cell
     * read 1.09. This is a transient to wait out, not a gate to relax. */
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

    /* ---- the ladder --------------------------------------------------------- */
    rc = 0;
    {
        const gd_pass_t pass = GD_PASS_BASE;
        if (switch_pass(cha, pass) != 0) { rc = 1; goto out_pmon; }
        {
            const int s0 = g_sock_used[0] ? 0 : 1;
            plat_report_kv_int(g_ctx->rep, "pmon_unavailable",
                               gd_pmon_unavailable(g_pmon[s0]));
            plat_report_kv_bool(g_ctx->rep, "pmon_no_m2m",
                                gd_pmon_no_m2m(g_pmon[s0]));
            plat_report_kv_int(g_ctx->rep, "pmon_upi_links_s0",
                               gd_pmon_nupi(g_pmon[s0], 0));
            plat_report_kv_int(g_ctx->rep, "pmon_upi_links_s1",
                               gd_pmon_nupi(g_pmon[s0], 1));
            /* THE EVENT MANIFEST COVERS EVERY PASS THIS RUN WILL PROGRAM, not
             * only the one that happens to be loaded now. A reader of
             * pmon_events.json has to be able to see the table behind a
             * queue_write column without rerunning anything (ds §7). */
            if (g_ctx->out_dir) {
                FILE *ef = plat_report_raw(g_ctx->rep, "pmon_events.txt");
                if (ef) {
                    for (int q = 0; q < npass; q++) {
                        fprintf(ef, "# pass %s\n", rw_pass_name(passes[q]));
                        gd_pmon_dump_events(passes[q], ef);
                    }
                    fflush(ef);
                }
                write_pmon_events_json(passes, npass);
            }
        }

        /* The warm-up cells. Their rows ARE written -- with phase = "warmup",
         * so the reducer excludes them by name rather than by a rule nobody
         * can see. A discarded cell that leaves no trace is a silent sample
         * filter; a labelled one is evidence. */
        for (int k = 0; k < (int)g_warmup_cells && rc == 0; k++) {
            const db_path_t wp = paths[0];
            const int ws = db_path_home_socket(wp);
            rw_cell_t c = {
                .fig = rw_fig_of_path(wp), .pdir = pdirs[0], .sdir = sdirs[0],
                .path = wp, .rel = rels[0], .sock = ws, .other = 1 - ws,
                .bk = db_press_bucket(rels[0]),
                .box = (rels[0] == DB_IMC_SAME) ? g_box_m : g_box_d,
                .pass = pass, .target_frac = DB_RUNG_PARKED, .target_bps = 0.0,
                .rate_idx = -1, .rep = k, .order_idx = k, .phase = "warmup"
            };
            if (run_cell(&c, NULL) != 0) rc = 1;
        }

        /* Phase 1: the unpaced ceiling of each controller, per home socket AND
         * per direction. The ceiling is a property of the PRESSURE, so one
         * calibration serves both probe paths of a figure -- which is what
         * lets the two lines share one absolute x ladder (ds §4 Phase 1). */
        if (!g_no_calib) {
            plat_report_say(g_ctx->rep, "== phase 1: controller ceilings ==\n");
            for (int s = 0; s < DB_NSOCK && rc == 0; s++) {
                if (!g_sock_used[s]) continue;
                /* Any selected path with this home socket will do; prefer a
                 * host one, because its window is longer and the ceiling
                 * estimate is less noisy. */
                db_path_t cp = DB_PATH_N;
                for (int i = 0; i < npath; i++)
                    if (db_path_home_socket(paths[i]) == s &&
                        !db_path_is_device(paths[i])) { cp = paths[i]; break; }
                if (cp == DB_PATH_N)
                    for (int i = 0; i < npath; i++)
                        if (db_path_home_socket(paths[i]) == s) { cp = paths[i]; break; }
                if (cp == DB_PATH_N) continue;

                /* THE CEILING IS A PROPERTY OF THE PRESSURE ALONE, so it is
                 * calibrated per PRESSURE direction and never per probe
                 * direction (ds §4.0). Re-picking a ceiling for each probe_dir
                 * would give the read-probe and write-probe rows of one panel
                 * two different x ladders, and the pairing the whole revision
                 * rests on would be gone. The probe used here is whatever the
                 * cheapest available path is; it is a bystander. */
                for (int di = 0; di < nsdir && rc == 0; di++) {
                    for (int bi = 0; bi < 2 && rc == 0; bi++) {
                        if (g_ceiling_bps[s][sdirs[di]][bi] > 0.0) continue;
                        double v[16];
                        int nv = 0;
                        for (int k = 0; k < (int)g_calib_reps && nv < 16; k++) {
                            rw_cell_t c = {
                                .fig = rw_fig_of_path(cp),
                                .pdir = RW_DIR_READ, .sdir = sdirs[di],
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
                            fprintf(stderr, "REFUSED: socket %d box %d pressure "
                                            "dir %s produced no unpaced rate\n",
                                    s, bi ? g_box_d : g_box_m,
                                    rw_dir_name(sdirs[di]));
                            rc = 1;
                            break;
                        }
                        plat_dist_t d;
                        plat_dist_dbl(v, (size_t)nv, &d);
                        g_ceiling_bps[s][sdirs[di]][bi] = d.p50;
                    }
                }
            }
        }

        for (int s = 0; s < DB_NSOCK && rc == 0; s++) {
            if (!g_sock_used[s]) continue;
            for (int di = 0; di < nsdir && rc == 0; di++) {
                const rw_dir_t d = sdirs[di];
                if (db_ladder_targets(g_ceiling_bps[s][d][0], g_ceiling_bps[s][d][1],
                                      g_ladder_bps[s][d]) != 0) {
                    int need_frac = 0;
                    for (int i = 0; i < nrate; i++)
                        if (rates[i] != DB_RUNG_PARKED && rates[i] != DB_RUNG_UNPACED)
                            need_frac = 1;
                    if (need_frac) {
                        fprintf(stderr, "REFUSED: socket %d dir %s has no ceiling, "
                                        "so a fraction rung has no absolute target "
                                        "(--no-calib without --ceiling-gbps)\n",
                                s, rw_dir_name(d));
                        rc = 1;
                    }
                    continue;
                }
                char key[64];
                snprintf(key, sizeof(key), "ceiling_gbps_s%d_%s_m", s, rw_dir_name(d));
                plat_report_kv_dbl(g_ctx->rep, key, g_ceiling_bps[s][d][0] / 1e9);
                snprintf(key, sizeof(key), "ceiling_gbps_s%d_%s_d", s, rw_dir_name(d));
                plat_report_kv_dbl(g_ctx->rep, key, g_ceiling_bps[s][d][1] / 1e9);
                plat_report_say(g_ctx->rep,
                    "  socket %d %-5s ceilings: M(box %d) %.2f  D(box %d) %.2f GB/s "
                    " -> common ladder from %.2f GB/s\n",
                    s, rw_dir_name(d), g_box_m, g_ceiling_bps[s][d][0] / 1e9,
                    g_box_d, g_ceiling_bps[s][d][1] / 1e9,
                    (g_ceiling_bps[s][d][0] < g_ceiling_bps[s][d][1]
                     ? g_ceiling_bps[s][d][0] : g_ceiling_bps[s][d][1]) / 1e9);
            }
        }
        if (rc) goto out_pmon;

        /* Phase 2. rep is OUTERMOST: a whole matrix is swept, then the next
         * repetition starts, so a slow drift shows up between reps instead of
         * hiding inside one arm. */
        plat_report_say(g_ctx->rep, "== phase 2: the ladder ==\n");
        for (int rep = 0; rep < (int)g_reps && rc == 0; rep++) {
            int order[RW_DIR_N * RW_DIR_N * DB_PATH_N * DB_IMC_REL_N * 16];
            int n = rw_order_shuffle(npdir, nsdir, npath, nrel, nrate, rep,
                                     (uint64_t)g_seed, order,
                                     (int)(sizeof(order) / sizeof(order[0])));
            if (n < 0) { rc = 1; break; }
            for (int k = 0; k < n && rc == 0; k++) {
                int pdi = 0, sdi = 0, pi = 0, ri = 0, ti = 0;
                rw_order_decode(order[k], nsdir, npath, nrel, nrate,
                                &pdi, &sdi, &pi, &ri, &ti);
                const rw_dir_t     pdir = pdirs[pdi];
                const rw_dir_t     sdir = sdirs[sdi];
                const db_path_t    path = paths[pi];
                const db_imc_rel_t rel  = rels[ri];
                const int s = db_path_home_socket(path);

                /* THE TARGET IS INDEXED BY THE PRESSURE DIRECTION. Both
                 * probe_dir rows of one panel therefore aim at the same
                 * absolute bandwidth, which is what makes them comparable at
                 * all (ds §4.0). */
                double tgt = 0.0;
                if (rates[ti] != DB_RUNG_PARKED && rates[ti] != DB_RUNG_UNPACED) {
                    int li = -1;
                    for (int j = 0; j < DB_NRUNG; j++)
                        if (DB_RUNGS[j] == rates[ti]) { li = j; break; }
                    const double cmin = g_ceiling_bps[s][sdir][0] < g_ceiling_bps[s][sdir][1]
                                      ? g_ceiling_bps[s][sdir][0] : g_ceiling_bps[s][sdir][1];
                    tgt = (li >= 0) ? g_ladder_bps[s][sdir][li] : rates[ti] * cmin;
                    tgt *= g_ceil_derate;
                }

                /* THE PHYSICAL PASSES OF ONE LOGICAL CELL RUN BACK TO BACK.
                 * G_PMON_PASS_MATCH holds them to the same probe ops, window
                 * duration, achieved bandwidth and core frequency; separating
                 * them in time would make that comparison a test of how much
                 * the machine drifted rather than of whether the passes
                 * describe one measurement. */
                for (int q = 0; q < npass && rc == 0; q++) {
                    /* `deep` runs only on its pre-registered rungs. That list
                     * is a flag, not a rule derived from the data, so which
                     * rungs got the extra reason bits is on the record. */
                    if (passes[q] == GD_PASS_DEEP) {
                        int want = 0;
                        for (int j = 0; j < ndeep; j++)
                            if (deep_rungs[j] == rates[ti]) want = 1;
                        if (!want) continue;
                    }
                    if (switch_pass(cha, passes[q]) != 0) { rc = 1; break; }
                    rw_cell_t c = {
                        .fig = rw_fig_of_path(path), .pdir = pdir, .sdir = sdir,
                        .path = path, .rel = rel, .sock = s, .other = 1 - s,
                        .bk = db_press_bucket(rel),
                        .box = (rel == DB_IMC_SAME) ? g_box_m : g_box_d,
                        .pass = passes[q], .target_frac = rates[ti],
                        .target_bps = tgt, .rate_idx = ti, .rep = rep,
                        .order_idx = k, .phase = "ladder"
                    };
                    if (run_cell(&c, NULL) != 0) rc = 1;
                }
            }
        }
        /* Leave the counters on `base` so a later phase, or a reader of the
         * last window, is not looking at a queue table. */
        if (rc == 0) (void)switch_pass(cha, GD_PASS_BASE);
    }

out_pmon:
    for (int s = 0; s < DB_NSOCK; s++)
        if (g_pmon[s]) { gd_pmon_close(g_pmon[s]); g_pmon[s] = NULL; }
out_press:
    for (int s = 0; s < DB_NSOCK; s++) if (g_press[s]) rw_press_quit(g_press[s]);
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
    plat_report_say(g_ctx->rep, "done: %ld cells, run gates 0x%04x\n",
                    g_cell_seq, g_run_gates);
    return exp_finish(g_ctx) ? 1 : rc;
}
