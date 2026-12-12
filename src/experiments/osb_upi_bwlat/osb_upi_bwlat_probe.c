/**
 * File: src/experiments/osb_upi_bwlat/osb_upi_bwlat_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   UPI DIRECTIONAL PRESSURE x OSB PROBABILITY. Fix an S1-homed host-DRAM
 *   line whose only copy is Modified on S0, then time an S1-local read of it.
 *   With UPI idle this machine broadcasts the snoop opportunistically (OSB)
 *   ahead of the in-memory directory read, so the directory is off the
 *   critical path. This probe asks whether loading UPI -- in a CHOSEN
 *   physical data direction -- makes that broadcast back off, and whether the
 *   directory then becomes visible in the latency.
 *
 *   Design spec: doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md (the methodology
 *   authority; no measured number may be quoted from it). Execution sheet:
 *   the -plan.zh.md beside it. Results:
 *   doc/closed_issues/osb_upi_bwlat/README.md.
 *
 *   THE THREE-PART VERDICT, and why no one of them is enough alone:
 *
 *       p_osb falls          the broadcast really did back off
 *       AND p_snoop ~ 1      the snoop was DELAYED, not cancelled -- i.e.
 *                            this is the same transaction, differently
 *                            scheduled, and not a different one
 *       AND exposed_gdir_ns  the extra time lands on the GDir arm and NOT on
 *           rises            the matched HitMe arm, so it is the directory
 *                            and not the link queueing both arms share
 *
 *   UPI pressure queues the snoop request and the data response too. A bare
 *   latency slope under load is therefore expected under EVERY hypothesis and
 *   proves nothing; the HitMe control is what subtracts it (ds §6, H5).
 *
 *   THE PRESSURE IS A PEER-MEMORY COLD READ (ds section 3.2, rewritten
 *   2026-08-29). `fwd` = S1 readers cold-load S0-homed memory; `rev` = S0
 *   readers cold-load S1-homed memory. The names are the REQUEST direction;
 *   the 64 B response travels the other way, and ou_pmon.h keeps the two
 *   socket mappings apart. The clean-E cache-to-cache forward this probe used
 *   to drive is a RETIRED traffic class and its v1 result.csv rows may not be
 *   merged, paired or plotted with these.
 *
 *   AND IT COSTS SOMETHING, WRITTEN DOWN RATHER THAN HIDDEN: a peer-memory
 *   read loads the TARGET socket's memory controller, and for `rev` that is
 *   S1 -- whose DRAM holds the probe's directory. The HitMe control does NOT
 *   rescue that: the HitMe arm never reads the directory, so a busy S1 iMC
 *   makes only the GDir arm pay and `exposed_gdir_ns` rises with no OSB
 *   involved. `p_osb` is the only discriminator, because pure iMC queueing
 *   does not move an OSB counter. exposed_gdir up + p_osb FLAT must be
 *   written as queueing, never as backoff (ds section 3.2, section 6 H5').
 *
 *   HOST-ONLY. No FPGA, no BAR, no traffic generator, no BIOS or CSR write.
 *   The device on this rig is irrelevant to this measurement and is not
 *   touched -- including no `setpci`.
 *
 *   THE PHASES (--phase):
 *     0  the go/no-go oracle, pressure parked or unpaced. Do the two
 *        constructions actually differ (HitMe hit vs directory read)? Does
 *        pressure alone stay out of OSB.LOCAL_READ? Are all six UPI boxes
 *        alive, and does the frozen gap really count nothing?
 *     1  calibration: the per-direction unpaced ceiling and the pool/window
 *        sizes that keep it cache-resident. Freezes the rate ladder inputs.
 *     2  the formal matrix: regime x direction x rate x pass x rep, each cell
 *        as solo / pressure-only / loaded / pressure-only / solo.
 *
 *   Usage (the ds's Phase 0 smoke):
 *     sudo flock -n /tmp/cxl_hw.lock ./bin/osb_upi_bwlat_probe --phase 0 \
 *       --map-in log/addr_map/<...>/addr_map.txt --cha-x 15 \
 *       --dirs off,fwd,rev,bidir --rates parked,unpaced --passes O,Q,C \
 *       --reps 2 --out-dir log/osb_upi_bwlat/<ts>_p0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <inttypes.h>
#include <math.h>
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

#include "ou_plan.h"
#include "ou_pmon.h"
#include "ou_press.h"
#include "ou_probe.h"

#define REFUSE(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)

#define GIB           (1024ULL * 1024 * 1024)
#define MIB           (1024ULL * 1024)
#define LINE          64ULL
#define MSR_IA32_MPERF 0xE7u
#define MSR_IA32_APERF 0xE8u

/* ---- CLI ---------------------------------------------------------------- */

static const char *g_map_in     = NULL;
static int    g_node_s1         = 1;      /* the probe / rev-pool home node */
static int    g_cha_x           = 15;
static int    g_cha_z           = 31;     /* the control arena's CHA        */
static const char *g_set_bits   = "6:16";

static const char *g_regimes    = "gdir,hitme";
static const char *g_dirs       = "off,fwd,rev,bidir";
static const char *g_rates      = "parked,unpaced";
static const char *g_passes     = "O";
static int    g_reps            = 1;
static const char *g_phase      = "0";

static int    g_cpu_pre         = 34;
static const char *g_cpu_holders= "2,3,4,5";
static int    g_cpu_req         = 36;
static int    g_cpu_ctrl        = 30;

/* THE READER LISTS, AND WHY THERE ARE SIXTEEN OF THEM PER DIRECTION.
 *
 * Each socket has 32 physical cores. The retired clean-E campaign gave one
 * direction 8 consumer cores, and that -- not the traffic class -- is why it
 * could not load the link: 16 readers cold-reading the peer socket reach
 * 87-92 GiB/s, 8 reach about half. The reader COUNT is a Phase 1 axis (ds
 * section 4), not a constant, which is why OU_PRESS_MAX_CORES is 32.
 *
 * The defaults dodge every other role: `fwd` avoids cpu 32 (package 1's first
 * cpu), 34 (pre-store) and 36 (the timed read); `rev` avoids cpu 0 (package
 * 0's first cpu), 2-5 (the probe holders) and 30 (the controller). topo_ok()
 * re-checks all of it, including HT siblings, and hard-fails rather than
 * rebinding. */
static const char *g_fwd_readers = "40,41,42,43,44,45,46,47,52,53,54,55,56,57,58,59";
static const char *g_rev_readers = "6,7,8,9,10,11,12,13,18,19,20,21,22,23,24,25";

/* 65536 lines = 4 MiB per reader, ~64 MiB per direction.
 *
 * NOT 24576, and the arithmetic is the point: at ~90 GiB/s over 16 readers a
 * reader retires about 91 M lines/s, so a 360 us counted slice needs ~33 k
 * lines from it BEFORE the warm-up prefix. A 24576-line shard runs out
 * mid-slice, sets `exhausted`, and G_DATA throws the whole cell away -- which
 * is exactly how the previous campaign lost 27 of 28 `rev unpaced` and
 * `bidir unpaced` cells. There is no upper bound from cache footprint any
 * more: the cold read holds nothing. */
static long long g_press_per_reader = 65536;
static long long g_probe_lines      = 256;
static long long g_micro_windows    = 40;
static double    g_micro_window_us  = 400.0;
static long long g_warmup_ops       = 256;
static double    g_probe_gap_ns     = 0.0;

static double g_ceil_fwd_mops   = 0.0;    /* frozen by Phase 1              */
static double g_ceil_rev_mops   = 0.0;

static long long g_seed         = 20260828;
static long long g_hammer_k     = 4000;
static int    g_cha_check       = 16;
static const char *g_label      = "";
static int    g_strict          = 0;

/* gate thresholds; every one of them is a Phase-1 output, not a constant of
 * nature. The defaults are starting points and are recorded in the manifest. */
static double g_gate_gdir_hit   = 0.25;
static double g_gate_gdir_dir_lo= 0.60;
static double g_gate_gdir_dir_hi= 1.60;
static double g_gate_hitme_hit  = 0.60;
static double g_gate_hitme_dir  = 0.50;
static double g_gate_snoop_lo   = 0.50;
static double g_gate_snoop_hi   = 1.80;
static double g_gate_osb_iso    = 0.25;
/* G_PRESS_MEMORY is a BAND on the target socket's read CAS per pressure op,
 * and it is a FLOOR-plus-ceiling because the witness changed sign with the
 * traffic class: the retired clean-E pool had to prove it did NOT touch
 * memory (CAS <= 0.35/op); a cold read has to prove it DID. One 64 B line is
 * one CAS, so the ideal is 1.0; the Phase 0 band is deliberately wide and
 * Phase 1 freezes it from admitted runs. */
static double g_gate_press_imc_lo = 0.50;
static double g_gate_press_imc_hi = 3.00;
static double g_gate_dir_leak   = 0.50;
static double g_gate_rate_tol   = 0.20;
static double g_gate_freq       = 1.05;
static double g_gate_hot_hi     = 60.0;
static double g_gate_pass_tol   = 0.15;
static double g_noise_frac      = 0.30;
static double g_noise_per_op    = 0.20;
static double g_mode_sep_k      = 3.0;
static double g_mode_min_frac   = 0.05;

