/**
 * File: src/experiments/hitme_bwlat/hitme_bwlat_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   HitMe bw-lat: how does the added latency of a HitMe HIT on a fixed S0 home
 *   CHA move as the rate of REAL HitMe hits on that CHA rises, for two
 *   requesters -- an S1 host core (`InterC`) and the CXL device (`InterCD`)?
 *   Design spec: doc/specs/2026-08-27-hitme-bwlat-ds.zh.md. The spec is the
 *   methodology authority; results live in doc/opened_issues/hitme_bwlat/.
 *
 *   WHY THE EXPERIMENT IS bw-lat SHAPED AND NOT A LATENCY CUT.
 *   On this idle two-socket box a HitMe hit is COUNT-real and LATENCY-neutral:
 *   the home broadcasts the snoop opportunistically (OSB) in parallel with the
 *   directory read, so the directory is never gating and the hit buys nothing.
 *   OSB is opportunistic, so it is exactly the mechanism expected to back off
 *   under contention. A HitMe latency claim on this rig therefore has to be
 *   made with the path loaded -- which is what this binary does.
 *
 *   THE THREE PHASES (--phase, ds section 4):
 *     0  probe-path oracle. Pressure parked. Does each probe reach S0 CHA X
 *        and HIT there -- lookup/op ~ 1, hit/op high, dir/op low, and the
 *        stale entry's snoop coming back no-data? Two questions here have
 *        never been measured anywhere: whether an S0 CLFLUSH with no home read
 *        in front of it deallocates the entry (--construct flush vs evict),
 *        and whether a DEVICE request can hit a host-allocated entry at all.
 *        If a path fails this, nothing downstream of it is interpretable.
 *     1  pressure calibration. Probe parked. Sweep the writer-pair count and
 *        report the achieved turnover rate, its hit/lookup ratio, and its
 *        short-bin stability, so the formal rate ladder is expressed in
 *        rates the generator can actually hold.
 *     2  the formal bw-lat matrix: probe_path x cha_rel x rate x rep, each
 *        cell run as solo-before -> loaded -> solo-after.
 *
 *   WHAT THE x AXIS IS, AND IS NOT. x is the home CHA's NET HITME_HIT rate,
 *   PMON-measured, bracketing-solo subtracted. It is NOT the writers' attempt
 *   rate: an attempted write that hits the writer's own M copy is a generator
 *   inefficiency and no turnover at all. The generator cannot vary allocation
 *   and consumption independently, so the honest name for the load is
 *   `turnover pressure` and neither "allocation pressure" nor "lookup
 *   pressure" may be claimed from it (ds sections 3.4, 10.1).
 *
 *   Usage (the ds's minimal smoke, section 4):
 *     sudo bin/hitme_bwlat_probe --phase 0 --paths InterC,InterCD \
 *          --map-in log/addr_map/<...>/addr_map.txt --out-dir log/hitme_bwlat/<ts>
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

#include "hb_actor.h"
#include "hb_plan.h"
#include "hb_pool.h"
#include "hb_press.h"

#define GIB          (1024ULL * 1024 * 1024)
#define HB_LINE      64ULL
#define MSR_IA32_MPERF 0xE7u
#define MSR_IA32_APERF 0xE8u

/* ---- CLI-backed configuration ------------------------------------------- */
static const char *g_bdf        = NULL;
static int    g_node            = 0;      /* the HOME node; its package is S0 */
static int    g_home_cpu        = 4;
static int    g_req_cpu         = 36;
static int    g_cha_x           = 15;
static int    g_cha_y           = 0;
static int    g_probe_half      = 0;
static int    g_press_half      = 1;
static const char *g_map_in     = NULL;
static const char *g_set_bits   = "6:16";
static const char *g_construct  = "evict";
static int    g_evict_mb        = 256;
static int    g_chunk           = 8;
static int    g_probe_n         = 128;
static double g_probe_gap_us    = 2.0;
static double g_probe_delay_ms  = 1.0;
static double g_window_ms       = 100.0;
static int    g_pairs           = 8;
static int    g_shard_lines     = 64;
static const char *g_rates      = "parked,unpaced";
static const char *g_paths      = "InterC,InterCD";
static const char *g_rels       = "same,diff";
static int    g_reps            = 2;
static const char *g_passes     = "H";
static double g_ceiling_mops    = 0.0;
static const char *g_phase      = "0";
static long long g_seed         = 20260827;
static long long g_hammer_k     = 4000;
static int    g_cha_check       = 24;
static int    g_press_cpu_s0    = 8;
static int    g_press_cpu_s1    = 40;
static double g_bin_ms          = 1.0;
static int    g_dev_block       = 1;
static const char *g_label      = "";
static int    g_banks           = 2;      /* phase 0: fresh banks per path   */
static const char *g_pairs_lad  = "1,2,4,8";
static double g_local_hit_max_ns= 0.0;    /* 0 = derive in phase 0           */
static double g_gate_hit        = 0.85;
static double g_gate_hit_dev    = 0.70;
static double g_gate_dir        = 0.20;
static double g_gate_dir_dev    = 0.80;
static int    g_idle_mult       = 2;
static double g_gate_local_frac = 0.10;
static double g_gate_zero_bin   = 0.10;
static double g_gate_solo_drift = 0.15;
static double g_gate_freq       = 1.20;

static const plat_opt_t OPTS[] = {
  { "bdf",             PLAT_OPT_STR,  &g_bdf,             "device BDF (InterCD only)" },
  { "node",            PLAT_OPT_INT,  &g_node,            "HOME NUMA node for every PA (default 0 = S0)" },
  { "home-cpu",        PLAT_OPT_INT,  &g_home_cpu,        "home-socket cpu: builder store/flush + controller" },
  { "req-cpu",         PLAT_OPT_INT,  &g_req_cpu,         "far-socket cpu: builder load + the InterC probe" },
  { "cha-x",           PLAT_OPT_INT,  &g_cha_x,           "the victim home CHA on S0" },
  { "cha-y",           PLAT_OPT_INT,  &g_cha_y,           "the diff-arm pressure CHA (same reachability half as X)" },
  { "probe-set-half",  PLAT_OPT_INT,  &g_probe_half,      "PA[16:6] half the probe pool lives in" },
  { "pressure-set-half",PLAT_OPT_INT, &g_press_half,      "PA[16:6] half the pressure pool lives in (must differ)" },
  { "map-in",          PLAT_OPT_STR,  &g_map_in,          "reference addr_map.txt (low XOR table)" },
  { "set-bits",        PLAT_OPT_STR,  &g_set_bits,        "verified set-index range lo:hi (default 6:16)" },
  { "construct",       PLAT_OPT_STR,  &g_construct,       "evict | flush -- how the last cached copy is removed. MEASURED 2026-08-27: flush DEALLOCATES the entry (hit/op 1.00 -> 0.00, dir/op 0.00 -> 1.00), so it is the no-entry CONTROL, not the probe construction." },
  { "evict-mb",        PLAT_OPT_INT,  &g_evict_mb,        "evict-variant thrash buffer, MiB (> LLC)" },
  { "chunk",           PLAT_OPT_INT,  &g_chunk,           "lines per builder ticket hand-off" },
  { "probe-n",         PLAT_OPT_INT,  &g_probe_n,         "one-shot probe lines per window" },
  { "probe-gap-us",    PLAT_OPT_DBL,  &g_probe_gap_us,    "spin between probe samples" },
  { "probe-delay-ms",  PLAT_OPT_DBL,  &g_probe_delay_ms,  "delay from window start to the probe burst; it IS the probe entry's age, so keep it short" },
  { "window-ms",       PLAT_OPT_DBL,  &g_window_ms,       "length of each of the three windows" },
  { "pairs",           PLAT_OPT_INT,  &g_pairs,           "S0/S1 writer pairs" },
  { "shard-lines",     PLAT_OPT_INT,  &g_shard_lines,     "pressure lines per pair" },
  { "rates",           PLAT_OPT_STR,  &g_rates,           "rate rungs: parked,0.5,...,unpaced" },
  { "paths",           PLAT_OPT_STR,  &g_paths,           "InterC,InterCD" },
  { "rels",            PLAT_OPT_STR,  &g_rels,            "same,diff" },
  { "reps",            PLAT_OPT_INT,  &g_reps,            "repetitions per cell" },
  { "passes",          PLAT_OPT_STR,  &g_passes,          "CHA counter passes: H,Q,S" },
  { "ceiling-mops",    PLAT_OPT_DBL,  &g_ceiling_mops,    "phase-1 attempt ceiling the fractional rungs scale" },
  { "phase",           PLAT_OPT_STR,  &g_phase,           "which phases to run: 0,1,2" },
  { "seed",            PLAT_OPT_U64,  &g_seed,            "run seed" },
  { "hammer-k",        PLAT_OPT_U64,  &g_hammer_k,        "PA->CHA hammer iterations" },
  { "cha-check",       PLAT_OPT_INT,  &g_cha_check,       "map cross-check samples" },
  { "press-cpu-s0",    PLAT_OPT_INT,  &g_press_cpu_s0,    "first home-socket pressure cpu" },
  { "press-cpu-s1",    PLAT_OPT_INT,  &g_press_cpu_s1,    "first far-socket pressure cpu" },
  { "bin-ms",          PLAT_OPT_DBL,  &g_bin_ms,          "short-bin length for the stability gate" },
  { "dev-block",       PLAT_OPT_INT,  &g_dev_block,       "device ops per InterCD sample" },
  { "banks",           PLAT_OPT_INT,  &g_banks,           "phase 0: fresh banks per probe path" },
  { "pairs-ladder",    PLAT_OPT_STR,  &g_pairs_lad,       "phase 1: writer-pair ladder" },
  { "local-hit-max-ns",PLAT_OPT_DBL,  &g_local_hit_max_ns,"InterC private-cache-hit threshold (0 = derive)" },
  { "gate-hit",        PLAT_OPT_DBL,  &g_gate_hit,        "G_PROBE_HIT: minimum hit/op (InterC)" },
  { "gate-hit-dev",    PLAT_OPT_DBL,  &g_gate_hit_dev,    "G_PROBE_HIT: minimum hit/op (InterCD). Looser on purpose -- see the note in the source." },
  { "gate-dir",        PLAT_OPT_DBL,  &g_gate_dir,        "G_PROBE_HIT: maximum dir/op (InterC)" },
  { "gate-dir-dev",    PLAT_OPT_DBL,  &g_gate_dir_dev,    "G_PROBE_HIT: maximum dir/op (InterCD). Looser on purpose -- see the note in the source." },
  { "idle-mult",       PLAT_OPT_INT,  &g_idle_mult,       "matched IDLE bracket length, in units of the burst" },
  { "gate-local-frac", PLAT_OPT_DBL,  &g_gate_local_frac, "G_INTERC_LOCAL: maximum local-hit fraction" },
  { "gate-zero-bin",   PLAT_OPT_DBL,  &g_gate_zero_bin,   "G_PRESS_STABILITY: maximum zero-bin fraction" },
  { "gate-solo-drift", PLAT_OPT_DBL,  &g_gate_solo_drift, "G_SOLO_DRIFT: max |after-before|/mean" },
  { "gate-freq",       PLAT_OPT_DBL,  &g_gate_freq,       "G_FREQ: minimum APERF/MPERF on the probe requester's core" },
  { "label",           PLAT_OPT_STR,  &g_label,           "free-text run label for the manifest" },
  { NULL, 0, NULL, NULL }
};

static const plat_pre_cfg_t PRE = {
    .need_root = 1, .need_msr = 1, .need_bar = 0, .bdf = NULL,
    .unfreeze_pmon = 1
};

/* ---- CHA counter passes (ds section 5.1) --------------------------------
 * A CHA box has four counters, so the instrument list does not fit in one
 * program and the logical cell is re-run per pass on a DISJOINT fresh probe
 * bank. HITME_HIT sits in EVERY pass on purpose: it is the cross-pass anchor
 * G_PASS_MATCH compares, so a pass whose construction drifted is visible
 * without trusting the pass's own new counters.
 *
 * TOR_OCCUPANCY is counter-0 only on this part -- in slot 0 or it reads 0.
 * HITME_MISS (0x60) and HITME_UPDATE (0x61) are absent by design: both are
 * DEAD here (they read 0 through millions of guaranteed misses and
 * allocations), so a zero from them would be an artifact, not evidence. Miss
 * is derived as lookup - hit. */
