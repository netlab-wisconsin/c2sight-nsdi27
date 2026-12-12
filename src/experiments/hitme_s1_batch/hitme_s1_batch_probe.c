/**
 * File: src/experiments/hitme_s1_batch/hitme_s1_batch_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   S1-home HitMe A-entry batch bw-lat: how does the added latency of ONE
 *   S1-local ownership write move as the rate of A-entry ALLOCATION, and
 *   separately of A-entry LOOKUP, rises on the same socket-1 home CHA -- for
 *   an S1 host core (`IntraC`) and for the S1-attached CXL device (`IntraCD`)?
 *   Design spec: doc/specs/2026-08-28-hitme-bwlat-s1-batch-ds.zh.md; execution
 *   sheet: the -plan.zh.md beside it. The spec is the methodology authority,
 *   results live in doc/opened_issues/hitme_bwlat_s1_batch/.
 *
 *   WHAT IS NEW COMPARED WITH v1 (hitme_bwlat, S0-home Inter). v1's generator
 *   ran the two sockets' writers asynchronously against one shard, so
 *   allocation and consumption could not be varied independently and its x
 *   axis was honestly named `turnover`. Here a BARRIERED batch state machine
 *   drives exactly one of them at a time:
 *
 *       RESET_S1  (S1 writes)  -> every line M in a socket-1 cache
 *       ALLOC_S0  (S0 writes)  -> M@S0, and the forward that served each write
 *                                 leaves A(S0) in the S1 home CHA's HitMe
 *       LOOKUP_S1 (S1 writes)  -> the A entry is looked up, hit and consumed
 *
 *   The counted window opens the PMON shutter for the TARGET phase only, so
 *   the complementary phase's traffic is present but not counted. That is the
 *   whole reason the two panels of the main figure are allowed to exist.
 *
 *   WHAT THE x AXES ARE, AND ARE NOT.
 *     LOOKUP panel  net HITME_HIT / counted time at the pressure CHA. Direct.
 *     ALLOC panel   NOT an allocation counter: HITME_UPDATE is dead on this
 *                   part (it reads 0 through millions of guaranteed
 *                   allocations), so allocation is measured by its CONSEQUENCE
 *                   -- the entries that survive to be hit in the drain that
 *                   immediately follows. Above the capacity knee that number
 *                   under-counts allocation, which is exactly why the ds gates
 *                   the ALLOC x on a high survival yield and refuses to fit
 *                   the rows that fail it.
 *   Neither is a HitMe SRAM micro-op rate. Both actions are complete coherence
 *   transactions carrying snoops, a cache-to-cache forward and a UPI crossing.
 *
 *   THE THREE PHASES (--phase, ds section 4):
 *     0  the go/no-go oracle. Pressure parked. Does each probe path reach the
 *        S1 CHA X and HIT an A entry there (lookup ~ 1/op, hit high, dir low)?
 *        Does one allocation phase leave entries that the next drain finds,
 *        and does a second drain with no rebuild degrade to a local hit? Do
 *        the two controls behave? A path that fails this produces diagnostics
 *        only.
 *     1  calibration: the occupancy ladder d, the achievable rates, and the
 *        probe insertion position. Freezes d_bw and the rate ladder.
 *     2  the formal matrix: action x path x cha_rel x rate x rep, each cell as
 *        solo_before -> loaded -> solo_after.
 *
 *   Usage (the ds's minimal smoke, section 4):
 *     sudo bin/hitme_s1_batch_probe --phase 0 --paths IntraC,IntraCD \
 *          --map-in log/addr_map/<...>/addr_map.txt \
 *          --out-dir log/hitme_bwlat_s1_batch/<ts>_p0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <immintrin.h>
#include <inttypes.h>
#include <math.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "exp.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cli.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#include "device/traffic_generator.h"

#include "hs_batch.h"
#include "hs_plan.h"
#include "hs_pool.h"
#include "hs_probe.h"
#include "../hitme_bwlat/hb_pool.h"   /* the measured CHA -> iMC reachability halves */

/* Every REFUSED goes out at once: stderr is fully buffered in this program
 * (see main), and a refusal the operator cannot see is a hang. */
#define REFUSE(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)

#define GIB           (1024ULL * 1024 * 1024)
#define HS_LINE       64ULL
#define MSR_IA32_MPERF 0xE7u
#define MSR_IA32_APERF 0xE8u
#define CHA_M48       ((1ULL << 48) - 1)

/* ---- CLI ---------------------------------------------------------------- */
static const char *g_bdf         = "0000:bd:00.1";
static int    g_node             = 1;      /* the HOME node; its package is S1 */
static int    g_cha_x            = 15;
static int    g_cha_y            = 0;
static int    g_victim_set       = 1024;
static const char *g_map_in      = NULL;
static const char *g_set_bits    = "6:16";
static int    g_depth            = 8;
static const char *g_depth_ladder= "4,8,12,16,20,23";
static const char *g_cpu_s1      = "37,38,39,40,41,42,43,44";
static const char *g_cpu_s0      = "1,2,3,4,5,6,7,8";
static int    g_cpu_b1           = 33;
static int    g_cpu_b0           = 9;
static int    g_cpu_probe        = 36;
static int    g_cpu_dev          = 30;
static int    g_cpu_ctrl         = 31;
static double g_window_ms        = 40.0;
static int    g_probe_n          = 32;
static int    g_probe_per_round  = 2;
static double g_probe_gap_us     = 1.0;
static double g_position         = 0.50;
static const char *g_positions   = "0.25,0.50,0.75";
static const char *g_rates       = "parked,unpaced";
static const char *g_paths       = "IntraC";
static const char *g_rels        = "same";
static const char *g_actions     = "alloc,lookup";
static int    g_reps             = 1;
static const char *g_passes      = "H";
static double g_ceiling_mops     = 0.0;
static const char *g_phase       = "0";
static int    g_p1_set_depth     = 0;
static long long g_seed          = 20260828;
static long long g_hammer_k      = 4000;
static int    g_cha_check        = 16;
static double g_bin_ms           = 1.0;
static const char *g_label       = "";
static int    g_idle_mult        = 2;
static double g_gate_hit         = 0.85;
static double g_gate_hit_dev     = 0.60;
static double g_gate_dir         = 0.25;
static double g_gate_dir_dev     = 1.30;
static double g_gate_lookup_hit  = 0.50;
static double g_gate_survival    = 0.70;
static double g_gate_noentry     = 0.35;
static double g_gate_zero_bin    = 0.15;
static double g_gate_cv          = 0.35;
static double g_gate_solo_drift  = 0.20;
static double g_gate_freq        = 1.10;
static double g_gate_imc_tol     = 0.10;
static double g_gate_idle_mhit   = 0.50;
static int    g_gate_percore_set = 8;
static double g_noise_frac       = 0.25;

static const plat_opt_t OPTS[] = {
  { "bdf",            PLAT_OPT_STR, &g_bdf,          "device BDF (IntraCD only)" },
  { "node",           PLAT_OPT_INT, &g_node,         "HOME NUMA node for every PA (default 1 = S1)" },
  { "cha-x",          PLAT_OPT_INT, &g_cha_x,        "the probe victim's S1 home CHA" },
  { "cha-y",          PLAT_OPT_INT, &g_cha_y,        "the diff-arm pressure CHA (same iMC reachability half as X)" },
  { "victim-set",     PLAT_OPT_INT, &g_victim_set,   "the PA[16:6] visible set RESERVED for probe victims" },
  { "map-in",         PLAT_OPT_STR, &g_map_in,       "reference addr_map.txt (the measured low XOR table)" },
  { "set-bits",       PLAT_OPT_STR, &g_set_bits,     "verified set-index range lo:hi (default 6:16)" },
  { "depth",          PLAT_OPT_INT, &g_depth,        "set depth d: pressure lines per visible set" },
  { "depth-ladder",   PLAT_OPT_STR, &g_depth_ladder, "phase 1: the d ladder" },
  { "cpu-s1",         PLAT_OPT_STR, &g_cpu_s1,       "socket-1 pressure worker cpus" },
  { "cpu-s0",         PLAT_OPT_STR, &g_cpu_s0,       "socket-0 holder cpus. NOT cpu 0: every CHA counter read on package 0 IPIs it." },
  { "cpu-b1",         PLAT_OPT_INT, &g_cpu_b1,       "socket-1 victim builder cpu. NOT cpu 32: every CHA counter read on package 1 IPIs it." },
  { "cpu-b0",         PLAT_OPT_INT, &g_cpu_b0,       "socket-0 victim holder cpu" },
  { "cpu-probe",      PLAT_OPT_INT, &g_cpu_probe,    "socket-1 probe cpu (IntraC timed store)" },
  { "cpu-dev",        PLAT_OPT_INT, &g_cpu_dev,      "device station cpu (issues the tgen task)" },
  { "cpu-ctrl",       PLAT_OPT_INT, &g_cpu_ctrl,     "controller cpu (PMON reads, no measured work)" },
  { "window-ms",      PLAT_OPT_DBL, &g_window_ms,    "COUNTED time per window (shutter-open time, not wall time)" },
  { "probe-n",        PLAT_OPT_INT, &g_probe_n,      "probe samples per window" },
  { "probe-per-round",PLAT_OPT_INT, &g_probe_per_round, "probe samples per counted round; keep the burst well inside one phase" },
  { "probe-gap-us",   PLAT_OPT_DBL, &g_probe_gap_us, "spin between probe samples" },
  { "position",       PLAT_OPT_DBL, &g_position,     "probe insertion point, as a fraction of the counted window" },
  { "positions",      PLAT_OPT_STR, &g_positions,    "phase 1: the insertion-point ladder" },
  { "rates",          PLAT_OPT_STR, &g_rates,        "rate rungs: parked,0.5,...,unpaced" },
  { "paths",          PLAT_OPT_STR, &g_paths,        "IntraC,IntraCD" },
  { "rels",           PLAT_OPT_STR, &g_rels,         "same,diff" },
  { "actions",        PLAT_OPT_STR, &g_actions,      "alloc,lookup" },
  { "reps",           PLAT_OPT_INT, &g_reps,         "repetitions per cell" },
  { "passes",         PLAT_OPT_STR, &g_passes,       "CHA counter passes: H,S" },
  { "ceiling-mops",   PLAT_OPT_DBL, &g_ceiling_mops, "phase-1 rate the fractional rungs scale" },
  { "phase",          PLAT_OPT_STR, &g_phase,        "which phases to run: 0,1,2" },
  { "p1-set-depth",   PLAT_OPT_FLAG,&g_p1_set_depth, "let Phase 1's ladder overwrite --depth for Phase 2. OFF by default: the ladder measures standalone cycles and cannot see the loaded-window decay that made d=24 unusable on 2026-08-28." },
  { "seed",           PLAT_OPT_U64, &g_seed,         "run seed" },
  { "hammer-k",       PLAT_OPT_U64, &g_hammer_k,     "PA->CHA hammer iterations" },
  { "cha-check",      PLAT_OPT_INT, &g_cha_check,    "map cross-check samples" },
  { "bin-ms",         PLAT_OPT_DBL, &g_bin_ms,       "short-bin length for the stability gate" },
  { "idle-mult",      PLAT_OPT_INT, &g_idle_mult,    "matched IDLE bracket length, in units of the probe burst" },
  { "gate-hit",       PLAT_OPT_DBL, &g_gate_hit,     "G_A_PROBE_INTRAC: minimum hit/op" },
  { "gate-hit-dev",   PLAT_OPT_DBL, &g_gate_hit_dev, "G_A_PROBE_INTRACD: minimum hit/op" },
  { "gate-dir",       PLAT_OPT_DBL, &g_gate_dir,     "G_A_PROBE_INTRAC: maximum dir/op" },
  { "gate-dir-dev",   PLAT_OPT_DBL, &g_gate_dir_dev, "G_A_PROBE_INTRACD: maximum dir/op. MEASURED 2026-08-28: a device WR_OWNED that hits the A entry ALSO does about one directory lookup (median 0.99 over three reps) where a core store hitting the SAME entry does 0.000. The ds predicted ~0 for both; the cap admits what the device actually does, and the difference is a result -- see the results README." },
  { "gate-lookup-hit",PLAT_OPT_DBL, &g_gate_lookup_hit, "G_LOOKUP_HIT: minimum net hit per completed S1 write" },
  { "gate-survival",  PLAT_OPT_DBL, &g_gate_survival,"G_ALLOC_SURVIVAL: minimum drain hits per completed S0 write" },
  { "gate-noentry",   PLAT_OPT_DBL, &g_gate_noentry, "G_NOENTRY_CONTROL: the no-entry construction's hit/op as a FRACTION of the same path's normal hit/op. A ratio, not an absolute: the census floor moves by a few tenths between runs, so an absolute cap near zero is a coin flip while a 3x collapse is not." },
  { "gate-zero-bin",  PLAT_OPT_DBL, &g_gate_zero_bin,"G_RATE_STABILITY: maximum zero-bin fraction" },
  { "gate-cv",        PLAT_OPT_DBL, &g_gate_cv,      "G_RATE_STABILITY: maximum |last third - first third| / mean of the per-round rate (ds section 3.8's drift check)" },
  { "gate-solo-drift",PLAT_OPT_DBL, &g_gate_solo_drift, "G_SOLO_DRIFT: max |after-before|/mean" },
  { "gate-freq",      PLAT_OPT_DBL, &g_gate_freq,    "G_FREQ: minimum APERF/MPERF on the probe requester" },
  { "gate-imc-tol",   PLAT_OPT_DBL, &g_gate_imc_tol, "G_IMC_BALANCE: max per-box share difference same vs diff" },
  { "gate-idle-mhit", PLAT_OPT_DBL, &g_gate_idle_mhit, "G_IDLE: maximum ambient Mhit/s at the probe CHA when parked" },
  { "gate-percore-set",PLAT_OPT_INT,&g_gate_percore_set, "G_HOLDER_RESIDENCY: max lines per (holder core, visible set)" },
  { "noise-frac",     PLAT_OPT_DBL, &g_noise_frac,   "G_PROBE_SUBTRACT: how far below zero a net counter may go, as a fraction of the probe-only value" },
  { "label",          PLAT_OPT_STR, &g_label,        "free-text run label for the manifest" },
  { NULL, 0, NULL, NULL }
};

static const plat_pre_cfg_t PRE = {
    .need_root = 1, .need_msr = 1, .need_bar = 0, .bdf = NULL,
    .unfreeze_pmon = 1
};

/* ---- CHA counter passes (ds section 5.1) --------------------------------
 * Four counters per box, so the instrument list does not fit in one program.
 * HITME_HIT sits in EVERY pass: it is the cross-pass anchor G_PASS_MATCH
 * compares, so a pass whose construction drifted is visible without trusting
 * that pass's own new counters.
 *
 * HITME_MISS (0x60) and HITME_UPDATE (0x61) are absent BY DESIGN: both are
 * dead on this part (they read 0 through millions of guaranteed misses and
 * allocations), so a zero from them would be an artifact, not evidence.
 * Allocation is measured by the post-phase drain instead. */