static const plat_opt_t OPTS[] = {
  { "map-in",        PLAT_OPT_STR, &g_map_in,       "reference addr_map.txt (the measured PA->CHA low XOR table)" },
  { "node",          PLAT_OPT_INT, &g_node_s1,      "HOME node for the probe pool, the control line and the rev pressure pool (1 = S1). The fwd pool is always node 0 -- the two directions are defined by which memory they read" },
  { "cha-x",         PLAT_OPT_INT, &g_cha_x,        "the probe line's S1 home CHA" },
  { "cha-z",         PLAT_OPT_INT, &g_cha_z,        "the control-arena CHA: the cross-socket handshake line lives here, outside both X and the pressure set" },
  { "set-bits",      PLAT_OPT_STR, &g_set_bits,     "verified set-index range lo:hi" },
  { "regimes",       PLAT_OPT_STR, &g_regimes,      "gdir,hitme" },
  { "dirs",          PLAT_OPT_STR, &g_dirs,         "off,fwd,rev,bidir -- the DOMINANT DATA DIRECTION of the pressure" },
  { "rates",         PLAT_OPT_STR, &g_rates,        "rate rungs: parked,0.10,...,unpaced" },
  { "passes",        PLAT_OPT_STR, &g_passes,       "counter passes: O,Q,C (C is calibration only)" },
  { "reps",          PLAT_OPT_INT, &g_reps,         "repetitions; rep is the OUTERMOST loop" },
  { "phase",         PLAT_OPT_STR, &g_phase,        "0 oracle / 1 calibration / 2 formal" },
  { "prestore-cpu",  PLAT_OPT_INT, &g_cpu_pre,      "S1 cpu that flushes and (hitme only) pre-stores" },
  { "probe-holder-cpus", PLAT_OPT_STR, &g_cpu_holders, "S0 cpus that hold the victim Modified" },
  { "probe-cpu",     PLAT_OPT_INT, &g_cpu_req,      "S1 cpu that issues the TIMED read" },
  { "ctrl-cpu",      PLAT_OPT_INT, &g_cpu_ctrl,     "controller cpu. On S0 on purpose: a CHA counter pread issued from socket 1 runs a full VFS path on the measured socket" },
  { "fwd-reader-cpus",   PLAT_OPT_STR, &g_fwd_readers, "S1 cpus that COLD-READ the node-0 fwd pool. Request S1 -> S0, returned data S0 -> S1. Default 16 cores: 8 could not load the link, and that -- not the traffic class -- was the previous campaign's ceiling" },
  { "rev-reader-cpus",   PLAT_OPT_STR, &g_rev_readers, "S0 cpus that COLD-READ the node-1 rev pool. Request S0 -> S1, returned data S1 -> S0" },
  { "press-lines-per-reader", PLAT_OPT_U64, &g_press_per_reader, "pressure lines per READER core. Only one requirement: big enough that the counted slice never reaches the end of a shard (`exhausted` fails G_DATA and voids the cell). There is no cache-footprint ceiling any more -- a cold read holds nothing" },
  { "probe-lines",   PLAT_OPT_U64, &g_probe_lines,  "victim lines cycled by the probe" },
  { "micro-windows", PLAT_OPT_U64, &g_micro_windows,"counted slices per window" },
  { "micro-window-us", PLAT_OPT_DBL, &g_micro_window_us, "counted length of one slice" },
  { "warmup-ops",    PLAT_OPT_U64, &g_warmup_ops,   "per-READER ops consumed FROZEN before each counted slice. The counted slice starts PAST them: a warm-up line re-read while counting is a local cache hit that makes no link traffic" },
  { "probe-gap-ns",  PLAT_OPT_DBL, &g_probe_gap_ns, "spin before each probe sample" },
  { "ceiling-fwd-mops", PLAT_OPT_DBL, &g_ceil_fwd_mops, "Phase-1 frozen fwd unpaced ceiling, Mops/s; the fractional rungs scale it" },
  { "ceiling-rev-mops", PLAT_OPT_DBL, &g_ceil_rev_mops, "Phase-1 frozen rev unpaced ceiling, Mops/s" },
  { "seed",          PLAT_OPT_U64, &g_seed,         "run seed; the cell order is reproducible from it" },
  { "hammer-k",      PLAT_OPT_U64, &g_hammer_k,     "PA->CHA hammer iterations" },
  { "cha-check",     PLAT_OPT_INT, &g_cha_check,    "map cross-check samples" },
  { "gate-gdir-hit", PLAT_OPT_DBL, &g_gate_gdir_hit,"G_GDIR: max HITME_HIT per probe op" },
  { "gate-gdir-dir-lo", PLAT_OPT_DBL, &g_gate_gdir_dir_lo, "G_GDIR: min DIR_LOOKUP.SNP per probe op" },
  { "gate-gdir-dir-hi", PLAT_OPT_DBL, &g_gate_gdir_dir_hi, "G_GDIR: max DIR_LOOKUP.SNP per probe op" },
  { "gate-hitme-hit",PLAT_OPT_DBL, &g_gate_hitme_hit, "G_HITME: min HITME_HIT per probe op" },
  { "gate-hitme-dir",PLAT_OPT_DBL, &g_gate_hitme_dir, "G_HITME: max DIR_LOOKUP.SNP per probe op" },
  { "gate-snoop-lo", PLAT_OPT_DBL, &g_gate_snoop_lo,"G_SNOOP: min SNOOPS_SENT.LOCAL per probe op" },
  { "gate-snoop-hi", PLAT_OPT_DBL, &g_gate_snoop_hi,"G_SNOOP: max SNOOPS_SENT.LOCAL per probe op" },
  { "gate-osb-iso",  PLAT_OPT_DBL, &g_gate_osb_iso, "G_OSB_ISOLATION: max pressure-only OSB.LOCAL_READ rate as a FRACTION of the loaded window's. A ratio, not an absolute: the ambient floor moves between runs, a 4x collapse does not" },
  { "gate-press-imc-rd-lo", PLAT_OPT_DBL, &g_gate_press_imc_lo, "G_PRESS_MEMORY: MIN iMC read CAS per pressure op at the TARGET socket (fwd -> S0, rev -> S1), with that direction's OWN completed ops as the denominator. The cold read's witness is that it REACHED memory, so this is a floor, not a ceiling" },
  { "gate-press-imc-rd-hi", PLAT_OPT_DBL, &g_gate_press_imc_hi, "G_PRESS_MEMORY: MAX iMC read CAS per pressure op at the target socket. Well above 1.0 catches a pool that is being re-read or prefetched into a multi-CAS pattern" },
  { "gate-dir-leak", PLAT_OPT_DBL, &g_gate_dir_leak,"G_PRESS_DIR: max opposite-direction ALL_DATA rate as a fraction of the intended one" },
  { "gate-rate-tol", PLAT_OPT_DBL, &g_gate_rate_tol,"G_RATE_MATCH: loaded vs pressure-only tolerance" },
  { "gate-freq",     PLAT_OPT_DBL, &g_gate_freq,    "G_FREQ: minimum APERF/MPERF on the probe requester" },
  { "gate-hot-hi",   PLAT_OPT_DBL, &g_gate_hot_hi,  "G_FREQ: max in-situ L1-hot floor, ns. A raised floor means the core downclocked" },
  { "gate-pass-tol", PLAT_OPT_DBL, &g_gate_pass_tol,"G_PASS_MATCH: tolerance on the cross-pass ACHIEVED PRESSURE RATE. Not on p_osb: that carries the measured CHA's per-cell ambient, and comparing single windows on it rejected 45 of 126 Phase-0 cells whose medians agreed within a few per cent" },
  { "noise-frac",    PLAT_OPT_DBL, &g_noise_frac,   "how far below zero a net RATE may go, as a fraction of the loaded value; a diagnostic only" },
  { "noise-per-op",  PLAT_OPT_DBL, &g_noise_per_op, "G_DATA: how far below zero a PER-OP net counter may go. An absolute floor, because a counter that is legitimately ~0 in the loaded window (the HitMe arm's directory lookup) has no relative band to survive" },
  { "mode-sep-k",    PLAT_OPT_DBL, &g_mode_sep_k,   "bimodal detector: minimum separation in pooled sd" },
  { "mode-min-frac", PLAT_OPT_DBL, &g_mode_min_frac,"bimodal detector: minimum minority share" },
  { "label",         PLAT_OPT_STR, &g_label,        "free-text run label for the manifest" },
  { "strict",        PLAT_OPT_FLAG,&g_strict,       "exit nonzero when any admitted-gate fails" },
  { NULL, 0, NULL, NULL }
};

static const plat_pre_cfg_t PRE = {
    .need_root = 1, .need_msr = 1, .need_bar = 0, .bdf = NULL,
    .unfreeze_pmon = 1
};

/* ---- run state ---------------------------------------------------------- */

static exp_ctx_t      *g_ctx;
static ou_pmon_t      *g_pm;
static ou_press_t     *g_ps;
static ou_probe_t     *g_pr;
static plat_buf_t      g_buf1, g_buf0;

/* TWO MAPS, TWO INDEPENDENT CALIBRATIONS, AND THEY ANSWER DIFFERENT QUESTIONS.
 *
 *   g_map   the node-1 (S1) 1 GiB window. base_cha is hammered from the
 *           controller and read on socket 1, so plat_addr_cha_of() returns the
 *           line's HOME CHA. The probe pool (== X), the control line (== Z)
 *           and the `rev` pool (not X, not Z) are all sieved with it.
 *
 *   g_map0  the node-0 1 GiB window, base_cha hammered FROM AN S1 CORE and
 *           read on socket 1. Those lines are homed on S0, so no S1 CHA is
 *           their home -- what lights up is the REQUESTER-SIDE PROXY CHA, the
 *           S1 box that receives the reader's request and forwards it across
 *           the link. That is the thing the `fwd` pool has to be sieved on.
 *
 * THE TWO base_cha VALUES ARE DIFFERENT AND MUST NOT BE SHARED. They belong
 * to different 1 GiB windows; only the low XOR table over PA[29:6] is common,
 * and that is exactly the part this repo has verified is window-independent.
 * Both go in the manifest.
 *
 * WHY THE fwd SIEVE IS LOAD-BEARING AND NOT BELT-AND-BRACES. "node 0 and node
 * 1 are physically disjoint" does not help: the collision is in the HASH, not
 * the address. One line in 32 of the node-0 pool proxies through CHA X, and
 * a 16-reader cold stream puts on the order of a hundred million requests per
 * second into it -- against the probe's own half-million. The probe's timed
 * read queues in that CHA, and `exposed_gdir_ns` is this experiment's
 * headline. Worse, the pollution is DIRECTIONAL: unsieved it hits `fwd` and
 * not `rev`, so "fwd is slower" would be true by construction -- and H1 is
 * precisely "fwd is the sensitive direction". */
static plat_addr_map_t g_map, g_map0;

static void   **g_probe_pool, **g_fwd_pool, **g_rev_pool;
static size_t   g_probe_n, g_fwd_n, g_rev_n;
static void    *g_ctl_line;
static uint64_t g_ctl_phys;
static int      g_ctl_cha = -1;

static int g_hold_cpu[OU_PROBE_MAX_HOLDERS], g_nhold;
static int g_fwdr[OU_PRESS_MAX_CORES], g_nfwdr;
static int g_revr[OU_PRESS_MAX_CORES], g_nrevr;

/* The role lists, ';'-joined for the CSV. File scope because main() parses
 * them and every row carries them: a run whose result.csv does not say which
 * cores held the victim cannot be compared with one that placed them
 * differently. */
static char g_hold_j[128];
static char g_fwdr_j[256], g_revr_j[256];
/* The two pool sieves, as the CSV describes them. Two strings because the two
 * pools are judged on DIFFERENT SIDES -- `rev` on the home CHA, `fwd` on the
 * requester-side proxy CHA -- and one shared field would have to lie about
 * one of them. */
static char g_fwd_chas_j[64], g_rev_chas_j[64];

static ou_ladder_t g_ladder;
static ou_matrix_t g_matrix;
static FILE       *g_csv;
static FILE       *g_wcsv;
static FILE       *g_ucsv;
static char        g_run_id[40], g_ts[32];
static int         g_freq_fd = -1;
static int         g_fails;

/* The cross-pass anchor table: OSB.LOCAL_READ per probe op, keyed by
 * (rep, dir, rate, regime, pass). G_PASS_MATCH compares O against Q. */
static double g_anchor[OU_PASS_N][OU_DIR_N][OU_MAX_RATES][OU_REG_N];

/* delta_latency_ns of the GDir arm of each (pass, dir, rate), so the HitMe
 * arm -- which the matrix guarantees runs IMMEDIATELY after it -- can print
 * the headline `exposed_gdir_ns` on the spot. The Python reducer recomputes
 * it from result.csv and is authoritative; this is the operator's live view,
 * which is what tells a long campaign whether it is still worth running. */
static double g_delta_gdir[OU_PASS_N][OU_DIR_N][OU_MAX_RATES];

/* ---- small helpers ------------------------------------------------------ */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void spin_ns(uint64_t ns)
{
    uint64_t t0 = host_tsc_begin();
    while (host_tsc_to_ns(host_tsc_end(t0)) < ns) _mm_pause();
}

static int parse_cpus(const char *s, int *out, int max, char *joined, size_t nj)
{
    char buf[256];
    if (!s || strlen(s) >= sizeof buf) return -1;
    snprintf(buf, sizeof buf, "%s", s);
    int n = 0;
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        if (n >= max) return -1;
        char *end = NULL;
        long v = strtol(t, &end, 10);
        if (!end || *end || v < 0) return -1;
        out[n++] = (int)v;
    }
    if (joined && nj) {
        /* Written with ';' because a CSV field may not carry a comma. */
        size_t u = 0;
        joined[0] = '\0';
        for (int i = 0; i < n && u + 8 < nj; i++)
            u += (size_t)snprintf(joined + u, nj - u, "%s%d", i ? ";" : "", out[i]);
    }
    return n ? n : -1;
}

static int parse_enum_list(const char *s, int (*of)(const char *),
                           int *out, int max)
{
    char buf[128];
    if (!s || strlen(s) >= sizeof buf) return -1;
    snprintf(buf, sizeof buf, "%s", s);
    int n = 0;
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        int v = of(t);
        if (v < 0 || n >= max) return -1;
        out[n++] = v;
    }
    return n ? n : -1;
}

static double aperf_mperf(void)
{
    if (g_freq_fd < 0) return -1.0;
    uint64_t a0 = 0, m0 = 0, a1 = 0, m1 = 0;
    if (pread(g_freq_fd, &a0, 8, MSR_IA32_APERF) != 8) return -1.0;
    if (pread(g_freq_fd, &m0, 8, MSR_IA32_MPERF) != 8) return -1.0;
    spin_ns(200000);
    if (pread(g_freq_fd, &a1, 8, MSR_IA32_APERF) != 8) return -1.0;
    if (pread(g_freq_fd, &m1, 8, MSR_IA32_MPERF) != 8) return -1.0;
    if (m1 <= m0) return -1.0;
    return (double)(a1 - a0) / (double)(m1 - m0);
}

/* ---- topology gate (G_TOPO) --------------------------------------------- */