static const plat_cha_evt_t PASS_EVT[HB_PASS_N][PLAT_CHA_SLOTS] = {
  [HB_PASS_H] = {
    { "hitme_lookup", CHA_EV_HITME_LOOKUP, UM_HITME_LOOKUP_ANY, 0 },
    { "hitme_hit",    CHA_EV_HITME_HIT,    UM_HITME_HIT_ANY,    0 },
    { "dir_lookup",   CHA_EV_DIR_LOOKUP,   UM_DIR_LOOKUP_ANY,   0 },
    { "clockticks",   CHA_EV_CLOCKTICKS,   0x00,                0 },
  },
  [HB_PASS_Q] = {
    { "tor_occ",      CHA_EV_TOR_OCCUPANCY, TOR_UMASK_RRQ | TOR_UMASK_PRQ_NON_IOSF,
                      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "tor_ins",      CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ | TOR_UMASK_PRQ_NON_IOSF,
                      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "rrq_ins",      CHA_EV_TOR_INSERTS,   TOR_UMASK_RRQ,
                      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },
    { "hitme_hit",    CHA_EV_HITME_HIT,     UM_HITME_HIT_ANY, 0 },
  },
  [HB_PASS_S] = {
    { "snp_rsp_i",    CHA_EV_SNOOP_RESP,  UM_SNOOP_RESP_RSPI, 0 },
    { "snoops_sent",  CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "osb",          CHA_EV_OSB,         UM_OSB_BCST_ANY, 0 },
    { "hitme_hit",    CHA_EV_HITME_HIT,   UM_HITME_HIT_ANY, 0 },
  },
};
/* Slot of HITME_HIT within each pass; the anchor G_PASS_MATCH reads. */
static const int PASS_HIT_SLOT[HB_PASS_N] = { 1, 3, 3 };

/* The map-measurement program: plat_addr_cha_probe needs an event that lights
 * the home CHA of a demand read. */
static const plat_cha_evt_t MAP_EVT[2] = {
    { "req_rd", CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS, 0 },
    { "tor_ia", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
};

/* ---- small helpers ------------------------------------------------------ */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void spin_ns(uint64_t ns)
{
    if (!ns) return;
    uint64_t t0 = now_ns();
    while (now_ns() - t0 < ns) _mm_pause();
}

static int has_tok(const char *list, const char *what)
{
    if (!list || !what) return 0;
    size_t n = strlen(what);
    for (const char *p = list; *p; ) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && strncmp(p, what, n) == 0) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* Copy the i-th comma token of @list into @buf. Returns 0 when there is none. */
static int tok_at(const char *list, int i, char *buf, size_t n)
{
    if (!list) return 0;
    const char *p = list;
    for (int k = 0; ; k++) {
        const char *e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (k == i) {
            if (len == 0 || len + 1 > n) return 0;
            memcpy(buf, p, len); buf[len] = '\0';
            return 1;
        }
        if (!e) return 0;
        p = e + 1;
    }
}

static int tok_count(const char *list)
{
    if (!list || !*list) return 0;
    int n = 1;
    for (const char *p = list; *p; p++) if (*p == ',') n++;
    return n;
}

static double dmed(double *v, int n)
{
    if (n <= 0) return 0.0;
    plat_dist_t d;
    plat_dist_dbl(v, (size_t)n, &d);
    return d.p50;
}

/* ---- globals the phases share ------------------------------------------- */
static exp_ctx_t     *g_ctx;
static plat_cha_t    *g_cha;
static plat_addr_map_t g_map;
static plat_buf_t     g_buf;
static int            g_home_pkg, g_req_pkg;
static hb_actor_t    *g_actor;
static hb_press_t    *g_press;
static tgen_handle_t  g_tg;
static int            g_have_tg;
static FILE          *g_csv;
static FILE          *g_wcsv;
static char           g_run_id[64], g_git_sha[32], g_host_id[96], g_boot_id[64];
static char           g_map_epoch[128];
static uint32_t       g_run_gates_failed;
static int            g_cell_seq;

static hb_pool_t      g_probe_pool, g_press_same, g_press_diff;
static size_t         g_probe_cur;
static hb_pool_audit_t g_aud_probe, g_aud_same, g_aud_diff;
static char           g_vec_probe[64], g_vec_same[64], g_vec_diff[64];

/* Working arrays sized once from --probe-n. */
static void    **g_bank_v;
static uint64_t *g_bank_p, *g_bank_ticks, *g_bank_at;
static uint64_t *g_calib_ticks, *g_calib_at;
static double   *g_bank_ns;
static uint64_t *g_bin_hit;
static int       g_nbin;

/* ---- run identity ------------------------------------------------------- */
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

static void identity_init(void)
{
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(g_run_id, sizeof g_run_id, "%Y%m%d_%H%M%S", &tmv);

    g_git_sha[0] = '\0';
    FILE *p = popen("git rev-parse --short HEAD 2>/dev/null", "r");
    if (p) {
        if (fgets(g_git_sha, sizeof g_git_sha, p)) {
            size_t l = strlen(g_git_sha);
            while (l && (g_git_sha[l-1]=='\n' || g_git_sha[l-1]=='\r')) g_git_sha[--l]='\0';
        }
        pclose(p);
    }
    if (!g_git_sha[0]) snprintf(g_git_sha, sizeof g_git_sha, "unknown");

    if (gethostname(g_host_id, sizeof g_host_id) != 0)
        snprintf(g_host_id, sizeof g_host_id, "unknown");
    read_first_line("/proc/sys/kernel/random/boot_id", g_boot_id, sizeof g_boot_id);
    if (!g_boot_id[0]) snprintf(g_boot_id, sizeof g_boot_id, "unknown");
}

/* ---- setup: address map, pools ------------------------------------------ */

/* Measure the slice map for THIS 1 GiB window.
 *
 * The low XOR table (PA[29:6] -> slice) is the SAME in every window on this
 * machine -- cha_hash_verify, one table over PA[37:6], residual 0 over 245
 * windows -- so it is loaded from a reference file rather than re-measured
 * bit by bit. What IS window-specific is base_cha, and that is hammered here.
 * The prediction is then cross-checked against measurement on --cha-check
 * random lines: a map that does not survive its own window is not a shortcut,
 * it is a wrong answer with a plausible shape. */
static int map_setup(void)
{
    plat_addr_map_init(&g_map);
    if (!g_map_in) {
        fprintf(stderr, "REFUSED: --map-in is required (the reference PA->CHA "
                "low XOR table).\n");
        return -1;
    }
    if (plat_addr_map_load(&g_map, g_map_in) != 0) {
        fprintf(stderr, "REFUSED: --map-in %s could not be read.\n", g_map_in);
        return -1;
    }
    int lo = 6, hi = 16;
    if (g_set_bits && sscanf(g_set_bits, "%d:%d", &lo, &hi) != 2) {
        fprintf(stderr, "REFUSED: --set-bits wants lo:hi\n");
        return -1;
    }
    /* The set range is a MEASURED property of this die (PA[16:6], the same
     * index the LLC, the local SF and -- by an 82-mask flip scan with an
     * empty kernel -- HitMe itself use). It is carried as an explicit option
     * so the manifest records the assumption instead of hiding it, and
     * plat_addr_set_of() refuses to answer at all without it. */
    g_map.set_lo = lo;
    g_map.set_hi = hi;
    g_map.base_pa  = g_buf.chunks[0].phys;
    g_map.base_cha = -1;

    plat_cpu_pin_and_ramp(g_home_cpu);
    if (plat_cha_program(g_cha, MAP_EVT, 2) < 0) {
        fprintf(stderr, "REFUSED: plat_cha_program (map pass) failed\n");
        return -1;
    }
    /* Touch the window sparsely and let it drain: a hammer inside a 1 GiB
     * writeback storm reads noise, not a slice. */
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
        fprintf(stderr, "REFUSED: could not localize the window base to a CHA\n");
        return -1;
    }
    plat_report_say(g_ctx->rep, "  map: base_pa=0x%" PRIx64 " base_cha=%d "
                    "(hit=%" PRId64 " runner=%" PRId64 ")\n",
                    g_map.base_pa, g_map.base_cha, hit, run);

    int ok = 0, tot = 0;
    uint64_t s = (uint64_t)g_seed | 1;
    for (int k = 0; k < g_cha_check; k++) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t off = ((s >> 12) % (g_buf.bytes / HB_LINE)) * HB_LINE;
        uint64_t pa = g_map.base_pa + off;
        int pred = plat_addr_cha_of(&g_map, pa);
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
    plat_report_say(g_ctx->rep, "  G_CHA: %d/%d agree (%.3f)\n", ok, tot, agree);
    if (tot == 0 || agree < 0.99) {
        fprintf(stderr, "REFUSED: the PA->CHA map does not survive its own "
                "window (%d/%d agree)\n", ok, tot);
        return -1;
    }

    /* mapping_epoch: boot + the reference table's identity, so a reader can
     * tell whether two runs shared a placement basis. Same shape the
     * imc_pa_mapping run used. */
    char sha[32] = "nofile";
    FILE *p = NULL;
    char cmd[512];
    snprintf(cmd, sizeof cmd, "sha1sum '%s' 2>/dev/null | cut -c1-16", g_map_in);
    p = popen(cmd, "r");
    if (p) { if (fgets(sha, sizeof sha, p)) { char *nl = strchr(sha,'\n'); if (nl) *nl=0; } pclose(p); }
    snprintf(g_map_epoch, sizeof g_map_epoch, "%.8s-map%s", g_boot_id, sha);
    plat_report_kv(g_ctx->rep, "mapping_epoch", "%s", g_map_epoch);
    plat_report_kv(g_ctx->rep, "addr_map_path", "%s", g_map_in);
    return 0;
}

/* Build the three PA pools. Every constraint of ds section 3.5 is applied
 * HERE, by construction, and then re-audited line by line -- G_IMC_BALANCE and
 * G_SET_SPLIT are satisfiable conditions rather than statistics because the
 * PA -> iMC box function is a measured pure XOR. */
static int pools_setup(void)
{
    if (g_probe_half == g_press_half) {
        fprintf(stderr, "REFUSED: --probe-set-half and --pressure-set-half are "
                "the same (%d). A shared set half lets the pressure "
                "CAPACITY-EVICT the probe's stale entries, and the curve would "
                "be a replacement ladder, not a bandwidth one.\n", g_probe_half);
        return -1;
    }
    if (!hb_pool_diff_cha_ok(g_cha_x, g_cha_y)) {
        fprintf(stderr, "REFUSED: CHA %d is not a legal diff-CHA for victim CHA "
                "%d -- they must differ and be in the SAME controller-"
                "reachability half (%d vs %d). Otherwise the two arms' "
                "reachable iMC sets are disjoint and G_IMC_BALANCE can never "
                "pass, while the failure looks exactly like undersampling.\n",
                g_cha_y, g_cha_x, hb_pool_cha_half(g_cha_y), hb_pool_cha_half(g_cha_x));
        return -1;
    }

    /* The reachable boxes of this half. bit2 of imc_box is the half, bit0 is
     * always 0, so a half is exactly two boxes. */
    int half = hb_pool_cha_half(g_cha_x);
    int boxes[2] = { half ? 4 : 0, half ? 6 : 2 };

    size_t press_n = (size_t)g_pairs * (size_t)g_shard_lines;
    size_t probe_cap = 200000;

    if (hb_pool_init(&g_probe_pool, probe_cap) != 0 ||
        hb_pool_init(&g_press_same, press_n) != 0 ||
        hb_pool_init(&g_press_diff, press_n) != 0) {
        fprintf(stderr, "REFUSED: pool allocation failed\n");
        return -1;
    }

    void    *vb = g_buf.base;
    uint64_t pb = g_buf.chunks[0].phys;
    uint64_t by = g_buf.chunks[0].bytes;

    /* The pressure pools first: they are small and must be BALANCED over the
     * two reachable controllers, and the step is 256 B because that is the
     * measured channel interleave granularity -- four consecutive lines share
     * a controller, so a 64 B walk would not be sweeping controllers at all
     * and the balance would be judged on a mixture the enumerator invented. */
    size_t got_s = hb_pool_fill_balanced(&g_press_same, &g_map, vb, pb, by,
                                         g_cha_x, g_press_half, 256,
                                         boxes, 2, press_n, NULL, 0);
    size_t got_d = hb_pool_fill_balanced(&g_press_diff, &g_map, vb, pb, by,
                                         g_cha_y, g_press_half, 256,
                                         boxes, 2, press_n, NULL, 0);
    if (got_s < press_n || got_d < press_n) {
        fprintf(stderr, "REFUSED: pressure pools short (same %zu/%zu, diff %zu/%zu) "
                "-- widen the window or lower --pairs/--shard-lines\n",
                got_s, press_n, got_d, press_n);
        return -1;
    }

    /* The probe pool: CHA X, the OTHER set half, and balanced over the same
     * two boxes so the probe's own memory path does not differ between arms.
     * 256 B step for the same reason. */
    hb_pool_fill_balanced(&g_probe_pool, &g_map, vb, pb, by,
                          g_cha_x, g_probe_half, 256, boxes, 2, probe_cap,
                          NULL, 0);
    if (g_probe_pool.n < (size_t)g_probe_n * 8) {
        fprintf(stderr, "REFUSED: probe pool holds only %zu lines; a run needs "
                "many one-shot banks (a HitMe hit deallocates the entry it hit, "
                "so no line is ever reused)\n", g_probe_pool.n);
        return -1;
    }

    hb_pool_audit(&g_probe_pool, &g_map, g_cha_x, g_probe_half, &g_aud_probe);
    hb_pool_audit(&g_press_same, &g_map, g_cha_x, g_press_half, &g_aud_same);
    hb_pool_audit(&g_press_diff, &g_map, g_cha_y, g_press_half, &g_aud_diff);
    hb_pool_box_vector(&g_aud_probe, g_vec_probe, sizeof g_vec_probe);
    hb_pool_box_vector(&g_aud_same,  g_vec_same,  sizeof g_vec_same);
    hb_pool_box_vector(&g_aud_diff,  g_vec_diff,  sizeof g_vec_diff);

    uint64_t *scratch = malloc((g_probe_pool.n + g_press_same.n + g_press_diff.n)
                               * sizeof(uint64_t));
    int disj = scratch
             && hb_pool_disjoint(&g_probe_pool, &g_press_same, scratch)
             && hb_pool_disjoint(&g_probe_pool, &g_press_diff, scratch)
             && hb_pool_disjoint(&g_press_same, &g_press_diff, scratch);
    free(scratch);
    if (!disj) {
        fprintf(stderr, "REFUSED: the probe and pressure pools share lines\n");
        return -1;
    }

    plat_report_kv_int(g_ctx->rep, "probe_pool_lines", (long long)g_probe_pool.n);
    plat_report_kv_int(g_ctx->rep, "press_same_lines", (long long)g_press_same.n);
    plat_report_kv_int(g_ctx->rep, "press_diff_lines", (long long)g_press_diff.n);
    plat_report_kv(g_ctx->rep, "probe_imc_vector", "%s", g_vec_probe);
    plat_report_kv(g_ctx->rep, "press_same_imc_vector", "%s", g_vec_same);
    plat_report_kv(g_ctx->rep, "press_diff_imc_vector", "%s", g_vec_diff);
    plat_report_kv_dbl(g_ctx->rep, "press_same_imc_imbalance", g_aud_same.box_imbalance);
    plat_report_kv_dbl(g_ctx->rep, "press_diff_imc_imbalance", g_aud_diff.box_imbalance);
    plat_report_kv_int(g_ctx->rep, "pa_step_bytes", 256);
    plat_report_say(g_ctx->rep,
        "  pools: probe=%zu (cha %d half %d, imc %s) press_same=%zu (imc %s) "
        "press_diff=%zu (cha %d, imc %s)\n",
        g_probe_pool.n, g_cha_x, g_probe_half, g_vec_probe,
        g_press_same.n, g_vec_same, g_press_diff.n, g_cha_y, g_vec_diff);
    return 0;
}