static const plat_cha_evt_t PASS_EVT[HS_PASS_N][PLAT_CHA_SLOTS] = {
  [HS_PASS_H] = {
    { "hitme_lookup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "hitme_hit",    CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
    { "dir_lookup",   CHA_EV_DIR_LOOKUP,   UM_DIR_LOOKUP_ANY,   0 },
    { "clockticks",   CHA_EV_CLOCKTICKS,   0x00,                0 },
  },
  [HS_PASS_S] = {
    { "snoops_sent",  CHA_EV_SNOOPS_SENT,  SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "hitme_hit",    CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
    { "snp_rsp_fwd",  CHA_EV_SNOOP_RESP,   UM_SNOOP_RESP_FWD_ANY, 0 },
    { "tor_ins",      CHA_EV_TOR_INSERTS,  TOR_UMASK_RRQ | TOR_UMASK_IA,
                      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
  },
};
/* Slot of HITME_HIT within each pass; the anchor G_PASS_MATCH reads. */
static const int PASS_HIT_SLOT[HS_PASS_N] = { 1, 1 };
static const int PASS_LOOKUP_SLOT[HS_PASS_N] = { 0, -1 };
static const int PASS_DIR_SLOT[HS_PASS_N]    = { 2, -1 };

static const plat_cha_evt_t MAP_EVT[2] = {
    { "req_rd", CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS, 0 },
    { "tor_ia", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
};

/* ---- run state ---------------------------------------------------------- */

static exp_ctx_t   *g_ctx;
static plat_cha_t  *g_cha;
static plat_buf_t   g_buf;
static plat_addr_map_t g_map;
static tgen_handle_t g_tg;
static int          g_have_tg;
static int          g_home_pkg = 1;

static hs_pool_t    g_p_same, g_p_diff, g_p_victim, g_p_ctrl;
/* THE CONTROL ARENA: cache lines whose home CHA is neither X nor Y, handed to
 * the batch and the probe so their cross-socket handshake spins never land on
 * a measured counter. Taken from the same 1 GiB window, which is why it is
 * automatically disjoint from every pool (those filter on X or Y). */
static hs_pool_t    g_p_ctlarena;
static int          g_cha_ctl = -1;
static hs_pool_audit_t g_a_same, g_a_diff, g_a_victim;
static char         g_vec_same[64], g_vec_diff[64], g_vec_victim[64];

static hs_batch_t  *g_batch;        /* bound to whichever pressure pool      */
static hs_probe_t  *g_probe;
static hs_rel_t     g_bound_rel = HS_REL_N;

static int          g_s1cpu[HS_BATCH_MAX_WORKERS], g_ns1;
static int          g_s0cpu[HS_BATCH_MAX_WORKERS], g_ns0;

static char g_run_id[32], g_git_sha[32], g_host_id[64], g_boot_id[64];
static char g_map_epoch[96], g_ts_utc[32];
static char g_cpu_s1_str[128], g_cpu_s0_str[128];
static char g_press_chas[32];
static FILE *g_csv;
static int   g_sharding_max = -1;
/* One long-lived MSR fd on the probe requester's core. rd_msr_cpu() opens and
 * closes per call (~10 us), which is more than the bracket it would measure. */
static int   g_freq_fd = -1;
/* THE CENSUS RUNS IN PHASE 0 AND NOWHERE ELSE.
 *
 * Its handshake PARKS the probe station between the S0 holder write and the
 * timed op while the controller reads counters -- about ten microseconds of
 * extra entry age. In Phase 0 that is harmless: every window is parked and
 * every window carries it. In Phase 2 it would be applied to the two SOLO
 * windows (which are parked) and not to the loaded one, so `delta_latency`
 * would be a comparison between two different constructions. The oracle is
 * frozen in Phase 0 and carried anyway (ds section 5.3). */
static int   g_census_enable;
static long long g_batch_lines;
static int   g_phase_num;

/* Gates that are decided ONCE, structurally or in Phase 0, and then carried
 * into every later row. A gate re-decided under load would be answering a
 * different question each time it was asked (ds section 5.3). */
static uint32_t g_carry_pass;      /* bits proven so far                     */
static uint32_t g_carry_known;     /* bits that have been evaluated at all   */
static double   g_idle_mhit_seen = -1.0;
static double   g_ceiling_seen   = 0.0;

/* ---- small helpers ------------------------------------------------------ */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void spin_ns(uint64_t ns)
{
    uint64_t d = now_ns() + ns;
    while (now_ns() < d) _mm_pause();
}

static double d48(uint64_t a, uint64_t b)
{
    uint64_t x = a & CHA_M48, y = b & CHA_M48;
    return y >= x ? (double)(y - x) : 0.0;
}

static int tok_count(const char *l)
{
    if (!l || !*l) return 0;
    int n = 1;
    for (const char *p = l; *p; p++) if (*p == ',') n++;
    return n;
}

static int tok_at(const char *l, int i, char *buf, size_t n)
{
    if (!l) return -1;
    const char *p = l;
    for (int k = 0; k < i; k++) {
        p = strchr(p, ',');
        if (!p) return -1;
        p++;
    }
    const char *e = strchr(p, ',');
    size_t len = e ? (size_t)(e - p) : strlen(p);
    if (len >= n) len = n - 1;
    memcpy(buf, p, len);
    buf[len] = '\0';
    return 0;
}

static int parse_cpus(const char *s, int *out, int max)
{
    int n = tok_count(s);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) {
        char b[32];
        if (tok_at(s, i, b, sizeof b) != 0) return -1;
        out[i] = atoi(b);
    }
    return n;
}

static void read_first_line(const char *path, char *out, size_t n)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)n, f)) {
        size_t l = strlen(out);
        while (l && (out[l-1] == '\n' || out[l-1] == '\r')) out[--l] = '\0';
    }
    fclose(f);
}

static uint64_t rd_msr_cpu(int cpu, uint32_t msr)
{
    int fd = -1;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0 || fd < 0) return 0;
    uint64_t v = read_msr(fd, msr);
    close(fd);
    return v;
}

static void identity_init(void)
{
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(g_run_id, sizeof g_run_id, "%Y%m%d_%H%M%S", &tmv);
    gmtime_r(&t, &tmv);
    strftime(g_ts_utc, sizeof g_ts_utc, "%Y-%m-%dT%H:%M:%SZ", &tmv);

    g_git_sha[0] = '\0';
    FILE *p = popen("git rev-parse --short HEAD 2>/dev/null", "r");
    if (p) {
        if (fgets(g_git_sha, sizeof g_git_sha, p)) {
            size_t l = strlen(g_git_sha);
            while (l && (g_git_sha[l-1] == '\n' || g_git_sha[l-1] == '\r'))
                g_git_sha[--l] = '\0';
        }
        pclose(p);
    }
    if (!g_git_sha[0]) snprintf(g_git_sha, sizeof g_git_sha, "unknown");
    if (gethostname(g_host_id, sizeof g_host_id) != 0)
        snprintf(g_host_id, sizeof g_host_id, "unknown");
    read_first_line("/proc/sys/kernel/random/boot_id", g_boot_id, sizeof g_boot_id);
    if (!g_boot_id[0]) snprintf(g_boot_id, sizeof g_boot_id, "unknown");
}

/* ---- setup: topology, address map, pools -------------------------------- */

/* G_TOPO_S1 is structural and is decided HERE, before anything is measured:
 * every PA homes to the node the run names, the probe requester and the
 * pressure workers are on the packages their roles claim, and no cpu is used
 * twice. ds section 3.1 requires a hard failure rather than a silent rebind --
 * a role quietly moved to another package turns `Intra` into `Inter` with no
 * column changing. */
static int topo_check(char *why, size_t n)
{
    int want_home = g_node;                 /* node id == package id here    */
    int other = want_home ? 0 : 1;

    struct { const char *name; int cpu; int pkg; } role[] = {
        { "cpu-b1",    g_cpu_b1,    want_home },
        { "cpu-probe", g_cpu_probe, want_home },
        { "cpu-b0",    g_cpu_b0,    other     },
        { "cpu-dev",   g_cpu_dev,   other     },
        { "cpu-ctrl",  g_cpu_ctrl,  other     },
    };
    for (size_t i = 0; i < sizeof role / sizeof role[0]; i++) {
        int pkg = plat_cpu_pkg(role[i].cpu);
        if (pkg != role[i].pkg) {
            snprintf(why, n, "%s = cpu %d is on package %d, the role needs %d",
                     role[i].name, role[i].cpu, pkg, role[i].pkg);
            return 0;
        }
    }
    for (int i = 0; i < g_ns1; i++)
        if (plat_cpu_pkg(g_s1cpu[i]) != want_home) {
            snprintf(why, n, "--cpu-s1 %d is not on package %d",
                     g_s1cpu[i], want_home);
            return 0;
        }
    for (int i = 0; i < g_ns0; i++)
        if (plat_cpu_pkg(g_s0cpu[i]) != other) {
            snprintf(why, n, "--cpu-s0 %d is not on package %d",
                     g_s0cpu[i], other);
            return 0;
        }

    int all[4 + 2 * HS_BATCH_MAX_WORKERS], na = 0;
    all[na++] = g_cpu_b1; all[na++] = g_cpu_b0;
    all[na++] = g_cpu_probe; all[na++] = g_cpu_ctrl;
    for (int i = 0; i < g_ns1; i++) all[na++] = g_s1cpu[i];
    for (int i = 0; i < g_ns0; i++) all[na++] = g_s0cpu[i];
    for (int i = 0; i < na; i++)
        for (int j = i + 1; j < na; j++)
            if (all[i] == all[j]) {
                snprintf(why, n, "cpu %d is used by two roles", all[i]);
                return 0;
            }

    /* NO ROLE MAY SIT ON A PACKAGE'S FIRST CPU.
     *
     * plat_cha_open() addresses each package's CHA MSRs through /dev/cpu/N/msr
     * where N is the FIRST cpu of that package, and a pread on that file is a
     * cross-cpu MSR access: the kernel sends an IPI and the handler runs on
     * THAT core. A measurement role pinned there is interrupted by every
     * counter read the controller makes.
     *
     * MEASURED 2026-08-28: with the socket-1 victim builder on cpu 32 -- this
     * machine's first cpu of package 1 -- the probe census floor (two adjacent
     * counter reads with no operation between them) carried 4.8 HitMe hits and
     * 14.2 lookups per op at the home CHA. Moving the builder off cpu 32 is
     * what makes a 1/op signal readable at all. */
    for (int pkg = 0; pkg < 2; pkg++) {
        int first = plat_cpu_first_of_pkg(pkg);
        if (first < 0) continue;
        for (int i = 0; i < na; i++)
            if (all[i] == first) {
                snprintf(why, n, "cpu %d is package %d's first cpu -- every CHA "
                         "counter read on that package IPIs it, so no measured "
                         "role may live there", first, pkg);
                return 0;
            }
    }

    /* Distinct PHYSICAL cores, not just distinct logicals: two roles on one
     * core's SMT siblings share an L1 and an L2, so the builder would be
     * warming the probe's own cache. */
    for (int i = 0; i < na; i++)
        for (int j = i + 1; j < na; j++) {
            int ci = plat_cpu_core_id(all[i]), cj = plat_cpu_core_id(all[j]);
            if (ci >= 0 && ci == cj &&
                plat_cpu_pkg(all[i]) == plat_cpu_pkg(all[j])) {
                snprintf(why, n, "cpu %d and cpu %d are SMT siblings of one "
                         "physical core", all[i], all[j]);
                return 0;
            }
        }
    why[0] = '\0';
    return 1;
}

static int map_setup(void)
{
    plat_addr_map_init(&g_map);
    if (!g_map_in) {
        REFUSE("REFUSED: --map-in is required (the reference PA->CHA "
                "low XOR table).\n");
        return -1;
    }
    if (plat_addr_map_load(&g_map, g_map_in) != 0) {
        REFUSE("REFUSED: --map-in %s could not be read.\n", g_map_in);
        return -1;
    }
    int lo = 6, hi = 16;
    if (g_set_bits && sscanf(g_set_bits, "%d:%d", &lo, &hi) != 2) {
        REFUSE("REFUSED: --set-bits wants lo:hi\n");
        return -1;
    }
    g_map.set_lo = lo;
    g_map.set_hi = hi;
    g_map.base_pa  = g_buf.chunks[0].phys;
    g_map.base_cha = -1;

    plat_cpu_pin_and_ramp(g_cpu_ctrl);
    if (plat_cha_program(g_cha, MAP_EVT, 2) < 0) {
        REFUSE("REFUSED: plat_cha_program (map pass) failed\n");
        return -1;
    }
    for (uint64_t off = 0; off < g_buf.bytes; off += 2ULL << 20)
        *(volatile uint64_t *)((char *)g_buf.base + off) = off;
    _mm_mfence();
    spin_ns(5000000ULL);

    int64_t hit = 0, run = 0;
    for (int a = 0; a < 3 && g_map.base_cha < 0; a++)
        g_map.base_cha = plat_addr_cha_probe(g_cha, g_home_pkg, 0,
                                             (volatile uint64_t *)g_buf.base,
                                             (int)g_hammer_k, &hit, &run);
    if (g_map.base_cha < 0) {
        REFUSE("REFUSED: could not localize the window base to a CHA\n");
        return -1;
    }
    plat_report_say(g_ctx->rep, "  map: base_pa=0x%" PRIx64 " base_cha=%d "
                    "(hit=%" PRId64 " runner=%" PRId64 ")\n",
                    g_map.base_pa, g_map.base_cha, hit, run);

    int ok = 0, tot = 0;
    uint64_t s = (uint64_t)g_seed | 1;
    for (int k = 0; k < g_cha_check; k++) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t off = ((s >> 12) % (g_buf.bytes / HS_LINE)) * HS_LINE;
        int pred = plat_addr_cha_of(&g_map, g_map.base_pa + off);
        int meas = plat_addr_cha_probe(g_cha, g_home_pkg, 0,
                        (volatile uint64_t *)((char *)g_buf.base + off),
                        (int)g_hammer_k, NULL, NULL);
        if (meas < 0) continue;
        tot++;
        if (meas == pred) ok++;
    }
    double agree = tot ? (double)ok / tot : 0.0;
    plat_report_kv_int(g_ctx->rep, "cha_check_n", tot);
    plat_report_kv_dbl(g_ctx->rep, "cha_check_agree", agree);
    plat_report_say(g_ctx->rep, "  map cross-check: %d/%d agree (%.3f)\n",
                    ok, tot, agree);
    if (tot == 0 || agree < 0.99) {
        REFUSE("REFUSED: the PA->CHA map does not survive its own "
                "window (%d/%d agree)\n", ok, tot);
        return -1;
    }

    char sha[32] = "nofile";
    char cmd[512];
    snprintf(cmd, sizeof cmd, "sha1sum '%s' 2>/dev/null | cut -c1-16", g_map_in);
    FILE *p = popen(cmd, "r");
    if (p) {
        if (fgets(sha, sizeof sha, p)) {
            char *nl = strchr(sha, '\n');
            if (nl) *nl = '\0';
        }
        pclose(p);
    }
    snprintf(g_map_epoch, sizeof g_map_epoch, "%.8s-map%s", g_boot_id, sha);
    plat_report_kv(g_ctx->rep, "mapping_epoch", "%s", g_map_epoch);
    plat_report_kv(g_ctx->rep, "addr_map_path", "%s", g_map_in);
    return 0;
}

/* Build the four pools. Every constraint of ds sections 3.6/3.7 is applied
 * HERE, by construction, and then re-audited line by line. */