static int topo_ok(char *why, size_t n)
{
    /* 3 + 8 holders + two 32-core reader lists, with room to spare. The old
     * 64 was sized for 8-core pressure lists and would overflow at the
     * defaults. */
    int all[96], na = 0;
    all[na++] = g_cpu_pre;
    all[na++] = g_cpu_req;
    all[na++] = g_cpu_ctrl;
    for (int i = 0; i < g_nhold; i++) all[na++] = g_hold_cpu[i];
    for (int i = 0; i < g_nfwdr; i++) all[na++] = g_fwdr[i];
    for (int i = 0; i < g_nrevr; i++) all[na++] = g_revr[i];

    /* NO ROLE ON A PACKAGE'S FIRST CPU. plat_cha_open() addresses each
     * package's CHA MSRs through /dev/cpu/<first>/msr, and a pread on that
     * file IPIs that core -- so a measured role living there is interrupted
     * by every counter read the controller makes. */
    for (int pkg = 0; pkg < 2; pkg++) {
        int first = plat_cpu_first_of_pkg(pkg);
        if (first < 0) continue;
        for (int i = 0; i < na; i++)
            if (all[i] == first) {
                snprintf(why, n, "cpu %d is package %d's first cpu; every CHA "
                         "counter read on that package IPIs it", first, pkg);
                return 0;
            }
    }

    /* DISTINCT PHYSICAL CORES. Two roles on one core's SMT siblings share an
     * L1 and an L2, so a pressure reader would be evicting the probe's
     * working set from a cache the probe is being timed against. */
    for (int i = 0; i < na; i++)
        for (int j = i + 1; j < na; j++) {
            if (all[i] == all[j]) {
                snprintf(why, n, "cpu %d is used by two roles", all[i]);
                return 0;
            }
            int ci = plat_cpu_core_id(all[i]), cj = plat_cpu_core_id(all[j]);
            if (ci >= 0 && ci == cj &&
                plat_cpu_pkg(all[i]) == plat_cpu_pkg(all[j])) {
                snprintf(why, n, "cpu %d and cpu %d are SMT siblings of one "
                         "physical core", all[i], all[j]);
                return 0;
            }
        }

    /* EACH ROLE ON ITS OWN SOCKET. The whole construction is defined by which
     * socket each step runs on; a mis-sited role measures a different corner
     * and nothing downstream can tell. */
    struct { int cpu; int want; const char *nm; } need[] = {
        { g_cpu_pre,  1, "prestore-cpu (must be on the home socket)" },
        { g_cpu_req,  1, "probe-cpu (the timed read is S1-LOCAL)" },
        { g_cpu_ctrl, 0, "ctrl-cpu (reads S1's counters FROM S0)" },
    };
    for (size_t i = 0; i < sizeof need / sizeof need[0]; i++)
        if (plat_cpu_pkg(need[i].cpu) != need[i].want) {
            snprintf(why, n, "%s: cpu %d is on package %d, want %d",
                     need[i].nm, need[i].cpu, plat_cpu_pkg(need[i].cpu),
                     need[i].want);
            return 0;
        }
    for (int i = 0; i < g_nhold; i++)
        if (plat_cpu_pkg(g_hold_cpu[i]) != 0) {
            snprintf(why, n, "probe holder cpu %d is not on socket 0",
                     g_hold_cpu[i]); return 0; }
    /* THE READERS' SOCKETS *ARE* THE DIRECTIONS. `fwd` is defined as "S1
     * readers cold-load S0 memory"; a fwd reader that landed on S0 would be
     * doing a socket-local read, which is not this experiment's traffic at
     * all and would produce a plausible-looking cell with no UPI in it. */
    for (int i = 0; i < g_nfwdr; i++)
        if (plat_cpu_pkg(g_fwdr[i]) != 1) {
            snprintf(why, n, "fwd reader cpu %d is on package %d, want 1 "
                     "(fwd = S1 readers cold-loading S0 memory)",
                     g_fwdr[i], plat_cpu_pkg(g_fwdr[i])); return 0; }
    for (int i = 0; i < g_nrevr; i++)
        if (plat_cpu_pkg(g_revr[i]) != 0) {
            snprintf(why, n, "rev reader cpu %d is on package %d, want 0 "
                     "(rev = S0 readers cold-loading S1 memory)",
                     g_revr[i], plat_cpu_pkg(g_revr[i])); return 0; }

    why[0] = '\0';
    return 1;
}

/* ---- the address map ---------------------------------------------------- */

static plat_cha_t *g_mapcha;