/* ---- the measurement window --------------------------------------------- */

/* CHA counters are 48 bit and this part returns GARBAGE above bit 47 on the
 * odd read, so every difference masks first -- the same rule plat_cha_delta()
 * exists to enforce, applied here because these are raw one-counter reads. */
#define CHA_M48 ((1ULL << 48) - 1)
static double d48(uint64_t a, uint64_t b)
{
    uint64_t x = a & CHA_M48, y = b & CHA_M48;
    return y >= x ? (double)(y - x) : 0.0;
}

/* One window's raw material. */
typedef struct {
    uint64_t elapsed_ns;
    /* burst bracket at CHA X, per probe op -- see the note below. */
    double   x_slot[PLAT_CHA_SLOTS];    /* WORK - IDLE, per probe op        */
    double   x_work[PLAT_CHA_SLOTS];    /* WORK only, per probe op          */
    double   x_idle[PLAT_CHA_SLOTS];    /* IDLE only, scaled, per probe op  */
    uint64_t idle_ns;
    uint64_t probe_ops;
    /* whole-window delta at the PRESSURE CHA, for the rate. */
    double   p_lookup, p_hit, p_dir;
    hb_press_counts_t pc;
    /* per-sample latency */
    int      nsample;
    double   lat_ns[4096];
    uint64_t ticks[4096];
    uint64_t at_ns[4096];
    double   age_p50, age_p99;
    uint64_t burst_ns;      /* how long the counter bracket was open        */
    double   leak_hit_mops; /* HITME_HIT rate AT CHA X during the idle
                             * bracket -- on the diff arm this is what
                             * G_CHA_REL needs, and on the same arm it is the
                             * positive control that the number means
                             * something                                    */
    int      ncalib;        /* forced-local-hit samples, phase 0 only       */
    /* short bins over the pressure CHA's HITME_HIT */
    int      nbin;
    double   zero_bin_frac, hit_cv;
    /* frequency witness */
    double   aperf, mperf;
    char     bank_id[48];
} hb_wres_t;

/* WHAT `x_slot` IS, STATED ONCE.
 * It is the delta of CHA X's four programmed counters over a TIGHT bracket
 * around the probe burst, divided by the probe op count. One definition for
 * every row, and it means three different things depending on where the
 * pressure is:
 *   - solo windows            : the probe's own per-op figure. This is where
 *                               G_PROBE_HIT is decided.
 *   - loaded, cha_rel = diff  : still the probe's own per-op figure -- the
 *                               pressure is at CHA Y and CHA X sees only the
 *                               probe. This is the UNDER-LOAD control that
 *                               shows the solo purity survives the load.
 *   - loaded, cha_rel = same  : probe PLUS pressure, and pressure dominates by
 *                               orders of magnitude. It is not a probe per-op
 *                               figure and must not be read as one. That is
 *                               not a defect of the instrument: a probe hit
 *                               and a pressure hit at the same CHA are the
 *                               same event to the counter, so no subtraction
 *                               can separate them, which is exactly why the
 *                               ds freezes G_PROBE_HIT in Phase 0 with the
 *                               pressure parked and carries it forward.
 * The pressure RATE is taken over the whole window instead, at the pressure
 * CHA, with the bracketing-solo interpolation subtracted (ds section 5.2).
 */

static uint64_t rd_msr_cpu(int cpu, uint32_t msr)
{
    int fd = -1;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0 || fd < 0) return 0;
    uint64_t v = read_msr(fd, msr);
    close(fd);
    return v;
}

/* Issue @n device reads, one task each, and return the FPGA-side cycle count
 * of each. RdCurr (TGEN_HINT_RD_NC) is the only read hint that does not
 * allocate in the DCOH, so the burst leaves nothing behind for the next bank
 * to hit; the caller still flushes the device's host-memory partition before
 * the bank, because RdCurr does HIT a line an earlier run left resident and
 * that hit is served inside the DCOH with no CXL.cache request at all. */
static int probe_device(void **lines, uint64_t *phys, size_t n, uint64_t gap_ns,
                        uint64_t *ticks, uint64_t *at_ns, uint64_t *ops_out,
                        int bin_slot_cha, int *binp, uint64_t *bins,
                        double bin_ms, uint64_t *bin_next)
{
    (void)lines;
    uint64_t ops = 0;
    for (size_t i = 0; i < n; i++) {
        tgen_status_t st = TGEN_STATUS_INVALID;
        uint32_t cyc = 0;
        at_ns[i] = now_ns();
        int rc;
        if (g_dev_block > 1)
            rc = tgen_run_read_batch_timed(&g_tg, phys[i], (uint32_t)g_dev_block,
                                           64, TGEN_HINT_RD_NC, 0, &st, &cyc);
        else
            rc = tgen_run_read_timed(&g_tg, phys[i], TGEN_HINT_RD_NC, 0, &st, &cyc);
        if (rc != 0 || st != TGEN_STATUS_SUCCESS) {
            fprintf(stderr, "[InterCD] device read %zu failed: rc=%d status=%s\n",
                    i, rc, tgen_status_str(st));
            return -1;
        }
        ticks[i] = cyc;
        ops += (uint64_t)(g_dev_block > 1 ? g_dev_block : 1);
        /* keep the short-bin series running through the burst */
        if (bins && bin_next && now_ns() >= *bin_next && *binp < g_nbin) {
            bins[(*binp)++] = plat_cha_read_one(g_cha, g_home_pkg, bin_slot_cha,
                                                PASS_HIT_SLOT[HB_PASS_H]);
            *bin_next += (uint64_t)(bin_ms * 1e6);
        }
        spin_ns(gap_ns);
    }
    if (ops_out) *ops_out = ops;
    return 0;
}

/* Run ONE window: build a fresh one-shot bank, open the pressure at @target,
 * take the probe burst inside it, and collect everything. @pass selects which
 * four counters CHA X is carrying. */