static int pools_setup(int depth)
{
    hs_pool_free(&g_p_same);
    hs_pool_free(&g_p_diff);
    hs_pool_free(&g_p_victim);
    hs_pool_free(&g_p_ctrl);

    if (!hb_pool_diff_cha_ok(g_cha_x, g_cha_y)) {
        REFUSE("REFUSED: CHA %d is not a legal diff-CHA for victim CHA "
                "%d -- they must differ and be in the SAME controller-"
                "reachability half. Otherwise the two arms' reachable iMC sets "
                "are disjoint, G_IMC_BALANCE can never pass, and the failure "
                "looks exactly like undersampling.\n", g_cha_y, g_cha_x);
        return -1;
    }

    void    *vb = g_buf.base;
    uint64_t pb = g_buf.chunks[0].phys;
    uint64_t by = g_buf.chunks[0].bytes;

    /* Cap: 2048 visible sets x depth, plus slack. */
    size_t cap = (size_t)HS_MAX_SETS * (size_t)depth + 16;

    if (hs_pool_init(&g_p_same, cap) != 0 ||
        hs_pool_init(&g_p_diff, cap) != 0 ||
        hs_pool_init(&g_p_victim, 1024) != 0 ||
        hs_pool_init(&g_p_ctrl, 1024) != 0) {
        REFUSE("REFUSED: pool allocation failed\n");
        return -1;
    }

    /* The victim pool FIRST: it owns the reserved visible set outright, and
     * every pressure pool then excludes that set. Reserving it after the
     * pressure pools were built would leave the exclusion to luck. */
    hs_pool_req_t vr = { .cha = g_cha_x, .depth = HS_MAX_DEPTH,
                         .only_set = g_victim_set, .exclude_set = -1,
                         .step = HS_LINE };
    hs_pool_fill(&g_p_victim, &g_map, vb, pb, by, &vr, NULL, 0);
    if (g_p_victim.n < 8) {
        REFUSE("REFUSED: the reserved victim set (CHA %d, PA[16:6] = "
                "%d) holds only %zu lines in this window\n",
                g_cha_x, g_victim_set, g_p_victim.n);
        return -1;
    }

    hs_pool_req_t sr = { .cha = g_cha_x, .depth = depth, .only_set = -1,
                         .exclude_set = g_victim_set, .step = HS_LINE };
    hs_pool_req_t dr = { .cha = g_cha_y, .depth = depth, .only_set = -1,
                         .exclude_set = g_victim_set, .step = HS_LINE };
    hs_pool_fill(&g_p_same, &g_map, vb, pb, by, &sr, NULL, 0);
    hs_pool_fill(&g_p_diff, &g_map, vb, pb, by, &dr, NULL, 0);
    if (g_p_same.n == 0 || g_p_diff.n == 0) {
        REFUSE("REFUSED: a pressure pool came out empty "
                "(same %zu, diff %zu)\n", g_p_same.n, g_p_diff.n);
        return -1;
    }

    /* The control pool: the SAME geometry as the same-arm pressure, but its
     * own lines, so alloc_noentry / lookup_miss never touch a line whose
     * history includes a real construction. It is small -- the controls are
     * identification, not a rate ladder. */
    hs_pool_req_t cr = { .cha = g_cha_x, .depth = 4, .only_set = -1,
                         .exclude_set = g_victim_set, .step = HS_LINE };
    uint64_t *skip = malloc((g_p_same.n + g_p_victim.n) * sizeof *skip);
    size_t nskip = 0;
    if (skip) {
        for (size_t i = 0; i < g_p_same.n; i++)   skip[nskip++] = g_p_same.phys[i];
        for (size_t i = 0; i < g_p_victim.n; i++) skip[nskip++] = g_p_victim.phys[i];
    }
    hs_pool_fill(&g_p_ctrl, &g_map, vb, pb, by, &cr, skip, nskip);
    free(skip);

    /* The control arena. Its CHA is chosen to be neither X nor Y, so the
     * handshake spins of hs_batch and hs_probe are invisible to both the
     * pressure counter and the probe counter. */
    hs_pool_free(&g_p_ctlarena);
    if (hs_pool_init(&g_p_ctlarena, 256) != 0) return -1;
    g_cha_ctl = -1;
    for (int c = 0; c < g_map.nslice && g_cha_ctl < 0; c++) {
        if (c == g_cha_x || c == g_cha_y) continue;
        hs_pool_req_t ar = { .cha = c, .depth = HS_MAX_DEPTH, .only_set = -1,
                             .exclude_set = g_victim_set, .step = HS_LINE };
        g_p_ctlarena.n = 0;
        if (hs_pool_fill(&g_p_ctlarena, &g_map, vb, pb, by, &ar, NULL, 0)
            >= (size_t)(HS_BATCH_CTL_LINES + HS_PROBE_CTL_LINES))
            g_cha_ctl = c;
    }
    if (g_cha_ctl < 0) {
        REFUSE("REFUSED: no CHA other than %d and %d could supply a "
                "control arena; the handshake spins would land on a measured "
                "counter\n", g_cha_x, g_cha_y);
        return -1;
    }

    /* Shard both pressure pools over the holder cores. The realised maximum
     * lines per (core, visible set) is what G_HOLDER_RESIDENCY reads. */
    int ncore = g_ns1;   /* == g_ns0; main refuses a mismatch up front */
    int m1 = hs_pool_shard(&g_p_same, ncore);
    int m2 = hs_pool_shard(&g_p_diff, ncore);
    hs_pool_shard(&g_p_ctrl, ncore);
    g_sharding_max = m1 > m2 ? m1 : m2;

    hs_pool_audit(&g_p_same,   &g_map, &g_a_same);
    hs_pool_audit(&g_p_diff,   &g_map, &g_a_diff);
    hs_pool_audit(&g_p_victim, &g_map, &g_a_victim);
    hs_pool_box_vector(&g_a_same,   g_vec_same,   sizeof g_vec_same);
    hs_pool_box_vector(&g_a_diff,   g_vec_diff,   sizeof g_vec_diff);
    hs_pool_box_vector(&g_a_victim, g_vec_victim, sizeof g_vec_victim);

    uint64_t *scr = malloc((g_p_same.n + g_p_diff.n + g_p_victim.n +
                            g_p_ctrl.n) * 2 * sizeof(uint64_t));
    int disj = scr
            && hs_pool_disjoint(&g_p_same, &g_p_victim, scr)
            && hs_pool_disjoint(&g_p_diff, &g_p_victim, scr)
            && hs_pool_disjoint(&g_p_same, &g_p_diff, scr)
            && hs_pool_disjoint(&g_p_ctrl, &g_p_same, scr)
            && hs_pool_disjoint(&g_p_ctrl, &g_p_victim, scr);
    free(scr);
    if (!disj) {
        REFUSE("REFUSED: the pressure, victim and control pools share "
                "lines\n");
        return -1;
    }

    g_batch_lines = (long long)g_p_same.n;
    snprintf(g_press_chas, sizeof g_press_chas, "%d", g_cha_x);

    plat_report_kv_int(g_ctx->rep, "set_depth", depth);
    plat_report_kv_int(g_ctx->rep, "press_same_lines", (long long)g_p_same.n);
    plat_report_kv_int(g_ctx->rep, "press_diff_lines", (long long)g_p_diff.n);
    plat_report_kv_int(g_ctx->rep, "victim_lines", (long long)g_p_victim.n);
    plat_report_kv_int(g_ctx->rep, "control_lines", (long long)g_p_ctrl.n);
    plat_report_kv_int(g_ctx->rep, "same_sets_full", g_p_same.nsets);
    plat_report_kv_int(g_ctx->rep, "same_sets_short", g_p_same.nsets_short);
    plat_report_kv_int(g_ctx->rep, "diff_sets_full", g_p_diff.nsets);
    plat_report_kv_int(g_ctx->rep, "max_lines_per_core_set", g_sharding_max);
    plat_report_kv_int(g_ctx->rep, "ctl_arena_cha", g_cha_ctl);
    plat_report_kv(g_ctx->rep, "same_imc_vector", "%s", g_vec_same);
    plat_report_kv(g_ctx->rep, "diff_imc_vector", "%s", g_vec_diff);
    plat_report_kv(g_ctx->rep, "victim_imc_vector", "%s", g_vec_victim);
    plat_report_kv_dbl(g_ctx->rep, "same_imc_imbalance", g_a_same.box_imbalance);
    plat_report_kv_dbl(g_ctx->rep, "diff_imc_imbalance", g_a_diff.box_imbalance);
    plat_report_say(g_ctx->rep,
        "  pools d=%d: same=%zu (CHA %d, %d full sets, imc %s) "
        "diff=%zu (CHA %d, imc %s) victim=%zu (set %d) ctrl=%zu; "
        "max lines per (core,set)=%d\n",
        depth, g_p_same.n, g_cha_x, g_p_same.nsets, g_vec_same,
        g_p_diff.n, g_cha_y, g_vec_diff, g_p_victim.n, g_victim_set,
        g_p_ctrl.n, g_sharding_max);
    return 0;
}

/* Bind the barriered worker pools to one arm's pressure pool. The batch owns
 * its shards, so switching arms tears the pool down and rebuilds it -- which
 * is legal only between windows. */
static int bind_arm(hs_rel_t rel)
{
    if (g_batch && g_bound_rel == rel) return 0;
    if (g_batch) { hs_batch_stop(g_batch); g_batch = NULL; }

    hs_batch_cfg_t bc;
    memset(&bc, 0, sizeof bc);
    bc.ncore_s1 = g_ns1;
    bc.ncore_s0 = g_ns0;
    for (int i = 0; i < g_ns1; i++) bc.cpu_s1[i] = g_s1cpu[i];
    for (int i = 0; i < g_ns0; i++) bc.cpu_s0[i] = g_s0cpu[i];
    bc.pool = (rel == HS_REL_SAME) ? &g_p_same : &g_p_diff;
    bc.ctl_lines = g_p_ctlarena.virt;

    g_batch = hs_batch_start(&bc);
    if (!g_batch) {
        REFUSE("REFUSED: could not start the batch worker pools for "
                "the %s arm\n", hs_rel_name(rel));
        return -1;
    }
    char why[192];
    if (!hs_batch_contract_ok(g_batch, why, sizeof why)) {
        REFUSE("REFUSED: batch contract violated: %s\n", why);
        hs_batch_stop(g_batch);
        g_batch = NULL;
        return -1;
    }
    g_bound_rel = rel;
    snprintf(g_press_chas, sizeof g_press_chas, "%d",
             rel == HS_REL_SAME ? g_cha_x : g_cha_y);
    return 0;
}

/* ---- one measurement window --------------------------------------------- */

typedef struct {
    hs_win_t win;
    uint64_t counted_ns;        /* SHUTTER-OPEN time, not wall time          */
    uint64_t wall_ns;
    uint64_t s0_writes, s1_writes;
    int      nrounds;
    int      nphase_short;      /* phases a worker did not finish in full    */
    double   pace_err;

    /* whole-window deltas, one CHA each */
    double   press[PLAT_CHA_SLOTS];     /* at the pressure CHA               */
    double   probecha[PLAT_CHA_SLOTS];  /* at CHA X                          */

    /* the tight bracket around the probe burst at CHA X, per timed op */
    double   x_slot[PLAT_CHA_SLOTS];    /* WORK - scaled IDLE                */
    double   x_work[PLAT_CHA_SLOTS];
    double   x_idle[PLAT_CHA_SLOTS];
    uint64_t burst_ns, idle_ns;

    /* The per-FINAL-OP figures, from the census taps inside the probe relay.
     * x_slot counts the WHOLE sample (three writes, all of which reach the
     * home CHA); x_census counts only the timed op. The A-entry oracle can
     * only be read off x_census. -1 when the census was off. */
    double   x_census[PLAT_CHA_SLOTS];
    double   x_census_floor[PLAT_CHA_SLOTS];
    uint64_t census_n;

    hs_probe_res_t pr;
    double   lat_med, lat_p25, lat_p75;

    int      nbin;
    double   zero_bin_frac, hit_cv;
    /* THE STABILITY METRIC IS PER ROUND, NOT PER MILLISECOND.
     * A counted window is a train of short target phases with frozen gaps
     * between them, and a wall-clock bin lands wherever it lands: with rounds
     * of ~0.35 ms and a 1 ms bin, most bins straddle a frozen gap and the CV
     * of the series describes the ROUND STRUCTURE rather than the load. The
     * round is the natural unit -- one phase, one rate -- and "was the load
     * steady" is exactly "did every round run at the same rate". */
    int      nround_bin;
    double   round_cv, round_zero_frac;
    double   third_mops[3];
    double   aperf, mperf;
    char     bank_id[32];
} hs_wres_t;

static void *g_bank_v[HS_PROBE_MAX];
static uint64_t g_bank_p[HS_PROBE_MAX];
static size_t g_victim_cur;
static uint64_t g_bins[8192];
static double   g_round_rate[8192];
static int g_nbin_cap = 8192;

static void take_bank(int n)
{
    for (int i = 0; i < n; i++) {
        size_t k = (g_victim_cur + (size_t)i) % g_p_victim.n;
        g_bank_v[i] = g_p_victim.virt[k];
        g_bank_p[i] = g_p_victim.phys[k];
    }
    g_victim_cur = (g_victim_cur + (size_t)n) % g_p_victim.n;
}

/* THE PROBE ACCUMULATOR.
 *
 * The insertion point is a position in the BATCH, not in the window (ds
 * section 3.5): "about 50% of the batch" means half the batch's lines have
 * been written. A counted window holds many rounds of the target phase, and a
 * probe burst long enough to fill the window in one go would outlast a single
 * phase -- its later samples would then be taken with the pressure already
 * finished, which is exactly the condition the experiment is measuring the
 * absence of. So the burst is SMALL and fires once per round, at the same
 * batch progress every time, until the window's sample quota is filled.
 *
 * The idle half of the WORK - IDLE subtraction is the same bracket in the
 * rounds where no probe fires. Alternating them means the two brackets sit at
 * the SAME batch progress under the SAME load, which is a stronger match than
 * scaling one to the other's duration -- and it is what makes the per-op
 * figures at CHA X mean anything on the `same` arm at all.
 */
typedef struct {
    int      want;              /* samples this window should collect       */
    int      per_round;
    int      taken;
    int      round;             /* bracket index; even = work, odd = idle   */
    double   position;
    uint64_t est_burst_ns;      /* seeds the idle length; then measured      */
    hs_path_t path;
    hs_cons_t cons;
    uint64_t gap_ns;

    double   work_acc[PLAT_CHA_SLOTS], idle_acc[PLAT_CHA_SLOTS];
    uint64_t work_ns, idle_ns, work_ops;
    int      nwork, nidle;
    double   lat[HS_PROBE_MAX];
    int      nlat;
    uint64_t setup_ops, final_ops, dev_fail, dev_status;
    double   census[PLAT_CHA_SLOTS];
    double   census_floor[PLAT_CHA_SLOTS];
    uint64_t census_n;
    /* THE FREQUENCY WITNESS WATCHES THE BRACKETS, NOT THE WINDOW. The probe
     * core is idle between brackets -- a window-wide APERF/MPERF ratio is
     * then a statement about how long it slept, not about the frequency the
     * timed op ran at. */
    double   aperf, mperf;
} pbacc_t;

static void pb_init(pbacc_t *a, int want, int per_round, double position,
                    hs_path_t path, hs_cons_t cons, uint64_t gap_ns)
{
    memset(a, 0, sizeof *a);
    a->want = want;
    a->per_round = per_round > 0 ? per_round : 1;
    a->position = position;
    a->path = path;
    a->cons = cons;
    a->gap_ns = gap_ns;
    a->est_burst_ns = (uint64_t)a->per_round * (gap_ns + 4000ULL);
}

static void pb_read(uint64_t *dst)
{
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        dst[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);
}

/* One bracket. @do_probe decides WORK or IDLE; both are otherwise identical.
 * Returns 0, or -1 if the probe relay failed. */
static int pb_bracket(pbacc_t *a, int do_probe)
{
    uint64_t c0[PLAT_CHA_SLOTS], c1[PLAT_CHA_SLOTS];
    uint64_t ap0 = 0, mp0 = 0;
    if (do_probe && g_freq_fd >= 0) {
        ap0 = read_msr(g_freq_fd, MSR_IA32_APERF);
        mp0 = read_msr(g_freq_fd, MSR_IA32_MPERF);
    }
    pb_read(c0);
    uint64_t t0 = now_ns();
    hs_probe_res_t r;
    memset(&r, 0, sizeof r);

    if (do_probe) {
        int n = a->per_round;
        if (a->taken + n > a->want) n = a->want - a->taken;
        if (n <= 0) do_probe = 0;
        else {
            take_bank(n);
            if (hs_probe_start(g_probe, a->path, a->cons, g_bank_v, g_bank_p,
                               (size_t)n, a->gap_ns) != 0)
                return -1;
            /* The census stations PARK at their op and wait for the
             * controller's counter reads, so the pump has to run here or the
             * burst never retires. When the census is off the pump is a
             * cheap load and returns immediately. */
            while (hs_probe_busy(g_probe)) {
                if (!hs_probe_census_pump(g_probe)) _mm_pause();
            }
            if (hs_probe_wait(g_probe, &r) != 0) return -1;
        }
    }
    if (!do_probe) spin_ns(a->est_burst_ns);

    uint64_t dt = now_ns() - t0;
    pb_read(c1);

    if (do_probe) {
        for (size_t i = 0; i < r.n && a->nlat < HS_PROBE_MAX; i++)
            a->lat[a->nlat++] = r.lat_ns[i];
        a->taken += (int)r.n;
        a->setup_ops += r.setup_ops;
        a->final_ops += r.final_ops;
        a->dev_fail  += r.dev_fail;
        a->dev_status = r.dev_status_last;
        for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
            a->work_acc[e] += d48(c0[e], c1[e]);
            a->census[e]       += r.census[e];
            a->census_floor[e] += r.census_floor[e];
        }
        a->census_n += r.census_n;
        if (g_freq_fd >= 0) {
            a->aperf += (double)(read_msr(g_freq_fd, MSR_IA32_APERF) - ap0);
            a->mperf += (double)(read_msr(g_freq_fd, MSR_IA32_MPERF) - mp0);
        }
        a->work_ns += dt;
        a->work_ops += r.final_ops;
        a->nwork++;
        /* the measured burst length is what the next idle bracket copies */
        a->est_burst_ns = dt;
    } else {
        for (int e = 0; e < PLAT_CHA_SLOTS; e++)
            a->idle_acc[e] += d48(c0[e], c1[e]);
        a->idle_ns += dt;
        a->nidle++;
    }
    a->round++;
    return 0;
}