static const plat_cha_evt_t MAP_EVT[2] = {
    { "req_rd", CHA_EV_REQUESTS,    REQUESTS_PMON_UMASK_READS, 0 },
    { "tor_ia", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
};

static int map_setup(void)
{
    plat_addr_map_init(&g_map);
    if (!g_map_in) { REFUSE("REFUSED: --map-in is required\n"); return -1; }
    if (plat_addr_map_load(&g_map, g_map_in) != 0) {
        REFUSE("REFUSED: --map-in %s could not be read\n", g_map_in); return -1; }
    int lo = 6, hi = 16;
    if (g_set_bits && sscanf(g_set_bits, "%d:%d", &lo, &hi) != 2) {
        REFUSE("REFUSED: --set-bits wants lo:hi\n"); return -1; }
    g_map.set_lo = lo; g_map.set_hi = hi;

    /* base_cha IS A PROPERTY OF THIS RUN'S OWN 1 GiB WINDOW, not of the
     * artifact: the low XOR table is portable, the base slice is not. It is
     * re-measured here every time. */
    g_map.base_pa  = g_buf1.chunks[0].phys;
    g_map.base_cha = -1;

    g_mapcha = plat_cha_open(2);
    if (!g_mapcha) { REFUSE("REFUSED: plat_cha_open for the map pass\n"); return -1; }
    plat_cpu_pin_and_ramp(g_cpu_ctrl);
    if (plat_cha_program(g_mapcha, MAP_EVT, 2) < 0) {
        REFUSE("REFUSED: plat_cha_program (map pass)\n"); return -1; }

    for (uint64_t off = 0; off < g_buf1.bytes; off += 2 * MIB)
        *(volatile uint64_t *)((char *)g_buf1.base + off) = off;
    _mm_mfence();
    spin_ns(5000000ull);

    int64_t hit = 0, run = 0;
    for (int a = 0; a < 3 && g_map.base_cha < 0; a++)
        g_map.base_cha = plat_addr_cha_probe(g_mapcha, g_node_s1 ? 1 : 0, 0,
                                             (volatile uint64_t *)g_buf1.base,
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
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        uint64_t off = ((s >> 12) % (g_buf1.bytes / LINE)) * LINE;
        int pred = plat_addr_cha_of(&g_map, g_map.base_pa + off);
        int meas = plat_addr_cha_probe(g_mapcha, 1, 0,
                     (volatile uint64_t *)((char *)g_buf1.base + off),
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
    plat_cha_close(g_mapcha);
    g_mapcha = NULL;
    if (tot == 0 || agree < 0.99) {
        REFUSE("REFUSED: the PA->CHA map does not survive its own window "
               "(%d/%d agree)\n", ok, tot);
        return -1;
    }
    return 0;
}

/* ---- pools -------------------------------------------------------------- */

/* CALIBRATE THE node-0 WINDOW'S REQUESTER-SIDE CHA, on socket 1.
 *
 * This is the SECOND, INDEPENDENT hammer of the run. map_setup() measured the
 * node-1 window's base_cha from the controller and read it on socket 1, which
 * gives each node-1 line its HOME CHA. Here we pin to an S1 core and hammer a
 * node-0 address while still reading socket 1's CHAs. Those lines are homed on
 * S0, so nothing on S1 is their home -- the S1 box that lights up is the
 * REQUESTER-SIDE PROXY, the one that will receive every fwd reader's request
 * and forward it over the link. That is what the fwd pool must be sieved on,
 * and it cannot be derived from the node-1 calibration: different 1 GiB
 * window, different base slice.
 *
 * THE EVENT IS TOR_INSERTS.IA, NOT REQUESTS.READS. A proxy CHA is not the
 * home, so home-side accounting need not light up there at all; the ingress
 * TOR insert is what a requester-side box definitely counts, and it is the
 * same counter whose 84 M/s reading is the reason this sieve exists.
 *
 * Returns 0 with g_map0 filled, or -1. */
static int map0_setup(void)
{
    g_map0 = g_map;                        /* the low XOR table travels */
    g_map0.base_pa  = g_buf0.chunks[0].phys;
    g_map0.base_cha = -1;
    g_map0.node     = 0;

    plat_cha_t *h = plat_cha_open(2);
    if (!h) { REFUSE("REFUSED: plat_cha_open for the fwd map pass\n"); return -1; }
    /* PINNED TO AN S1 CORE. The requester side is a property of WHO ASKS, so
     * hammering this address from the controller (S0) would measure an S0
     * proxy CHA and sieve the pool against the wrong socket's hash. Use a fwd
     * reader's own core. */
    plat_cpu_pin_and_ramp(g_nfwdr > 0 ? g_fwdr[0] : g_cpu_pre);
    if (plat_cha_program(h, MAP_EVT, 2) < 0) {
        REFUSE("REFUSED: plat_cha_program (fwd map pass)\n");
        plat_cha_close(h); return -1;
    }

    for (uint64_t off = 0; off < g_buf0.bytes; off += 2 * MIB)
        *(volatile uint64_t *)((char *)g_buf0.base + off) = off;
    _mm_mfence();
    spin_ns(5000000ull);

    int64_t hit = 0, run = 0;
    for (int a = 0; a < 3 && g_map0.base_cha < 0; a++)
        g_map0.base_cha = plat_addr_cha_probe(h, 1, 1,
                                              (volatile uint64_t *)g_buf0.base,
                                              (int)g_hammer_k, &hit, &run);
    plat_cha_close(h);
    if (g_map0.base_cha < 0) {
        REFUSE("REFUSED: could not localize the node-0 window to a "
               "requester-side S1 CHA\n");
        return -1;
    }
    plat_report_kv_int(g_ctx->rep, "fwd_req_base_cha", g_map0.base_cha);
    plat_report_kv(g_ctx->rep, "fwd_req_base_pa", "0x%" PRIx64, g_map0.base_pa);
    plat_report_say(g_ctx->rep,
        "  fwd map (REQUESTER-SIDE, hammered on S1 cpu %d, read on socket 1): "
        "base_pa=0x%" PRIx64 " base_cha=%d (hit=%" PRId64 " runner=%" PRId64 ")\n",
        g_nfwdr > 0 ? g_fwdr[0] : g_cpu_pre, g_map0.base_pa, g_map0.base_cha,
        hit, run);
    /* The node-1 calibration is reported by map_setup(); saying both here
     * makes the "two independent hammers" property visible in one line of the
     * report instead of two pages apart. */
    plat_report_say(g_ctx->rep,
        "  two INDEPENDENT base_cha calibrations: node-1 home-side %d, "
        "node-0 requester-side %d. They are different windows; neither may be "
        "reused for the other.\n", g_map.base_cha, g_map0.base_cha);
    return 0;
}

/* A 32-bin CHA histogram, joined with ';' for the manifest. Returns @buf. */
static char *cha_hist_str(const int *hist, int nbin, char *buf, size_t n)
{
    size_t u = 0;
    buf[0] = '\0';
    for (int c = 0; c < nbin && u + 12 < n; c++)
        if (hist[c])
            u += (size_t)snprintf(buf + u, n - u, "%s%d:%d",
                                  u ? ";" : "", c, hist[c]);
    return buf;
}

/* THE THREE NODE-1 CLASSES AND THE ONE NODE-0 CLASS, and every one of them is
 * a home/proxy CHA predicate, so they are disjoint by construction:
 *
 *   probe  node 1, HOME CHA == X.                      the measurement
 *   ctl    node 1, HOME CHA == Z.                      the handshake line the
 *          probe's stations spin on across the socket boundary for the whole
 *          of every sample
 *   rev    node 1, HOME CHA not in {X, Z}.             S0 readers cold-load it
 *   fwd    node 0, REQUESTER-SIDE (S1) CHA not in {X, Z}.
 *                                                      S1 readers cold-load it
 *
 * The last two sieves are judged ON DIFFERENT SIDES, which is the single
 * easiest thing to get wrong here, so the dry run prints both.
 */
static int build_pools(void)
{
    /* EVERY LINE'S PA IS COMPUTED AS base + k*64, AND THAT IS ONLY TRUE OF ONE
     * PHYSICALLY CONTIGUOUS CHUNK. With two chunks the second one's addresses
     * would be predicted from the first one's base, so plat_addr_cha_of()
     * would return a confident, wrong CHA for most of the window -- and the
     * sieve would "pass" while the pool was never sieved at all. A 1 GiB
     * request backed by 1 GiB pages gives one chunk; this asserts it rather
     * than trusting it. */
    if (g_buf1.nchunks != 1 || g_buf0.nchunks != 1) {
        REFUSE("REFUSED: the PA sieve needs ONE physical chunk per window, "
               "got node%d=%zu and node0=%zu. Every CHA prediction outside "
               "the first chunk would be wrong and nothing downstream could "
               "tell.\n", g_node_s1, g_buf1.nchunks, g_buf0.nchunks);
        return -1;
    }
    /* hist0/hist1 are indexed by g_cha_x and g_cha_z below. */
    if (g_cha_x < 0 || g_cha_x >= PLAT_CHA_MAX ||
        g_cha_z < 0 || g_cha_z >= PLAT_CHA_MAX || g_cha_x == g_cha_z) {
        REFUSE("REFUSED: --cha-x %d / --cha-z %d must be distinct and in "
               "[0, %d)\n", g_cha_x, g_cha_z, PLAT_CHA_MAX);
        return -1;
    }

    size_t want_fwd = (size_t)g_press_per_reader * (size_t)g_nfwdr;
    size_t want_rev = (size_t)g_press_per_reader * (size_t)g_nrevr;
    size_t want_pr  = (size_t)g_probe_lines;

    g_probe_pool = calloc(want_pr,  sizeof *g_probe_pool);
    g_fwd_pool   = calloc(want_fwd, sizeof *g_fwd_pool);
    g_rev_pool   = calloc(want_rev, sizeof *g_rev_pool);
    if (!g_probe_pool || !g_fwd_pool || !g_rev_pool) {
        REFUSE("REFUSED: pool alloc\n"); return -1; }

    /* ---- node 1: probe, control, rev ------------------------------------ */
    /* Z-homed node-1 lines dropped after the control line was taken. X-homed
     * ones are NOT counted here: the first branch below claims them for the
     * probe pool and simply drops the surplus, so a second `cha == g_cha_x`
     * arm would be unreachable. The proof that no X line reached rev_pool is
     * the HISTOGRAM, which is built from what actually went in. */
    int hist1[PLAT_CHA_MAX], skipped_rev = 0;
    memset(hist1, 0, sizeof hist1);
    {
        char *base = (char *)g_buf1.base;
        uint64_t pbase = g_buf1.chunks[0].phys;
        size_t nline = g_buf1.bytes / LINE;
        for (size_t k = 0; k < nline; k++) {
            if (g_probe_n >= want_pr && g_ctl_line && g_rev_n >= want_rev) break;
            uint64_t pa = pbase + (uint64_t)k * LINE;
            int cha = plat_addr_cha_of(&g_map, pa);
            if (cha < 0) continue;
            void *v = base + k * LINE;
            if (cha == g_cha_x) {
                if (g_probe_n < want_pr) g_probe_pool[g_probe_n++] = v;
            } else if (cha == g_cha_z) {
                if (!g_ctl_line) { g_ctl_line = v; g_ctl_phys = pa; g_ctl_cha = cha; }
                else skipped_rev++;
            } else if (g_rev_n < want_rev) {
                g_rev_pool[g_rev_n++] = v;
                if (cha >= 0 && cha < PLAT_CHA_MAX) hist1[cha]++;
            }
        }
    }

    /* ---- node 0: fwd, sieved on the REQUESTER-SIDE CHA ------------------ */
    int hist0[PLAT_CHA_MAX], skipped_fwd = 0;
    memset(hist0, 0, sizeof hist0);
    {
        char *base = (char *)g_buf0.base;
        uint64_t pbase = g_buf0.chunks[0].phys;
        size_t nline = g_buf0.bytes / LINE;
        for (size_t k = 0; k < nline && g_fwd_n < want_fwd; k++) {
            uint64_t pa = pbase + (uint64_t)k * LINE;
            int cha = plat_addr_cha_of(&g_map0, pa);
            if (cha < 0) continue;
            /* THE SIEVE. 2 of 32 slices, so it costs ~6 % of the window --
             * and without it a 16-reader stream proxies ~1/32 of ~90 GiB/s
             * straight through the CHA whose latency IS the result. */
            if (cha == g_cha_x || cha == g_cha_z) { skipped_fwd++; continue; }
            g_fwd_pool[g_fwd_n++] = base + k * LINE;
            if (cha < PLAT_CHA_MAX) hist0[cha]++;
        }
    }

    if (g_probe_n < want_pr || !g_ctl_line ||
        g_rev_n < want_rev || g_fwd_n < want_fwd) {
        REFUSE("REFUSED: the windows yielded probe=%zu/%zu rev=%zu/%zu "
               "fwd=%zu/%zu ctl=%s\n", g_probe_n, want_pr, g_rev_n, want_rev,
               g_fwd_n, want_fwd, g_ctl_line ? "yes" : "no");
        return -1;
    }

    /* THE SIEVES MUST BE PROVED, NOT ASSERTED. A histogram with a nonzero X
     * or Z bin means the predicate ran but did not do what it says, which is
     * far worse than a refusal: every later number would be measured on a
     * polluted CHA and nothing downstream could tell. */
    if (hist1[g_cha_x] || hist1[g_cha_z] || hist0[g_cha_x] || hist0[g_cha_z]) {
        REFUSE("REFUSED: a pool sieve leaked. rev(home) X=%d Z=%d, "
               "fwd(requester) X=%d Z=%d\n",
               hist1[g_cha_x], hist1[g_cha_z], hist0[g_cha_x], hist0[g_cha_z]);
        return -1;
    }

    static char h0[512], h1[512];
    cha_hist_str(hist0, PLAT_CHA_MAX, h0, sizeof h0);
    cha_hist_str(hist1, PLAT_CHA_MAX, h1, sizeof h1);

    snprintf(g_fwd_chas_j, sizeof g_fwd_chas_j, "node0-s1req-not%d-not%d",
             g_cha_x, g_cha_z);
    snprintf(g_rev_chas_j, sizeof g_rev_chas_j, "node1-home-not%d-not%d",
             g_cha_x, g_cha_z);

    plat_report_kv_int(g_ctx->rep, "probe_lines", (long long)g_probe_n);
    plat_report_kv_int(g_ctx->rep, "fwd_lines",   (long long)g_fwd_n);
    plat_report_kv_int(g_ctx->rep, "rev_lines",   (long long)g_rev_n);
    plat_report_kv_int(g_ctx->rep, "fwd_node", 0);
    plat_report_kv_int(g_ctx->rep, "rev_node", g_node_s1);
    plat_report_kv_int(g_ctx->rep, "fwd_lines_sieved_out", skipped_fwd);
    plat_report_kv_int(g_ctx->rep, "rev_lines_sieved_out", skipped_rev);
    plat_report_kv_int(g_ctx->rep, "ctl_cha",     g_ctl_cha);
    plat_report_kv(g_ctx->rep, "ctl_phys", "0x%" PRIx64, g_ctl_phys);
    plat_report_kv(g_ctx->rep, "fwd_requester_cha_hist", "%s", h0);
    plat_report_kv(g_ctx->rep, "rev_home_cha_hist", "%s", h1);
    plat_report_kv(g_ctx->rep, "fwd_pool_sieve", "%s", g_fwd_chas_j);
    plat_report_kv(g_ctx->rep, "rev_pool_sieve", "%s", g_rev_chas_j);
    plat_report_say(g_ctx->rep,
        "  pools: probe %zu @CHA %d (node %d) | ctl 1 @CHA %d (node %d)\n"
        "         fwd  %zu lines on node 0, sieved on the REQUESTER-SIDE (S1) "
        "CHA, %d lines dropped for X/Z\n"
        "         rev  %zu lines on node %d, sieved on the HOME-side CHA, "
        "%d lines dropped for X/Z\n"
        "         (the two sieves are judged on DIFFERENT SIDES -- see the "
        "histograms in the manifest, both must have zero X and Z bins)\n",
        g_probe_n, g_cha_x, g_node_s1, g_ctl_cha, g_node_s1,
        g_fwd_n, skipped_fwd, g_rev_n, g_node_s1, skipped_rev);
    return 0;
}

/* ---- one window --------------------------------------------------------- */

typedef struct {
    ou_win_t       pm;
    ou_probe_res_t pb;
    uint64_t       press_ops[OU_PG_N];
    uint64_t       press_exhausted;
    uint64_t       press_lines[OU_PG_N];
    double         aperf;
    uint64_t       wall_ns;
    int            has_probe, has_press;
} ou_wres_t;

/* Run one of the five windows: @with_probe and @with_press select which.
 * A window is @nmw counted SLICES; each slice is preceded by a FROZEN rearm
 * of the one-shot pressure pool, which is why the shutter is opened per slice
 * rather than once per window. */
static void run_window(ou_regime_t reg, ou_dir_t dir, const ou_rate_t *rate,
                       int with_probe, int with_press, ou_wres_t *out)
{
    memset(out, 0, sizeof *out);
    out->has_probe = with_probe;
    out->has_press = with_press;

    /* WHICH GROUPS RUN is a separate decision from HOW FAST. See the note in
     * ou_press.h: frac == 0 already means "flat out" in the pacing
     * arithmetic, so a direction that must stay parked has to be excluded by
     * the run mask, not by its fraction. */
    int    run[OU_PG_N]   = { 0, 0 };
    double frac[OU_PG_N]  = { 0.0, 0.0 };
    double ceil_[OU_PG_N] = { g_ceil_fwd_mops * 1e6, g_ceil_rev_mops * 1e6 };
    if (with_press && !rate->parked) {
        double f = rate->unpaced ? -1.0 : rate->frac;
        if (ou_dir_has_fwd(dir)) { run[OU_PG_FWD] = 1; frac[OU_PG_FWD] = f; }
        if (ou_dir_has_rev(dir)) { run[OU_PG_REV] = 1; frac[OU_PG_REV] = f; }
    }
    int live_press = with_press && !rate->parked && dir != OU_DIR_OFF;

    ou_pmon_window_reset(g_pm);
    ou_probe_window_reset(g_pr);
    uint64_t dur_ns = (uint64_t)(g_micro_window_us * 1000.0);
    uint64_t t0 = now_ns();

    for (long long mw = 0; mw < g_micro_windows; mw++) {
        /* --- FROZEN: rearm the one-shot pool and warm the pipeline ------ */
        if (live_press) ou_press_rearm(g_ps, (uint64_t)g_warmup_ops);

        /* --- COUNTED ---------------------------------------------------- */
        ou_pmon_begin(g_pm);
        if (live_press) ou_press_start(g_ps, run, frac, ceil_, dur_ns);
        if (with_probe) ou_probe_start(g_pr, reg, (uint64_t)g_probe_gap_ns);

        if (live_press) {
            ou_press_res_t pr;
            ou_press_wait(g_ps, &pr);
            for (int g = 0; g < OU_PG_N; g++) {
                out->press_ops[g]   += pr.completed[g];
                out->press_lines[g] += pr.flushed_lines[g];
                out->press_exhausted += (uint64_t)pr.exhausted[g];
            }
        } else {
            spin_ns(dur_ns);
        }
        if (with_probe) {
            ou_probe_stop(g_pr);
            ou_probe_wait(g_pr, NULL);
        }
        ou_pmon_end(g_pm);
    }

    out->wall_ns = now_ns() - t0;
    ou_pmon_window_read(g_pm, &out->pm);
    if (with_probe) ou_probe_wait(g_pr, &out->pb);
    out->aperf = aperf_mperf();
}

/* ---- one logical cell = five windows ------------------------------------ */

static double per_op(double net, uint64_t ops)
{ return ops ? net / (double)ops : OU_NA; }

static void run_cell(const ou_cell_t *c)
{
    const ou_rate_t *rate = &g_ladder.r[c->rate];
    ou_wres_t sa, pa, ld, pb, sb;

    run_window(c->regime, c->dir, rate, 1, 0, &sa);   /* solo_before        */
    run_window(c->regime, c->dir, rate, 0, 1, &pa);   /* pressure_only      */
    run_window(c->regime, c->dir, rate, 1, 1, &ld);   /* loaded             */
    run_window(c->regime, c->dir, rate, 0, 1, &pb);   /* pressure_only      */
    run_window(c->regime, c->dir, rate, 1, 0, &sb);   /* solo_after         */

    /* ---- the probe-attributed counters ------------------------------- */
    double net_all[OU_SLOTS], net_x[OU_SLOTS];
    int net_ok = 0;
    ou_win_net_probe(&ld.pm, &pa.pm, &pb.pm, g_noise_frac,
                     net_all, net_x, &net_ok);

    uint64_t pops = (uint64_t)ld.pb.n;
    int s_osb = ou_cha_slot(c->pass, OU_EV_OSB_LOCAL_READ);
    int s_snp = ou_cha_slot(c->pass, OU_EV_SNOOPS_LOCAL);
    int s_dir = ou_cha_slot(c->pass, OU_EV_DIR_LOOKUP_SNP);
    int s_hit = ou_cha_slot(c->pass, OU_EV_HITME_HIT);
    int s_opw = ou_cha_slot(c->pass, OU_EV_OSB_OFF_PWR);
    int s_bcs = ou_cha_slot(c->pass, OU_EV_SNOOPS_BCST_LOCAL);
    int s_dsl = ou_cha_slot(c->pass, OU_EV_SNOOPS_DIRECT_LOC);
    int s_tor = ou_cha_slot(c->pass, OU_EV_TOR_IA);

    /* EVERY PER-OP FIGURE IS READ AT CHA X, NOT AS THE ALL-CHA SUM.
     *
     * ds section 5.1 asks for the all-CHA sum on the grounds that an OSB
     * broadcast is counted across several CHAs. The manual is explicit that it
     * is not (SPR uncore guide Table 2-93): OSB "counts by 1 per REQUEST
     * causing OSB snoops to be broadcast. Does not count all the snoops
     * generated by OSB" -- so it is counted once, at the home CHA of the line
     * the request was for, which is X by construction.
     *
     * MEASURED 2026-08-28 (ou_smoke1) and this is why the spec was corrected:
     * at CHA X the parked GDir arm reads osb 421, snoop 420 and dir 403 over
     * 420 timed reads -- 1.00, 1.00 and 0.96 per op. The all-CHA sum of the
     * same window reads 2142 and 1290, i.e. 5.1 and 3.1 per op, because it
     * also carries (a) the probe stations' own cross-socket handshake line,
     * which is homed on the control CHA and is polled at memory speed for the
     * whole of every sample, and (b) every other CHA's ambient. A 1/op oracle
     * cannot be read through that, and the p_snoop ~ 1 test -- which is one
     * third of this experiment's verdict -- would be meaningless.
     *
     * The all-CHA vector is still recorded, per window, in
     * raw/windows.csv (cha_all_*), so the choice is auditable and the
     * broadcast question can be revisited from the data. */
    double p_osb  = (s_osb >= 0) ? per_op(net_x[s_osb], pops) : OU_NA;
    double p_snp  = (s_snp >= 0) ? per_op(net_x[s_snp], pops) : OU_NA;
    double p_dir  = (s_dir >= 0) ? per_op(net_x[s_dir], pops) : OU_NA;
    double p_hit  = (s_hit >= 0) ? per_op(net_x[s_hit], pops) : OU_NA;
    double p_opw  = (s_opw >= 0) ? per_op(net_x[s_opw], pops) : OU_NA;
    double p_bcs  = (s_bcs >= 0) ? per_op(net_x[s_bcs], pops) : OU_NA;
    double p_dsl  = (s_dsl >= 0) ? per_op(net_x[s_dsl], pops) : OU_NA;

    /* ---- latency ------------------------------------------------------ */
    double solo = ou_solo_interp(sa.pb.p50, sb.pb.p50);
    double delta = (ld.pb.p50 >= 0.0 && solo >= 0.0) ? ld.pb.p50 - solo : OU_NA;

    ou_modes_t md;
    memset(&md, 0, sizeof md);
    int have_modes = 0;
    if (ld.pb.n >= 4) {
        double *tmp = malloc(ld.pb.n * sizeof *tmp);
        if (tmp) {
            memcpy(tmp, ld.pb.lat_ns, ld.pb.n * sizeof *tmp);
            /* the detector needs a sorted sample */
            for (size_t i = 1; i < ld.pb.n; i++) {
                double v = tmp[i]; size_t j = i;
                while (j && tmp[j - 1] > v) { tmp[j] = tmp[j - 1]; j--; }
                tmp[j] = v;
            }
            have_modes = (ou_modes(tmp, ld.pb.n, g_mode_sep_k,
                                   g_mode_min_frac, &md) == 0);
            free(tmp);
        }
    }

    /* ---- UPI ---------------------------------------------------------- */
    int u_dat = ou_upi_slot(c->pass, OU_EV_TXL_ALL_DATA);
    int u_nod = ou_upi_slot(c->pass, OU_EV_TXL_NON_DATA);
    int u_ins = ou_upi_slot(c->pass, OU_EV_TXQ_INSERTS);
    int u_occ = ou_upi_slot(c->pass, OU_EV_TXQ_OCC);
    int u_clk = ou_upi_slot(c->pass, OU_EV_UPI_CLOCKTICKS);
    int u_tl0 = ou_upi_slot(c->pass, OU_EV_TXL0P);
    /* THE RETURNED-DATA SIDE is the x axis and every direction gate: `fwd`
     * reads S0 memory, so its 64 B responses leave S0. The REQUEST side is
     * the opposite socket and is carried in its own columns. Mixing them does
     * not fail anything -- it just inverts the direction result. */
    int d_fwd = ou_dir_data_tx_sock(OU_PG_FWD);      /* S0 */
    int d_rev = ou_dir_data_tx_sock(OU_PG_REV);      /* S1 */
    int q_fwd = ou_dir_request_tx_sock(OU_PG_FWD);   /* S1 */
    int q_rev = ou_dir_request_tx_sock(OU_PG_REV);   /* S0 */

    /* The x axis comes from the PRESSURE-ONLY brackets, so the probe's own
     * (tiny) UPI traffic is not part of the load it is being plotted against.
     * ds §5.2. */
    ou_win_t px = pa.pm;
    for (int e = 0; e < OU_SLOTS; e++) {
        /* THE CHA HALF HAS TO BE SUMMED TOO. px carries the COMBINED duration
         * of both brackets, so leaving cha_all/cha_x at the `before` bracket's
         * counts alone would divide one window's events by two windows' time
         * and halve every rate derived from it -- which silently made
         * G_OSB_ISOLATION twice as lenient as its threshold says. */
        px.cha_all[e] += pb.pm.cha_all[e];
        px.cha_x[e]   += pb.pm.cha_x[e];
    }
    for (int s = 0; s < OU_SOCKS; s++) {
        px.imc_rd[s] += pb.pm.imc_rd[s];
        px.imc_wr[s] += pb.pm.imc_wr[s];
        for (int e = 0; e < OU_SLOTS; e++) {
            px.upi[s][e] += pb.pm.upi[s][e];
            for (int b = 0; b < OU_UPI_BOXES; b++)
                px.upi_box[s][b][e] += pb.pm.upi_box[s][b][e];
        }
    }
    px.counted_ns = pa.pm.counted_ns + pb.pm.counted_ns;

    /* data side: the TARGET memory's Tx */
    double fwd_dat = (u_dat >= 0) ? ou_win_upi_rate(&px, d_fwd, u_dat) : OU_NA;
    double rev_dat = (u_dat >= 0) ? ou_win_upi_rate(&px, d_rev, u_dat) : OU_NA;
    /* request side: the READER's Tx */
    double fwd_nod = (u_nod >= 0) ? ou_win_upi_rate(&px, q_fwd, u_nod) : OU_NA;
    double rev_nod = (u_nod >= 0) ? ou_win_upi_rate(&px, q_rev, u_nod) : OU_NA;
    double fwd_ins = (u_ins >= 0) ? ou_win_upi_rate(&px, q_fwd, u_ins) : OU_NA;
    double rev_ins = (u_ins >= 0) ? ou_win_upi_rate(&px, q_rev, u_ins) : OU_NA;
    double fwd_occ = OU_NA, rev_occ = OU_NA, s1_l0p = OU_NA, s0_l0p = OU_NA;
    if (u_occ >= 0 && u_clk >= 0 && px.upi[q_fwd][u_clk] > 0.0)
        fwd_occ = px.upi[q_fwd][u_occ] / px.upi[q_fwd][u_clk];
    if (u_occ >= 0 && u_clk >= 0 && px.upi[q_rev][u_clk] > 0.0)
        rev_occ = px.upi[q_rev][u_occ] / px.upi[q_rev][u_clk];
    if (u_tl0 >= 0 && u_clk >= 0 && px.upi[1][u_clk] > 0.0)
        s1_l0p = px.upi[1][u_tl0] / px.upi[1][u_clk];
    if (u_tl0 >= 0 && u_clk >= 0 && px.upi[0][u_clk] > 0.0)
        s0_l0p = px.upi[0][u_tl0] / px.upi[0][u_clk];

    /* Per-link share is about the DATA path, so it reads the data-Tx socket
     * of whichever direction this cell drives. */
    double link_share = (u_dat >= 0)
        ? ou_upi_max_link_share(&px, ou_dir_has_rev(c->dir) &&
                                     !ou_dir_has_fwd(c->dir) ? d_rev : d_fwd,
                                u_dat)
        : OU_NA;

    /* ---- the actor's own read rate, and the cold-memory witness -------- */
    uint64_t press_ops[OU_PG_N];
    for (int gi = 0; gi < OU_PG_N; gi++)
        press_ops[gi] = pa.press_ops[gi] + pb.press_ops[gi];
    uint64_t press_ops_total = press_ops[OU_PG_FWD] + press_ops[OU_PG_REV];
    double press_sec = (double)px.counted_ns / 1e9;
    double fwd_gib = press_sec > 0.0
        ? (double)press_ops[OU_PG_FWD] * 64.0
          / press_sec / (1024.0 * 1024.0 * 1024.0) : OU_NA;
    double rev_gib = press_sec > 0.0
        ? (double)press_ops[OU_PG_REV] * 64.0
          / press_sec / (1024.0 * 1024.0 * 1024.0) : OU_NA;

    /* THE PUBLISHED iMC COLUMNS KEEP THE COMBINED DENOMINATOR so they stay
     * comparable across cells, but G_PRESS_MEMORY below does NOT use them:
     * dividing `fwd`'s S0 CAS by fwd+rev ops halves the witness in every
     * bidir cell and would fail a perfectly good one. */
    double imc[OU_SOCKS][2];
    for (int s = 0; s < OU_SOCKS; s++) {
        imc[s][0] = press_ops_total
            ? (pa.pm.imc_rd[s] + pb.pm.imc_rd[s]) / (double)press_ops_total : OU_NA;
        imc[s][1] = press_ops_total
            ? (pa.pm.imc_wr[s] + pb.pm.imc_wr[s]) / (double)press_ops_total : OU_NA;
    }

    /* ---- gates -------------------------------------------------------- */
    /* A gate this PASS cannot measure is not required of it -- see
     * ou_pass_gates(). Without the intersection the Phase-0 oracle rejected
     * every pass-Q cell for `gdir,hitme,snoop`, gates whose counters pass Q
     * does not program at all. */
    uint32_t req = ou_required_gates(c->regime, c->dir, rate->parked) &
                   ou_pass_gates(c->pass);
    uint32_t got = 0;

    char why[256];
    if (topo_ok(why, sizeof why)) got |= OU_G_TOPO;

    if (c->regime == OU_REG_GDIR) {
        if (p_hit > OU_NA && p_dir > OU_NA &&
            p_hit <= g_gate_gdir_hit &&
            p_dir >= g_gate_gdir_dir_lo && p_dir <= g_gate_gdir_dir_hi)
            got |= OU_G_GDIR;
    } else {
        if (p_hit > OU_NA && p_dir > OU_NA &&
            p_hit >= g_gate_hitme_hit && p_dir <= g_gate_hitme_dir)
            got |= OU_G_HITME;
    }
    /* G_SNOOP asks whether the snoop is still THERE -- delayed, not cancelled.
     * The band is per op of the TIMED read only; the HitMe arm's extra
     * construction write is an S1-local request of its own and shows up in
     * osb_local_read (measured 2.0/op against gdir's 1.0/op on 2026-08-28),
     * but it finds the line Invalid and sends no snoop, so p_snoop stays at
     * 1/op in both regimes. That asymmetry is why p_osb is compared WITHIN a
     * regime across the rate ladder and never between regimes. */
    if (p_snp > OU_NA && p_snp >= g_gate_snoop_lo && p_snp <= g_gate_snoop_hi)
        got |= OU_G_SNOOP;

    /* G_OSB_ISOLATION: what the PRESSURE alone puts into the probe's own
     * qualifier. A ratio against the loaded window, not an absolute: the
     * ambient floor moves between runs, a 4x collapse does not. */
    if (s_osb >= 0) {
        double lr = ou_win_cha_rate(&ld.pm, s_osb, 1);
        double pr = ou_win_cha_rate(&px, s_osb, 1);
        if (lr > 0.0 && pr >= 0.0 && pr <= g_gate_osb_iso * lr)
            got |= OU_G_OSB_ISOLATION;
        else if (lr <= 0.0) got |= OU_G_OSB_ISOLATION;  /* nothing to isolate */
    }

    /* G_PRESS_MEMORY: THE COLD READ REALLY REACHED MEMORY, PER DIRECTION.
     *
     * The witness changed SIGN with the traffic class. The retired clean-E
     * pool had to prove it did NOT touch a memory controller (CAS <= 0.35 per
     * op); a peer-memory cold read has to prove it DID, at the socket whose
     * DRAM it is reading. A 64 B line is one read CAS, so the ideal is 1.0
     * per op and the band brackets it.
     *
     * TWO THINGS THIS GETS RIGHT THAT THE OBVIOUS VERSION DOES NOT.
     *
     *   THE SOCKET IS PER DIRECTION. `fwd` reads node-0 memory, so its
     *   witness is the S0 controller; `rev` reads node 1, so its witness is
     *   S1. Reading one fixed socket would pass every cell of one direction
     *   and fail every cell of the other.
     *
     *   THE DENOMINATOR IS THAT DIRECTION'S OWN COMPLETED OPS. In a bidir
     *   cell fwd+rev ops is roughly twice fwd's, so a correct S0 witness of
     *   1.0/op would read 0.5 and trip the floor. bidir therefore evaluates
     *   the two witnesses INDEPENDENTLY and requires both.
     *
     * The other socket's CAS and both sockets' write CAS stay in the row as
     * the cost of the traffic class; they are not conditions. */
    {
        int ok = 1, any = 0;
        const int has[OU_PG_N] = { ou_dir_has_fwd(c->dir),
                                   ou_dir_has_rev(c->dir) };
        for (int gi = 0; gi < OU_PG_N; gi++) {
            if (!has[gi]) continue;
            any = 1;
            int tgt = ou_dir_data_tx_sock(gi);   /* the memory being read */
            if (tgt < 0 || press_ops[gi] == 0) { ok = 0; continue; }
            double rd = (pa.pm.imc_rd[tgt] + pb.pm.imc_rd[tgt])
                      / (double)press_ops[gi];
            if (rd < g_gate_press_imc_lo || rd > g_gate_press_imc_hi) ok = 0;
        }
        if (any && ok) got |= OU_G_PRESS_MEMORY;
    }

    /* G_PRESS_DIR: the payload really went the way the column is named. */
    if (fwd_dat > OU_NA && rev_dat > OU_NA) {
        double want = 0.0, other = 0.0;
        if (c->dir == OU_DIR_FWD)      { want = fwd_dat; other = rev_dat; }
        else if (c->dir == OU_DIR_REV) { want = rev_dat; other = fwd_dat; }
        else if (c->dir == OU_DIR_BIDIR) {
            /* both must be up, and neither may dominate the other. */
            double lo = fwd_dat < rev_dat ? fwd_dat : rev_dat;
            double hi = fwd_dat < rev_dat ? rev_dat : fwd_dat;
            if (lo > 0.0 && hi > 0.0 && lo >= (1.0 - g_gate_dir_leak) * hi)
                got |= OU_G_PRESS_DIR;
            want = -1.0;
        }
        if (want >= 0.0 && want > 0.0 && other <= g_gate_dir_leak * want)
            got |= OU_G_PRESS_DIR;
    }

    /* G_UPI_BOX */
    if (ld.pm.upi_unavail == 0 &&
        ld.pm.upi_nbox[0] == OU_UPI_BOXES && ld.pm.upi_nbox[1] == OU_UPI_BOXES)
        got |= OU_G_UPI_BOX;

    /* G_RATE_MATCH: the loaded window and its brackets must have run the SAME
     * pressure, or the subtraction is against a different machine. */
    {
        double lo_ops = ld.wall_ns ? (double)(ld.press_ops[OU_PG_FWD] +
                                              ld.press_ops[OU_PG_REV]) : 0.0;
        double br_ops = 0.5 * (double)(pa.press_ops[OU_PG_FWD] +
                                       pa.press_ops[OU_PG_REV] +
                                       pb.press_ops[OU_PG_FWD] +
                                       pb.press_ops[OU_PG_REV]);
        int ops_ok = ou_rate_match(lo_ops, br_ops, g_gate_rate_tol);
        /* THE FLIT RATE IS COMPARED ON THE DIRECTION THIS CELL DRIVES.
         * Comparing a `rev` cell on socket 1's Tx counter reads two numbers
         * that are both ambient, so they would match whatever the pressure
         * did -- or, as measured on 2026-08-28, fail for a reason that has
         * nothing to do with the cell. bidir must match on BOTH. */
        /* A pass with no TxL_FLITS view (Q and C) defers to the completed-op
         * comparison alone -- see ou_pass_gates(). It must NOT be treated as
         * a failure: the gate's job is to catch a bracket that ran at a
         * different rate, and completed ops already say that. */
        int dat_ok = 1;
        if (u_dat >= 0) {
            /* the DATA-Tx socket of each direction, same as the x axis */
            const int socks[OU_PG_N] = { d_fwd, d_rev };
            const int has[OU_PG_N] = { ou_dir_has_fwd(c->dir),
                                       ou_dir_has_rev(c->dir) };
            int any = 0;
            for (int gi = 0; gi < OU_PG_N; gi++) {
                if (!has[gi]) continue;
                any = 1;
                double a = ou_win_upi_rate(&ld.pm, socks[gi], u_dat);
                double b = ou_win_upi_rate(&px,     socks[gi], u_dat);
                if (a < 0.0 || b < 0.0 ||
                    !ou_rate_match(a, b, g_gate_rate_tol)) dat_ok = 0;
            }
            if (!any) dat_ok = 0;
        }
        if (ops_ok && dat_ok) got |= OU_G_RATE_MATCH;
    }

    /* G_DATA, and the FIVE WINDOWS MUST HAVE LASTED THE SAME TIME.
     *
     * counted_ns is the denominator of every rate the subtraction is built
     * on. A window that counted far less time than its siblings turns a
     * normal count into an enormous rate, and the signed net then comes out
     * at a magnitude no coherence event can have.
     *
     * MEASURED 2026-08-28, and it is worth recording what it looked like: a
     * `bidir` block ran while a full `make` was compiling on the same box.
     * The window lengths diverged, the probe collected 12803 samples in one
     * window and 2774 in another, the solo latency rose from 163 to 176 ns,
     * and the per-op figures came out at `p_hit = -77869` and
     * `p_osb = -24.9`. Every construction gate duly failed, but they failed
     * for the wrong reason and said nothing about what had happened. This
     * check names it.
     *
     * THE OPERATING RULE THAT GOES WITH IT: do not build, do not run the test
     * suite, and do not start another experiment while a campaign is on the
     * rig. The runner's preflight refuses a conflicting PROBE; it cannot see
     * a compiler. */
    {
        uint64_t mm = sa.pb.mismatches + ld.pb.mismatches + sb.pb.mismatches;
        int ok = (mm == 0 && ld.pb.n > 0 && sa.pb.n > 0 && sb.pb.n > 0 &&
                  pa.press_exhausted == 0 && pb.press_exhausted == 0 &&
                  ld.press_exhausted == 0);
        const ou_wres_t *W[OU_WIN_N] = { &sa, &pa, &ld, &pb, &sb };
        for (int w = 0; w < OU_WIN_N && ok; w++)
            if (!ou_rate_match((double)W[w]->pm.counted_ns,
                               (double)ld.pm.counted_ns, g_gate_rate_tol))
                ok = 0;
        if (ok) got |= OU_G_DATA;
    }

    /* G_FREQ: one frequency mode across the whole bracket. The in-situ hot
     * floor is the canary -- a downclocked core reads a raised floor on the
     * SAME instruction pair. */
    {
        int ok = 1;
        if (ld.aperf > 0.0 && ld.aperf < g_gate_freq) ok = 0;
        if (ld.pb.hot_p50 > g_gate_hot_hi || sa.pb.hot_p50 > g_gate_hot_hi ||
            sb.pb.hot_p50 > g_gate_hot_hi) ok = 0;
        if (ok) got |= OU_G_FREQ;
    }

    /* G_PASS_MATCH: THE ANCHOR IS THE ACHIEVED PRESSURE RATE, NOT p_osb.
     *
     * What the ds asks this gate to catch is stitching two different pressure
     * implementations into one row -- a pass whose actor ran at a different
     * rate than its partner's. The achieved rate is the direct witness for
     * that, and it is stable to a few per cent between passes.
     *
     * p_osb is NOT, and using it here was a mistake worth recording: it
     * carries the full per-cell ambient of the measured CHA, so on the Phase 0
     * oracle of 2026-08-28 a single-window cross-pass comparison at a 25 %
     * tolerance rejected 45 of 126 cells whose medians agreed to within a few
     * per cent. It was rejecting noise, in the one column an operator reads to
     * decide whether the campaign is worth continuing.
     *
     * The p_osb agreement across passes is still checked -- by the reducer,
     * over the MEDIAN of reps, which is where a per-cell noise term belongs.
     *
     * A parked cell has no pressure and its anchor is 0 in every pass; two
     * zeros match, and the gate is correctly vacuous there. */
    {
        double rate = ld.pm.counted_ns
            ? (double)(ld.press_ops[OU_PG_FWD] + ld.press_ops[OU_PG_REV])
              * 1e9 / (double)ld.pm.counted_ns
            : OU_NA;
        g_anchor[c->pass][c->dir][c->rate][c->regime] = rate;
        int matched = 1;
        for (int q = 0; q < OU_PASS_N; q++) {
            if (q == (int)c->pass) continue;
            double other = g_anchor[q][c->dir][c->rate][c->regime];
            if (other <= OU_NA || rate <= OU_NA) continue;
            if (!ou_rate_match(rate, other, g_gate_pass_tol)) matched = 0;
        }
        if (matched) got |= OU_G_PASS_MATCH;
    }

    /* THE SUBTRACTION VALIDITY TEST IS PER OP, WITH AN ABSOLUTE FLOOR, and a
     * relative one will not do. In the HitMe arm the directory lookup is
     * legitimately ~0 per op, so `noise_frac x loaded` is a band of nearly
     * zero width and the bracket's own ambient walks straight through it --
     * measured on 2026-08-28 as p_dir = -0.056/op rejecting an otherwise
     * perfect cell. -0.2 per op is a statement about the measurement anyone
     * can read; a fraction of a near-zero number is not.
     *
     * @net_ok from ou_win_net_probe() stays as a RATE-level diagnostic. */
    {
        const double v[] = { p_osb, p_snp, p_dir, p_hit, p_opw, p_bcs, p_dsl };
        for (size_t i = 0; i < sizeof v / sizeof v[0]; i++)
            if (v[i] > OU_NA && v[i] < -g_noise_per_op) got &= ~OU_G_DATA;
    }

    /* ---- the row ------------------------------------------------------ */
    ou_row_t r;
    ou_row_init(&r);
    r.run_id = g_run_id;
    r.rep = c->rep; r.order_idx = c->order_idx; r.pass = c->pass;
    r.logical_cell_id = c->cell_id;
    r.regime = c->regime; r.dir = c->dir;
    r.rate_level = g_ladder.r[c->rate].name;
    r.home_socket = 1; r.home_cha = g_cha_x;
    /* TWO sieve descriptions, because the two pools are judged on different
     * sides: `fwd` on the node-0 line's requester-side (S1) proxy CHA, `rev`
     * on the node-1 line's home CHA. */
    r.fwd_home_chas = g_fwd_chas_j;
    r.rev_home_chas = g_rev_chas_j;
    r.probe_cpu = g_cpu_req;
    r.probe_holder_cpus = g_hold_j;
    r.fwd_reader_cpus = g_fwdr_j;
    r.rev_reader_cpus = g_revr_j;
    r.probe_ops = (uint64_t)ld.pb.n;
    r.pressure_fwd_ops = ld.press_ops[OU_PG_FWD];
    r.pressure_rev_ops = ld.press_ops[OU_PG_REV];
    r.window_ns = ld.pm.counted_ns;

    r.solo_before_p50_ns = sa.pb.p50 >= 0.0 ? sa.pb.p50 : OU_NA;
    r.loaded_p50_ns      = ld.pb.p50 >= 0.0 ? ld.pb.p50 : OU_NA;
    r.solo_after_p50_ns  = sb.pb.p50 >= 0.0 ? sb.pb.p50 : OU_NA;
    r.loaded_p25_ns      = ld.pb.p25 >= 0.0 ? ld.pb.p25 : OU_NA;
    r.loaded_p75_ns      = ld.pb.p75 >= 0.0 ? ld.pb.p75 : OU_NA;
    r.loaded_p95_ns      = ld.pb.p95 >= 0.0 ? ld.pb.p95 : OU_NA;
    r.delta_latency_ns   = delta;
    if (have_modes) {
        r.bimodal      = md.bimodal;
        r.mode_lo_ns   = md.mode_lo_ns;
        r.mode_hi_ns   = md.mode_hi_ns;
        r.mode_lo_frac = md.mode_lo_frac;
    }

    r.osb_local_read_per_op       = p_osb;
    r.snoops_local_per_op         = p_snp;
    r.dir_lookup_snp_per_op       = p_dir;
    r.hitme_hit_per_op            = p_hit;
    r.osb_off_pwr_per_op          = p_opw;
    r.snoops_bcst_local_per_op    = p_bcs;
    r.snoops_direct_local_per_op  = p_dsl;

    r.fwd_read_gib_s = fwd_gib;  r.rev_read_gib_s = rev_gib;
    r.fwd_data_txl_all_data_s = fwd_dat; r.rev_data_txl_all_data_s = rev_dat;
    r.fwd_req_txl_non_data_s = fwd_nod;  r.rev_req_txl_non_data_s = rev_nod;
    r.fwd_req_txq_inserts_s  = fwd_ins;  r.rev_req_txq_inserts_s  = rev_ins;
    r.fwd_req_txq_occ_per_clk = fwd_occ; r.rev_req_txq_occ_per_clk = rev_occ;
    r.s1_txl0p_frac = s1_l0p; r.s0_txl0p_frac = s0_l0p;

    r.s1_imc_rd_per_press_op = imc[1][0]; r.s1_imc_wr_per_press_op = imc[1][1];
    r.s0_imc_rd_per_press_op = imc[0][0]; r.s0_imc_wr_per_press_op = imc[0][1];

    r.upi_link_count = ld.pm.upi_nbox[0] + ld.pm.upi_nbox[1];
    r.upi_max_link_share = link_share;
    r.hot_floor_ns = ld.pb.hot_p50 >= 0.0 ? ld.pb.hot_p50 : OU_NA;
    r.aperf_mperf = ld.aperf >= 0.0 ? ld.aperf : OU_NA;
    r.mismatches = sa.pb.mismatches + ld.pb.mismatches + sb.pb.mismatches;
    r.gates_passed = got;
    r.gates_required = req;
    r.rc = ou_admitted(got, req) ? 0 : 1;

    if (g_csv) { ou_csv_row(g_csv, &r); fflush(g_csv); }
    if (r.rc) g_fails++;

    double exposed = OU_NA;
    if (c->regime == OU_REG_GDIR)
        g_delta_gdir[c->pass][c->dir][c->rate] = delta;
    else {
        int okx = 0;
        exposed = ou_exposed_gdir(g_delta_gdir[c->pass][c->dir][c->rate],
                                  delta, &okx);
        if (!okx) exposed = OU_NA;
    }

    /* THE CHA X INGRESS WITNESS (pass C only). ds section 4 Phase 0 item 3:
     * the pressure-only windows must leave CHA X's TOR alone, and
     * OSB.LOCAL_READ CANNOT stand in for this -- in the `fwd` shape the pool
     * is homed on S0, so the OSB qualifier is quiet whether or not the sieve
     * worked. What the sieve actually prevents is requests ENTERING X as the
     * requester-side proxy, and TOR_INSERTS.IA is the only counter here that
     * sees them.
     *
     * The comparison is pressure-only against SOLO, not against loaded: solo
     * is the ambient with no pressure at all, which is what "falls back to
     * ambient" means. Both numbers are also in raw/windows.csv per window. */
    if (s_tor >= 0) {
        double tor_press = ou_win_cha_rate(&px, s_tor, 1);
        double tor_solo  = 0.5 * (ou_win_cha_rate(&sa.pm, s_tor, 1) +
                                  ou_win_cha_rate(&sb.pm, s_tor, 1));
        plat_report_say(g_ctx->rep,
            "      CHA %d ingress: pressure_only %.3g/s vs solo %.3g/s "
            "(ratio %.2f) -- the sieve witness; OSB.LOCAL_READ cannot show "
            "this\n", g_cha_x, tor_press, tor_solo,
            tor_solo > 0.0 ? tor_press / tor_solo : NAN);
    }

    char failed[256];
    ou_gates_failed_str(got, req, failed, sizeof failed);
    plat_report_say(g_ctx->rep,
        "  %-34s n=%-6llu p_osb=%-8.3f p_snp=%-7.3f p_dir=%-7.3f p_hit=%-7.3f "
        "solo=%-8.1f loaded=%-8.1f d=%-7.1f exp=%-7.1f fwd=%.3g rev=%.3g %s%s\n",
        c->cell_id, (unsigned long long)ld.pb.n,
        p_osb > OU_NA ? p_osb : NAN, p_snp > OU_NA ? p_snp : NAN,
        p_dir > OU_NA ? p_dir : NAN, p_hit > OU_NA ? p_hit : NAN,
        solo, ld.pb.p50, delta > OU_NA ? delta : NAN,
        exposed > OU_NA ? exposed : NAN,
        fwd_dat > OU_NA ? fwd_dat : NAN, rev_dat > OU_NA ? rev_dat : NAN,
        r.rc ? "REJECT:" : "ok", r.rc ? failed : "");

    /* the per-window raw record */
    if (g_wcsv) {
        const ou_wres_t *W[OU_WIN_N] = { &sa, &pa, &ld, &pb, &sb };
        for (int w = 0; w < OU_WIN_N; w++) {
            const ou_wres_t *x = W[w];
            fprintf(g_wcsv, "%s,%s,%s,%d,%llu,%d,%llu,%llu,%llu,%.6g,%.6g",
                    g_run_id, c->cell_id, ou_window_name((ou_window_t)w),
                    x->pm.slices, (unsigned long long)x->pm.counted_ns,
                    (int)x->pb.n,
                    (unsigned long long)x->press_ops[OU_PG_FWD],
                    (unsigned long long)x->press_ops[OU_PG_REV],
                    (unsigned long long)x->press_exhausted,
                    x->pb.p50, x->pb.hot_p50);
            for (int e = 0; e < OU_SLOTS; e++)
                fprintf(g_wcsv, ",%.6g,%.6g", x->pm.cha_all[e], x->pm.cha_x[e]);
            for (int s = 0; s < OU_SOCKS; s++)
                for (int e = 0; e < OU_SLOTS; e++)
                    fprintf(g_wcsv, ",%.6g", x->pm.upi[s][e]);
            for (int s = 0; s < OU_SOCKS; s++)
                fprintf(g_wcsv, ",%.6g,%.6g", x->pm.imc_rd[s], x->pm.imc_wr[s]);
            fprintf(g_wcsv, "\n");
        }
        fflush(g_wcsv);
    }
    if (g_ucsv) {
        const ou_wres_t *W[OU_WIN_N] = { &sa, &pa, &ld, &pb, &sb };
        for (int w = 0; w < OU_WIN_N; w++)
            for (int s = 0; s < OU_SOCKS; s++)
                for (int b = 0; b < W[w]->pm.upi_nbox[s]; b++)
                    for (int e = 0; e < OU_SLOTS; e++) {
                        int nn = 0;
                        const plat_imc_evt_t *t = ou_upi_table(c->pass, &nn);
                        fprintf(g_ucsv, "%s,%s,%s,%d,%d,%s,%.6g\n",
                                g_run_id, c->cell_id,
                                ou_window_name((ou_window_t)w), s, b,
                                t ? t[e].name : "?", W[w]->pm.upi_box[s][b][e]);
                    }
        fflush(g_ucsv);
    }
}

/* ---- main --------------------------------------------------------------- */

static void write_headers(void)
{
    if (g_csv) ou_csv_header(g_csv);
    if (g_wcsv) {
        fprintf(g_wcsv, "run_id,cell_id,window,slices,counted_ns,probe_n,"
                        "press_fwd_ops,press_rev_ops,press_exhausted,"
                        "probe_p50_ns,probe_hot_p50_ns");
        for (int e = 0; e < OU_SLOTS; e++)
            fprintf(g_wcsv, ",cha_all_%d,cha_x_%d", e, e);
        for (int s = 0; s < OU_SOCKS; s++)
            for (int e = 0; e < OU_SLOTS; e++)
                fprintf(g_wcsv, ",upi_s%d_%d", s, e);
        for (int s = 0; s < OU_SOCKS; s++)
            fprintf(g_wcsv, ",imc_rd_s%d,imc_wr_s%d", s, s);
        fprintf(g_wcsv, "\n");
    }
    if (g_ucsv)
        fprintf(g_ucsv, "run_id,cell_id,window,socket,upi_box,event,delta\n");
}

/* THE RETIRED FLAGS OF THE clean-E CAMPAIGN, REFUSED BY NAME.
 *
 * plat_cli would reject them as unknown, but "unknown option" sends an
 * operator to `--help` to look for a typo. These flags did something specific
 * and the new spelling does something DIFFERENT, so the message has to say so:
 * `--press-lines-per-holder 24576` and `--press-lines-per-reader 24576` are
 * not the same run -- one direction had 8 holders and now has 16 readers.
 *
 * Silently accepting and ignoring them would be worse than either: the run
 * would proceed at the defaults and produce a plausible number for a
 * configuration nobody asked for. */
static int refuse_retired_flags(int argc, char **argv)
{
    static const struct { const char *old; const char *why; } DEAD[] = {
      { "--press-node",
        "both pools now have a FIXED node: fwd is node 0 (S1 readers read it), "
        "rev is node 1 (S0 readers read it). The direction IS the placement" },
      { "--fwd-holder-cpus",
        "there is no holder role. Use --fwd-reader-cpus (S1 cores)" },
      { "--fwd-consumer-cpus",
        "renamed AND resited: use --fwd-reader-cpus, which is on S1, not S0" },
      { "--rev-holder-cpus",
        "there is no holder role. Use --rev-reader-cpus (S0 cores)" },
      { "--rev-consumer-cpus",
        "renamed AND resited: use --rev-reader-cpus, which is on S0, not S1" },
      { "--press-lines-per-holder",
        "use --press-lines-per-reader; the per-core count is NOT carried over, "
        "the default rose from 24576 to 65536 because a cold read empties a "
        "24576-line shard mid-slice and `exhausted` voids the cell" },
      { "--probe-ops",
        "removed: it was declared but never read, so it silently did nothing. "
        "The probe free-runs the whole counted slice; use --micro-window-us "
        "and --probe-gap-ns to change how many samples that is" },
      { "--gate-press-cas",
        "the witness changed sign with the traffic class. Use "
        "--gate-press-imc-rd-lo / --gate-press-imc-rd-hi: a cold read must "
        "prove it REACHED memory, where the clean-E forward had to prove it "
        "did not" },
      { NULL, NULL }
    };
    int bad = 0;
    for (int i = 1; i < argc; i++)
        for (int k = 0; DEAD[k].old; k++) {
            size_t L = strlen(DEAD[k].old);
            if (strncmp(argv[i], DEAD[k].old, L) != 0) continue;
            if (argv[i][L] != '\0' && argv[i][L] != '=') continue;
            REFUSE("REFUSED: %s is retired with the clean-E pressure class.\n"
                   "         %s\n", DEAD[k].old, DEAD[k].why);
            bad = 1;
        }
    return bad ? -1 : 0;
}

int main(int argc, char **argv)
{
    if (refuse_retired_flags(argc, argv) != 0) return 1;
    /* OU_NA, not 0: a zero anchor would make the FIRST pass of every cell
     * compare its p_osb against a "measured" zero and fail G_PASS_MATCH. */
    for (int a = 0; a < OU_PASS_N; a++)
      for (int b = 0; b < OU_DIR_N; b++)
        for (int c = 0; c < OU_MAX_RATES; c++)
          for (int d = 0; d < OU_REG_N; d++) g_anchor[a][b][c][d] = OU_NA;
    for (int a = 0; a < OU_PASS_N; a++)
      for (int b = 0; b < OU_DIR_N; b++)
        for (int c = 0; c < OU_MAX_RATES; c++) g_delta_gdir[a][b][c] = OU_NA;

    g_ctx = exp_init(argc, argv, "osb_upi_bwlat_probe",
                     "UPI directional pressure x OSB probability bw-lat "
                     "(host-only; ds 2026-08-28-osb-upi-bwlat)",
                     OPTS, &PRE);
    if (!g_ctx) return 1;

    time_t tt = time(NULL);
    struct tm tmv;
    gmtime_r(&tt, &tmv);
    strftime(g_ts, sizeof g_ts, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    strftime(g_run_id, sizeof g_run_id, "ou%Y%m%d_%H%M%S", &tmv);
    plat_report_kv(g_ctx->rep, "run_id", "%s", g_run_id);
    plat_report_kv(g_ctx->rep, "timestamp_utc", "%s", g_ts);
    plat_report_kv(g_ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(g_ctx->rep, "schema_version", OU_SCHEMA_VERSION);
    plat_report_kv(g_ctx->rep, "host_only", "%s",
                   "no FPGA, no BAR, no TGEN, no BIOS or CSR write");

    /* ---- parse the axes ---------------------------------------------- */
    char why[256];
    if (ou_ladder_parse(g_rates, &g_ladder, why, sizeof why) < 0) {
        REFUSE("REFUSED: --rates: %s\n", why); return 1; }

    ou_plan_req_t q;
    memset(&q, 0, sizeof q);
    int tmpv[8];
    int n = parse_enum_list(g_dirs, ou_dir_of, tmpv, OU_DIR_N);
    if (n < 0) { REFUSE("REFUSED: --dirs\n"); return 1; }
    for (int i = 0; i < n; i++) q.dirs[i] = (ou_dir_t)tmpv[i];
    q.ndir = n;
    n = parse_enum_list(g_regimes, ou_regime_of, tmpv, OU_REG_N);
    if (n < 0) { REFUSE("REFUSED: --regimes\n"); return 1; }
    for (int i = 0; i < n; i++) q.regimes[i] = (ou_regime_t)tmpv[i];
    q.nreg = n;
    n = parse_enum_list(g_passes, ou_pass_of, tmpv, OU_PASS_N);
    if (n < 0) { REFUSE("REFUSED: --passes\n"); return 1; }
    for (int i = 0; i < n; i++) q.passes[i] = (ou_pass_t)tmpv[i];
    q.npass = n;
    q.ladder = &g_ladder;
    q.reps = g_reps;
    q.seed = (uint64_t)g_seed;

    if (ou_plan_build(&q, &g_matrix, why, sizeof why) < 0) {
        REFUSE("REFUSED: matrix: %s\n", why); return 1; }

    g_nhold = parse_cpus(g_cpu_holders, g_hold_cpu, OU_PROBE_MAX_HOLDERS,
                         g_hold_j, sizeof g_hold_j);
    g_nfwdr = parse_cpus(g_fwd_readers, g_fwdr, OU_PRESS_MAX_CORES,
                         g_fwdr_j, sizeof g_fwdr_j);
    g_nrevr = parse_cpus(g_rev_readers, g_revr, OU_PRESS_MAX_CORES,
                         g_revr_j, sizeof g_revr_j);
    if (g_nhold < 1 || g_nfwdr < 1 || g_nrevr < 1) {
        REFUSE("REFUSED: a cpu list did not parse (probe-holder=%d "
               "fwd-reader=%d rev-reader=%d)\n", g_nhold, g_nfwdr, g_nrevr);
        return 1; }

    plat_report_kv(g_ctx->rep, "probe_holder_cpus", "%s", g_hold_j);
    plat_report_kv(g_ctx->rep, "fwd_reader_cpus", "%s", g_fwdr_j);
    plat_report_kv(g_ctx->rep, "rev_reader_cpus", "%s", g_revr_j);
    plat_report_kv_int(g_ctx->rep, "fwd_readers", g_nfwdr);
    plat_report_kv_int(g_ctx->rep, "rev_readers", g_nrevr);
    plat_report_kv_int(g_ctx->rep, "press_lines_per_reader",
                       (long long)g_press_per_reader);
    plat_report_kv_int(g_ctx->rep, "cells", g_matrix.n);

    plat_report_say(g_ctx->rep, "PLAN %d cells, %d rate rungs, reps=%d, "
                    "phase=%s, seed=%lld\n",
                    g_matrix.n, g_ladder.n, g_reps, g_phase, g_seed);
    for (int i = 0; i < g_matrix.n && i < 8; i++)
        plat_report_say(g_ctx->rep, "  cell %2d: %s\n", i, g_matrix.c[i].cell_id);
    if (g_matrix.n > 8)
        plat_report_say(g_ctx->rep, "  ... %d more\n", g_matrix.n - 8);
    plat_report_say(g_ctx->rep, "WINDOW ORDER per cell: %s -> %s -> %s -> %s -> %s\n",
                    ou_window_name(OU_WIN_SOLO_A), ou_window_name(OU_WIN_PRESS_A),
                    ou_window_name(OU_WIN_LOADED), ou_window_name(OU_WIN_PRESS_B),
                    ou_window_name(OU_WIN_SOLO_B));
    for (int p = 0; p < q.npass; p++)
        ou_pmon_dump_tables(stdout, q.passes[p]);

    /* THE TRAFFIC CONTRACT, PRINTED IN FULL -- including the two SIEVES and
     * the fact that they are judged on different sides. This block exists so
     * that "did we sieve the fwd pool against the requester side or the home
     * side?" is answerable by reading one screen of a dry run instead of by
     * reading build_pools(). */
    plat_report_say(g_ctx->rep,
        "PRESSURE = PEER-MEMORY COLD READ (ds 3.2). `fwd`/`rev` name the "
        "REQUEST direction; the 64 B data comes back the other way.\n"
        "  fwd: readers=S1 (%d cores), memory_home=S0 (node 0), "
        "request=S1->S0, data=S0->S1, %lld lines/reader\n"
        "       sieve: requester-side (S1) CHA not in {%d, %d}\n"
        "  rev: readers=S0 (%d cores), memory_home=S1 (node %d), "
        "request=S0->S1, data=S1->S0, %lld lines/reader\n"
        "       sieve: home-side (S1) CHA not in {%d, %d}\n"
        "  THE TWO SIEVES ARE JUDGED ON DIFFERENT SIDES. `rev` collides with "
        "CHA X as a HOME; `fwd` collides with it as the REQUESTER-SIDE PROXY, "
        "because a core reading peer memory goes through its own socket's "
        "hash-selected CHA first. Physical disjointness of node 0 and node 1 "
        "does not prevent the second one.\n"
        "  x axis = returned-data TxL_FLITS.ALL_DATA at the TARGET socket "
        "(fwd -> S0 Tx, rev -> S1 Tx); the request witness is NON_DATA at the "
        "READER's socket (fwd -> S1 Tx, rev -> S0 Tx).\n"
        "  CONFOUND, on the record: a peer-memory read loads the target "
        "socket's iMC. `rev` therefore loads S1 -- the DRAM holding the "
        "probe's directory -- and the HitMe control cannot subtract that, "
        "because the HitMe arm never reads the directory. p_osb is the only "
        "discriminator.\n",
        g_nfwdr, (long long)g_press_per_reader, g_cha_x, g_cha_z,
        g_nrevr, g_node_s1, (long long)g_press_per_reader, g_cha_x, g_cha_z);

    if (g_ctx->dry_run) {
        plat_report_say(g_ctx->rep,
            "DRY RUN: no hugepage, no MSR write, no counter opened.\n");
        exp_finish(g_ctx);
        return 0;
    }

    if (!topo_ok(why, sizeof why)) {
        REFUSE("REFUSED (G_TOPO): %s\n", why); exp_finish(g_ctx); return 1; }

    /* ---- the machine -------------------------------------------------- */
    /* Prefetchers OFF for every core this run drives: the pressure actor is a
     * bandwidth actor, and exp_init has already registered the restore of the
     * AS-FOUND value on exit and on SIGINT/SIGTERM. */
    int allcpu[96], nall = 0;
    allcpu[nall++] = g_cpu_pre; allcpu[nall++] = g_cpu_req;
    allcpu[nall++] = g_cpu_ctrl;
    for (int i = 0; i < g_nhold; i++) allcpu[nall++] = g_hold_cpu[i];
    for (int i = 0; i < g_nfwdr; i++) allcpu[nall++] = g_fwdr[i];
    for (int i = 0; i < g_nrevr; i++) allcpu[nall++] = g_revr[i];
    long long pf0 = plat_cpu_prefetch_read(g_cpu_req);
    plat_report_kv_int(g_ctx->rep, "msr_1a4_before_run", pf0);
    for (int i = 0; i < nall; i++) plat_cpu_prefetch_off(allcpu[i]);

    /* BOTH windows are 1 GiB pages, and that is a requirement of the sieve,
     * not a performance choice: this rig's PA->CHA artifact has no high
     * table, so plat_addr_cha_of() is only valid inside the ONE 1 GiB window
     * its base_pa names. A 2 MiB-backed node-0 buffer would scatter across
     * hundreds of windows and every requester-side CHA prediction in it would
     * be a guess. */
    if (plat_buf_alloc(&g_buf1, GIB, g_node_s1, PLAT_PAGE_1G) != 0) {
        REFUSE("REFUSED: 1 GiB hugepage on node %d\n", g_node_s1);
        exp_finish(g_ctx); return 1;
    }
    if (plat_buf_alloc(&g_buf0, GIB, 0, PLAT_PAGE_1G) != 0) {
        REFUSE("REFUSED: 1 GiB hugepage on node 0 (the fwd pool)\n");
        exp_finish(g_ctx); return 1;
    }
    if (map_setup() != 0)   { exp_finish(g_ctx); return 1; }
    if (map0_setup() != 0)  { exp_finish(g_ctx); return 1; }
    if (build_pools() != 0) { exp_finish(g_ctx); return 1; }

    char fpath[512];
    if (g_ctx->out_dir) {
        snprintf(fpath, sizeof fpath, "%s/result.csv", g_ctx->out_dir);
        g_csv = fopen(fpath, "w");
        g_wcsv = plat_report_raw_data(g_ctx->rep, "windows.csv");
        g_ucsv = plat_report_raw_data(g_ctx->rep, "upi_boxes.csv");
    }
    write_headers();

    char msrp[64];
    snprintf(msrp, sizeof msrp, "/dev/cpu/%d/msr", g_cpu_req);
    g_freq_fd = open(msrp, O_RDONLY);

    /* ---- the actors --------------------------------------------------- */
    ou_press_cfg_t pc;
    memset(&pc, 0, sizeof pc);
    pc.seed = (uint64_t)g_seed;
    pc.pin_freq = 1;
    pc.g[OU_PG_FWD].enabled = 1;
    pc.g[OU_PG_FWD].nreader = g_nfwdr;
    memcpy(pc.g[OU_PG_FWD].reader_cpu, g_fwdr, sizeof g_fwdr);
    pc.g[OU_PG_FWD].lines = g_fwd_pool; pc.g[OU_PG_FWD].n = g_fwd_n;
    pc.g[OU_PG_REV].enabled = 1;
    pc.g[OU_PG_REV].nreader = g_nrevr;
    memcpy(pc.g[OU_PG_REV].reader_cpu, g_revr, sizeof g_revr);
    pc.g[OU_PG_REV].lines = g_rev_pool; pc.g[OU_PG_REV].n = g_rev_n;

    ou_probe_cfg_t bc;
    memset(&bc, 0, sizeof bc);
    bc.cpu_pre = g_cpu_pre; bc.cpu_req = g_cpu_req; bc.pin_freq = 1;
    bc.nholder = g_nhold;
    memcpy(bc.cpu_holder, g_hold_cpu, sizeof g_hold_cpu);
    bc.lines = g_probe_pool; bc.nlines = g_probe_n;
    bc.ctl_line = g_ctl_line;

    ou_pmon_cfg_t mc = { .home_sock = 1, .cha_x = g_cha_x, .want_imc = 1 };
    g_pm = ou_pmon_open(&mc);
    if (!g_pm) { REFUSE("REFUSED: ou_pmon_open (CHA MSR unavailable?)\n");
                 exp_finish(g_ctx); return 1; }

    g_pr = ou_probe_open(&bc);
    if (!g_pr) { REFUSE("REFUSED: ou_probe_open\n"); exp_finish(g_ctx); return 1; }

    /* THE PRESSURE ACTOR IS ALWAYS ARMED, even for `off`: the direction axis
     * chooses which group RUNS, and keeping the threads alive means the `off`
     * arm has the same thread population as the loaded ones. */
    g_ps = ou_press_open(&pc);
    if (!g_ps) { REFUSE("REFUSED: ou_press_open\n"); exp_finish(g_ctx); return 1; }

    plat_cpu_pin_and_ramp(g_cpu_ctrl);

    /* ---- THE THROWAWAY WARM-UP WINDOW --------------------------------- */
    /*
     * ou_press_open() and ou_probe_open() return as soon as their threads are
     * CREATED. Each of those ~36 threads then runs plat_cpu_pin_and_ramp(),
     * which is a millisecond of real memory traffic per thread, and it happens
     * CONCURRENTLY WITH WHATEVER RUNS NEXT.
     *
     * MEASURED 2026-08-28 (ou_smoke1): the first window of the run recorded
     * 2.39 M all-CHA OSB events and 4.6 M socket-1 read CAS against later
     * windows' ~2.5 k and ~4.6 k -- a factor of a thousand -- and collected
     * 205 probe samples where every later window collected ~430. That window
     * was the ramp, not the measurement, and it was cell 0's `solo_before`,
     * i.e. one half of cell 0's own baseline.
     *
     * So one full window is run and DISCARDED first. Running it (rather than
     * sleeping) is the point: it drives the same rearm, the same stations and
     * the same counter path, so every thread is past its ramp and every page
     * is faulted before the first recorded number.
     */
    {
        ou_wres_t warm;
        ou_rate_t parked = { "parked", 0.0, 1, 0 };
        plat_report_say(g_ctx->rep,
            "WARM-UP: two discarded windows, one per regime (the actors' "
            "threads ramp their cores AFTER pthread_create returns, and the "
            "HitMe arm's first cell otherwise meets a cold entry structure -- "
            "MEASURED 2026-08-28, the run's first hitme cell read 2.50 osb, "
            "1.50 snoop and 0.41 dir per op where every later parked hitme "
            "cell read 2.0, 1.0 and 0.0)\n");
        ou_rate_t unpaced = { "unpaced", -1.0, 0, 1 };
        for (int rg = 0; rg < OU_REG_N; rg++) {
            run_window((ou_regime_t)rg, OU_DIR_OFF, &parked, 1, 0, &warm);
            plat_report_say(g_ctx->rep, "  warm-up %-6s parked  %llu samples\n",
                            ou_regime_name((ou_regime_t)rg),
                            (unsigned long long)warm.pb.n);
            /* AND ONE LOADED WINDOW, bidir so BOTH pressure groups run. The
             * first pressure window of a run is slower than the ones after
             * it -- measured 2026-08-28, a `rev` cell's first bracket ran at
             * 244 M ops/s where its loaded window and second bracket ran at
             * 305 and 310, which is a 25 % mismatch between the two halves of
             * its own subtraction and duly failed G_RATE_MATCH. */
            run_window((ou_regime_t)rg, OU_DIR_BIDIR, &unpaced, 1, 1, &warm);
            plat_report_say(g_ctx->rep,
                            "  warm-up %-6s bidir   %llu samples, "
                            "fwd %llu / rev %llu pressure ops\n",
                            ou_regime_name((ou_regime_t)rg),
                            (unsigned long long)warm.pb.n,
                            (unsigned long long)warm.press_ops[OU_PG_FWD],
                            (unsigned long long)warm.press_ops[OU_PG_REV]);
        }
    }

    /* ---- run ---------------------------------------------------------- */
    ou_pass_t cur = OU_PASS_N;
    for (int i = 0; i < g_matrix.n; i++) {
        const ou_cell_t *c = &g_matrix.c[i];
        if (c->pass != cur) {
            if (ou_pmon_program(g_pm, c->pass) != 0) {
                REFUSE("REFUSED: ou_pmon_program(%s)\n", ou_pass_name(c->pass));
                break;
            }
            cur = c->pass;
        }
        run_cell(c);
    }

    /* ---- the frozen-gap witness --------------------------------------- */
    ou_win_t frz;
    ou_pmon_frozen_read(g_pm, &frz);
    plat_report_kv_dbl(g_ctx->rep, "frozen_gap_ns", (double)frz.counted_ns);
    plat_report_kv_dbl(g_ctx->rep, "frozen_gap_cha0", frz.cha_all[0]);
    plat_report_kv_dbl(g_ctx->rep, "frozen_gap_upi_s1_1", frz.upi[1][1]);
    plat_report_say(g_ctx->rep,
        "FROZEN-GAP WITNESS (what moved with the shutter CLOSED, over the\n"
        "whole run; it answers whether MSR 0x2ff0 gates the perf uncore --\n"
        "the CHA half must be ~0 by construction, the UPI half is the test):\n"
        "  frozen wall %.3f s | cha_all[0] %.0f | upi S1 slot1 %.0f\n",
        (double)frz.counted_ns / 1e9, frz.cha_all[0], frz.upi[1][1]);

    plat_report_kv_int(g_ctx->rep, "cells_rejected", g_fails);
    plat_report_say(g_ctx->rep, "DONE: %d cells, %d rejected\n",
                    g_matrix.n, g_fails);

    if (g_csv) fclose(g_csv);
    if (g_freq_fd >= 0) close(g_freq_fd);
    ou_probe_close(g_pr);
    ou_press_close(g_ps);
    ou_pmon_close(g_pm);
    plat_buf_free(&g_buf0);
    plat_buf_free(&g_buf1);
    free(g_probe_pool); free(g_fwd_pool); free(g_rev_pool);

    int rc = exp_finish(g_ctx);
    if (g_strict && g_fails) return 2;
    return rc ? 1 : 0;
}