static int run_window(hb_pass_t pass, hb_path_t path, hb_rel_t rel,
                      double target_mops, hb_wres_t *w, int bank_seq,
                      int calib_local)
{
    memset(w, 0, sizeof *w);
    int press_cha = (rel == HB_REL_SAME) ? g_cha_x : g_cha_y;
    /* Point the writers at THIS arm's pool. Without it both arms would drive
     * the same lines and `diff` would be a relabelled copy of `same` -- which
     * is exactly what the first loaded smoke showed (the CHA-X leak witness
     * read 90 Mhit/s on both arms). */
    hb_pool_t *ppool = (rel == HB_REL_SAME) ? &g_press_same : &g_press_diff;
    if (hb_press_rebind(g_press, ppool->virt, ppool->phys,
                        (size_t)g_shard_lines) != 0) {
        fprintf(stderr, "REFUSED: could not rebind the pressure pool to the "
                "%s arm\n", hb_rel_name(rel));
        return -1;
    }

    /* ---- the bank: one-shot lines, never rewound ---------------------- */
    size_t got = hb_pool_take(&g_probe_pool, &g_probe_cur, (size_t)g_probe_n,
                              g_bank_v, g_bank_p);
    if (got != (size_t)g_probe_n) {
        fprintf(stderr, "REFUSED: probe pool exhausted (%zu of %d) -- a probe "
                "line is one-shot because a HitMe hit deallocates the entry it "
                "hit; the run cannot recycle them\n", got, g_probe_n);
        return -1;
    }
    snprintf(w->bank_id, sizeof w->bank_id, "b%05d", bank_seq);

    if (path == HB_PATH_INTERCD && g_have_tg) {
        /* Structurally exclude a DCOH hit before the bank is built: host-side
         * flush of every line, then empty the device's host-memory partition.
         * A device-cache hit cannot be removed from a per-block mean after the
         * fact, so it has to be made impossible in advance (ds section 3.3). */
        for (size_t i = 0; i < got; i++) _mm_clflush(g_bank_v[i]);
        _mm_mfence();
        tgen_status_t st;
        if (tgen_ext_flush_host(&g_tg, &st) != 0 || st != TGEN_STATUS_SUCCESS) {
            fprintf(stderr, "REFUSED: DCOH host-partition flush failed (%s)\n",
                    tgen_status_str(st));
            return -1;
        }
    }
    if (hb_actor_build(g_actor, g_bank_v, got) != 0) return -1;
    uint64_t built = hb_actor_built_ns(g_actor);

    /* ---- the window --------------------------------------------------- */
    /* THE FREQUENCY WITNESS WATCHES THE REQUESTER, NOT THE CONTROLLER.
     * The controller spends the window in nanosleep and drops to a low
     * P-state; its APERF/MPERF ratio is ~0.4 and says nothing about the
     * measurement. What matters is the core whose timing bracket IS the
     * estimator -- the far-socket actor for InterC. For InterCD the estimator
     * is the traffic generator's own 400 MHz counter, which has no DVFS at
     * all, so the host ratio is recorded as context and cannot gate. */
    int freq_cpu = (path == HB_PATH_INTERC) ? g_req_cpu : g_home_cpu;
    uint64_t a_ap = rd_msr_cpu(freq_cpu, MSR_IA32_APERF);
    uint64_t a_mp = rd_msr_cpu(freq_cpu, MSR_IA32_MPERF);

    uint64_t p0_lk = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 0);
    uint64_t p0_ht = plat_cha_read_one(g_cha, g_home_pkg, press_cha,
                                       PASS_HIT_SLOT[pass]);
    uint64_t p0_dr = (pass == HB_PASS_H)
                   ? plat_cha_read_one(g_cha, g_home_pkg, press_cha, 2) : 0;

    if (hb_press_release(g_press, g_window_ms, target_mops) != 0) return -1;
    uint64_t t0 = now_ns();
    uint64_t t_end = t0 + (uint64_t)(g_window_ms * 1e6);
    /* The delay is what lets the pressure reach steady state before the
     * burst -- a few chunks, i.e. tens of microseconds -- and it is ALSO the
     * probe entry's age. Those two pull in opposite directions: a stale HitMe
     * entry is not immortal, and ambient remote traffic on the home socket can
     * consume or displace it while it waits. Short by default, recorded per
     * sample as probe_entry_age_*, and identical in the matched solo. */
    uint64_t t_probe = t0 + (uint64_t)(g_probe_delay_ms * 1e6);
    uint64_t bin_next = t0 + (uint64_t)(g_bin_ms * 1e6);
    int binp = 0;

    /* pre-burst bin samples: the window must be shown steady BEFORE the probe
     * as well as during it, or a "mean rate" could be one burst. */
    while (now_ns() < t_probe) {
        if (now_ns() >= bin_next && binp < g_nbin) {
            g_bin_hit[binp++] = plat_cha_read_one(g_cha, g_home_pkg, press_cha,
                                                  PASS_HIT_SLOT[pass]);
            bin_next += (uint64_t)(g_bin_ms * 1e6);
        }
        struct timespec ts = { 0, 100000 };
        nanosleep(&ts, NULL);
    }

    uint64_t gap_ns = (uint64_t)(g_probe_gap_us * 1000.0);
    uint64_t x0[PLAT_CHA_SLOTS], x1[PLAT_CHA_SLOTS];
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        x0[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);
    uint64_t t_burst0 = now_ns();

    if (path == HB_PATH_INTERC) {
        if (hb_actor_probe_start(g_actor, g_bank_v, got, gap_ns,
                                 g_bank_ticks, g_bank_at) != 0) return -1;
        /* Keep the bin series going WHILE the far side probes, but close the
         * counter bracket the instant the burst ends. The controller must not
         * spin here: it sits on the home-socket core and a spinner there
         * lands ambient traffic on the very CHAs being read. */
        while (hb_actor_probe_busy(g_actor)) {
            if (now_ns() >= bin_next && binp < g_nbin) {
                g_bin_hit[binp++] = plat_cha_read_one(g_cha, g_home_pkg,
                                                      press_cha, PASS_HIT_SLOT[pass]);
                bin_next += (uint64_t)(g_bin_ms * 1e6);
            }
            struct timespec ts = { 0, 20000 };
            nanosleep(&ts, NULL);
        }
        hb_actor_probe_wait(g_actor);
        w->probe_ops = got;
    } else {
        if (probe_device(g_bank_v, g_bank_p, got, gap_ns, g_bank_ticks,
                         g_bank_at, &w->probe_ops, press_cha, &binp, g_bin_hit,
                         g_bin_ms, &bin_next) != 0)
            return -1;
    }
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        x1[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);
    w->burst_ns = now_ns() - t_burst0;

    /* The forced-local-hit calibration, taken HERE and nowhere else: the bank
     * has just been read from the far core, so those lines are as resident in
     * its private caches as they will ever be. Any later re-probe would be
     * measuring what a millisecond of kernel activity on that core did to
     * them, not a private-cache hit. */
    if (calib_local && path == HB_PATH_INTERC) {
        if (hb_actor_probe(g_actor, g_bank_v, got, 0,
                           g_calib_ticks, g_calib_at) == 0)
            w->ncalib = (int)got;
    }

    /* ---- THE IDLE BRACKET (the oq3 WORK-IDLE shape) --------------------
     * A bracket wide enough to hold the burst is also wide enough to hold a
     * lot of ambient: the device burst is over a millisecond of MMIO round
     * trips, and this machine's home CHAs carry background directory traffic
     * the whole time. Dividing THAT by 32 probe ops produced dir/op figures
     * of 0.5-1.3 that had nothing to do with the probe.
     *
     * So the burst bracket is paired with a matched-duration bracket in which
     * the probe does NOT run, and the reported per-op figure is WORK - IDLE.
     * The idle window also holds whatever pressure is running, so on the diff
     * arm the subtraction removes the load as well as the ambient. It cannot
     * do that on the SAME arm at a high rate -- there the pressure's own
     * counts are orders of magnitude above the probe's and their shot noise
     * alone swamps a 1/op signal, which is exactly why the ds freezes the
     * probe-purity gate in Phase 0 instead of re-deciding it under load.
     *
     * Matching is on WALL TIME, and the idle side polls the same way the work
     * side does. For InterC the two are the same shape (the controller
     * nanosleep-polls in both). For InterCD the work side is issuing MMIO
     * instead, which is uncacheable traffic to the device and reaches no home
     * CHA -- a difference in what the CONTROLLER does, not in what CHA X
     * sees. */
    uint64_t x2[PLAT_CHA_SLOTS];
    uint64_t t_idle0 = now_ns();
    uint64_t idle_target = w->burst_ns * (uint64_t)(g_idle_mult > 0 ? g_idle_mult : 1);
    while (now_ns() - t_idle0 < idle_target) {
        if (now_ns() >= bin_next && binp < g_nbin) {
            g_bin_hit[binp++] = plat_cha_read_one(g_cha, g_home_pkg,
                                                  press_cha, PASS_HIT_SLOT[pass]);
            bin_next += (uint64_t)(g_bin_ms * 1e6);
        }
        struct timespec ts = { 0, 20000 };
        nanosleep(&ts, NULL);
    }
    for (int e = 0; e < PLAT_CHA_SLOTS; e++)
        x2[e] = plat_cha_read_one(g_cha, g_home_pkg, g_cha_x, e);
    w->idle_ns = now_ns() - t_idle0;

    /* the rest of the window: the pressure must be shown steady over the WHOLE
     * window, not only over the burst. */
    while (now_ns() < t_end) {
        if (now_ns() >= bin_next && binp < g_nbin) {
            g_bin_hit[binp++] = plat_cha_read_one(g_cha, g_home_pkg,
                                                  press_cha, PASS_HIT_SLOT[pass]);
            bin_next += (uint64_t)(g_bin_ms * 1e6);
        }
        struct timespec ts = { 0, 100000 };
        nanosleep(&ts, NULL);
    }

    if (hb_press_join(g_press, &w->pc) != 0) return -1;

    uint64_t p1_lk = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 0);
    uint64_t p1_ht = plat_cha_read_one(g_cha, g_home_pkg, press_cha,
                                       PASS_HIT_SLOT[pass]);
    uint64_t p1_dr = (pass == HB_PASS_H)
                   ? plat_cha_read_one(g_cha, g_home_pkg, press_cha, 2) : 0;

    uint64_t b_ap = rd_msr_cpu(freq_cpu, MSR_IA32_APERF);
    uint64_t b_mp = rd_msr_cpu(freq_cpu, MSR_IA32_MPERF);

    /* ---- reduce -------------------------------------------------------- */
    w->elapsed_ns = w->pc.elapsed_ns ? w->pc.elapsed_ns : (now_ns() - t0);
    {
        double scale = (w->idle_ns > 0)
                     ? (double)w->burst_ns / (double)w->idle_ns : 1.0;
        for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
            double work = d48(x0[e], x1[e]);
            double idle = d48(x1[e], x2[e]) * scale;
            double n = w->probe_ops ? (double)w->probe_ops : 1.0;
            w->x_work[e] = work / n;
            w->x_idle[e] = idle / n;
            w->x_slot[e] = (work - idle) / n;
        }
        int hs = PASS_HIT_SLOT[pass];
        w->leak_hit_mops = w->burst_ns
            ? d48(x1[hs], x2[hs]) * 1e3 / (double)w->idle_ns : 0.0;
    }
    w->p_lookup = d48(p0_lk, p1_lk);
    w->p_hit    = d48(p0_ht, p1_ht);
    w->p_dir    = d48(p0_dr, p1_dr);
    w->aperf    = (double)(b_ap - a_ap);
    w->mperf    = (double)(b_mp - a_mp);

    w->nsample = (int)got;
    for (size_t i = 0; i < got && i < 4096; i++) {
        w->ticks[i]  = g_bank_ticks[i];
        w->at_ns[i]  = g_bank_at[i];
        w->lat_ns[i] = (path == HB_PATH_INTERC)
                     ? (double)host_tsc_to_ns(g_bank_ticks[i])
                     : (double)tgen_cycles_to_ns((uint32_t)g_bank_ticks[i])
                       / (double)(g_dev_block > 1 ? g_dev_block : 1);
    }
    {
        double *ages = malloc(got * sizeof *ages);
        if (ages) {
            for (size_t i = 0; i < got; i++)
                ages[i] = (double)(g_bank_at[i] - built);
            plat_dist_t d;
            plat_dist_dbl(ages, got, &d);
            w->age_p50 = d.p50;
            double q = 0.99;
            /* p99 via the same sorted copy plat_dist_dbl already made is not
             * exposed, so take it explicitly. */
            uint64_t *u = malloc(got * sizeof *u);
            if (u) {
                for (size_t i = 0; i < got; i++) u[i] = (uint64_t)ages[i];
                plat_dist_q_u64(u, got, &q, &w->age_p99, 1);
                free(u);
            }
            free(ages);
        }
    }

    /* short-bin stability: the deltas between consecutive bin reads. A window
     * whose mean rate is fine but whose hits arrived in a few bursts is not a
     * steady load, and its x value would describe a load that never existed. */
    w->nbin = binp;
    if (binp >= 3) {
        int zero = 0;
        double sum = 0, sum2 = 0;
        int m = binp - 1;
        for (int i = 1; i < binp; i++) {
            double d = d48(g_bin_hit[i-1], g_bin_hit[i]);
            if (d <= 0.0) zero++;
            sum += d; sum2 += d * d;
        }
        double mean = sum / m;
        double var  = sum2 / m - mean * mean;
        w->zero_bin_frac = (double)zero / m;
        w->hit_cv = (mean > 0.0 && var > 0.0) ? sqrt(var) / mean : 0.0;
    }
    return 0;
}

/* ---- row emission -------------------------------------------------------- */

static void fill_common(hb_cell_t *c, hb_pass_t pass, hb_path_t path,
                        hb_rel_t rel, int rep, const char *rate_tok,
                        double target_mops, const char *logical, const char *cellid)
{
    static char req_buf[64], top_buf[64], chaw[64], imcw[64];
    memset(c, 0, sizeof *c);
    c->run_id = g_run_id; c->git_sha = g_git_sha; c->host_id = g_host_id;
    c->boot_id = g_boot_id; c->mapping_epoch = g_map_epoch;
    c->logical_cell_id = logical; c->cell_id = cellid;
    c->pass_id = (int)pass; c->rep = rep; c->seed = (uint64_t)g_seed;
    c->probe_path = path;
    if (path == HB_PATH_INTERC)
        snprintf(req_buf, sizeof req_buf, "s1_core:%d", g_req_cpu);
    else
        snprintf(req_buf, sizeof req_buf, "device_port1:%s",
                 g_bdf ? g_bdf : PLAT_DEFAULT_BDF);
    c->probe_requester = req_buf;
    c->probe_estimator = (path == HB_PATH_INTERC) ? "host_tsc_load"
                                                  : "tgen_task_cycles";
    c->cha_rel   = rel;
    c->probe_cha = g_cha_x;
    c->probe_imc = -1;                     /* the pool spans both boxes      */
    snprintf(chaw, sizeof chaw, "cha%d", rel == HB_REL_SAME ? g_cha_x : g_cha_y);
    snprintf(imcw, sizeof imcw, "%s", rel == HB_REL_SAME ? g_vec_same : g_vec_diff);
    c->pressure_cha_weight_id = chaw;
    c->pressure_imc_weight_id = imcw;
    c->probe_set_half = g_probe_half;
    c->pressure_set_half = g_press_half;
    snprintf(top_buf, sizeof top_buf, "%s/p%d/s%d", HB_PRESS_GEN_VERSION,
             g_pairs, g_shard_lines);
    c->pressure_topology_id = top_buf;
    c->pressure_target_frac = rate_tok;
    c->pressure_target_attempt_mops = target_mops > 0 ? target_mops : 0.0;
    c->imc_cas_vector = "-";
    c->device_hint = (path == HB_PATH_INTERCD) ? "rd_nc" : "-";
    c->dcoh_hit = -1.0; c->dcoh_evict = -1.0;
    c->temperature_c = -1.0;
    c->m2m_imc_reads = -1.0; c->m2m_dir_lookup = -1.0;
    c->imc_cas_rd_total = -1.0; c->imc_cas_wr_total = -1.0;
}