/* Reduce the accumulators into the per-op figures. The idle side is scaled to
 * the work side's total duration, so an idle bracket that came out a little
 * long or short does not bias the subtraction. */
static void pb_reduce(const pbacc_t *a, hs_wres_t *w)
{
    w->burst_ns = a->work_ns;
    w->idle_ns  = a->idle_ns;
    w->census_n = a->census_n;
    /* The floor is the same bracket with no op in it; subtracting it leaves
     * the timed op alone. */
    for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
        w->x_census[e] = a->census_n
            ? (a->census[e] - a->census_floor[e]) / (double)a->census_n : -1.0;
        w->x_census_floor[e] = a->census_n
            ? a->census_floor[e] / (double)a->census_n : -1.0;
    }
    if (!a->work_ops || !a->nwork) {
        for (int e = 0; e < PLAT_CHA_SLOTS; e++)
            w->x_work[e] = w->x_idle[e] = w->x_slot[e] = -1.0;
        return;
    }
    double scale = a->idle_ns ? (double)a->work_ns / (double)a->idle_ns : 0.0;
    double nops = (double)a->work_ops;
    for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
        double work = a->work_acc[e];
        double idle = a->idle_acc[e] * scale;
        w->x_work[e] = work / nops;
        w->x_idle[e] = idle / nops;
        w->x_slot[e] = (work - idle) / nops;
    }
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

/* Latency is summarised as median + p25/p75, never mean +- sd: the host TSC
 * bracket has a heavy tail (an interrupt inside one bracket moves a mean by
 * more than the effect under measurement). */
static void lat_summary(const double *v, size_t n, double *med,
                        double *p25, double *p75)
{
    *med = *p25 = *p75 = -1.0;
    if (!n) return;
    double *s = malloc(n * sizeof *s);
    if (!s) return;
    memcpy(s, v, n * sizeof *s);
    qsort(s, n, sizeof *s, cmp_dbl);
    *med = s[n / 2];
    *p25 = s[(size_t)(0.25 * (double)n)];
    *p75 = s[(size_t)(0.75 * (double)n)];
    free(s);
}

/* TWO DISCARDED CYCLES, AND WHY EVERY COUNTED WINDOW NEEDS THEM.
 *
 * MEASURED 2026-08-28: the FIRST reset->alloc->drain cycle after a pool is
 * built has a degraded allocation survival yield at every set depth --
 * 0.485 / 0.870 / 0.117 / 0.631 at d = 4 / 8 / 16 / 23 -- while the second and
 * third cycles of the same pool land at 0.95-1.00. The cold cycle also runs
 * its allocation phase 2-3x slower and carries a nonzero dir_lookup/op where
 * the warm ones read 0.000. Read as a capacity result it looked like a
 * constant ~3800 surviving entries independent of the batch size; it is
 * nothing of the kind, it is the first touch of a freshly faulted pool.
 *
 * So every counted window and every calibration rep runs the cycle twice and
 * throws both away first. */
static int batch_warmup(char *why, size_t nwhy)
{
    hs_batch_counts_t c;
    /* SIX cycles, not two. MEASURED 2026-08-28: with two, the per-round rate
     * of a counted window drifted between its first and last third by a median
     * of 0.30 and a p75 of 0.54 -- the batch was still coming up to speed
     * inside the measurement. */
    for (int k = 0; k < 6; k++) {
        if (hs_batch_run(g_batch, HS_PH_RESET_S1, 0, &c, why, nwhy) != 0) return -1;
        if (hs_batch_run(g_batch, HS_PH_ALLOC_S0, 0, &c, why, nwhy) != 0) return -1;
        if (hs_batch_run(g_batch, HS_PH_LOOKUP_S1, 0, &c, why, nwhy) != 0) return -1;
    }
    return 0;
}

/* Run ONE window.
 *
 * THE WINDOW IS DEFINED BY COUNTED TIME, NOT WALL TIME. The PMON shutter is
 * open only while the TARGET phase runs; the complementary phase that puts the
 * batch back at its start state runs frozen. All three windows of a cell
 * (solo_before, loaded, solo_after) therefore accumulate the same counted
 * duration, and the ambient each carries is comparable by construction --
 * which is what makes the WORK - PROBE_ONLY subtraction of ds section 5.2
 * mean anything.
 *
 * Inside a loaded window, one probe or idle bracket fires per round at a fixed
 * BATCH PROGRESS. See pbacc_t. */
static int run_window(hs_win_t win, hs_act_t act, hs_path_t path, hs_rel_t rel,
                      hs_cons_t cons, int parked, double pace_ns_per_chunk,
                      double position, int probe_n, hs_pass_t pass,
                      hs_wres_t *w, char *why, size_t nwhy)
{
    memset(w, 0, sizeof *w);
    w->win = win;
    int press_cha = (rel == HS_REL_SAME) ? g_cha_x : g_cha_y;
    int hit_slot = PASS_HIT_SLOT[pass];
    uint64_t gap_ns = (uint64_t)(g_probe_gap_us * 1000.0);
    uint64_t budget = (uint64_t)(g_window_ms * 1e6);

    if (path == HS_PATH_INTRACD && g_have_tg) {
        /* Empty the device's host-memory partition before the window. A DCOH
         * hit cannot be removed from a per-sample latency after the fact, so
         * it is made impossible in advance. */
        tgen_status_t st;
        if (tgen_ext_flush_host(&g_tg, &st) != 0 || st != TGEN_STATUS_SUCCESS) {
            snprintf(why, nwhy, "DCOH host-partition flush failed (%s)",
                     tgen_status_str(st));
            return -1;
        }
    }

    int freq_cpu = (path == HS_PATH_INTRAC) ? g_cpu_probe : g_cpu_b0;
    uint64_t a_ap = rd_msr_cpu(freq_cpu, MSR_IA32_APERF);
    uint64_t a_mp = rd_msr_cpu(freq_cpu, MSR_IA32_MPERF);

    plat_cha_shutter(g_cha, 1);
    uint64_t p0[PLAT_CHA_SLOTS], q0[PLAT_CHA_SLOTS];
    for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
        p0[e] = plat_cha_read_one(g_cha, g_home_pkg, press_cha, e);
        q0[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);
    }

    /* The census costs eight MSR preads per sample. It buys the only per-op
     * figure the A-entry oracle can be decided on, and the oracle is decided
     * with the pressure PARKED and then carried (ds section 5.3) -- so it is
     * on exactly there. */
    hs_probe_census(g_probe, g_census_enable && parked);

    pbacc_t pa;
    pb_init(&pa, probe_n, g_probe_per_round, position, path, cons, gap_ns);
    snprintf(w->bank_id, sizeof w->bank_id, "v%05zu", g_victim_cur);

    uint64_t counted = 0;
    uint64_t wall0 = now_ns();
    int binp = 0;
    uint64_t bin_next = 0;
    double  third_v[3] = { -1, -1, -1 };
    uint64_t third_t[3] = { 0, 0, 0 };
    int nthird = 0;
    double base_hit = (double)(p0[hit_slot] & CHA_M48);

    if (parked) {
        /* ---- the parked / probe-only shape ------------------------------
         * No phases, so the brackets simply alternate back to back until the
         * sample quota is filled, and the rest of the counted time is held
         * open so the window's ambient matches the loaded window's. */
        plat_cha_shutter(g_cha, 0);
        uint64_t t0 = now_ns();
        bin_next = t0 + (uint64_t)(g_bin_ms * 1e6);
        for (;;) {
            uint64_t el = now_ns() - t0;
            if (pa.taken < pa.want || pa.nidle < pa.nwork) {
                if (pb_bracket(&pa, pa.taken < pa.want && (pa.round % 2) == 0) != 0) {
                    plat_cha_shutter(g_cha, 1);
                    snprintf(why, nwhy, "the probe relay failed");
                    return -1;
                }
            }
            if (now_ns() >= bin_next && binp < g_nbin_cap) {
                g_bins[binp++] = plat_cha_read_one(g_cha, g_home_pkg,
                                                   press_cha, hit_slot);
                bin_next += (uint64_t)(g_bin_ms * 1e6);
            }
            while (nthird < 3 &&
                   (double)el >= (double)(nthird + 1) * (double)budget / 3.0) {
                third_v[nthird] = (double)plat_cha_read_one(g_cha, g_home_pkg,
                                                            press_cha, hit_slot);
                third_t[nthird] = el;
                nthird++;
            }
            if (el >= budget && pa.taken >= pa.want) break;
            if (pa.taken >= pa.want && pa.nidle >= pa.nwork) {
                struct timespec ts = { 0, 50000 };
                nanosleep(&ts, NULL);
            }
        }
        counted = now_ns() - t0;
        plat_cha_shutter(g_cha, 1);
        w->nrounds = pa.round;
    } else {
        /* ---- the loaded shape: target phases counted, complements frozen -- */
        hs_phase_t tgt = hs_act_phase(act);
        hs_phase_t cmp = hs_act_complement(act);
        hs_state_t need = (tgt == HS_PH_ALLOC_S0) ? HS_ST_M_S1 : HS_ST_M_S0;
        int guard = 0;
        uint64_t round_prev_hit = plat_cha_read_one(g_cha, g_home_pkg,
                                                    press_cha, hit_slot);
        if (batch_warmup(why, nwhy) != 0) return -1;
        while (counted < budget || pa.taken < pa.want || pa.nidle < pa.nwork) {
            if (++guard > 20000) {
                snprintf(why, nwhy, "window never converged (%d rounds, "
                         "%d/%d samples)", guard, pa.taken, pa.want);
                plat_cha_shutter(g_cha, 1);
                return -1;
            }
            /* Put the batch back at the target's start state, FROZEN. */
            if (hs_batch_state(g_batch) != need) {
                hs_batch_counts_t cc;
                hs_phase_t fix = (hs_batch_state(g_batch) == HS_ST_UNBUILT)
                               ? HS_PH_RESET_S1 : cmp;
                if (hs_batch_run(g_batch, fix, 0, &cc, why, nwhy) != 0) {
                    if (hs_batch_run(g_batch, HS_PH_RESET_S1, 0, &cc,
                                     why, nwhy) != 0) {
                        plat_cha_shutter(g_cha, 1);
                        return -1;
                    }
                }
                if (hs_batch_state(g_batch) != need) continue;
            }

            if (hs_batch_arm(g_batch, tgt, why, nwhy) != 0) {
                plat_cha_shutter(g_cha, 1);
                return -1;
            }
            plat_cha_shutter(g_cha, 0);
            uint64_t t0 = now_ns();
            bin_next = t0 + (uint64_t)(g_bin_ms * 1e6);
            hs_batch_go(g_batch, (uint64_t)pace_ns_per_chunk, 0);

            int fired = 0;
            for (;;) {
                if (!fired && hs_batch_progress(g_batch) >= pa.position) {
                    int want_work = (pa.taken < pa.want) && ((pa.round % 2) == 0);
                    int want_idle = (pa.nidle < pa.nwork) && ((pa.round % 2) == 1);
                    if (want_work || want_idle) {
                        if (pb_bracket(&pa, want_work) != 0) {
                            plat_cha_shutter(g_cha, 1);
                            snprintf(why, nwhy, "the probe relay failed");
                            return -1;
                        }
                    }
                    fired = 1;
                }
                uint64_t el = now_ns() - t0;
                if (now_ns() >= bin_next && binp < g_nbin_cap) {
                    g_bins[binp++] = plat_cha_read_one(g_cha, g_home_pkg,
                                                       press_cha, hit_slot);
                    bin_next += (uint64_t)(g_bin_ms * 1e6);
                }
                while (nthird < 3 &&
                       (double)(counted + el) >=
                       (double)(nthird + 1) * (double)budget / 3.0) {
                    third_v[nthird] = (double)plat_cha_read_one(g_cha, g_home_pkg,
                                                                press_cha, hit_slot);
                    third_t[nthird] = counted + el;
                    nthird++;
                }
                if (!hs_batch_busy(g_batch)) break;
                struct timespec ts = { 0, 5000 };
                nanosleep(&ts, NULL);
            }
            uint64_t dt = now_ns() - t0;
            plat_cha_shutter(g_cha, 1);
            counted += dt;
            {
                uint64_t hnow = plat_cha_read_one(g_cha, g_home_pkg,
                                                  press_cha, hit_slot);
                if (w->nround_bin < g_nbin_cap && dt > 0) {
                    g_round_rate[w->nround_bin++] =
                        d48(round_prev_hit, hnow) * 1e3 / (double)dt;
                }
                round_prev_hit = hnow;
            }

            hs_batch_counts_t cc;
            if (hs_batch_done(g_batch, &cc) != 0) {
                snprintf(why, nwhy, "a pressure worker did not retire its pass");
                return -1;
            }
            if (tgt == HS_PH_ALLOC_S0) w->s0_writes += cc.completed_writes;
            else                       w->s1_writes += cc.completed_writes;
            if (cc.nfinished != cc.nworkers) w->nphase_short++;
            w->pace_err = cc.pace_err;
            w->nrounds++;
        }
    }

    uint64_t p1[PLAT_CHA_SLOTS], q1[PLAT_CHA_SLOTS];
    for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
        p1[e] = plat_cha_read_one(g_cha, g_home_pkg, press_cha, e);
        q1[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);
    }
    uint64_t b_ap = rd_msr_cpu(freq_cpu, MSR_IA32_APERF);
    uint64_t b_mp = rd_msr_cpu(freq_cpu, MSR_IA32_MPERF);

    w->counted_ns = counted;
    w->wall_ns    = now_ns() - wall0;
    for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
        w->press[e]    = d48(p0[e], p1[e]);
        w->probecha[e] = d48(q0[e], q1[e]);
    }
    /* window-wide, kept only as the fallback when no work bracket ran */
    w->aperf = (double)(b_ap - a_ap);
    w->mperf = (double)(b_mp - a_mp);

    pb_reduce(&pa, w);
    if (pa.mperf > 0) { w->aperf = pa.aperf; w->mperf = pa.mperf; }
    w->pr.n = (size_t)pa.nlat;
    for (int i = 0; i < pa.nlat; i++) w->pr.lat_ns[i] = pa.lat[i];
    w->pr.setup_ops = pa.setup_ops;
    w->pr.final_ops = pa.final_ops;
    w->pr.dev_fail  = pa.dev_fail;
    w->pr.dev_status_last = pa.dev_status;
    lat_summary(w->pr.lat_ns, w->pr.n, &w->lat_med, &w->lat_p25, &w->lat_p75);

    /* PER-ROUND STABILITY, AS ds SECTION 3.8 DEFINES IT: the fraction of
     * rounds that saw nothing, and the DRIFT between the first and last third
     * of the window. Not the CV of the per-round rate -- one round in three
     * carries a probe bracket and one does not, so a round-to-round CV of
     * 0.7-0.9 is the bracket schedule showing through, not an unsteady load.
     * What the gate has to exclude is a window whose rate WALKED, and thirds
     * are what the spec asks for. */
    if (w->nround_bin >= 6) {
        int zero = 0;
        double t[3] = { 0, 0, 0 };
        int    c[3] = { 0, 0, 0 };
        for (int i = 0; i < w->nround_bin; i++) {
            double r = g_round_rate[i];
            if (r <= 0.0) zero++;
            int k = (i * 3) / w->nround_bin;
            if (k > 2) k = 2;
            t[k] += r; c[k]++;
        }
        w->round_zero_frac = (double)zero / w->nround_bin;
        for (int k = 0; k < 3; k++) w->third_mops[k] = c[k] ? t[k] / c[k] : -1.0;
        double mean = (w->third_mops[0] + w->third_mops[1] + w->third_mops[2]) / 3.0;
        w->round_cv = (mean > 0.0)
                    ? fabs(w->third_mops[2] - w->third_mops[0]) / mean : 0.0;
    } else {
        w->round_zero_frac = 0.0;
        w->round_cv = 0.0;
    }

    /* short-bin stability at the pressure CHA */
    w->nbin = binp;
    if (binp >= 3) {
        int zero = 0;
        double sum = 0, sum2 = 0;
        int m = binp - 1;
        for (int i = 1; i < binp; i++) {
            double d = d48(g_bins[i-1], g_bins[i]);
            if (d <= 0.0) zero++;
            sum += d; sum2 += d * d;
        }
        double mean = sum / m;
        double var  = sum2 / m - mean * mean;
        w->zero_bin_frac = (double)zero / m;
        w->hit_cv = (mean > 0.0 && var > 0.0) ? sqrt(var) / mean : 0.0;
    }
    for (int k = 0; k < 3 && w->nround_bin < 6; k++) {
        if (third_v[k] < 0) { w->third_mops[k] = -1.0; continue; }
        double prev = (k == 0) ? base_hit : third_v[k-1];
        uint64_t dtn = third_t[k] - (k ? third_t[k-1] : 0);
        double dv = third_v[k] - prev;
        w->third_mops[k] = (dtn > 0 && dv >= 0) ? dv * 1e3 / (double)dtn : -1.0;
    }
    return 0;
}