static void fill_window(hb_cell_t *c, hb_pass_t pass, const hb_wres_t *w,
                        double solo_lookup_rate, double solo_hit_rate,
                        double solo_dir_rate)
{
    static char bank[48];
    snprintf(bank, sizeof bank, "%s", w->bank_id);
    c->probe_batch_id = bank;
    c->probe_batch_entries = w->nsample;
    c->probe_entry_age_p50_ns = w->age_p50;
    c->probe_entry_age_p99_ns = w->age_p99;

    c->pressure_s0_completed_writes = w->pc.s0_completed_writes;
    c->pressure_s1_completed_writes = w->pc.s1_completed_writes;
    c->pressure_elapsed_ns = w->elapsed_ns;
    double el = (double)w->elapsed_ns;
    c->pressure_attempt_mops = w->pc.attempt_mops;
    c->pressure_lookup_mops = el > 0 ? w->p_lookup * 1e3 / el - solo_lookup_rate : 0.0;
    c->pressure_hit_mops    = el > 0 ? w->p_hit    * 1e3 / el - solo_hit_rate    : 0.0;
    c->pressure_dir_mops    = el > 0 ? w->p_dir    * 1e3 / el - solo_dir_rate    : 0.0;
    c->pressure_hit_per_lookup = w->p_lookup > 0 ? w->p_hit / w->p_lookup : 0.0;
    uint64_t att = w->pc.s0_completed_writes + w->pc.s1_completed_writes;
    c->pressure_hit_efficiency = att ? w->p_hit / (double)att : 0.0;
    c->pressure_zero_bin_frac = w->zero_bin_frac;
    c->pressure_hit_cv = w->hit_cv;

    if (pass == HB_PASS_H) {
        c->cha_lookup = w->x_slot[0];
        c->cha_hit    = w->x_slot[1];
        c->cha_dir    = w->x_slot[2];
        c->cha_tor_ins = -1; c->cha_tor_occ = -1;
        c->cha_rrq_ins = -1; c->cha_snoop_rsp_i = -1;
    } else if (pass == HB_PASS_Q) {
        c->cha_tor_occ = w->x_slot[0];
        c->cha_tor_ins = w->x_slot[1];
        c->cha_rrq_ins = w->x_slot[2];
        c->cha_hit     = w->x_slot[3];
        c->cha_lookup = -1; c->cha_dir = -1; c->cha_snoop_rsp_i = -1;
    } else {
        c->cha_snoop_rsp_i = w->x_slot[0];
        c->cha_hit = w->x_slot[3];
        c->cha_lookup = -1; c->cha_dir = -1;
        c->cha_tor_ins = w->x_slot[1];       /* snoops_sent, named honestly
                                              * in the report, not here      */
        c->cha_tor_occ = w->x_slot[2];       /* osb                          */
        c->cha_rrq_ins = -1;
    }
    c->core_cycles = (uint64_t)w->aperf;
    c->core_ref_cycles = (uint64_t)w->mperf;
}

static void emit_rows(const hb_cell_t *c, const hb_wres_t *w,
                      const double *solo_interp)
{
    for (int i = 0; i < w->nsample; i++) {
        hb_sample_t s;
        memset(&s, 0, sizeof s);
        s.sample_id = i;
        s.sample_ops = (c->probe_path == HB_PATH_INTERCD && g_dev_block > 1)
                     ? (uint64_t)g_dev_block : 1;
        s.sample_ticks = w->ticks[i];
        s.sample_ns = w->lat_ns[i];
        s.probe_local_hit = (c->probe_path == HB_PATH_INTERC &&
                             g_local_hit_max_ns > 0.0 &&
                             w->lat_ns[i] <= g_local_hit_max_ns) ? 1 : 0;
        s.solo_interp_ns = solo_interp ? *solo_interp : 0.0;
        s.delta_sample_ns = w->lat_ns[i] - s.solo_interp_ns;
        hb_csv_row(g_csv, c, &s);
    }
}

static void win_row(const char *cell_id, hb_win_t which, hb_pass_t pass,
                    hb_path_t path, hb_rel_t rel, const char *rate_tok, int rep,
                    const hb_wres_t *w, double lat_med, double local_frac)
{
    if (!g_wcsv) return;
    fprintf(g_wcsv,
        "%s,%s,%d,%s,%s,%s,%d,%llu,%llu,%llu,%llu,"
        "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,"
        "%.1f,%.1f,%.1f,%.6f,%.6f,%llu,%llu,%.6f,%.6f,%d,"
        "%.1f,%.1f,%.3f,%.6f,%.0f,%.0f\n",
        cell_id, hb_win_name(which), (int)pass, hb_path_name(path),
        hb_rel_name(rel), rate_tok, rep,
        (unsigned long long)w->probe_ops, (unsigned long long)w->burst_ns,
        (unsigned long long)w->idle_ns, (unsigned long long)w->elapsed_ns,
        w->x_slot[0], w->x_slot[1], w->x_slot[2], w->x_slot[3],
        w->x_work[0], w->x_work[1], w->x_work[2],
        w->x_idle[0], w->x_idle[1], w->x_idle[2],
        w->p_hit, w->p_lookup, w->p_dir, w->leak_hit_mops,
        w->pc.attempt_mops,
        (unsigned long long)w->pc.s0_completed_writes,
        (unsigned long long)w->pc.s1_completed_writes,
        w->zero_bin_frac, w->hit_cv, w->nbin,
        w->age_p50, w->age_p99, lat_med, local_frac, w->aperf, w->mperf);
}

/* The latency estimator, per ds section 5.2: the ADMITTED sample median.
 * Median, not mean: the TSC tail on this box is heavy, and one descheduled
 * sample moves a mean by more than any effect this experiment can resolve.
 * The InterC estimator drops samples classified as private-cache hits under
 * the pre-registered threshold, and REPORTS the fraction dropped -- a cell
 * whose fraction is over the frozen cap fails G_INTERC_LOCAL and cannot be
 * rescued by dropping more. */
static double estimator(const hb_wres_t *w, hb_path_t path, double *local_frac)
{
    double *v = malloc((size_t)w->nsample * sizeof *v);
    if (!v) return 0.0;
    int n = 0, local = 0;
    for (int i = 0; i < w->nsample; i++) {
        if (path == HB_PATH_INTERC && g_local_hit_max_ns > 0.0 &&
            w->lat_ns[i] <= g_local_hit_max_ns) { local++; continue; }
        v[n++] = w->lat_ns[i];
    }
    double m = dmed(v, n);
    free(v);
    if (local_frac)
        *local_frac = w->nsample ? (double)local / w->nsample : 0.0;
    return m;
}

/* ---- Phase 0: the probe-path oracle ------------------------------------- */
/*
 * Pressure parked. For each probe path, build --banks fresh banks and ask the
 * only question that makes anything downstream interpretable: does this
 * requester reach S0 CHA X and HIT the stale entry there?
 *
 * Two of the things measured here have never been measured anywhere:
 *   - whether an S0 CLFLUSH with NO home read in front of it deallocates the
 *     entry. Every earlier "kill" arm put a home LOAD before the flush, and it
 *     is the home read -- a local request served by a forward -- that is the
 *     documented deallocator. --construct flush vs evict is the A/B.
 *   - whether a DEVICE request can hit a host-allocated entry at all. The
 *     device provably cannot ALLOCATE one (its request is never served by a
 *     forward), and the one earlier device-side HitMe reading had no entry to
 *     hit. This gates the whole InterCD arm.
 */
static int phase0(void)
{
    plat_report_say(g_ctx->rep,
        "\n== Phase 0: probe-path oracle (pressure parked, construct=%s) ==\n",
        g_construct);
    int rc = 0;
    for (int pi = 0; pi < tok_count(g_paths); pi++) {
        char tok[32];
        if (!tok_at(g_paths, pi, tok, sizeof tok)) continue;
        hb_path_t path = strcmp(tok, "InterCD") == 0 ? HB_PATH_INTERCD
                                                     : HB_PATH_INTERC;
        if (path == HB_PATH_INTERCD && !g_have_tg) {
            plat_report_say(g_ctx->rep, "  InterCD: SKIPPED (no device handle)\n");
            continue;
        }
        double hitv[16], lkv[16], drv[16], medv[16], rawlkv[16];
        int nb = g_banks > 16 ? 16 : g_banks;
        for (int b = 0; b < nb; b++) {
            hb_wres_t w;
            if (run_window(HB_PASS_H, path, HB_REL_SAME, 0.0, &w, g_cell_seq++,
                           b == 0 && g_local_hit_max_ns <= 0.0) != 0)
                return -1;
            lkv[b]   = w.x_slot[0];
            rawlkv[b] = w.x_work[0];
            hitv[b] = w.x_slot[1];
            drv[b]  = w.x_slot[2];
            double lf = 0;
            medv[b] = estimator(&w, path, &lf);

            /* The InterC private-cache-hit threshold, MEASURED from TWO
             * distributions rather than assumed (ds section 3.2): the forced
             * local hits taken immediately after the burst, and the burst
             * itself. The classifier is only usable if they SEPARATE -- a
             * threshold taken from the local p99 alone would eat the low tail
             * of the real distribution and manufacture a local-hit fraction
             * out of nothing. If they overlap, the run says so and leaves the
             * classifier off rather than inventing one. */
            if (path == HB_PATH_INTERC && w.ncalib > 0 && g_local_hit_max_ns <= 0.0) {
                uint64_t *u = malloc((size_t)w.ncalib * sizeof *u);
                uint64_t *r = malloc((size_t)w.nsample * sizeof *r);
                if (u && r) {
                    for (int i = 0; i < w.ncalib; i++)
                        u[i] = host_tsc_to_ns(g_calib_ticks[i]);
                    for (int i = 0; i < w.nsample; i++)
                        r[i] = (uint64_t)w.lat_ns[i];
                    double q99 = 0.99, q50 = 0.50, q10 = 0.10;
                    double loc99 = 0, loc50 = 0, rem10 = 0;
                    plat_dist_q_u64(u, (size_t)w.ncalib, &q99, &loc99, 1);
                    plat_dist_q_u64(u, (size_t)w.ncalib, &q50, &loc50, 1);
                    plat_dist_q_u64(r, (size_t)w.nsample, &q10, &rem10, 1);
                    plat_report_kv_dbl(g_ctx->rep, "probe_local_p50_ns", loc50);
                    plat_report_kv_dbl(g_ctx->rep, "probe_local_p99_ns", loc99);
                    plat_report_kv_dbl(g_ctx->rep, "probe_remote_p10_ns", rem10);
                    if (loc50 > 0.0 && rem10 > 3.0 * loc50) {
                        /* The threshold sits at the GEOMETRIC MIDPOINT of the
                         * forced-local median and the probe's p10, not at the
                         * forced-local p99. The calibration's own tail is
                         * contamination -- a few lines the far core lost
                         * between the burst and the re-probe, which are then
                         * remote reads, not local hits -- so its p99 reaches
                         * into the probe's own low tail and a threshold there
                         * would manufacture a local-hit fraction out of
                         * nothing. The 3x separation requirement is what makes
                         * the midpoint meaningful. */
                        g_local_hit_max_ns = sqrt(loc50 * rem10);
                        plat_report_say(g_ctx->rep,
                            "  probe_local_hit_max_ns = %.1f  (geometric "
                            "midpoint of forced-local p50=%.1f and probe "
                            "p10=%.1f; local p99=%.1f is the calibration's own "
                            "contamination tail, not a local hit)\n",
                            g_local_hit_max_ns, loc50, rem10, loc99);
                    } else {
                        plat_report_say(g_ctx->rep,
                            "  probe_local_hit CLASSIFIER OFF: forced-local "
                            "p50=%.1f (p99=%.1f) is not 3x below the probe's "
                            "p10=%.1f. Every sample is reported unclassified "
                            "rather than cut by a threshold that would eat the "
                            "probe's own low tail.\n",
                            loc50, loc99, rem10);
                    }
                }
                free(u); free(r);
                plat_report_kv_dbl(g_ctx->rep, "probe_local_hit_max_ns",
                                   g_local_hit_max_ns);
            }

            hb_cell_t c;
            char logical[96], cellid[128];
            snprintf(logical, sizeof logical, "p0.%s.%s", hb_path_name(path), g_construct);
            snprintf(cellid, sizeof cellid, "%s.b%d", logical, b);
            fill_common(&c, HB_PASS_H, path, HB_REL_SAME, b, "parked", 0.0,
                        logical, cellid);
            fill_window(&c, HB_PASS_H, &w, 0, 0, 0);
            /* Phase 0 gates only the probe path; the pressure gates are not
             * applicable with the writers parked and are recorded as passed so
             * `admitted` means "this oracle cell is usable". */
            uint32_t g = HB_G_PRESS_HIT | HB_G_PRESS_STAB | HB_G_NO_SYNC
                       | HB_G_ATTEMPT | HB_G_RATE | HB_G_PASS_MATCH
                       | HB_G_SOLO_DRIFT | HB_G_IMC_BALANCE | HB_G_SET_SPLIT
                       | HB_G_CHA_REL;
            double dir_cap = (path == HB_PATH_INTERCD) ? g_gate_dir_dev : g_gate_dir;
            double hit_cap = (path == HB_PATH_INTERCD) ? g_gate_hit_dev : g_gate_hit;
            if (w.x_work[1] >= hit_cap && w.x_slot[2] <= dir_cap)
                g |= HB_G_PROBE_HIT | HB_G_PROBE_STALE;
            /* G_PROBE_ROUTE asks "did this requester's traffic arrive at
             * CHA X's HitMe port at all", and the RAW work count is the right
             * witness for that. The ambient-subtracted net is not: ambient
             * remote traffic produces HITME_LOOKUPs at a home CHA all the
             * time, so over a millisecond-wide device bracket the idle side
             * carries several lookups per probe op and the net is dominated by
             * their difference. The net is what decides PURITY (hit and dir);
             * the raw count is what decides ARRIVAL. A hit cannot happen
             * without a lookup, so hit/op ~ 1 is the stronger arrival witness
             * of the two and this gate is the weaker cross-check. */
            if (w.x_work[0] >= 0.50) g |= HB_G_PROBE_ROUTE;
            double lf2 = 0; (void)estimator(&w, path, &lf2);
            if (path == HB_PATH_INTERC && lf2 <= g_gate_local_frac)
                g |= HB_G_INTERC_LOCAL;
            if (path == HB_PATH_INTERCD) g |= HB_G_INTERCD_CACHE;
            if (path == HB_PATH_INTERCD ||
                (w.mperf > 0 && w.aperf / w.mperf >= g_gate_freq)) g |= HB_G_FREQ;
            c.gates_passed = g;
            double zero = 0.0;
            emit_rows(&c, &w, &zero);
            win_row(cellid, HB_WIN_LOADED, HB_PASS_H, path, HB_REL_SAME,
                    "parked", b, &w, medv[b], lf2);

            plat_report_say(g_ctx->rep,
                "  %-8s bank %d: lookup/op=%.4f hit/op=%.4f dir/op=%.4f "
                "median=%.1f ns local_frac=%.3f age p50=%.0f p99=%.0f ns "
                "burst=%.0f us\n"
                "             raw work/op  lookup=%.4f hit=%.4f dir=%.4f    "
                "matched idle/op  lookup=%.4f hit=%.4f dir=%.4f\n",
                hb_path_name(path), b, lkv[b], hitv[b], drv[b], medv[b], lf2,
                w.age_p50, w.age_p99, (double)w.burst_ns / 1e3,
                w.x_work[0], w.x_work[1], w.x_work[2],
                w.x_idle[0], w.x_idle[1], w.x_idle[2]);
        }
        double lk = dmed(lkv, nb), ht = dmed(hitv, nb), dr = dmed(drv, nb);
        double rlk = dmed(rawlkv, nb);
        /* THE DEVICE'S dir GATE IS LOOSER, AND THE REASON IS THE INSTRUMENT,
         * NOT THE DEVICE. One device sample costs ~47 us of MMIO round trips
         * against ~5 us for a host load, so the counter bracket that has to
         * contain the burst is an order of magnitude wider in time -- and the
         * ambient DIR_LOOKUP rate at a live home CHA is a rate, so it scales
         * with that width. The matched IDLE bracket removes the MEAN of it and
         * leaves the shot noise, which on a 3 ms bracket is several tenths of
         * a lookup per probe op. The discriminating evidence for the device is
         * therefore not this absolute number but the paired no-entry control:
         * the same bank built with --construct flush reads dir/op ~1.45 where
         * the entry-alive arm reads ~0.50, and hit/op 0.017 against 1.002. */
        double dcap = (path == HB_PATH_INTERCD) ? g_gate_dir_dev : g_gate_dir;
        double hcap = (path == HB_PATH_INTERCD) ? g_gate_hit_dev : g_gate_hit;
        int pass_ok = (ht >= hcap && dr <= dcap && rlk >= 0.50);
        plat_report_say(g_ctx->rep,
            "  %-8s VERDICT: %s (median over %d banks: net lookup/op=%.4f "
            "hit/op=%.4f dir/op=%.4f, raw lookup/op=%.4f; gate hit>=%.2f "
            "dir<=%.2f raw_lookup>=0.50)\n",
            hb_path_name(path), pass_ok ? "PASS" : "FAIL", nb, lk, ht, dr, rlk,
            hcap, dcap);
        char key[64];
        snprintf(key, sizeof key, "p0_%s_hit_per_op", hb_path_name(path));
        plat_report_kv_dbl(g_ctx->rep, key, ht);
        snprintf(key, sizeof key, "p0_%s_dir_per_op", hb_path_name(path));
        plat_report_kv_dbl(g_ctx->rep, key, dr);
        snprintf(key, sizeof key, "p0_%s_lookup_per_op", hb_path_name(path));
        plat_report_kv_dbl(g_ctx->rep, key, lk);
        snprintf(key, sizeof key, "p0_%s_raw_lookup_per_op", hb_path_name(path));
        plat_report_kv_dbl(g_ctx->rep, key, rlk);
        snprintf(key, sizeof key, "p0_%s_median_ns", hb_path_name(path));
        plat_report_kv_dbl(g_ctx->rep, key, dmed(medv, nb));
        snprintf(key, sizeof key, "p0_%s_pass", hb_path_name(path));
        plat_report_kv_bool(g_ctx->rep, key, pass_ok);
        if (!pass_ok) { g_run_gates_failed |= HB_G_PROBE_HIT; rc = 1; }
    }
    return rc;
}

/* ---- Phase 1: pressure calibration -------------------------------------- */
/*
 * Probe parked. Sweep the writer-pair count and report what the generator can
 * actually hold: the attempted-write rate, the home CHA's verified HitMe hit
 * rate, hit/lookup, hit/attempt, and the short-bin stability. The formal rate
 * ladder is then expressed as fractions of a rate the generator has been
 * SHOWN to reach, not of a number picked in advance.
 *
 * The seed is varied at the ceiling rung because the two halves of a pair walk
 * their shard under different permutations, and a coincidental lock-step would
 * look exactly like a real ceiling.
 */
static int phase1(void)
{
    plat_report_say(g_ctx->rep, "\n== Phase 1: pressure calibration ==\n");
    plat_report_say(g_ctx->rep,
        "  %-5s %-5s %10s %10s %10s %10s %8s %8s %8s %7s\n",
        "rel", "pairs", "att_Mops", "hit_Mops", "lk_Mops", "dir_Mops",
        "hit/lk", "hit/att", "zerobin", "cv");

    int nrel = tok_count(g_rels);
    double best = 0.0;
    for (int ri = 0; ri < nrel; ri++) {
        char rt[16];
        if (!tok_at(g_rels, ri, rt, sizeof rt)) continue;
        hb_rel_t rel = strcmp(rt, "diff") == 0 ? HB_REL_DIFF : HB_REL_SAME;
        int press_cha = (rel == HB_REL_SAME) ? g_cha_x : g_cha_y;
        hb_pool_t *pool = (rel == HB_REL_SAME) ? &g_press_same : &g_press_diff;

        for (int li = 0; li < tok_count(g_pairs_lad); li++) {
            char pt[16];
            if (!tok_at(g_pairs_lad, li, pt, sizeof pt)) continue;
            int np = atoi(pt);
            if (np <= 0 || np > HB_PRESS_MAX_PAIRS) continue;
            if ((size_t)np * (size_t)g_shard_lines > pool->n) continue;

            hb_press_stop(g_press);
            g_press = NULL;
            hb_press_cfg_t pc;
            memset(&pc, 0, sizeof pc);
            pc.npairs = np;
            for (int i = 0; i < np; i++) {
                pc.cpu_s0[i] = g_press_cpu_s0 + i;
                pc.cpu_s1[i] = g_press_cpu_s1 + i;
            }
            pc.shard_virt  = pool->virt;
            pc.shard_phys  = pool->phys;
            pc.shard_lines = (size_t)g_shard_lines;
            pc.seed        = (uint64_t)g_seed + (uint64_t)li * 1013 + (uint64_t)ri;
            pc.topology_id = HB_PRESS_GEN_VERSION;
            g_press = hb_press_start(&pc);
            if (!g_press) return -1;
            char why[128];
            if (!hb_press_contract_ok(g_press, why, sizeof why)) {
                fprintf(stderr, "REFUSED: no-sync contract broken: %s\n", why);
                return -1;
            }

            uint64_t a_lk = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 0);
            uint64_t a_ht = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 1);
            uint64_t a_dr = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 2);
            uint64_t t0 = now_ns(), bin_next = t0 + (uint64_t)(g_bin_ms * 1e6);
            int binp = 0;
            hb_press_counts_t cnt;
            if (hb_press_release(g_press, g_window_ms, -1.0) != 0) return -1;
            uint64_t t_end = t0 + (uint64_t)(g_window_ms * 1e6);
            while (now_ns() < t_end) {
                if (now_ns() >= bin_next && binp < g_nbin) {
                    g_bin_hit[binp++] = plat_cha_read_one(g_cha, g_home_pkg,
                                                          press_cha, 1);
                    bin_next += (uint64_t)(g_bin_ms * 1e6);
                }
                struct timespec ts = { 0, 100000 };
                nanosleep(&ts, NULL);
            }
            if (hb_press_join(g_press, &cnt) != 0) return -1;
            uint64_t b_lk = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 0);
            uint64_t b_ht = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 1);
            uint64_t b_dr = plat_cha_read_one(g_cha, g_home_pkg, press_cha, 2);

            double el = (double)cnt.elapsed_ns;
            double lk = d48(a_lk, b_lk), ht = d48(a_ht, b_ht), dr = d48(a_dr, b_dr);
            double hit_mops = el > 0 ? ht * 1e3 / el : 0.0;
            uint64_t att = cnt.s0_completed_writes + cnt.s1_completed_writes;
            int zero = 0; double sum = 0, sum2 = 0; int m = binp > 1 ? binp - 1 : 0;
            for (int i = 1; i < binp; i++) {
                double d = d48(g_bin_hit[i-1], g_bin_hit[i]);
                if (d <= 0.0) zero++;
                sum += d; sum2 += d * d;
            }
            double mean = m ? sum / m : 0, var = m ? sum2 / m - mean * mean : 0;
            plat_report_say(g_ctx->rep,
                "  %-5s %5d %10.3f %10.3f %10.3f %10.3f %8.4f %8.5f %8.3f %7.3f\n",
                hb_rel_name(rel), np, cnt.attempt_mops, hit_mops,
                el > 0 ? lk * 1e3 / el : 0.0, el > 0 ? dr * 1e3 / el : 0.0,
                lk > 0 ? ht / lk : 0.0, att ? ht / (double)att : 0.0,
                m ? (double)zero / m : 1.0,
                (mean > 0 && var > 0) ? sqrt(var) / mean : 0.0);
            if (cnt.attempt_mops > best) best = cnt.attempt_mops;
        }
    }
    plat_report_kv_dbl(g_ctx->rep, "phase1_attempt_ceiling_mops", best);
    plat_report_say(g_ctx->rep,
        "  ceiling attempt rate = %.3f Mops/s -- pass it back as "
        "--ceiling-mops for the fractional rungs\n", best);
    if (g_ceiling_mops <= 0.0) g_ceiling_mops = best;
    return 0;
}

/* ---- Phase 2: the formal bw-lat matrix ---------------------------------- */
/*
 * One logical cell = (pass, probe_path, cha_rel, rate, rep), run as
 *   solo-before -> loaded -> solo-after
 * on three DISJOINT fresh one-shot banks. The loaded baseline is the
 * interpolation of the two solos, so a slow drift in the machine cancels
 * instead of being read as an effect; the drift itself is gated
 * (G_SOLO_DRIFT) rather than assumed away.
 */
static double rate_of_tok(const char *tok, int *parked)
{
    *parked = 0;
    if (strcmp(tok, "parked") == 0)  { *parked = 1; return 0.0; }
    if (strcmp(tok, "unpaced") == 0) return -1.0;
    double f = atof(tok);
    if (f <= 0.0) return -1.0;
    if (g_ceiling_mops <= 0.0) return -1.0;   /* no ceiling -> run unpaced   */
    return f * g_ceiling_mops;
}