/* ---- the post-allocation drain (ds section 5.2) -------------------------
 * `surviving allocs` is the only allocation oracle this part offers:
 * HITME_UPDATE is dead here, so an allocation is counted by the fact that the
 * NEXT lookup finds it. The drain therefore runs LOOKUP_S1 over the same
 * batch, with its own clear and read and NO probe in it.
 *
 * Its ambient control is the RESET_S1 pass that follows: the same S1 workers
 * writing the same lines, which are now local M, so every architectural event
 * except the HitMe hit repeats. That is the "matched empty drain" the ds asks
 * for, and it is matched by construction rather than by an assumption about
 * how ambient scales with time. */
typedef struct {
    double   hits, lookup, dir;
    double   amb_hits;
    uint64_t writes, amb_writes;
    uint64_t ns, amb_ns;
    double   net_hits;
} hs_drain_t;

static int run_drain(hs_rel_t rel, hs_pass_t pass, hs_drain_t *d,
                     char *why, size_t nwhy)
{
    (void)rel;
    memset(d, 0, sizeof *d);
    int cha = (rel == HS_REL_SAME) ? g_cha_x : g_cha_y;
    int hs = PASS_HIT_SLOT[pass];
    int ls = PASS_LOOKUP_SLOT[pass];
    int ds = PASS_DIR_SLOT[pass];

    if (hs_batch_state(g_batch) != HS_ST_M_S0) {
        snprintf(why, nwhy, "drain needs the batch at %s, it is %s",
                 hs_state_name(HS_ST_M_S0), hs_state_name(hs_batch_state(g_batch)));
        return -1;
    }

    hs_batch_counts_t cc;
    uint64_t a[PLAT_CHA_SLOTS], b[PLAT_CHA_SLOTS];

    plat_cha_shutter(g_cha, 1);
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        a[e] = plat_cha_read_one(g_cha, g_home_pkg, cha, e);
    if (hs_batch_arm(g_batch, HS_PH_LOOKUP_S1, why, nwhy) != 0) return -1;
    plat_cha_shutter(g_cha, 0);
    hs_batch_go(g_batch, 0, 0);
    if (hs_batch_done(g_batch, &cc) != 0) {
        plat_cha_shutter(g_cha, 1);
        snprintf(why, nwhy, "the drain pass did not retire");
        return -1;
    }
    plat_cha_shutter(g_cha, 1);
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        b[e] = plat_cha_read_one(g_cha, g_home_pkg, cha, e);
    d->hits   = d48(a[hs], b[hs]);
    d->lookup = (ls >= 0) ? d48(a[ls], b[ls]) : -1.0;
    d->dir    = (ds >= 0) ? d48(a[ds], b[ds]) : -1.0;
    d->writes = cc.completed_writes;
    d->ns     = cc.elapsed_ns;

    /* the matched empty drain */
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        a[e] = plat_cha_read_one(g_cha, g_home_pkg, cha, e);
    if (hs_batch_arm(g_batch, HS_PH_RESET_S1, why, nwhy) != 0) return -1;
    plat_cha_shutter(g_cha, 0);
    hs_batch_go(g_batch, 0, 0);
    if (hs_batch_done(g_batch, &cc) != 0) {
        plat_cha_shutter(g_cha, 1);
        snprintf(why, nwhy, "the empty-drain control did not retire");
        return -1;
    }
    plat_cha_shutter(g_cha, 1);
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        b[e] = plat_cha_read_one(g_cha, g_home_pkg, cha, e);
    d->amb_hits   = d48(a[hs], b[hs]);
    d->amb_writes = cc.completed_writes;
    d->amb_ns     = cc.elapsed_ns;

    d->net_hits = d->hits - d->amb_hits;
    return 0;
}

/* ---- a cell: three windows, one drain, one gate verdict ----------------- */

typedef struct {
    hs_act_t  act;
    hs_path_t path;
    hs_rel_t  rel;
    hs_pass_t pass;
    hs_cons_t cons;
    int       rep;
    int       parked;
    double    pace_ns;
    double    target_mops;
    const char *rate_tok;
    double    position;
    int       probe_n;
    char      logical[96], cellid[128];
} hs_cellcfg_t;

static double scale_to(double v, uint64_t from_ns, uint64_t to_ns)
{
    if (!from_ns) return 0.0;
    return v * (double)to_ns / (double)from_ns;
}

/* Emit every row of one finished cell and return the gate mask that passed. */
static uint32_t emit_cell(const hs_cellcfg_t *cc, const hs_wres_t *sb,
                          const hs_wres_t *ld, const hs_wres_t *sa,
                          const hs_drain_t *dr, int have_drain,
                          const char *reject)
{
    hs_cell_t c;
    memset(&c, 0, sizeof c);
    c.run_id = g_run_id; c.git_sha = g_git_sha; c.host_id = g_host_id;
    c.boot_id = g_boot_id; c.mapping_epoch = g_map_epoch;
    c.phase = g_phase_num;
    c.logical_cell = cc->logical; c.cell_id = cc->cellid;
    c.pass_id = (int)cc->pass;
    c.batch_rep = cc->rep;
    c.timestamp_utc = g_ts_utc;
    c.action = cc->act; c.path = cc->path; c.rel = cc->rel;
    c.rate_level = cc->rate_tok;
    c.probe_position = cc->position;
    c.home_socket = g_home_pkg;
    c.probe_cha = g_cha_x;
    c.pressure_chas = g_press_chas;
    c.imc_mix_id = (cc->rel == HS_REL_SAME) ? g_vec_same : g_vec_diff;
    c.visible_set_count = (cc->rel == HS_REL_SAME) ? g_p_same.nsets : g_p_diff.nsets;
    c.set_depth = g_depth;
    c.batch_lines = g_batch_lines;
    c.victim_set = g_victim_set;
    c.s1_builder_cpus = g_cpu_s1_str;
    c.s0_holder_cpus  = g_cpu_s0_str;
    c.probe_cpu = (cc->path == HS_PATH_INTRAC) ? g_cpu_probe : g_cpu_dev;
    c.controller_cpu = g_cpu_ctrl;
    c.probe_opcode = (cc->path == HS_PATH_INTRAC) ? "s1_store" : "tgen_wr_owned";
    c.device_dcoh  = (cc->path == HS_PATH_INTRAC) ? "-" : "flush_line";
    c.reject_reason = reject ? reject : "";

    uint64_t T = ld->counted_ns ? ld->counted_ns : 1;
    int hs = PASS_HIT_SLOT[cc->pass];
    int ls = PASS_LOOKUP_SLOT[cc->pass];
    int ds = PASS_DIR_SLOT[cc->pass];

    /* WORK - PROBE_ONLY, both scaled to the loaded window's counted time. */
    double lh = ld->press[hs];
    double sbh = scale_to(sb->press[hs], sb->counted_ns, T);
    double sah = scale_to(sa->press[hs], sa->counted_ns, T);
    int subok = 1;
    double noise = g_noise_frac * ((sbh > sah ? sbh : sah) + 1.0);
    double net_hit = hs_net_event(lh, sbh, sah, noise, &subok);

    double net_lk = -1.0, net_dr = -1.0;
    if (ls >= 0)
        net_lk = hs_net_event(ld->press[ls],
                              scale_to(sb->press[ls], sb->counted_ns, T),
                              scale_to(sa->press[ls], sa->counted_ns, T),
                              g_noise_frac * (sb->press[ls] + 1.0), NULL);
    if (ds >= 0)
        net_dr = hs_net_event(ld->press[ds],
                              scale_to(sb->press[ds], sb->counted_ns, T),
                              scale_to(sa->press[ds], sa->counted_ns, T),
                              g_noise_frac * (sb->press[ds] + 1.0), NULL);

    c.phase_time_ns = T;
    c.completed_s0_writes = ld->s0_writes;
    c.completed_s1_writes = ld->s1_writes;
    c.alloc_attempt_mops  = (double)ld->s0_writes * 1e3 / (double)T;
    c.lookup_attempt_mops = (double)ld->s1_writes * 1e3 / (double)T;
    c.net_hitme_lookup = net_lk;
    c.net_hitme_hit    = net_hit;
    c.net_dir_lookup   = net_dr;
    c.lookup_hit_mops  = net_hit * 1e3 / (double)T;
    c.lookup_hit_yield = ld->s1_writes ? net_hit / (double)ld->s1_writes : -1.0;
    c.s0_write_mops    = c.alloc_attempt_mops;

    if (have_drain) {
        /* THE YIELD IS PER BATCH, NOT PER WINDOW. A counted window holds many
         * rounds, and each round's frozen complementary phase CONSUMES the
         * entries the previous round made -- so the drain that follows the
         * window can only ever see the LAST round's survivors. Dividing that
         * by the window's whole S0 write count would report a yield of a few
         * percent for a construction that is actually near-perfect (measured
         * 2026-08-28: 0.02 that way against 0.96 per batch).
         *
         * The surviving-allocation RATE is then the attempt rate scaled by
         * that per-batch fraction, which is the quantity ds section 5.2 puts
         * on the ALLOC panel's x axis. */
        double B = (double)(c.batch_lines > 0 ? c.batch_lines : 1);
        c.post_lookup_hits = dr->net_hits;
        c.post_drain_ambient_hits = dr->amb_hits;
        c.alloc_survival_yield = dr->net_hits / B;
        c.surviving_alloc_mops = c.alloc_attempt_mops * c.alloc_survival_yield;
    } else {
        c.post_lookup_hits = -1.0;
        c.post_drain_ambient_hits = -1.0;
        c.surviving_alloc_mops = -1.0;
        c.alloc_survival_yield = -1.0;
    }

    if (cc->pass == HS_PASS_S) {
        c.snoop_sent    = ld->press[0];
        c.snoop_rsp_fwd = ld->press[2];
    } else {
        c.snoop_sent = c.snoop_rsp_fwd = -1.0;
    }
    /* Not instrumented in this build; recorded as -1 so a reducer can tell
     * "not measured" from "measured zero". See the README's blind spots. */
    c.upi_data = c.imc_reads = c.imc_writes = -1.0;

    c.probe_setup_ops = ld->pr.setup_ops;
    c.probe_final_ops = ld->pr.final_ops;
    c.device_bstat = ld->pr.dev_status_last;

    c.solo_before_ns = sb->lat_med;
    c.solo_after_ns  = sa->lat_med;
    c.solo_interp_ns = hs_solo_interp(sb->lat_med, sa->lat_med);

    /* ---- gates ------------------------------------------------------- */
    uint32_t g = 0;
    if (g_carry_pass & HS_G_TOPO_S1) g |= HS_G_TOPO_S1;

    /* the A-entry probe oracle, from the SOLO window: a probe hit and a
     * pressure hit at CHA X are the same event to the counter, so purity is
     * decided with the pressure parked and carried (ds section 5.3). */
    double hit_op = sb->census_n ? sb->x_census[hs] : sb->x_slot[hs];
    double lk_op  = (ls >= 0) ? (sb->census_n ? sb->x_census[ls] : sb->x_slot[ls]) : -1.0;
    double dir_op = (ds >= 0) ? (sb->census_n ? sb->x_census[ds] : sb->x_slot[ds]) : -1.0;
    double gh = (cc->path == HS_PATH_INTRAC) ? g_gate_hit : g_gate_hit_dev;
    double gd = (cc->path == HS_PATH_INTRAC) ? g_gate_dir : g_gate_dir_dev;
    uint32_t obit = (cc->path == HS_PATH_INTRAC) ? HS_G_A_PROBE_INTRAC
                                                 : HS_G_A_PROBE_INTRACD;
    /* THE ORACLE IS FROZEN IN PHASE 0 AND CARRIED (ds section 5.3). A probe
     * hit and a pressure hit at CHA X are the same event to the counter, so
     * purity cannot be re-decided under load; and re-deciding it per cell off
     * a 32-sample census makes a 1/op signal fluctuate across the threshold
     * for statistical reasons that have nothing to do with the cell. When
     * Phase 0 did not run in this invocation the cell's own parked window is
     * used, and the row says so through the gate mask. */
    if (g_carry_known & obit) {
        if (g_carry_pass & obit) g |= obit;
    } else {
        int oracle_ok = (hit_op >= gh) && (dir_op >= 0.0 ? dir_op <= gd : 1) &&
                        (lk_op  >= 0.0 ? lk_op >= gh : 1);
        if (oracle_ok) g |= obit;
    }

    /* phase identity: the counted window drove ONE side */
    hs_phase_t tgt = hs_act_phase(cc->act);
    int ident = cc->parked
              || (tgt == HS_PH_ALLOC_S0 ? (ld->s0_writes > 0 && ld->s1_writes == 0)
                                        : (ld->s1_writes > 0 && ld->s0_writes == 0));
    if (ident) g |= HS_G_PHASE_IDENTITY;

    /* A PARKED row has no pressure, so the three gates that describe the
     * pressure's own quality have nothing to judge. Requiring them would
     * reject the zero-load anchor of every curve for not having a load. */
    if (cc->parked) {
        g |= HS_G_ALLOC_SURVIVAL | HS_G_ALLOC_FORWARD | HS_G_LOOKUP_HIT;
    }
    if (have_drain && c.alloc_survival_yield >= g_gate_survival) {
        g |= HS_G_ALLOC_SURVIVAL;
        /* An S0 write served from MEMORY allocates nothing (measured 0.0000
         * hit/op in two earlier campaigns), so a high survival yield IS the
         * evidence that the forward path served the allocation. */
        g |= HS_G_ALLOC_FORWARD;
    }
    if (cc->act != HS_ACT_ALLOC) g |= HS_G_ALLOC_FORWARD;

    if (ld->s1_writes && c.lookup_hit_yield >= g_gate_lookup_hit)
        g |= HS_G_LOOKUP_HIT;

    if (g_carry_pass & HS_G_NOENTRY_CONTROL) g |= HS_G_NOENTRY_CONTROL;

    if (g_sharding_max > 0 && g_sharding_max <= g_gate_percore_set &&
        ld->nphase_short == 0)
        g |= HS_G_HOLDER_RESIDENCY;

    if (g_carry_pass & HS_G_PROBE_SET) g |= HS_G_PROBE_SET;

    /* The subtraction gate judges the counter that IS this cell's x. For a
     * LOOKUP cell that is net HITME_HIT at the pressure CHA. For an ALLOC cell
     * it is the post-phase drain, which carries its own matched empty-drain
     * control -- HITME_HIT during an allocation phase is near zero by
     * construction, so requiring ITS subtraction to stay positive would reject
     * every allocation cell for behaving correctly. */
    int xsub = (hs_act_phase(cc->act) == HS_PH_ALLOC_S0)
             ? (!have_drain || dr->net_hits >= 0.0)
             : subok;
    if (xsub && ld->pr.final_ops > 0 &&
        (sb->pr.final_ops == ld->pr.final_ops) &&
        (sa->pr.final_ops == ld->pr.final_ops))
        g |= HS_G_PROBE_SUBTRACT;

    /* G_CHA_REL: the pressure landed where the cell says it did. On the diff
     * arm CHA X must stay quiet; on the same arm CHA X IS the pressure CHA. */
    /* G_CHA_REL READS HITME_LOOKUP, NOT HITME_HIT.
     * An allocation phase produces lookups but almost no hits by construction,
     * so a placement witness built on the hit counter reads ~0 on every ALLOC
     * cell and rejects it for behaving correctly (20% of the 2026-08-28
     * campaign's rows failed exactly this way). The lookup counter moves for
     * both actions, which is what a placement witness needs. */
    int wslot = (ls >= 0) ? ls : hs;
    if (cc->parked) {
        g |= HS_G_CHA_REL;
    } else if (cc->rel == HS_REL_SAME) {
        if (ld->press[wslot] > 0 && ld->press[wslot] == ld->probecha[wslot])
            g |= HS_G_CHA_REL;
    } else {
        if (ld->press[wslot] > 0 && ld->probecha[wslot] < 0.1 * ld->press[wslot])
            g |= HS_G_CHA_REL;
    }

    if (hs_pool_imc_match(&g_a_same, &g_a_diff, g_gate_imc_tol))
        g |= HS_G_IMC_BALANCE;

    if (cc->parked ||
        (ld->nround_bin >= 3
         ? (ld->round_zero_frac <= g_gate_zero_bin && ld->round_cv <= g_gate_cv)
         : (ld->zero_bin_frac <= g_gate_zero_bin && ld->hit_cv <= g_gate_cv)))
        g |= HS_G_RATE_STABILITY;

    if (cc->path == HS_PATH_INTRAC ||
        (ld->pr.dev_fail == 0 && sb->pr.dev_fail == 0 && sa->pr.dev_fail == 0))
        g |= HS_G_DEVICE_CACHE;

    /* one pass in this run: the anchor cannot disagree with itself */
    if (tok_count(g_passes) <= 1) g |= HS_G_PASS_MATCH;
    else if (ld->press[hs] > 0)   g |= HS_G_PASS_MATCH;

    if (sb->lat_med > 0 && sa->lat_med > 0) {
        double m = 0.5 * (sb->lat_med + sa->lat_med);
        double dfx = fabs(sa->lat_med - sb->lat_med) / (m > 0 ? m : 1.0);
        if (dfx <= g_gate_solo_drift) g |= HS_G_SOLO_DRIFT;
    }

    if (cc->path == HS_PATH_INTRACD) {
        /* the estimator is the FPGA's own 400 MHz counter, which has no DVFS;
         * the host ratio is context and cannot gate */
        g |= HS_G_FREQ;
    } else if (ld->mperf > 0 && ld->aperf / ld->mperf >= g_gate_freq) {
        g |= HS_G_FREQ;
    }

    if (g_idle_mhit_seen >= 0.0 && g_idle_mhit_seen <= g_gate_idle_mhit)
        g |= HS_G_IDLE;

    c.gates_passed = g;

    /* ---- rows -------------------------------------------------------- */
    const hs_wres_t *wins[3] = { sb, ld, sa };
    const hs_win_t   wid[3]  = { HS_WIN_SOLO_BEFORE, HS_WIN_LOADED,
                                 HS_WIN_SOLO_AFTER };
    for (int k = 0; k < 3; k++) {
        c.win = wid[k];
        for (size_t i = 0; i < wins[k]->pr.n; i++) {
            hs_sample_t s;
            s.sample_id = (int)i;
            s.loaded_latency_ns = wins[k]->pr.lat_ns[i];
            s.delta_latency_ns = (c.solo_interp_ns >= 0)
                               ? wins[k]->pr.lat_ns[i] - c.solo_interp_ns : -1.0;
            hs_csv_row(g_csv, &c, &s);
        }
    }
    if (have_drain) {
        c.win = HS_WIN_DRAIN;
        c.phase_time_ns = dr->ns;
        c.completed_s1_writes = dr->writes;
        c.net_hitme_hit = dr->net_hits;
        c.net_hitme_lookup = dr->lookup;
        c.net_dir_lookup = dr->dir;
        hs_csv_row(g_csv, &c, NULL);
    }
    fflush(g_csv);
    return g;
}

/* ---- rate rungs --------------------------------------------------------- */

/* A rung is `parked` (no pressure at all), `unpaced` (the generator's own
 * ceiling), or a fraction of the Phase-1 ceiling. The fraction only SCHEDULES
 * the load; the x axis is always the achieved, counter-derived rate. */
static double pace_of(const char *tok, int *parked, double *target_mops)
{
    *parked = 0;
    *target_mops = -1.0;
    if (strcmp(tok, "parked") == 0) { *parked = 1; return 0.0; }
    if (strcmp(tok, "unpaced") == 0) return 0.0;
    double f = atof(tok);
    double ceil_m = g_ceiling_mops > 0 ? g_ceiling_mops : g_ceiling_seen;
    if (ceil_m <= 0 || f <= 0) return 0.0;
    double tgt = f * ceil_m;
    *target_mops = tgt;
    int nw = (hs_act_of("alloc") >= 0) ? g_ns0 : g_ns0;   /* per-side count  */
    if (nw <= 0) nw = 1;
    return (double)HS_BATCH_CHUNK * (double)nw * 1000.0 / tgt;
}

/* ---- Phase 0: the go/no-go oracle (ds section 4) ------------------------ */

static int phase0(void)
{
    char why[256];
    g_phase_num = 0;
    g_census_enable = 1;
    plat_report_say(g_ctx->rep, "\n== Phase 0: the A-entry probe oracle ==\n");

    int rc = 0;
    int npath = tok_count(g_paths);
    double normal_hit[HS_PATH_N] = { -1.0, -1.0 };
    double normal_dir[HS_PATH_N] = { -1.0, -1.0 };
    double normal_lk[HS_PATH_N]  = { -1.0, -1.0 };
    for (int pi = 0; pi < npath; pi++) {
        char tok[32];
        tok_at(g_paths, pi, tok, sizeof tok);
        int p = hs_path_of(tok);
        if (p < 0) { REFUSE("REFUSED: unknown path '%s'\n", tok); return -1; }
        if (p == HS_PATH_INTRACD && !g_have_tg) {
            plat_report_say(g_ctx->rep, "  IntraCD skipped: no traffic generator\n");
            continue;
        }
        for (int ci = 0; ci < 2; ci++) {
            hs_cons_t cons = ci ? HS_CONS_NOENTRY : HS_CONS_NORMAL;
            hs_wres_t sb, ld, sa;
            hs_cellcfg_t cc;
            memset(&cc, 0, sizeof cc);
            cc.act = ci ? HS_ACT_LOOKUP_MISS : HS_ACT_LOOKUP;
            cc.path = (hs_path_t)p; cc.rel = HS_REL_SAME; cc.pass = HS_PASS_H;
            cc.cons = cons; cc.parked = 1; cc.rate_tok = "parked";
            cc.position = g_position; cc.probe_n = g_probe_n; cc.rep = 0;
            snprintf(cc.logical, sizeof cc.logical, "p0.%s.%s",
                     hs_path_name(cc.path), hs_cons_name(cons));

            /* MEDIAN OF THREE, for the same reason the batch oracle takes one:
             * this is a 1/op signal read through a census floor that moves
             * with whatever else the machine is doing, and a single window can
             * land a whole campaign on the wrong side of a threshold. Each rep
             * is a complete solo/loaded/solo triple and all three are written
             * to result.csv. */
            int hs = PASS_HIT_SLOT[HS_PASS_H];
            int ls = PASS_LOOKUP_SLOT[HS_PASS_H];
            int ds = PASS_DIR_SLOT[HS_PASS_H];
            double hv[3], dv[3], lv[3], fv[3];
            for (int rep = 0; rep < 3; rep++) {
                cc.rep = rep;
                snprintf(cc.cellid, sizeof cc.cellid, "%s.r%d", cc.logical, rep);
                for (int k = 0; k < 3; k++) {
                    hs_wres_t *w = (k == 0) ? &sb : (k == 1) ? &ld : &sa;
                    hs_win_t wn = (k == 0) ? HS_WIN_SOLO_BEFORE
                                : (k == 1) ? HS_WIN_LOADED : HS_WIN_SOLO_AFTER;
                    if (run_window(wn, cc.act, cc.path, cc.rel, cons, 1, 0.0,
                                   cc.position, cc.probe_n, cc.pass, w,
                                   why, sizeof why) != 0) {
                        REFUSE("REFUSED: phase 0 window failed: %s\n", why);
                        return -1;
                    }
                }
                hv[rep] = ld.x_census[hs];
                dv[rep] = ld.x_census[ds];
                lv[rep] = ld.x_census[ls];
                fv[rep] = ld.x_census_floor[hs];
                plat_report_say(g_ctx->rep,
                    "  %-8s %-8s rep%d TIMED OP lookup/op=%.3f hit/op=%.3f "
                    "dir/op=%.3f (floor hit=%.3f lat_med=%.0f ns n=%zu "
                    "dev_fail=%" PRIu64 ")\n",
                    hs_path_name(cc.path), hs_cons_name(cons), rep,
                    lv[rep], hv[rep], dv[rep], fv[rep], ld.lat_med, ld.pr.n,
                    ld.pr.dev_fail);
                emit_cell(&cc, &sb, &ld, &sa, NULL, 0, "");
            }
            double hm[3], dm[3], lm[3];
            memcpy(hm, hv, sizeof hm); memcpy(dm, dv, sizeof dm);
            memcpy(lm, lv, sizeof lm);
            qsort(hm, 3, sizeof hm[0], cmp_dbl);
            qsort(dm, 3, sizeof dm[0], cmp_dbl);
            qsort(lm, 3, sizeof lm[0], cmp_dbl);

            double gh = (p == HS_PATH_INTRAC) ? g_gate_hit : g_gate_hit_dev;
            double gd = (p == HS_PATH_INTRAC) ? g_gate_dir : g_gate_dir_dev;
            if (cons == HS_CONS_NORMAL) {
                /* Held until the control has run: the directory half of the
                 * oracle is judged RELATIVE to it (see below). */
                normal_hit[p] = hm[1];
                normal_dir[p] = dm[1];
                normal_lk[p]  = lm[1];
            } else {
                /* THE CONTROL IS JUDGED AS A RATIO. The census floor moves by
                 * a few tenths of an event per op between runs, so an absolute
                 * cap near zero decides on the floor's mood. What the control
                 * has to show is that removing the entry COLLAPSES the hit. */
                double base = normal_hit[p] > 0 ? normal_hit[p] : 1.0;
                double ratio = hm[1] / base;
                int ok = ratio <= g_gate_noentry;
                plat_report_say(g_ctx->rep,
                    "    no-entry control: median hit/op=%.3f vs normal %.3f "
                    "= %.3f (cap %.2f) dir/op=%.3f -> %s\n",
                    hm[1], base, ratio, g_gate_noentry, dm[1],
                    ok ? "pass" : "FAIL");
                if (ok) g_carry_pass |= HS_G_NOENTRY_CONTROL;
                else rc = 2;

                /* THE DIRECTORY HALF OF THE ORACLE IS RELATIVE.
                 *
                 * The absolute dir/op of the DEVICE arm swings with the
                 * machine's ambient: the device's task is a whole MMIO
                 * sequence, so its bracket is tens of microseconds wide where
                 * the core's is a fraction of one, and even a duration-matched
                 * floor leaves a wide spread (measured 2026-08-28 across five
                 * runs: 0.115, 0.271, 0.438, 0.635, 1.328 -- all on a
                 * construction whose hit/op held at 0.95-1.21).
                 *
                 * What the oracle needs is that the HitMe hit REPLACED the
                 * directory read, and the no-entry control is the reference
                 * for that: it takes the directory path by construction. A
                 * normal arm whose dir/op is a fraction of the control's has
                 * shown it. The absolute cap still admits a clean arm whose
                 * control happened to read low. */
                double base_dir = normal_dir[p];
                double ctrl_dir = dm[1];
                int dir_ok = (base_dir <= gd) ||
                             (ctrl_dir > 0.3 && base_dir <= 0.5 * ctrl_dir);
                int ok2 = normal_hit[p] >= gh && dir_ok;
                plat_report_say(g_ctx->rep,
                    "    G_A_PROBE_%s: median lookup/op=%.3f hit/op=%.3f "
                    "(floor %.2f) dir/op=%.3f (cap %.2f, control %.3f) -> %s\n",
                    hs_path_name(cc.path), normal_lk[p], normal_hit[p], gh,
                    base_dir, gd, ctrl_dir, ok2 ? "pass" : "FAIL");
                if (ok2)
                    g_carry_pass |= (p == HS_PATH_INTRAC) ? HS_G_A_PROBE_INTRAC
                                                          : HS_G_A_PROBE_INTRACD;
                else rc = 2;
            }
            g_carry_known |= HS_G_A_PROBE_INTRAC | HS_G_A_PROBE_INTRACD |
                             HS_G_NOENTRY_CONTROL;
        }
    }

    /* The batch oracle: one allocation phase, then the drain that must find
     * what it left, then the empty-drain control that must not. */
    if (bind_arm(HS_REL_SAME) != 0) return -1;
    if (batch_warmup(why, sizeof why) != 0) {
        REFUSE("REFUSED: batch warm-up failed: %s\n", why);
        return -1;
    }
    /* THE BATCH ORACLE, MEDIAN OF THREE. A single reset->alloc->drain cycle
     * has a spread of its own: eight measurements across 2026-08-28 gave
     * survival yields of 0.985 0.955 0.945 0.935 0.930 0.921 0.919 0.670, so
     * one cycle can land a whole campaign on the wrong side of a floor for no
     * reason but which cycle it was. The median of three is the reported
     * number and the one the gate reads. */
    double ylist[3] = { -1, -1, -1 };
    double amops = 0, dmops = 0;
    uint64_t last_alloc_w = 0;
    for (int rep = 0; rep < 3; rep++) {
        hs_batch_counts_t rc1, ac;
        if (hs_batch_run(g_batch, HS_PH_RESET_S1, 0, &rc1, why, sizeof why) != 0) {
            REFUSE("REFUSED: RESET_S1 failed: %s\n", why);
            return -1;
        }
        uint64_t a0 = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x,
                                        PASS_HIT_SLOT[HS_PASS_H]);
        plat_cha_shutter(g_cha, 1);
        if (hs_batch_arm(g_batch, HS_PH_ALLOC_S0, why, sizeof why) != 0) return -1;
        plat_cha_shutter(g_cha, 0);
        hs_batch_go(g_batch, 0, 0);
        if (hs_batch_done(g_batch, &ac) != 0) return -1;
        plat_cha_shutter(g_cha, 1);
        uint64_t a1 = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x,
                                        PASS_HIT_SLOT[HS_PASS_H]);

        hs_drain_t dr;
        if (run_drain(HS_REL_SAME, HS_PASS_H, &dr, why, sizeof why) != 0) {
            REFUSE("REFUSED: drain failed: %s\n", why);
            return -1;
        }
        ylist[rep] = ac.completed_writes
                   ? dr.net_hits / (double)ac.completed_writes : -1.0;
        amops = ac.elapsed_ns
              ? (double)ac.completed_writes * 1e3 / (double)ac.elapsed_ns : 0;
        dmops = dr.ns ? (double)dr.writes * 1e3 / (double)dr.ns : 0;
        last_alloc_w = ac.completed_writes;
        if (dmops > g_ceiling_seen) g_ceiling_seen = dmops;
        if (amops > g_ceiling_seen) g_ceiling_seen = amops;
        plat_report_say(g_ctx->rep,
            "  batch rep %d: alloc %llu writes %.3f ms (%.1f Mops/s, hits during "
            "alloc=%.0f); drain %.3f ms (%.1f Mops/s) hits=%.0f amb=%.0f "
            "net=%.0f yield=%.3f\n",
            rep, (unsigned long long)ac.completed_writes,
            (double)ac.elapsed_ns / 1e6, amops, d48(a0, a1),
            (double)dr.ns / 1e6, dmops, dr.hits, dr.amb_hits, dr.net_hits,
            ylist[rep]);
    }
    qsort(ylist, 3, sizeof ylist[0], cmp_dbl);
    double yield = ylist[1];
    (void)last_alloc_w;

    plat_report_kv_dbl(g_ctx->rep, "p0_alloc_attempt_mops", amops);
    plat_report_kv_dbl(g_ctx->rep, "p0_drain_attempt_mops", dmops);
    plat_report_kv_dbl(g_ctx->rep, "p0_alloc_survival_yield_median", yield);
    plat_report_say(g_ctx->rep,
        "  batch d=%d B=%lld: survival yield %.3f %.3f %.3f -> median %.3f "
        "(floor %.2f) -> %s\n",
        g_depth, g_batch_lines, ylist[0], ylist[1], ylist[2], yield,
        g_gate_survival, yield >= g_gate_survival ? "pass" : "FAIL");
    if (yield >= g_gate_survival) g_carry_pass |= HS_G_ALLOC_SURVIVAL |
                                                  HS_G_ALLOC_FORWARD;
    else rc = 2;

    /* placement evidence */
    int imc_ok = hs_pool_imc_match(&g_a_same, &g_a_diff, g_gate_imc_tol);
    plat_report_say(g_ctx->rep,
        "  placement: same imc %s (imbalance %.3f), diff imc %s "
        "(imbalance %.3f) -> G_IMC_BALANCE %s\n",
        g_vec_same, g_a_same.box_imbalance, g_vec_diff,
        g_a_diff.box_imbalance, imc_ok ? "pass" : "FAIL");
    if (imc_ok) g_carry_pass |= HS_G_IMC_BALANCE; else rc = 2;

    /* G_PROBE_SET: structural disjointness was proven at pool build time; the
     * remaining half is that the victim's own entry survives the largest
     * same-CHA pressure this run will apply. Phase 1's max-d rung is where
     * that is measured; here we record the structural half. */
    g_carry_pass |= HS_G_PROBE_SET;
    return rc;
}