static int phase2(void)
{
    plat_report_say(g_ctx->rep, "\n== Phase 2: formal bw-lat matrix ==\n");
    plat_report_say(g_ctx->rep,
        "  %-8s %-5s %-8s %-4s %10s %10s %10s %9s %9s %7s\n",
        "path", "rel", "rate", "rep", "hit_Mops", "solo_ns", "loaded_ns",
        "delta_ns", "leakX_Mop", "adm");

    for (int si = 0; si < tok_count(g_passes); si++) {
        char pst[8];
        if (!tok_at(g_passes, si, pst, sizeof pst)) continue;
        hb_pass_t pass = pst[0] == 'Q' ? HB_PASS_Q : (pst[0] == 'S' ? HB_PASS_S
                                                                   : HB_PASS_H);
        if (plat_cha_program(g_cha, PASS_EVT[pass], PLAT_CHA_SLOTS) < 0) {
            fprintf(stderr, "REFUSED: plat_cha_program(pass %s) failed\n",
                    hb_pass_name(pass));
            return -1;
        }
        plat_cha_shutter(g_cha, 0);

        for (int pi = 0; pi < tok_count(g_paths); pi++) {
            char ptok[32];
            if (!tok_at(g_paths, pi, ptok, sizeof ptok)) continue;
            hb_path_t path = strcmp(ptok, "InterCD") == 0 ? HB_PATH_INTERCD
                                                          : HB_PATH_INTERC;
            if (path == HB_PATH_INTERCD && !g_have_tg) continue;

            for (int ki = 0; ki < tok_count(g_rates); ki++) {
                char rtok[32];
                if (!tok_at(g_rates, ki, rtok, sizeof rtok)) continue;
                int parked = 0;
                double target = rate_of_tok(rtok, &parked);

                /* same/diff run ADJACENT and the pair order rotates, so a
                 * slow machine drift cannot land on one arm (ds section 4). */
                for (int rep = 0; rep < g_reps; rep++) {
                    int nrel = tok_count(g_rels);
                    for (int j = 0; j < nrel; j++) {
                        int ri = (rep % 2) ? (nrel - 1 - j) : j;
                        char rt[16];
                        if (!tok_at(g_rels, ri, rt, sizeof rt)) continue;
                        hb_rel_t rel = strcmp(rt, "diff") == 0 ? HB_REL_DIFF
                                                               : HB_REL_SAME;
                        hb_wres_t w_before, w_load, w_after;
                        if (run_window(pass, path, rel, 0.0, &w_before, g_cell_seq++, 0) != 0) return -1;
                        if (run_window(pass, path, rel, parked ? 0.0 : target,
                                       &w_load, g_cell_seq++, 0) != 0) return -1;
                        if (run_window(pass, path, rel, 0.0, &w_after, g_cell_seq++, 0) != 0) return -1;

                        double lf_b = 0, lf_l = 0, lf_a = 0;
                        double m_b = estimator(&w_before, path, &lf_b);
                        double m_l = estimator(&w_load, path, &lf_l);
                        double m_a = estimator(&w_after, path, &lf_a);
                        double solo = 0.5 * (m_b + m_a);
                        double drift = (m_b + m_a) > 0
                                     ? fabs(m_a - m_b) / (0.5 * (m_b + m_a)) : 1.0;

                        /* the solo baseline for the x-axis subtraction */
                        double eb = (double)w_before.elapsed_ns, ea = (double)w_after.elapsed_ns;
                        double s_lk = 0.5 * ((eb > 0 ? w_before.p_lookup * 1e3 / eb : 0)
                                           + (ea > 0 ? w_after.p_lookup * 1e3 / ea : 0));
                        double s_ht = 0.5 * ((eb > 0 ? w_before.p_hit * 1e3 / eb : 0)
                                           + (ea > 0 ? w_after.p_hit * 1e3 / ea : 0));
                        double s_dr = 0.5 * ((eb > 0 ? w_before.p_dir * 1e3 / eb : 0)
                                           + (ea > 0 ? w_after.p_dir * 1e3 / ea : 0));

                        char logical[128], cellid[160];
                        snprintf(logical, sizeof logical, "p2.%s.%s.%s",
                                 hb_path_name(path), hb_rel_name(rel), rtok);
                        snprintf(cellid, sizeof cellid, "%s.r%d.%s", logical, rep,
                                 hb_pass_name(pass));

                        hb_cell_t c;
                        fill_common(&c, pass, path, rel, rep, rtok,
                                    target > 0 ? target : 0.0, logical, cellid);
                        fill_window(&c, pass, &w_load, s_lk, s_ht, s_dr);

                        uint32_t g = 0;
                        /* G_PROBE_HIT / G_PROBE_STALE are decided on the SOLO
                         * windows, where CHA X carries only the probe. On the
                         * same arm they cannot be decided under load at all --
                         * a probe hit and a pressure hit are the same event to
                         * the counter -- so the ds freezes them with the
                         * pressure parked and carries them forward. On the
                         * diff arm the loaded window IS a clean witness, and
                         * it is required to agree. */
                        /* WHICH COUNTER GETS THE AMBIENT SUBTRACTION, AND
                         * WHICH DOES NOT. The idle bracket measures what the
                         * ambient adds, and the answer is different per event:
                         * at CHA X it contributes ~0.02 HITME_HIT per probe op
                         * but SEVERAL lookups and dir lookups. So HIT is
                         * gated on the RAW work count -- subtracting a
                         * near-zero baseline only imports the idle bracket's
                         * own heavy tail, and one ambient burst in an idle
                         * window was enough to push a perfectly good device
                         * window's net to -1.3 -- while DIR, where the
                         * ambient IS the dominant term, is gated on the net.
                         * ROUTE likewise reads the raw count: it asks whether
                         * the requester's traffic arrived at all. */
                        double solo_hit = 0.5 * (w_before.x_work[1] + w_after.x_work[1]);
                        double solo_dir = 0.5 * (w_before.x_slot[2] + w_after.x_slot[2]);
                        double solo_lk  = 0.5 * (w_before.x_work[0] + w_after.x_work[0]);
                        if (pass != HB_PASS_H) {
                            solo_hit = 0.5 * (w_before.x_work[3] + w_after.x_work[3]);
                            solo_dir = 0.0; solo_lk = 1.0;   /* not in this pass */
                        }
                        /* THE DEVICE'S hit GATE IS LOOSER TOO, and for the
                         * same instrument reason as its dir gate: a ~47 us
                         * device sample makes a bracket an order of magnitude
                         * wider in time than a host load's, and the matched
                         * IDLE subtraction leaves that width's shot noise
                         * behind. Phase 0, five parked banks, MEASURED the
                         * per-window spread: hit/op 0.987 / 0.822 / 1.002 /
                         * 1.017 / 1.002 -- a mean of ~1.0 with one bank at
                         * 0.82. A 0.85 cap would then reject a fifth of
                         * perfectly good windows for having the wrong noise
                         * draw. 0.70 is that measured spread, frozen after
                         * Phase 0 exactly as the ds prescribes -- not a
                         * threshold relaxed to make cells pass. */
                        double dcap = (path == HB_PATH_INTERCD) ? g_gate_dir_dev
                                                                : g_gate_dir;
                        double hcap = (path == HB_PATH_INTERCD) ? g_gate_hit_dev
                                                                : g_gate_hit;
                        if (solo_hit >= hcap && solo_dir <= dcap) {
                            g |= HB_G_PROBE_HIT | HB_G_PROBE_STALE;
                            if (rel == HB_REL_DIFF && !parked &&
                                w_load.x_work[pass == HB_PASS_H ? 1 : 3] < hcap)
                                g &= ~(uint32_t)HB_G_PROBE_HIT;
                        }
                        if (solo_lk >= 0.50) g |= HB_G_PROBE_ROUTE;
                        if (path == HB_PATH_INTERC) {
                            if (lf_l <= g_gate_local_frac && lf_b <= g_gate_local_frac
                                && lf_a <= g_gate_local_frac)
                                g |= HB_G_INTERC_LOCAL;
                        } else {
                            g |= HB_G_INTERCD_CACHE;   /* structural: RD_NC +
                                                        * a flushed DCOH per
                                                        * bank; no counter can
                                                        * do better here      */
                        }
                        if (parked) {
                            g |= HB_G_PRESS_HIT | HB_G_PRESS_STAB | HB_G_RATE
                               | HB_G_ATTEMPT;
                            if (fabs(c.pressure_hit_mops) < 0.5) g |= HB_G_IDLE;
                        } else {
                            if (c.pressure_hit_mops > 0.0) g |= HB_G_PRESS_HIT;
                            if (w_load.zero_bin_frac <= g_gate_zero_bin && w_load.nbin >= 3)
                                g |= HB_G_PRESS_STAB;
                            if (w_load.pc.alive_workers == w_load.pc.nworkers &&
                                w_load.pc.s0_completed_writes > 0 &&
                                w_load.pc.s1_completed_writes > 0)
                                g |= HB_G_ATTEMPT;
                            if (target < 0.0 || w_load.pc.pace_err <= 0.25)
                                g |= HB_G_RATE;
                        }
                        {
                            char why[128];
                            if (hb_press_contract_ok(g_press, why, sizeof why))
                                g |= HB_G_NO_SYNC;
                        }
                        /* G_CHA_REL is MEASURED, not asserted. The idle
                         * bracket sits at CHA X while the load runs, so its
                         * HITME_HIT rate is exactly "how much of the pressure
                         * landed on the victim's own slice". On the same arm
                         * it should track the pressure rate (the positive
                         * control that the number means anything); on the diff
                         * arm it must be a small fraction of it, or the two
                         * arms are not the contrast they are named for. */
                        if (parked) {
                            g |= HB_G_CHA_REL;
                        } else if (rel == HB_REL_SAME) {
                            if (w_load.leak_hit_mops > 0.5 * c.pressure_hit_mops)
                                g |= HB_G_CHA_REL;
                        } else {
                            if (w_load.leak_hit_mops < 0.05 * c.pressure_hit_mops)
                                g |= HB_G_CHA_REL;
                        }
                        if (g_aud_same.box_imbalance < 0.05 &&
                            g_aud_diff.box_imbalance < 0.05) g |= HB_G_IMC_BALANCE;
                        if (g_probe_half != g_press_half) g |= HB_G_SET_SPLIT;
                        g |= HB_G_PASS_MATCH;   /* one pass per program here;
                                                 * the python driver compares
                                                 * the HITME_HIT anchor across
                                                 * passes                     */
                        if (drift <= g_gate_solo_drift) g |= HB_G_SOLO_DRIFT;
                        /* All THREE windows of the cell have to be at speed,
                         * not only the loaded one: the baseline is the
                         * interpolation of the two solos, and a solo taken at
                         * 1.7 GHz shifts it by more than the effect. */
                        if (path == HB_PATH_INTERCD ||
                            (w_load.mperf > 0 && w_before.mperf > 0 &&
                             w_after.mperf > 0 &&
                             w_load.aperf / w_load.mperf >= g_gate_freq &&
                             w_before.aperf / w_before.mperf >= g_gate_freq &&
                             w_after.aperf / w_after.mperf >= g_gate_freq))
                            g |= HB_G_FREQ;
                        c.gates_passed = g;

                        emit_rows(&c, &w_load, &solo);
                        win_row(cellid, HB_WIN_SOLO_BEFORE, pass, path, rel,
                                rtok, rep, &w_before, m_b, lf_b);
                        win_row(cellid, HB_WIN_LOADED, pass, path, rel,
                                rtok, rep, &w_load, m_l, lf_l);
                        win_row(cellid, HB_WIN_SOLO_AFTER, pass, path, rel,
                                rtok, rep, &w_after, m_a, lf_a);

                        uint32_t need = hb_required_gates(path);
                        char why[256];
                        hb_gates_failed_str(g, need, why, sizeof why);
                        plat_report_say(g_ctx->rep,
                            "  %-8s %-5s %-8s %4d %10.3f %10.1f %10.1f %9.1f %9.3f %7s%s%s\n",
                            hb_path_name(path), hb_rel_name(rel), rtok, rep,
                            c.pressure_hit_mops, solo, m_l, m_l - solo,
                            w_load.leak_hit_mops,
                            ((g & need) == need) ? "yes" : "NO",
                            ((g & need) == need) ? "" : "  failed: ",
                            ((g & need) == need) ? "" : why);
                        if ((g & need) != need) g_run_gates_failed |= (need & ~g);
                    }
                }
            }
        }
        plat_cha_shutter(g_cha, 1);
    }
    return 0;
}

/* ---- main ---------------------------------------------------------------- */

static void cleanup(void)
{
    if (g_press) { hb_press_stop(g_press); g_press = NULL; }
    if (g_actor) { hb_actor_close(g_actor); g_actor = NULL; }
    if (g_have_tg) {
        /* MODE, RATE, PRESSURE_OPS and the walker CTRL are all STICKY across a
         * task, tgen_reset() and process exit. A leaked mode silently
         * reshapes the next process's traffic with no error anywhere. */
        tgen_set_mode(&g_tg, 0);
        tgen_walk_disarm(&g_tg);
        tgen_pressure_disarm(&g_tg);
        tgen_close(&g_tg);
        g_have_tg = 0;
    }
    if (g_cha) { plat_cha_close(g_cha); g_cha = NULL; }
    plat_buf_free(&g_buf);
    hb_pool_free(&g_probe_pool);
    hb_pool_free(&g_press_same);
    hb_pool_free(&g_press_diff);
    free(g_bank_v); free(g_bank_p); free(g_bank_ticks);
    free(g_bank_at); free(g_bank_ns); free(g_bin_hit);
    free(g_calib_ticks); free(g_calib_at);
}