/* ---- Phase 1: occupancy, rate and insertion-point calibration ----------- */

static int phase1(void)
{
    char why[256];
    g_phase_num = 1;
    g_census_enable = 0;
    plat_report_say(g_ctx->rep, "\n== Phase 1: d ladder, rate ceiling, "
                    "insertion point ==\n");
    plat_report_say(g_ctx->rep,
        "  d   rep  B        alloc_ms  aMops    dMops    | per completed S0 "
        "write, at CHA X | drain\n");

    int nd = tok_count(g_depth_ladder);
    double best_yield = -1.0;
    int    best_d = -1;
    /* The ladder walks --depth through every rung, so the operator's value has
     * to be saved and put back: without this, "Phase 2 keeps --depth" kept the
     * LAST RUNG instead. */
    int    operator_depth = g_depth;
    int hs = PASS_HIT_SLOT[HS_PASS_H];
    int ls = PASS_LOOKUP_SLOT[HS_PASS_H];
    int ds = PASS_DIR_SLOT[HS_PASS_H];

    for (int i = 0; i < nd; i++) {
        char tok[32];
        tok_at(g_depth_ladder, i, tok, sizeof tok);
        int d = atoi(tok);
        if (d <= 0 || d > HS_MAX_DEPTH) continue;
        g_depth = d;
        if (g_batch) { hs_batch_stop(g_batch); g_batch = NULL; g_bound_rel = HS_REL_N; }
        if (pools_setup(d) != 0) return -1;
        if (bind_arm(HS_REL_SAME) != 0) return -1;

        if (batch_warmup(why, sizeof why) != 0) return -1;
        double ysum = 0;
        int    ynum = 0;
        double ybest = -1.0;
        double ymin = 1e9;
        for (int rep = 0; rep < g_reps; rep++) {
            hs_batch_counts_t r0, ac;
            if (hs_batch_run(g_batch, HS_PH_RESET_S1, 0, &r0, why, sizeof why) != 0)
                return -1;

            /* The ALLOCATION phase's OWN counters. Without them a low survival
             * yield cannot be told apart from an allocation that never
             * happened: the first says the entries were made and replaced, the
             * second says the S0 writes were served from memory and made
             * nothing. dir_lookup/op ~ 1 during ALLOC is the fingerprint of a
             * real remote ownership request reaching the home. */
            uint64_t a0[PLAT_CHA_SLOTS], a1[PLAT_CHA_SLOTS];
            plat_cha_shutter(g_cha, 1);
            for (int e = 0; e < PLAT_CHA_SLOTS; e++)
                a0[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);
            if (hs_batch_arm(g_batch, HS_PH_ALLOC_S0, why, sizeof why) != 0)
                return -1;
            plat_cha_shutter(g_cha, 0);
            hs_batch_go(g_batch, 0, 0);
            if (hs_batch_done(g_batch, &ac) != 0) return -1;
            plat_cha_shutter(g_cha, 1);
            for (int e = 0; e < PLAT_CHA_SLOTS; e++)
                a1[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);

            hs_drain_t dr;
            if (run_drain(HS_REL_SAME, HS_PASS_H, &dr, why, sizeof why) != 0)
                return -1;

            double W = ac.completed_writes ? (double)ac.completed_writes : 1.0;
            double yield = dr.net_hits / W;
            double amops = ac.elapsed_ns
                         ? (double)ac.completed_writes * 1e3 / (double)ac.elapsed_ns : 0;
            double dmops = dr.ns ? (double)dr.writes * 1e3 / (double)dr.ns : 0;
            plat_report_say(g_ctx->rep,
                "  %-3d %-4d %-8lld %-9.3f %-8.1f %-8.1f | alloc lk/op=%.3f "
                "hit/op=%.3f dir/op=%.3f | drain hits=%.0f amb=%.0f net=%.0f "
                "yield=%.3f\n",
                d, rep, g_batch_lines, (double)ac.elapsed_ns / 1e6, amops, dmops,
                d48(a0[ls], a1[ls]) / W, d48(a0[hs], a1[hs]) / W,
                d48(a0[ds], a1[ds]) / W,
                dr.hits, dr.amb_hits, dr.net_hits, yield);
            ysum += yield; ynum++;
            if (yield > ybest) ybest = yield;
            if (yield < ymin)  ymin  = yield;
            if (dmops > g_ceiling_seen) g_ceiling_seen = dmops;
        }
        double ymean = ynum ? ysum / ynum : -1.0;
        /* d IS CHOSEN ON THE WORST REP, NOT THE MEAN.
         *
         * MEASURED 2026-08-28: at d = 24 a standalone cycle yields 0.96, and
         * twelve reps of a LOADED window at the same d decay 0.99 -> 0.06 with
         * occasional recoveries, while d = 8/12/16 hold 1.00 across twelve.
         * A mean over a few cycles cannot see that; the minimum can. The
         * batch at d = 24 is 49,128 lines homing to ONE CHA, which is where
         * the snoop filter and HitMe geometry of a single slice run out. */
        if (ymin >= g_gate_survival && d > best_d) { best_d = d; best_yield = ymin; }
        plat_report_say(g_ctx->rep,
            "  d=%-3d yield mean %.3f MIN %.3f over %d reps (best %.3f)%s\n",
            d, ymean, ymin, ynum, ybest,
            ymin >= g_gate_survival ? "" : "   <- rejected on the worst rep");
    }
    plat_report_kv_int(g_ctx->rep, "p1_d_bw", best_d);
    plat_report_kv_dbl(g_ctx->rep, "p1_d_bw_yield", best_yield);
    plat_report_kv_dbl(g_ctx->rep, "p1_ceiling_mops", g_ceiling_seen);
    plat_report_say(g_ctx->rep,
        "  d_bw = %d (largest d whose survival yield >= %.2f; measured %.3f); "
        "ceiling = %.2f Mops/s\n",
        best_d, g_gate_survival, best_yield, g_ceiling_seen);
    if (best_d < 0) {
        plat_report_say(g_ctx->rep,
            "  no d on the ladder held the survival-yield floor on its worst "
            "rep; the ladder gives Phase 2 no recommendation.\n");
        if (g_p1_set_depth) return 2;
    }

    /* PHASE 1's LADDER DOES NOT GET TO SET d FOR PHASE 2 BY DEFAULT.
     *
     * The ladder measures STANDALONE cycles -- reset, allocate, drain, with
     * nothing else running -- and that is not the condition Phase 2 measures
     * in. MEASURED 2026-08-28: the standalone ladder passes d = 24 with a
     * worst-rep yield of 0.927, while twelve LOADED windows at the same d
     * decay from 0.99 to 0.06 with occasional recoveries; d = 8/12/16 hold
     * 1.00 across twelve. The ladder is therefore advisory and --depth stays
     * the operator's, unless --p1-set-depth says otherwise.
     *
     * Either way the pools are rebuilt here, because the ladder left them at
     * its last rung. */
    if (g_p1_set_depth && best_d > 0) {
        plat_report_say(g_ctx->rep,
            "  --p1-set-depth: Phase 2 will use d = %d from the ladder. The "
            "ladder cannot see loaded-window decay -- check the yield holds "
            "across reps before trusting it.\n", best_d);
        g_depth = best_d;
    } else {
        g_depth = operator_depth;
        plat_report_say(g_ctx->rep,
            "  Phase 2 keeps --depth %d; the ladder's d_bw = %d is advisory "
            "(it measures standalone cycles, not loaded windows).\n",
            g_depth, best_d);
    }
    if (g_batch) { hs_batch_stop(g_batch); g_batch = NULL; g_bound_rel = HS_REL_N; }
    if (pools_setup(g_depth) != 0) return -1;

    /* The insertion-point ladder, at the frozen d. If the result depends on
     * where in the batch the probe lands, Phase 2 must keep position as an
     * axis rather than reporting one point (ds section 3.5). */
    int np = tok_count(g_positions);
    plat_report_say(g_ctx->rep,
        "  position  lat_med   lat_p25   lat_p75   hit_Mops    n\n");
    for (int i = 0; i < np; i++) {
        char tok[32];
        tok_at(g_positions, i, tok, sizeof tok);
        double pos = atof(tok);
        if (bind_arm(HS_REL_SAME) != 0) return -1;
        hs_wres_t w;
        if (run_window(HS_WIN_LOADED, HS_ACT_LOOKUP, HS_PATH_INTRAC,
                       HS_REL_SAME, HS_CONS_NORMAL, 0, 0.0, pos, g_probe_n,
                       HS_PASS_H, &w, why, sizeof why) != 0) {
            REFUSE("REFUSED: position %s window failed: %s\n", tok, why);
            return -1;
        }
        /* NOT hit/op: on the `same` arm under load, a probe hit and a
         * pressure hit at CHA X are the same event to the counter, so the
         * per-op figure is not a probe figure (ds section 5.3). What the
         * ladder decides is whether the LATENCY depends on where in the batch
         * the probe lands. */
        double xm = w.counted_ns
                  ? w.press[PASS_HIT_SLOT[HS_PASS_H]] * 1e3 / (double)w.counted_ns
                  : 0.0;
        plat_report_say(g_ctx->rep,
                        "  %-9.2f %-9.1f %-9.1f %-9.1f %-11.2f %zu\n",
                        pos, w.lat_med, w.lat_p25, w.lat_p75, xm, w.pr.n);
    }
    return 0;
}

/* ---- Phase 2: the formal matrix ---------------------------------------- */

static int phase2(void)
{
    char why[256];
    g_phase_num = 2;
    g_census_enable = 0;
    plat_report_say(g_ctx->rep, "\n== Phase 2: the bw-lat matrix ==\n");

    int na = tok_count(g_actions), npath = tok_count(g_paths);
    int nrel = tok_count(g_rels), nrate = tok_count(g_rates);
    int npass = tok_count(g_passes);
    int rc = 0;

    for (int ps = 0; ps < npass; ps++) {
        char ptok[8];
        tok_at(g_passes, ps, ptok, sizeof ptok);
        hs_pass_t pass = (ptok[0] == 'S') ? HS_PASS_S : HS_PASS_H;
        if (plat_cha_program(g_cha, PASS_EVT[pass], PLAT_CHA_SLOTS) < 0) {
            REFUSE("REFUSED: could not program CHA pass %s\n",
                    hs_pass_name(pass));
            return -1;
        }
        for (int ai = 0; ai < na; ai++) {
            char atok[32];
            tok_at(g_actions, ai, atok, sizeof atok);
            int act = hs_act_of(atok);
            if (act < 0) {
                REFUSE("REFUSED: unknown action '%s'\n", atok);
                return -1;
            }
            for (int pi = 0; pi < npath; pi++) {
                char ptk[32];
                tok_at(g_paths, pi, ptk, sizeof ptk);
                int path = hs_path_of(ptk);
                if (path < 0) return -1;
                if (path == HS_PATH_INTRACD && !g_have_tg) continue;
                for (int ri = 0; ri < nrel; ri++) {
                    char rtk[32];
                    tok_at(g_rels, ri, rtk, sizeof rtk);
                    int rel = hs_rel_of(rtk);
                    if (rel < 0) return -1;
                    if (bind_arm((hs_rel_t)rel) != 0) return -1;
                    for (int qi = 0; qi < nrate; qi++) {
                        char qtk[32];
                        tok_at(g_rates, qi, qtk, sizeof qtk);
                        int parked = 0;
                        double tgt = -1.0;
                        double pace = pace_of(qtk, &parked, &tgt);
                        /* POSITION IS AN AXIS, NOT A CHOICE. Phase 1 measured
                         * the probe latency moving with where in the batch it
                         * lands, so ds section 3.5 forbids reporting one
                         * position. --positions with a single value collapses
                         * it again for a caller who has shown it flat. */
                        int npos = tok_count(g_positions);
                        for (int pxi = 0; pxi < npos; pxi++) {
                        char pxt[16];
                        tok_at(g_positions, pxi, pxt, sizeof pxt);
                        double pos = atof(pxt);
                        for (int rep = 0; rep < g_reps; rep++) {
                            hs_cellcfg_t cc;
                            memset(&cc, 0, sizeof cc);
                            cc.act = (hs_act_t)act; cc.path = (hs_path_t)path;
                            cc.rel = (hs_rel_t)rel; cc.pass = pass;
                            cc.cons = HS_CONS_NORMAL;
                            cc.parked = parked; cc.pace_ns = pace;
                            cc.target_mops = tgt; cc.rate_tok = qtk;
                            cc.position = pos; cc.probe_n = g_probe_n;
                            cc.rep = rep;
                            snprintf(cc.logical, sizeof cc.logical,
                                     "%s.%s.%s.%s.x%s", hs_act_name(cc.act),
                                     hs_path_name(cc.path), hs_rel_name(cc.rel),
                                     qtk, pxt);
                            snprintf(cc.cellid, sizeof cc.cellid, "%s.p%s.r%d",
                                     cc.logical, hs_pass_name(pass), rep);

                            hs_wres_t sb, ld, sa;
                            hs_drain_t dr;
                            memset(&sb, 0, sizeof sb);
                            memset(&ld, 0, sizeof ld);
                            memset(&sa, 0, sizeof sa);
                            memset(&dr, 0, sizeof dr);
                            int have_drain = 0;
                            const char *reject = "";

                            /* solo_before -> loaded -> (drain) -> solo_after.
                             * A window that fails is not retried and not
                             * dropped: the cell is still written, with the
                             * stage that broke in reject_reason and
                             * admitted=0. Deleting it would hide a systematic
                             * failure as thin coverage. */
                            if (run_window(HS_WIN_SOLO_BEFORE, cc.act, cc.path,
                                    cc.rel, cc.cons, 1, 0.0, cc.position,
                                    cc.probe_n, pass, &sb, why, sizeof why) != 0) {
                                reject = "solo_before_failed";
                            } else if (run_window(HS_WIN_LOADED, cc.act, cc.path,
                                    cc.rel, cc.cons, parked, pace, cc.position,
                                    cc.probe_n, pass, &ld, why, sizeof why) != 0) {
                                reject = "loaded_failed";
                            } else {
                                if (!parked &&
                                    hs_act_phase(cc.act) == HS_PH_ALLOC_S0 &&
                                    hs_batch_state(g_batch) == HS_ST_M_S0 &&
                                    run_drain(cc.rel, pass, &dr, why,
                                              sizeof why) == 0)
                                    have_drain = 1;
                                if (run_window(HS_WIN_SOLO_AFTER, cc.act, cc.path,
                                        cc.rel, cc.cons, 1, 0.0, cc.position,
                                        cc.probe_n, pass, &sa, why,
                                        sizeof why) != 0)
                                    reject = "solo_after_failed";
                            }
                            if (reject[0]) {
                                rc = 2;
                                plat_report_say(g_ctx->rep,
                                    "  %-40s %s: %s\n", cc.cellid, reject, why);
                            }

                            {
                                uint32_t g = emit_cell(&cc, &sb, &ld, &sa, &dr,
                                                       have_drain, reject);
                                uint32_t req = hs_required_gates(cc.path, cc.act);
                                char fb[256];
                                hs_gates_failed_str(g, req, fb, sizeof fb);
                                uint64_t T = ld.counted_ns ? ld.counted_ns : 1;
                                double x = (hs_act_phase(cc.act) == HS_PH_ALLOC_S0)
                                    ? (have_drain
                                       ? ((double)ld.s0_writes * 1e3 / (double)T)
                                         * (dr.net_hits / (double)(g_batch_lines
                                                                   ? g_batch_lines : 1))
                                       : -1.0)
                                    : ld.press[PASS_HIT_SLOT[pass]] * 1e3 / (double)T;
                                double dlat = (ld.lat_med >= 0 && sb.lat_med >= 0)
                                    ? ld.lat_med - hs_solo_interp(sb.lat_med,
                                                                  sa.lat_med)
                                    : 0.0;
                                plat_report_say(g_ctx->rep,
                                    "  %-38s x=%8.3f  dlat=%+8.2f ns  "
                                    "[lat %.0f/%.0f/%.0f solo %.0f|%.0f  "
                                    "ops %llu/%llu/%llu  f=%.3f  zb=%.2f cv=%.2f "
                                    "rounds=%d]  %s%s\n",
                                    cc.cellid, x, dlat,
                                    ld.lat_p25, ld.lat_med, ld.lat_p75,
                                    sb.lat_med, sa.lat_med,
                                    (unsigned long long)sb.pr.final_ops,
                                    (unsigned long long)ld.pr.final_ops,
                                    (unsigned long long)sa.pr.final_ops,
                                    ld.mperf > 0 ? ld.aperf / ld.mperf : -1.0,
                                    ld.round_zero_frac, ld.round_cv, ld.nrounds,
                                    fb[0] ? "FAIL:" : "ok", fb);
                                if (fb[0]) rc = 2;
                            }
                        }
                        }
                    }
                }
            }
        }
    }
    return rc;
}

/* ---- lifecycle ---------------------------------------------------------- */

static void cleanup(void)
{
    fflush(stderr);
    if (g_batch) { hs_batch_stop(g_batch); g_batch = NULL; }
    if (g_probe) { hs_probe_close(g_probe); g_probe = NULL; }
    if (g_have_tg) {
        tgen_status_t st;
        tgen_ext_flush_host(&g_tg, &st);
        tgen_close(&g_tg);
        g_have_tg = 0;
    }
    if (g_cha) {
        /* Leave the shutter OPEN. Our own tools have historically exited with
         * the global freeze set, after which `perf` reads 0 from every uncore
         * box with no error anywhere. */
        plat_cha_shutter(g_cha, 0);
        plat_cha_close(g_cha);
        g_cha = NULL;
    }
    if (g_freq_fd >= 0) { close(g_freq_fd); g_freq_fd = -1; }
    if (g_csv) { fclose(g_csv); g_csv = NULL; }
    hs_pool_free(&g_p_same);
    hs_pool_free(&g_p_diff);
    hs_pool_free(&g_p_victim);
    hs_pool_free(&g_p_ctrl);
    hs_pool_free(&g_p_ctlarena);
    plat_buf_free(&g_buf);
}

int main(int argc, char **argv)
{
    g_ctx = exp_init(argc, argv, "hitme_s1_batch",
        "S1-home HitMe A-entry batch bw-lat: ALLOC and LOOKUP pressure "
        "against an S1-local ownership-write probe",
        OPTS, &PRE);
    if (!g_ctx) return 1;

    /* THE TRAFFIC GENERATOR PRINTS SIX LINES PER TASK, AND stderr IS
     * UNBUFFERED. That is one write() syscall per line, inside the very
     * interval the IntraCD census brackets. MEASURED 2026-08-28: a matrix run
     * emitted 62,448 driver debug lines into a 3.9 MB log, and the device
     * arm's per-op figures came back at 8-33 HitMe lookups and 3-19 directory
     * lookups against a clean floor -- the syscall storm, not the device.
     *
     * A big fully-buffered stderr turns 62k syscalls into a handful of
     * memcpys. It is flushed at every phase boundary, before every refusal,
     * and in cleanup(), so nothing is lost. The driver's compile-time switch
     * (-DDEBUG_EFFORT=0) would remove the fprintf entirely, but it lives on a
     * shared object every other probe links, so it is not this program's to
     * flip. */
    static char errbuf[4u << 20];
    setvbuf(stderr, errbuf, _IOFBF, sizeof errbuf);

    identity_init();
    g_home_pkg = g_node;
    g_ns1 = parse_cpus(g_cpu_s1, g_s1cpu, HS_BATCH_MAX_WORKERS);
    g_ns0 = parse_cpus(g_cpu_s0, g_s0cpu, HS_BATCH_MAX_WORKERS);
    snprintf(g_cpu_s1_str, sizeof g_cpu_s1_str, "%s", g_cpu_s1);
    snprintf(g_cpu_s0_str, sizeof g_cpu_s0_str, "%s", g_cpu_s0);
    if (g_ns1 <= 0 || g_ns0 <= 0 || g_ns1 != g_ns0) {
        REFUSE("REFUSED: --cpu-s1 (%d cores) and --cpu-s0 (%d cores) "
                "must both be non-empty and the SAME length -- slot k of each "
                "side owns the same lines\n", g_ns1, g_ns0);
        exp_finish(g_ctx);
        return 1;
    }
    if (g_probe_n <= 0 || g_probe_n > HS_PROBE_MAX) {
        REFUSE("REFUSED: --probe-n must be in [1, %d]\n", HS_PROBE_MAX);
        exp_finish(g_ctx);
        return 1;
    }
    if (g_victim_set < 0 || g_victim_set >= HS_MAX_SETS) {
        REFUSE("REFUSED: --victim-set must be in [0, %d)\n", HS_MAX_SETS);
        exp_finish(g_ctx);
        return 1;
    }

    plat_report_kv(g_ctx->rep, "run_id", "%s", g_run_id);
    plat_report_kv(g_ctx->rep, "git_sha", "%s", g_git_sha);
    plat_report_kv(g_ctx->rep, "host_id", "%s", g_host_id);
    plat_report_kv(g_ctx->rep, "boot_id", "%s", g_boot_id);
    plat_report_kv(g_ctx->rep, "label", "%s", g_label);
    plat_report_kv(g_ctx->rep, "batch_gen_version", "%s", HS_BATCH_GEN_VERSION);
    plat_report_kv_int(g_ctx->rep, "batch_chunk", HS_BATCH_CHUNK);
    plat_report_kv_int(g_ctx->rep, "schema_version", HS_SCHEMA_VERSION);
    plat_report_kv_int(g_ctx->rep, "schema_ncol", HS_CSV_NCOL);

    char why[256];
    if (!topo_check(why, sizeof why)) {
        REFUSE("REFUSED: topology: %s\n", why);
        plat_report_say(g_ctx->rep, "G_TOPO_S1 FAIL: %s\n", why);
        exp_finish(g_ctx);
        return 1;
    }
    g_carry_pass |= HS_G_TOPO_S1;
    plat_report_say(g_ctx->rep, "G_TOPO_S1: pass (home package %d; probe cpu "
                    "%d, builders %d/%d, device %d, controller %d)\n",
                    g_home_pkg, g_cpu_probe, g_cpu_b1, g_cpu_b0, g_cpu_dev,
                    g_cpu_ctrl);

    if (g_ctx->dry_run) {
        plat_report_say(g_ctx->rep,
            "dry run: phases=%s actions=%s paths=%s rels=%s rates=%s "
            "passes=%s d=%d victim_set=%d cha_x=%d cha_y=%d window=%.1f ms "
            "probe_n=%d position=%.2f\n",
            g_phase, g_actions, g_paths, g_rels, g_rates, g_passes, g_depth,
            g_victim_set, g_cha_x, g_cha_y, g_window_ms, g_probe_n, g_position);
        exp_finish(g_ctx);
        return 0;
    }

    /* The prefetchers are disabled on the cores that matter and restored on
     * exit AND on SIGINT/SIGTERM by exp_init's atexit wiring. The as-found
     * value is what gets restored -- never a constant. */
    plat_report_kv_int(g_ctx->rep, "msr_1a4_before_run",
                       plat_cpu_prefetch_read(g_cpu_probe));

    host_timer_calibrate();

    if (plat_buf_alloc(&g_buf, GIB, g_node, PLAT_PAGE_1G) != 0) {
        REFUSE("REFUSED: could not get a 1 GiB hugepage on node %d\n",
                g_node);
        exp_finish(g_ctx);
        return 1;
    }
    if (g_buf.nchunks != 1) {
        REFUSE("REFUSED: the 1 GiB allocation came back as %zu chunks; "
                "the pool enumerator assumes one physically contiguous window\n",
                g_buf.nchunks);
        cleanup();
        exp_finish(g_ctx);
        return 1;
    }
    plat_report_kv(g_ctx->rep, "window_pa", "0x%" PRIx64, g_buf.chunks[0].phys);

    g_cha = plat_cha_open(2);
    if (!g_cha) {
        REFUSE("REFUSED: plat_cha_open failed (root? msr module?)\n");
        cleanup();
        exp_finish(g_ctx);
        return 1;
    }
    if (map_setup() != 0) { cleanup(); exp_finish(g_ctx); return 1; }
    if (pools_setup(g_depth) != 0) { cleanup(); exp_finish(g_ctx); return 1; }

    if (strstr(g_paths, "IntraCD")) {
        if (tgen_open(&g_tg, g_bdf) == 0) {
            g_have_tg = 1;
            tgen_status_t st;
            tgen_ext_flush_host(&g_tg, &st);
        } else {
            REFUSE("WARNING: --paths asks for IntraCD but the traffic "
                    "generator could not be opened on %s; that path is skipped "
                    "and every IntraCD row is absent, not zero.\n", g_bdf);
        }
    }

    hs_probe_cfg_t pc = { .cpu_b1 = g_cpu_b1, .cpu_b0 = g_cpu_b0,
                          .cpu_p = g_cpu_probe, .cpu_dev = g_cpu_dev,
                          .tg = g_have_tg ? &g_tg : NULL,
                          .cha = g_cha, .cha_sock = g_home_pkg,
                          .cha_id = g_cha_x,
                          .ctl_lines = g_p_ctlarena.virt +
                                       HS_BATCH_CTL_LINES };
    g_probe = hs_probe_open(&pc);
    if (!g_probe) {
        REFUSE("REFUSED: could not start the probe relay\n");
        cleanup();
        exp_finish(g_ctx);
        return 1;
    }

    if (plat_cha_program(g_cha, PASS_EVT[HS_PASS_H], PLAT_CHA_SLOTS) < 0) {
        REFUSE("REFUSED: plat_cha_program (pass H) failed\n");
        cleanup();
        exp_finish(g_ctx);
        return 1;
    }
    plat_cpu_pin_and_ramp(g_cpu_ctrl);

    if (open_msr_fd(&g_freq_fd, (uint32_t)g_cpu_probe) != 0) g_freq_fd = -1;

    /* The probe core spends most of a window waiting, and a core that waits
     * drops a P-state: the first Phase-2 diagnostic read APERF/MPERF = 0.401
     * across its own timing brackets, which inflates every store latency it
     * reports. Pin its cpufreq floor (restored on exit and on a signal by
     * plat_cpu_freq_restore_all, which exp_init has already wired in). */
    plat_cpu_freq_pin(g_cpu_probe);
    plat_cpu_freq_pin(g_cpu_b1);
    plat_cpu_freq_pin(g_cpu_b0);

    /* G_IDLE and G_PROBE_SET are decided HERE, not inside a phase: the first
     * is a property of the machine at this moment and the second is the
     * structural disjointness pools_setup() already proved. A run that starts
     * at Phase 2 must still carry both. */
    {
        plat_cha_shutter(g_cha, 1);
        uint64_t i0 = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x,
                                        PASS_HIT_SLOT[HS_PASS_H]);
        plat_cha_shutter(g_cha, 0);
        spin_ns(20000000ULL);
        plat_cha_shutter(g_cha, 1);
        uint64_t i1 = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x,
                                        PASS_HIT_SLOT[HS_PASS_H]);
        g_idle_mhit_seen = d48(i0, i1) / 20000.0;
        plat_report_kv_dbl(g_ctx->rep, "idle_mhit_s", g_idle_mhit_seen);
        plat_report_say(g_ctx->rep,
            "G_IDLE: ambient at CHA %d = %.4f Mhit/s (cap %.2f) -> %s\n",
            g_cha_x, g_idle_mhit_seen, g_gate_idle_mhit,
            g_idle_mhit_seen <= g_gate_idle_mhit ? "pass" : "FAIL");
        g_carry_pass |= HS_G_PROBE_SET;
    }

    char csvp[512];
    snprintf(csvp, sizeof csvp, "%s/result.csv",
             g_ctx->out_dir ? g_ctx->out_dir : ".");
    g_csv = fopen(csvp, "w");
    if (!g_csv) {
        REFUSE("REFUSED: cannot write %s\n", csvp);
        cleanup();
        exp_finish(g_ctx);
        return 1;
    }
    hs_csv_header(g_csv);

    int rc = 0;
    int nph = tok_count(g_phase);
    for (int i = 0; i < nph; i++) {
        char t[8];
        tok_at(g_phase, i, t, sizeof t);
        int r = 0;
        fflush(stderr);
        if      (t[0] == '0') r = phase0();
        else if (t[0] == '1') r = phase1();
        else if (t[0] == '2') r = phase2();
        else { REFUSE("REFUSED: unknown phase '%s'\n", t); r = 1; }
        fflush(stderr);
        if (r == 1) { rc = 1; break; }
        if (r == 2) rc = 2;
        /* Phase 0 is a HARD gate: nothing downstream of a failed probe oracle
         * is interpretable, so a later phase in the same invocation is not
         * started (ds section 4). */
        if (t[0] == '0' && r == 2 && nph > 1) {
            plat_report_say(g_ctx->rep,
                "\nPhase 0 failed a gate; the later phases in this invocation "
                "are NOT run. Diagnostics are in result.csv with admitted=0.\n");
            break;
        }
    }

    plat_report_kv_int(g_ctx->rep, "msr_1a4_after_run",
                       plat_cpu_prefetch_read(g_cpu_probe));
    cleanup();
    exp_finish(g_ctx);
    return rc;
}