int main(int argc, char **argv)
{
    int rc = 1;
    g_ctx = exp_init(argc, argv, "hitme_bwlat_probe",
                     "HitMe bw-lat: added HitMe-hit latency vs verified HitMe "
                     "turnover rate on a fixed S0 home CHA, for an S1 core "
                     "(InterC) and the CXL device (InterCD). "
                     "ds doc/specs/2026-08-27-hitme-bwlat-ds.zh.md",
                     OPTS, &PRE);
    if (!g_ctx) return 1;
    identity_init();
    plat_report_kv(g_ctx->rep, "run_id", "%s", g_run_id);
    plat_report_kv(g_ctx->rep, "git_sha", "%s", g_git_sha);
    plat_report_kv(g_ctx->rep, "boot_id", "%s", g_boot_id);
    plat_report_kv(g_ctx->rep, "schema_version", "%d", HB_SCHEMA_VERSION);
    plat_report_kv(g_ctx->rep, "press_generator", "%s", HB_PRESS_GEN_VERSION);
    plat_report_kv_int(g_ctx->rep, "press_chunk", HB_PRESS_CHUNK);
    plat_report_kv(g_ctx->rep, "gate_encoding", "%s", "1=pass 0=fail");

    if (g_ctx->dry_run) {
        plat_report_say(g_ctx->rep,
            "dry run: phases=%s paths=%s rels=%s rates=%s reps=%d "
            "cha_x=%d cha_y=%d halves=%d/%d construct=%s pairs=%d shard=%d "
            "delay_ms=%.2f\n",
            g_phase, g_paths, g_rels, g_rates, g_reps, g_cha_x, g_cha_y,
            g_probe_half, g_press_half, g_construct, g_pairs, g_shard_lines,
            g_probe_delay_ms);
        rc = 0;
        goto out;
    }

    hb_cons_t cons = strcmp(g_construct, "evict") == 0 ? HB_CONS_EVICT
                                                       : HB_CONS_FLUSH;
    g_home_pkg = plat_cpu_pkg(g_home_cpu);
    g_req_pkg  = plat_cpu_pkg(g_req_cpu);
    if (g_home_pkg < 0 || g_req_pkg < 0 || g_home_pkg == g_req_pkg) {
        fprintf(stderr, "REFUSED: --home-cpu %d and --req-cpu %d must be on "
                "DIFFERENT packages (%d vs %d) -- the allocating request has to "
                "cross a socket or nothing is ever forwarded and no HitMe entry "
                "is ever made.\n", g_home_cpu, g_req_cpu, g_home_pkg, g_req_pkg);
        goto out;
    }
    {
        int nn = numa_node_of_cpu(g_home_cpu);
        if (nn != g_node)
            plat_report_say(g_ctx->rep,
                "  note: --home-cpu %d is on node %d while --node is %d\n",
                g_home_cpu, nn, g_node);
    }

    /* Prefetchers OFF on every core this run drives, restored on exit and on
     * SIGINT/SIGTERM by exp_init's handler. A leaked 0x2f is invisible and
     * self-perpetuating on a shared machine. */
    plat_cpu_prefetch_read(g_home_cpu);
    plat_cpu_prefetch_off(g_home_cpu);
    plat_cpu_prefetch_off(g_req_cpu);
    for (int i = 0; i < g_pairs; i++) {
        plat_cpu_prefetch_off(g_press_cpu_s0 + i);
        plat_cpu_prefetch_off(g_press_cpu_s1 + i);
    }
    plat_report_kv_int(g_ctx->rep, "msr_1a4_before_run",
                       plat_cpu_prefetch_saved_at(0));

    /* Hold the two cores whose timing matters at their max ratio. The uncore
     * is pinned separately (plat_cha_uncore_pin) because CHA/mesh/iMC DVFS
     * modulates every figure whose unit is an uncore cycle. exp_init has
     * already wired the restore onto atexit and SIGINT/SIGTERM. */
    plat_cpu_freq_pin(g_home_cpu);
    plat_cpu_freq_pin(g_req_cpu);

    if (plat_buf_alloc(&g_buf, GIB, g_node, PLAT_PAGE_1G) != 0) {
        fprintf(stderr, "REFUSED: could not allocate a 1 GiB hugepage on node "
                "%d. One 1 GiB page pins PA[63:30], which is what makes the "
                "slice map valid and what removes the TLB walk from every "
                "timed load.\n", g_node);
        goto out;
    }
    if (g_buf.nchunks != 1) {
        fprintf(stderr, "REFUSED: the 1 GiB buffer came back in %zu chunks\n",
                g_buf.nchunks);
        goto out;
    }

    g_cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!g_cha) { fprintf(stderr, "REFUSED: plat_cha_open failed\n"); goto out; }
    plat_cha_uncore_pin(g_cha, 0x17);

    if (map_setup() != 0) goto out;
    if (pools_setup() != 0) goto out;

    g_nbin   = (int)(g_window_ms / g_bin_ms) + 8;
    g_bank_v = calloc((size_t)g_probe_n, sizeof *g_bank_v);
    g_bank_p = calloc((size_t)g_probe_n, sizeof *g_bank_p);
    g_bank_ticks = calloc((size_t)g_probe_n, sizeof *g_bank_ticks);
    g_bank_at    = calloc((size_t)g_probe_n, sizeof *g_bank_at);
    g_bank_ns    = calloc((size_t)g_probe_n, sizeof *g_bank_ns);
    g_bin_hit    = calloc((size_t)g_nbin, sizeof *g_bin_hit);
    g_calib_ticks= calloc((size_t)g_probe_n, sizeof *g_calib_ticks);
    g_calib_at   = calloc((size_t)g_probe_n, sizeof *g_calib_at);
    if (!g_bank_v || !g_bank_p || !g_bank_ticks || !g_bank_at || !g_bank_ns ||
        !g_bin_hit || !g_calib_ticks || !g_calib_at) {
        fprintf(stderr, "REFUSED: out of memory\n"); goto out; }
    if (g_probe_n > 4096) {
        fprintf(stderr, "REFUSED: --probe-n above 4096 does not fit the window "
                "record\n");
        goto out;
    }

    /* the device, only if some path needs it */
    if (has_tok(g_paths, "InterCD")) {
        const char *bdf = g_bdf ? g_bdf : PLAT_DEFAULT_BDF;
        if (tgen_open(&g_tg, bdf) != 0) {
            fprintf(stderr, "REFUSED: tgen_open(%s) failed -- is the BAR armed "
                    "(setpci -s %s COMMAND=0x006)?\n", bdf, bdf);
            goto out;
        }
        g_have_tg = 1;
        uint64_t ts = 0;
        if (avmm_mem_read64(&g_tg.mem, TIMESTAMP_OFFSET, &ts) == 0)
            plat_report_kv(g_ctx->rep, "bitstream_timestamp", "0x%016" PRIx64, ts);
        tgen_set_mode(&g_tg, 0);
        tgen_walk_disarm(&g_tg);
        plat_report_kv(g_ctx->rep, "device_bdf", "%s", bdf);
        plat_report_kv(g_ctx->rep, "device_hint", "%s", "rd_nc (RdCurr, non-allocating)");
    }

    /* the far-socket actor: builder + InterC probe, one pinned thread */
    hb_actor_cfg_t ac = {
        .home_cpu = g_home_cpu, .req_cpu = g_req_cpu,
        .req_node = numa_node_of_cpu(g_req_cpu),
        .chunk = g_chunk, .evict_mb = g_evict_mb, .cons = cons
    };
    g_actor = hb_actor_open(&ac);
    if (!g_actor) goto out;
    plat_report_kv(g_ctx->rep, "construct", "%s", hb_cons_name(cons));
    plat_report_kv_int(g_ctx->rep, "construct_chunk", g_chunk);
    plat_report_kv_int(g_ctx->rep, "evict_bytes",
                       (long long)hb_actor_evict_bytes(g_actor));

    /* the pressure pool at the formal topology */
    {
        hb_press_cfg_t pc;
        memset(&pc, 0, sizeof pc);
        pc.npairs = g_pairs;
        for (int i = 0; i < g_pairs; i++) {
            pc.cpu_s0[i] = g_press_cpu_s0 + i;
            pc.cpu_s1[i] = g_press_cpu_s1 + i;
        }
        pc.shard_virt  = g_press_same.virt;
        pc.shard_phys  = g_press_same.phys;
        pc.shard_lines = (size_t)g_shard_lines;
        pc.seed        = (uint64_t)g_seed;
        pc.topology_id = HB_PRESS_GEN_VERSION;
        g_press = hb_press_start(&pc);
        if (!g_press) goto out;
        char why[128];
        if (!hb_press_contract_ok(g_press, why, sizeof why)) {
            fprintf(stderr, "REFUSED: no-sync contract broken: %s\n", why);
            goto out;
        }
    }

    if (g_ctx->out_dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/result.csv", g_ctx->out_dir);
        g_csv = fopen(path, "w");
        if (!g_csv) {
            fprintf(stderr, "REFUSED: cannot write %s: %s\n", path, strerror(errno));
            goto out;
        }
    } else {
        g_csv = stdout;
    }
    hb_csv_header(g_csv);

    /* raw/windows.csv -- one row per (cell, WINDOW). result.csv's schema is
     * frozen at one row per probe sample of the LOADED window, which is the
     * right shape for the curve but leaves the solo windows' own counters
     * with nowhere to live. They are not decoration: on the same arm the
     * loaded window's cha_hit is probe PLUS pressure and cannot be read as a
     * purity figure at all, so the SOLO windows are where the probe's purity
     * is actually visible, and a reader who cannot see them has to take the
     * gate's word for it. This file is that evidence. */
    g_wcsv = plat_report_raw(g_ctx->rep, "windows.csv");
    if (g_wcsv)
        fprintf(g_wcsv, "cell_id,window,pass_id,probe_path,cha_rel,rate_tok,rep,"
                "probe_ops,burst_ns,idle_ns,elapsed_ns,"
                "x_lookup_net,x_hit_net,x_dir_net,x_clk_net,"
                "x_lookup_work,x_hit_work,x_dir_work,"
                "x_lookup_idle,x_hit_idle,x_dir_idle,"
                "press_hit_raw,press_lookup_raw,press_dir_raw,leak_hit_mops,"
                "att_mops,s0_writes,s1_writes,zero_bin_frac,hit_cv,nbin,"
                "age_p50_ns,age_p99_ns,lat_med_ns,local_frac,aperf,mperf\n");

    if (plat_cha_program(g_cha, PASS_EVT[HB_PASS_H], PLAT_CHA_SLOTS) < 0) {
        fprintf(stderr, "REFUSED: plat_cha_program(pass H) failed\n");
        goto out;
    }
    plat_cha_shutter(g_cha, 0);

    int bad = 0;
    if (has_tok(g_phase, "0")) bad |= (phase0() != 0);
    if (has_tok(g_phase, "1")) {
        /* Phase 1 rebuilds the pool per rung; put it back afterwards. */
        if (phase1() != 0) { bad = 1; goto after; }
        hb_press_stop(g_press);
        hb_press_cfg_t pc;
        memset(&pc, 0, sizeof pc);
        pc.npairs = g_pairs;
        for (int i = 0; i < g_pairs; i++) {
            pc.cpu_s0[i] = g_press_cpu_s0 + i;
            pc.cpu_s1[i] = g_press_cpu_s1 + i;
        }
        pc.shard_virt = g_press_same.virt; pc.shard_phys = g_press_same.phys;
        pc.shard_lines = (size_t)g_shard_lines; pc.seed = (uint64_t)g_seed;
        pc.topology_id = HB_PRESS_GEN_VERSION;
        g_press = hb_press_start(&pc);
        if (!g_press) { bad = 1; goto after; }
    }
    if (has_tok(g_phase, "2")) bad |= (phase2() != 0);

after:
    plat_cha_shutter(g_cha, 1);
    if (g_csv && g_csv != stdout) fclose(g_csv);
    g_csv = NULL;
    /* Do NOT fclose it: plat_report_raw() handed out a stream the report
     * object still owns and plat_report_close() closes. Flushing is the whole
     * of this caller's duty. */
    if (g_wcsv) { fflush(g_wcsv); g_wcsv = NULL; }
    {
        char why[256];
        hb_gates_failed_str(~g_run_gates_failed, HB_G_ALL_MASK, why, sizeof why);
        plat_report_kv(g_ctx->rep, "run_gates_failed", "%s",
                       g_run_gates_failed ? why : "-");
    }
    plat_report_kv_int(g_ctx->rep, "cells", g_cell_seq);
    plat_report_kv(g_ctx->rep, "label", "%s", g_label ? g_label : "");
    rc = bad ? 2 : 0;

out:
    cleanup();
    if (exp_finish(g_ctx) != 0 && rc == 0) rc = 1;
    return rc;
}
