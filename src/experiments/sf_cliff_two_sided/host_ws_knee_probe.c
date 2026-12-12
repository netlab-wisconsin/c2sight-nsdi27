/**
 * File: src/experiments/sf_cliff_two_sided/host_ws_knee_probe.c
 * Author: Peichen Guo
 * Description:
 *   Host per-physical-core working-set knee sweep, with a device RdShared
 *   hit-loop as the victim.  Experiment plan:
 *   doc/opened_issues/sf_cliff_two_sided/host_ws_knee_device_hit_loop_plan.zh.md
 *
 *   WHAT IT MEASURES.  A host antagonist (32 physical cores on the device's
 *   socket, 2 SMT workers each) walks a per-core active prefix W of a
 *   never-reallocated 4 MiB range, while the device runs a 256 KiB RdShared
 *   hit-loop against the DCOH host-memory cache.  When host SF entries start
 *   evicting the device's Shared lines, the host sends H2D invalidations and
 *   the device's hits stop being hits.  W sweeps 1 MiB -> 4 MiB in 256 KiB
 *   steps; the x axis is per PHYSICAL core, never per SMT thread.
 *
 *   THE PER-CORE SEMANTIC.  Physical core i owns [host_base[i], host_base[i]+4M).
 *   Its two SMT workers jointly walk the same active prefix W: smt=0 touches
 *   the even 64 B lines, smt=1 the odd ones (stride 128 B per pair), so the
 *   core's real footprint is exactly W and the 2 MiB L2 boundary sits on the
 *   x axis at W = 2 MiB.  The naive form (--ws-bytes 64*W across 64 threads)
 *   would give every SMT thread its own W and shift the knee by 2x.
 *
 *   THE STATE MACHINE (plan section 5), one process owning everything:
 *     preflight  - topology (32 cores x 2 online SMT from sysfs), uncore pin,
 *                  PMON unfreeze, host+device buffers with a disjoint-PA
 *                  proof, 64 workers spawned but parked
 *     per rep    - alternating W order and mode order; solo anchors before
 *                  and after the W ladder; per W: publish W, release workers,
 *                  sleep warmup, one cell per mode, park workers
 *     post       - restore uncore, finish manifest
 *
 *   Each cell: cold (tgen_ext_flush_host + CLFLUSH), warm 64 loops, then the
 *   measured pass (512 loops serialized for lat / 16384 open-loop for bw),
 *   bracketed by the H2D request-channel counters (bw_h2d) and per-worker
 *   host progress.  BSTAT identity + achieved rate ride the measured pass.
 *
 *   OUTPUT (plan section 6): run_manifest.json, raw.csv (43 columns, names
 *   fixed by the plan), raw/<case>.log.  summary.csv + the figure + the knee
 *   text + the sanity checks are produced from raw.csv by
 *   python/experiments/sf_cliff_two_sided/plot_host_ws_knee.py.
 *
 *   THE OFFERED RATE (schema 2; spec
 *   doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §3.1).  The 2026-08-14
 *   run let the 64 workers run free, so every step of W also changed how fast
 *   the host issued: two independent variables on one x axis.
 *   --host-rate-gib-s R now holds the antagonist at a FIXED aggregate offered
 *   rate.  Each worker owns an L0 issue-paced bucket (plat_pace.h) with R/64
 *   of it; one token is one unrolled iteration, i.e. 8 lines of that worker's
 *   phase.  -1 keeps the free-running ladder.  Debt is rebased, not banked,
 *   so a worker that cannot keep up reads BELOW target and rate_ok says so.
 *   The antagonist CPUs' HW prefetchers go off by default (--host-prefetch
 *   off).  The 2026-08-14 run left them ON, so only an `--host-prefetch on`
 *   ladder is the same construction as that run.
 */

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include <immintrin.h>

#include "exp.h"
#include "avmm.h"
#include "hdm_discover.h"
#include "traffic_generator.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_pace.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_host.h"
#include "bandwidth/bw_pmon.h"
#include "bandwidth/bw_tgen.h"
#include "hwk_walk.h"

#define HWK_MAX_PAIRS       64
#define HWK_LINE            64u
#define HWK_WALK_STRIDE    (8 * HWK_LINE) /* 8 complete cache lines/iteration */
#define HWK_WARM_LOOPS      64           /* plan section 4                     */
#define HWK_DEV_MAX_TIMES   262144       /* guards the 32-bit cycle counter    */
#define HWK_PLD_HZ          400000000.0
#define HWK_HP               (2ULL << 20)   /* hugepage size, bytes            */
/* discover_pairs() refuses anything but 32 physical cores x 2 SMT, so the
 * pacer's per-worker share is computed against this count before topology
 * discovery runs (the dry run prints it too). */
#define HWK_REQ_CORES        32
#define HWK_REQ_THREADS      64          /* legacy 32 cores x 2 SMT default */
#define HWK_MAX_WS_POINTS    64

/* Spec 2026-09-11 fixed-rate-ws-rerun §3.1 and §7.1. */
#define HWK_SCHEMA_VERSION   3
/* One pacer token = one unrolled iteration of hwk_worker_fn = 8 lines of
 * this worker's phase.  NOT A KNOB: it is the size of the loop body, and it is
 * recorded in the manifest so the offered-load granularity can be read back. */
#define HWK_TOKEN_LINES      8
_Static_assert(HWK_TOKEN_LINES * HWK_LINE == HWK_WALK_STRIDE,
               "one pacer token must be exactly one unrolled iteration");
#define HWK_RATE_LO          0.95   /* host_rate_ratio band, spec §3.1 item 6 */
#define HWK_RATE_HI          1.05
#define HWK_WORKER_RATIO_MIN 0.90   /* slowest worker vs its R/64 share       */

/* One physical core: its two SMT thread ids, ascending. */
typedef struct {
    int cpu[2];
} hwk_pair_t;

/* Fixed experimental parameters (plan section 2). */
#define HWK_WS_START_DEFAULT    1048576ULL
#define HWK_WS_END_DEFAULT      4194304ULL
#define HWK_WS_STEP_DEFAULT     262144ULL
#define HWK_MAX_WS_DEFAULT      4194304ULL
#define HWK_WINDOW_DEFAULT      262144ULL
#define HWK_WARMUP_S_DEFAULT    7.0
#define HWK_M_LAT_DEFAULT       512
#define HWK_M_BW_DEFAULT        16384
#define HWK_REPS_DEFAULT        5

#define HWK_CSV_HEADER \
    "schema_version,run_id,rep,order_index,arm,mode,host_ws_bytes," \
    "host_ws_kib,host_total_ws_bytes,host_total_ws_mib,host_socket," \
    "host_node,host_physical_cores,host_threads,host_cpu_list," \
    "host_range_policy,device_target,device_hint,device_window_bytes," \
    "device_lines,device_loops,device_ports,serialize,started_utc," \
    "ended_utc,rc,overlap_frac,host_seconds,host_completed_lines," \
    "host_gib_s,host_min_worker_gib_s,host_max_worker_gib_s," \
    "device_completed_ops,device_hw_seconds,device_wall_seconds," \
    "device_complete_mops,latency_ns_avg,bw_gib_s,bstat_ok,h2d_cxldp," \
    "h2d_cxlcm,h2d_per_op,cha_sf_evict,cha_llc_victims,cha_sf_lookup_e," \
    "cha_sf_lookup_s,notes," \
    /* --- schema 2, spec 2026-09-11 §7.1: appended, nothing renamed --- */ \
    "host_rate_gib_s_target,host_rate_ratio,host_min_worker_ratio,rate_ok," \
    "host_saturated,host_prefetch," \
    /* --- schema 3, spec 2026-09-12 §7: appended; unavailable = empty --- */ \
    "host_threads_per_core,host_walk_version,host_walk_stride_bytes," \
    "host_walk_bytes_per_iter,host_measure_seconds,host_measure_load_bytes," \
    "host_measure_min_worker_bytes,host_measure_max_worker_bytes," \
    "host_load_gib_s,host_progress_quantum_bytes,h2d_measure_cxldp," \
    "h2d_measure_cxlcm,h2d_measure_seconds,h2d_req_s,h2d_req_per_op," \
    "device_bw_wall_gib_s,device_hw_duty,device_bw_axi_mean_ns," \
    "bstat_cycles,bstat_ar_valid_p1,bstat_ar_stall_p1,bstat_ar_fire_p1," \
    "bstat_r_fire_p1,bstat_rd_inflight_acc,bstat_rd_inflight_max," \
    "bstat_inflight_underflow,cha_measure_seconds,gate_flags"

/* ------------------------------------------------------------------ */
/* CHA PMON (--cha-pmon), added 2026-08-17                             */
/*                                                                     */
/* WHY: host_ws_knee.md s5 blind spot 3 — this probe carried no host-  */
/* side witness at all, so the damage staircase could not be attributed */
/* to a host structure.  The two live hypotheses (cross_rig doc s0)     */
/* predict DIFFERENT counters, and both are in one 4-slot group:        */
/*                                                                     */
/*   A "set-level SF eviction"  -> SF_EVICTION tracks the 2.75 / 3.5    */
/*                                 bumps and is flat at 3.875           */
/*   B "host memory-path congestion" -> LLC_VICTIMS jumps at 3.875      */
/*                                 (host lines start leaving for DRAM)  */
/*                                 while SF_EVICTION stays smooth       */
/*                                                                     */
/* Only 4 CHA counters exist per box, so this is one group and not a    */
/* menu; the TOR residency pair (bw_pmon's TORQ group) is the follow-up */
/* if B wins and needs localizing.                                      */
/*                                                                     */
/* WINDOW: the shutter is open around the MEASURED PASS ONLY — tighter  */
/* than the H2D bracket, which spans cold+warm+measured (s5 blind spot  */
/* 2).  The two witnesses therefore have different denominators on      */
/* purpose; do not divide one by the other.                             */
/*                                                                     */
/* WORK-IDLE: no extra idle pass is added.  The sweep already runs      */
/* solo_before / co / solo_after at every W with the same device        */
/* stream, so the solo cells ARE the idle window and the host's         */
/* contribution is (co - solo) at the same W.  Raw per-cell counts go   */
/* in the CSV; the subtraction belongs to the analysis, not here.       */
/* ------------------------------------------------------------------ */
#define HWK_LOOKUP_EXT  (0x1FE0ULL << 32)   /* any request, all sources —
                                             * REQUIRED for LLC_LOOKUP, see
                                             * reference_llc_lookup_state_umask */
#define HWK_UM_SF_EVICTION  0x07
#define HWK_UM_LLC_VICTIMS  0x0F
#define HWK_UM_SF_S         0x02
#define HWK_UM_SF_E         0x04

enum { HWK_SLOT_SF_EVICT = 0, HWK_SLOT_LLC_VICTIMS, HWK_SLOT_SF_E,
       HWK_SLOT_SF_S, HWK_NSLOTS };

static const plat_cha_evt_t HWK_CHA_EVTS[HWK_NSLOTS] = {
    { "SF_EVICTION",      CHA_EV_SF_EVICTION, HWK_UM_SF_EVICTION, 0 },
    { "LLC_VICTIMS",      CHA_EV_LLC_VICTIMS, HWK_UM_LLC_VICTIMS, 0 },
    { "LLC_LOOKUP.SF_E",  CHA_EV_LLC_LOOKUP,  HWK_UM_SF_E, HWK_LOOKUP_EXT },
    { "LLC_LOOKUP.SF_S",  CHA_EV_LLC_LOOKUP,  HWK_UM_SF_S, HWK_LOOKUP_EXT },
};

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *bdf;
    int         host_socket;
    int         host_node;
    const char *host_cpu_pairs;      /* optional "a:b,c:d,..." override */
    const char *host_ws_start;       /* "1M" style, parsed below        */
    const char *host_ws_end;
    const char *host_ws_step;
    const char *host_ws_list;          /* explicit, comma-separated W ladder */
    const char *host_max_ws;
    const char *host_range_policy;
    double      host_warmup_s;
    const char *device_target;       /* "dram:<node>"                   */
    const char *device_hint;
    const char *device_window;
    int         m_lat;
    int         m_bw;
    int         reps;
    int         pin_uncore;
    const char *h2d_witness;         /* "auto" | "off"                  */
    int         force_shared;
    int         cha_pmon;            /* arm the 4-slot CHA group        */
    /* Spec 2026-09-11 §3.1 item 5.  REQUIRED: NAN means "not given" and is
     * refused; -1 = unpaced; 0 is refused ("no traffic" is ballast). */
    double      host_rate_gib_s;     /* aggregate offered rate, GiB/s   */
    const char *host_prefetch;       /* "off" | "on", antagonist CPUs   */
    /* Spec 2026-09-11 rev 4: the antagonist's page policy. "2m" = 2 MiB
     * hugetlb, the 2026-08-14 construction; "4k" = 4 KiB pages faulted in a
     * seeded random order (bw_alloc_scatter4k). With 2 MiB pages each core's
     * first 2 MiB is ONE page, and the measured CHA hash sends one SF set of
     * one 2 MiB page to only 16 of the 32 slices, so how much of the SF the
     * prefix can use depends on how the pool happened to be laid out. The
     * device victim is always 2 MiB: a 4 KiB-scattered window thrashes the
     * DCOH. */
    const char *host_page;           /* "2m" | "4k"                     */
    long long   host_page_seed;      /* the 4k fault-order seed         */
    int         host_threads_per_core; /* 1 or 2; default keeps old mode */
    int         cha_witness_pass;

    /* resolved */
    uint64_t ws_start, ws_end, ws_step, max_ws, window_bytes;
    uint64_t ws_values[HWK_MAX_WS_POINTS];
    int      nws;
    int      device_node;
} cfg_t;

static uint64_t parse_size(const char *s)
{
    if (!s || !*s) return 0;
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    while (end && (*end == ' ' || *end == '\t')) end++;
    uint64_t mult = 1;
    if (end && *end) {
        if      (*end == 'K' || *end == 'k') mult = 1024ULL;
        else if (*end == 'M' || *end == 'm') mult = 1024ULL * 1024;
        else if (*end == 'G' || *end == 'g') mult = 1024ULL * 1024 * 1024;
        else return 0;
        end++;
        if (*end == 'i' || *end == 'B') end++;   /* allow "1MiB", "256KB" */
        if (*end && *end != ' ' && *end != '\t') return 0;
    }
    if (errno || v <= 0) return 0;
    return (uint64_t)(v * (double)mult);
}

/* The schema-3 campaign has a deliberately non-uniform tail (4.5, 5, 6,
 * 8 MiB).  Keep the old start/end/step flags for historical ladders, but
 * resolve both forms into one ordered list before any allocation. */
static int parse_ws_list(const char *s, uint64_t *out, int cap)
{
    char buf[4096];
    int n = 0;
    if (!s || !*s || !out || cap <= 0) return -1;
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *tok = strtok(buf, ", \t\n"); tok;
         tok = strtok(NULL, ", \t\n")) {
        uint64_t v;
        if (n == cap || !(v = parse_size(tok)) || v % HWK_LINE ||
            (n && v <= out[n - 1])) return -1;
        out[n++] = v;
    }
    return n > 0 ? n : -1;
}

static void resolve_default_ladder(cfg_t *cfg)
{
    cfg->nws = 0;
    for (uint64_t w = cfg->ws_start; w <= cfg->ws_end;
         w += cfg->ws_step) {
        if (cfg->nws == HWK_MAX_WS_POINTS) break;
        cfg->ws_values[cfg->nws++] = w;
        if (w == cfg->ws_end) break; /* protects unsigned increment */
    }
}

/* ------------------------------------------------------------------ */
/* sysfs topology                                                      */
/* ------------------------------------------------------------------ */

static int read_sysfs_first_int(const char *path, int *out)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    if (v < 0) return -1;
    *out = v;
    return 0;
}

static int cpu_online(int cpu)
{
    char path[192];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
    int v = 1;
    /* A missing "online" file means the cpu exists and is online. */
    if (read_sysfs_first_int(path, &v) != 0) return 1;
    return v == 1;
}

/* Parse "a,b,c-d" into @out; returns the count, or -1 on garbage. */
static int parse_cpulist(const char *line, int *out, int max)
{
    int n = 0;
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *tok = strtok(buf, ", \t\n"); tok && n < max;
         tok = strtok(NULL, ", \t\n")) {
        char *dash = strchr(tok, '-');
        if (dash) {
            int lo = atoi(tok), hi = atoi(dash + 1);
            if (lo < 0 || hi < lo || hi - lo + 1 > max - n) return -1;
            for (int c = lo; c <= hi; c++) out[n++] = c;
        } else {
            out[n++] = atoi(tok);
        }
    }
    return n;
}

/* Discover the SMT pairs of @node's socket from sysfs: every physical core
 * appears as the first entry of its own thread_siblings_list.  A pair must
 * have exactly two ONLINE members.  Refuses (returns -1) on anything that
 * does not match the plan's 32 cores x 2 threads picture. */
static int discover_pairs(int node, hwk_pair_t *pairs, int max,
                          int *out_npairs, int *out_nthreads)
{
    char path[192], line[4096];
    int  all[1024];
    int  nall = 0;

    snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", node);
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "REFUSED: cannot read %s (is node %d the device socket?)\n",
                path, node);
        return -1;
    }
    if (fgets(line, sizeof(line), f)) nall = parse_cpulist(line, all, 1024);
    fclose(f);
    if (nall <= 0) {
        fprintf(stderr, "REFUSED: node %d has no cpus\n", node);
        return -1;
    }

    int npairs = 0;
    for (int i = 0; i < nall; i++) {
        int firstsib = all[i];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
                 all[i]);
        if (read_sysfs_first_int(path, &firstsib) != 0) {
            fprintf(stderr, "REFUSED: no SMT topology for cpu%d\n", all[i]);
            return -1;
        }
        if (firstsib != all[i]) continue;     /* not the head of its core */

        /* Collect the whole core, verify exactly 2 online siblings. */
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
                 all[i]);
        FILE *sf = fopen(path, "r");
        if (!sf || !fgets(line, sizeof(line), sf)) {
            if (sf) fclose(sf);
            fprintf(stderr, "REFUSED: cannot read siblings of cpu%d\n", all[i]);
            return -1;
        }
        fclose(sf);
        int sibs[8];
        int ns = parse_cpulist(line, sibs, 8);
        if (ns != 2) {
            fprintf(stderr, "REFUSED: physical core of cpu%d has %d threads "
                    "(expected 2)\n", all[i], ns);
            return -1;
        }
        for (int k = 0; k < ns; k++) {
            if (!cpu_online(sibs[k])) {
                fprintf(stderr, "REFUSED: cpu%d is offline\n", sibs[k]);
                return -1;
            }
        }
        if (npairs >= max) {
            fprintf(stderr, "REFUSED: more physical cores than %d\n", max);
            return -1;
        }
        pairs[npairs].cpu[0] = sibs[0] < sibs[1] ? sibs[0] : sibs[1];
        pairs[npairs].cpu[1] = sibs[0] < sibs[1] ? sibs[1] : sibs[0];
        npairs++;
    }

    *out_npairs = npairs;
    *out_nthreads = npairs * 2;
    return 0;
}

/* Validate a CLI-given pair list against sysfs: each pair must be one
 * physical core (its two members must be siblings of each other) and both
 * members online. */
static int verify_cli_pairs(hwk_pair_t *pairs, int n)
{
    for (int i = 0; i < n; i++) {
        int a = pairs[i].cpu[0], b = pairs[i].cpu[1];
        char path[192], line[4096];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", a);
        FILE *f = fopen(path, "r");
        if (!f || !fgets(line, sizeof(line), f)) {
            if (f) fclose(f);
            fprintf(stderr, "REFUSED: cannot verify cpu%d\n", a);
            return -1;
        }
        fclose(f);
        int sibs[8];
        int ns = parse_cpulist(line, sibs, 8);
        int found = 0;
        for (int k = 0; k < ns; k++) if (sibs[k] == b) found = 1;
        if (!found) {
            fprintf(stderr, "REFUSED: cpus %d and %d are not SMT siblings\n",
                    a, b);
            return -1;
        }
        if (!cpu_online(a) || !cpu_online(b)) {
            fprintf(stderr, "REFUSED: cpu %d or %d is offline\n", a, b);
            return -1;
        }
    }
    return 0;
}

/* Parse "--host-cpu-pairs a:b,c:d,..." into @pairs. */
static int parse_cli_pairs(const char *s, hwk_pair_t *pairs, int max, int *out_n)
{
    int n = 0;
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *tok = strtok(buf, ", \t\n"); tok && n < max;
         tok = strtok(NULL, ", \t\n")) {
        char *colon = strchr(tok, ':');
        if (!colon) return -1;
        *colon = 0;
        pairs[n].cpu[0] = atoi(tok);
        pairs[n].cpu[1] = atoi(colon + 1);
        n++;
    }
    if (n <= 0) return -1;
    *out_n = n;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Device exclusivity                                                   */
/* ------------------------------------------------------------------ */

static const char *HWK_EXCLUSIVE_COMMS[] = {
    "bw_run", "cacheline_state", "coh_runner", "tgen_test",
    "clst_monitor", "cha_monitor", "cha_hash_probe", "dcoh_dir_probe",
    "hdm_xsocket_sno", "hdm_pingpong_pe", "tgen_run",
    "host_ws_knee_pro", "bw_sweep", "bw_contention",
};
#define HWK_N_EXCLUSIVE (sizeof(HWK_EXCLUSIVE_COMMS) / sizeof(*HWK_EXCLUSIVE_COMMS))

/* One TGEN task FSM, one CLST counter set, one uncore-PMON freeze bit.  Two
 * processes on the device = a power cycle.  Mirror of
 * bw_sweep.py's preflight_exclusive().  comm names are truncated to 15
 * characters by the kernel, so the table is written truncated. */
static int exclusivity_check(int force, pid_t self_pid)
{
    if (force) {
        printf("[exclusive] --force-shared: skipping device-exclusivity check\n");
        return 0;
    }
    char path[192], comm[64];
    for (long pid = 1; pid < 1000000L; pid++) {
        snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(comm, sizeof(comm), f)) { fclose(f); continue; }
        fclose(f);
        comm[strcspn(comm, "\n")] = 0;
        if ((pid_t)pid == self_pid) continue;
        for (size_t e = 0; e < HWK_N_EXCLUSIVE; e++) {
            if (strcmp(comm, HWK_EXCLUSIVE_COMMS[e]) == 0) {
                fprintf(stderr,
                    "REFUSED: another device driver is running (pid %ld, comm %s).\n"
                    "  Two processes on the one TGEN FSM wedge it past every "
                    "software recovery; a power cycle is "
                    "the only exit.\n"
                    "  If that process is a zombie or otherwise known dead, "
                    "re-run with --force-shared.\n",
                    pid, comm);
                return -1;
            }
        }
    }
    printf("[exclusive] no other device process found\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Hugepages + uncore pin                                              */
/* ------------------------------------------------------------------ */

/* Ensure node @node has >= @need_bytes of 2 MiB hugepages free.  Writes the
 * sysfs knob only when the current count is short (the knob is sticky; a
 * zeroing write would tear down somebody else's pages).  Best effort — the
 * allocation itself fails loudly if this cannot deliver. */
static void reserve_hugepages(int node, uint64_t need_bytes)
{
    char path[192];
    snprintf(path, sizeof(path),
             "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/"
             "nr_hugepages", node);
    int cur = -1;
    if (read_sysfs_first_int(path, &cur) != 0 || cur < 0) {
        fprintf(stderr, "[warn] cannot read %s — hugepage state unknown\n", path);
        return;
    }
    int need = (int)((need_bytes + HWK_HP - 1) / HWK_HP) + 32;
    if (cur >= need) return;
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[warn] cannot write %s (need %d, have %d)\n",
                path, need, cur);
        return;
    }
    fprintf(f, "%d\n", need);
    fclose(f);
    printf("[hugepages] node%d: %d -> %d x 2MiB\n", node, cur, need);
}

/* Pin (or restore) the uncore clock: MSR 0x620 = 0x1717 (2.3 GHz) and the
 * stock 0x817.  Written on both sockets (cpus 0 and 32).  Failure is a
 * warning, not a refusal: an unpinned uncore shifts read-vs-write
 * comparisons but does not invalidate the run the way a wrong count does. */
static int pin_uncore(int on)
{
    int fd0, fd32;
    if (open_msr_fd(&fd0, 0) != 0) { perror("open_msr_fd(0)"); return -1; }
    if (open_msr_fd(&fd32, 32) != 0) { perror("open_msr_fd(32)"); return -1; }
    uint64_t v = on ? 0x1717ULL : 0x817ULL;
    int rc = 0;
    if (write_msr(fd0, 0x620, v) != 0)  rc = -1;
    if (write_msr(fd32, 0x620, v) != 0) rc = -1;
    close(fd0);
    close(fd32);
    printf("[uncore] %s %s\n", on ? "pinned" : "restored",
           rc ? "(write failed)" : "0x620");
    return rc;
}

/* ------------------------------------------------------------------ */
/* Host workers                                                         */
/* ------------------------------------------------------------------ */

/* One control block per physical core, shared by its two SMT workers.
 * go/quit/active_w each sit on their own cache line: workers spin on go and
 * re-read active_w every lap while the parent stores both. */
typedef struct {
    volatile uint64_t active_w;                       /* bytes, per lap      */
    char         pad0[64 - sizeof(uint64_t)];
    /* 1 = walk.  uint64_t, not int: plat_pace_wait() polls it through a
     * const volatile uint64_t *, so a park lands inside a token wait. */
    volatile uint64_t go;
    char         pad1[64 - sizeof(uint64_t)];
    volatile int quit;                                /* 1 = thread exits    */
    char         pad2[64 - sizeof(int)];
} __attribute__((aligned(64))) hwk_ctl_t;

typedef struct {
    hwk_ctl_t         *ctl;      /* per-core control                          */
    const char        *base;     /* this core's 4 MiB range base              */
    int                cpu;
    int                smt;      /* phase within this physical core            */
    int                threads_per_core;
    pthread_t          thr;
    volatile int       ready;    /* worker -> parent: pinned and ramped       */
    volatile uint64_t  lines;    /* worker -> parent: cumulative lines read   */
    uint64_t           tok_q16;  /* pacer token, q16 TSC ticks; 0 = unpaced   */
    int                prefetch_off; /* 1 = disable this cpu's prefetchers   */
    volatile int       pf_err;   /* worker -> parent: that disable failed     */
} __attribute__((aligned(64))) hwk_worker_t;

static volatile uint64_t g_hwk_sink;

/* The walk body is AVX2 loads; scoped to this one function like bw_host.c's
 * worker kernel rather than compiled for the whole file. */
#pragma GCC target("avx2")
static void *hwk_worker_fn(void *argp)
{
    hwk_worker_t *w = argp;
    (void)plat_cpu_pin_and_ramp(w->cpu);   /* pin AND ramp, one call */
    /* Spec 2026-09-11 §3.1 item 4: the antagonist is a sequential-access
     * bandwidth actor, so its HW prefetchers go off (root CLAUDE.md).
     * exp_init() registered the restore on atexit and on SIGINT/SIGTERM, and
     * the parent refuses the run if any worker's disable failed.
     * MSR 0x1a4 is CORE-scoped (measured 2026-09-11), so the two SMT workers
     * of a core register the SAME register and the second one saves 0x2f.
     * plat_cpu_prefetch_restore_all() undoes the saves last-in-first-out,
     * which is what puts the core's true as-found value back. */
    if (w->prefetch_off && plat_cpu_prefetch_off(w->cpu) < 0)
        w->pf_err = 1;
    w->ready = 1;

    __m256i acc[4];
    acc[0] = acc[1] = acc[2] = acc[3] = _mm256_setzero_si256();

    /* The pacer is initialised once per RELEASE, never per lap: its base is
     * a TSC epoch, and restarting it every lap would forgive the debt at each
     * lap boundary, so the offered load would stop being a constant. */
    plat_pace_t pace = { 0 };
    int released = 0;

    for (;;) {
        while (!w->ctl->go) {
            released = 0;
            if (w->ctl->quit) goto out;
            _mm_pause();
        }
        /* hwk_quit_join() raises go AFTER quit to unblock the spin above.  A
         * worker that saw go first must still leave, not walk forever. */
        if (w->ctl->quit) goto out;
        if (!released) { plat_pace_init(&pace, w->tok_q16); released = 1; }

        /* The active prefix, re-read every lap so a W change settles within
         * one lap (~1.3 ms at 4 MiB) instead of needing a barrier. */
        uint64_t W = w->ctl->active_w;
        const char *base = w->base;
        uint64_t lines_this_lap = 0;

        /* Each phase visits line `phase, phase+tpc, ...`; their union is the
         * complete [base, base+W) prefix exactly once.  Each line receives
         * its two 32-byte loads, so executed bytes, advance and accounting
         * share one definition.  The inner eight-line block is only an
         * unroll/pacing boundary; the tail uses the same loads and cannot
         * cross the active-prefix boundary. */
        const uint64_t nlines = W / HWK_LINE;
        for (uint64_t line = (uint64_t)w->smt; line < nlines; ) {
            if (!w->ctl->go || plat_pace_wait(&pace, &w->ctl->go)) break;
            lines_this_lap += hwk_walk_block(base, &line, nlines,
                                             w->threads_per_core, acc) / HWK_LINE;
        }
        /* Partial laps (a park mid-lap) count what they read — the progress
         * witness only needs the rate, and a 1 ms partial is honest. */
        __atomic_fetch_add(&w->lines, lines_this_lap, __ATOMIC_RELAXED);
    }
out:
    acc[0] = _mm256_add_epi64(acc[0], acc[1]);
    acc[2] = _mm256_add_epi64(acc[2], acc[3]);
    acc[0] = _mm256_add_epi64(acc[0], acc[2]);
    g_hwk_sink = (uint64_t)_mm256_extract_epi64(acc[0], 0)
               + (uint64_t)_mm256_extract_epi64(acc[0], 1)
               + (uint64_t)_mm256_extract_epi64(acc[0], 2)
               + (uint64_t)_mm256_extract_epi64(acc[0], 3);
    return NULL;
}

static void hwk_set_W(hwk_ctl_t *ctls, int n, uint64_t W)
{
    for (int i = 0; i < n; i++) ctls[i].active_w = W;
}

static void hwk_go(hwk_ctl_t *ctls, int n)   { for (int i = 0; i < n; i++) ctls[i].go = 1; }
static void hwk_park(hwk_ctl_t *ctls, int n) { for (int i = 0; i < n; i++) ctls[i].go = 0; }

static void hwk_snapshot(hwk_worker_t *w, int n, uint64_t *out)
{
    for (int i = 0; i < n; i++)
        out[i] = __atomic_load_n(&w[i].lines, __ATOMIC_RELAXED);
}

static int hwk_spawn(hwk_worker_t *w, hwk_ctl_t *ctls, hwk_pair_t *pairs,
                     int npairs, int threads_per_core, const char *host_base,
                     uint64_t per_core, uint64_t tok_q16, int prefetch_off)
{
    int n = 0;
    for (int p = 0; p < npairs; p++) {
        for (int s = 0; s < threads_per_core; s++) {
            hwk_worker_t *wk = &w[n];
            memset(wk, 0, sizeof(*wk));
            wk->ctl  = &ctls[p];
            wk->base = host_base + (uint64_t)p * per_core;
            wk->cpu  = pairs[p].cpu[s];
            wk->smt  = s;
            wk->threads_per_core = threads_per_core;
            wk->ready = 0;
            wk->lines = 0;
            wk->tok_q16 = tok_q16;
            wk->prefetch_off = prefetch_off;
            n++;
        }
    }
    for (int i = 0; i < n; i++) {
        if (pthread_create(&w[i].thr, NULL, hwk_worker_fn, &w[i]) != 0) {
            fprintf(stderr, "REFUSED: pthread_create failed\n");
            return -1;
        }
    }
    /* Wait for every worker to be pinned and ramped before returning. */
    for (int i = 0; i < n; i++) {
        while (!w[i].ready) _mm_pause();
    }
    return n;
}

static void hwk_quit_join(hwk_ctl_t *ctls, int npairs, hwk_worker_t *workers,
                          int nworkers)
{
    for (int i = 0; i < npairs; i++) ctls[i].quit = 1;
    for (int i = 0; i < npairs; i++) ctls[i].go = 1;   /* unblock parked workers */
    for (int i = 0; i < nworkers; i++)
        pthread_join(workers[i].thr, NULL);
}

/* ------------------------------------------------------------------ */
/* Device cell                                                         */
/* ------------------------------------------------------------------ */

/* Spec 2026-09-11 §5.3: one W point's accumulation for report.txt's
 * fixed-rate table.  co cells with rc == 0, both modes. */
typedef struct {
    double *gib;              /* host_gib_s of each counted cell            */
    int     cap, n;
    int     n_paced, n_ok;    /* paced co cells, and those with rate_ok = 1 */
    double  ratio_min, ratio_max;
} hwk_wstat_t;

typedef struct {
    exp_ctx_t     *ctx;
    cfg_t         *cfg;
    tgen_handle_t *h;
    const bw_buf_t *hbuf;      /* host antagonist buffer                   */
    const bw_buf_t *dbuf;      /* device victim buffer                     */
    bw_h2d_t      *h2d;
    plat_cha_t    *cha;        /* NULL unless --cha-pmon                   */
    hwk_worker_t  *workers;
    hwk_ctl_t     *ctls;
    int            npairs;
    int            nworkers;
    int            threads_per_core;
    int            witness_pass;
    int            order_index;
    char           run_id[128];
    int            cell_id;    /* for case names and per-cell logs          */
    double         active_start;  /* worker-release window for this W point  */
    int            window_open;   /* workers released; set before hwk_go,     */
                                   /* cleared after hwk_park.  The numeric end */
                                   /* is unknowable at cell time (park happens */
                                   /* after the cells), and the plan 6.2 gate */
                                   /* treats co cells as inside by construction. */
    hwk_wstat_t   *wstat;         /* NULL = no rate table (allocation failed) */
    int            nwpt;
} cell_env_t;

static void utc_now(char *buf, size_t n)
{
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleepf(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

/* Run one device cell and write its raw.csv row.  @arm is co / solo_before /
 * solo_after, @mode lat / bw, @W is the per-core active prefix (0 for solo).
 * Returns 0 on success; >0 encodes the failing stage (1 setup, 2 warm,
 * 3 measure) so the sweep can decide whether to keep going. */
static int run_cell(cell_env_t *e, const char *arm, const char *mode,
                    uint64_t W, int rep)
{
    cfg_t *cfg = e->cfg;
    const char *out_arm = arm;
    if (e->witness_pass)
        out_arm = strcmp(arm, "co") == 0 ? "co_cha" :
                  strcmp(arm, "solo_before") == 0 ? "solo_before_cha" : "solo_after_cha";
    int rc = 0;
    char started[64], ended[64];
    utc_now(started, sizeof(started));

    int serialized = (strcmp(mode, "lat") == 0);
    int loops      = serialized ? cfg->m_lat : cfg->m_bw;

    uint8_t hint4;
    if      (strcmp(cfg->device_hint, "nc")     == 0) hint4 = TGEN_HINT_RD_NC;
    else if (strcmp(cfg->device_hint, "owned")  == 0) hint4 = TGEN_HINT_RD_OWNED;
    else                                            hint4 = TGEN_HINT_RD_SHARED;

    /* ---- bracket: host progress + H2D counters over the whole cell ------ */
    uint64_t lines_before[HWK_MAX_PAIRS * 2], lines_after[HWK_MAX_PAIRS * 2];
    uint64_t measure_before[HWK_MAX_PAIRS * 2], measure_after[HWK_MAX_PAIRS * 2];
    hwk_snapshot(e->workers, e->nworkers, lines_before);
    memcpy(measure_before, lines_before, sizeof(measure_before));
    memcpy(measure_after, lines_before, sizeof(measure_after));
    bw_h2d_res_t h2d0, h2d1;
    int h2d_ok = 0;
    if (e->h2d) { if (bw_h2d_read(e->h2d, &h2d0) == 0) h2d_ok = 1; }
    /* Heap, not stack: three plat_cha snapshots are 3 x 2 x 64 x 4 x 8 B =
     * 12 KiB each and this function already carries the worker arrays. */
    static plat_cha_snap_t cha_a, cha_b;
    static plat_cha_delta_t cha_d;
    int cha_ok = 0;
    double t0 = now_s();
    bw_h2d_res_t h2dm0, h2dm1;
    int h2d_measure_ok = 0;
    double measure_t0 = 0.0, measure_t1 = 0.0;
    double h2d_t0 = 0.0, h2d_t1 = 0.0, cha_t0 = 0.0, cha_t1 = 0.0;
    bw_dev_res_t wres = {0}, res = {0};

    /* ---- 1. cold: purge the DCOH host-memory cache + CLFLUSH the buffer -- */
    if (bw_setup_state(e->h, e->dbuf, "cold", hint4,
                       cfg->window_bytes, 0, NULL) != 0) {
        fprintf(stderr, "[cell] cold setup failed\n");
        rc = 1;
        goto out;
    }

    /* ---- 2. warm 64 loops under the same host pressure ------------------ */
    bw_dev_cfg_t wcfg = {
        .hint4        = hint4,
        .is_write     = 0,
        .loops        = HWK_WARM_LOOPS,
        .ports        = 1,
        .chain        = BW_CHAIN_QUEUED,
        .mode         = 0,
        .max_times    = HWK_DEV_MAX_TIMES,
        .window_bytes = cfg->window_bytes,
        .target_hdm   = 0,
        .d2h_bypass   = 0,
    };
    if (bw_dev_stream(e->h, e->dbuf, &wcfg, &wres) != 0 || wres.err != 0) {
        fprintf(stderr, "[cell] warm stream failed (err %d)\n", wres.err);
        rc = 2;
        goto out;
    }

    /* The schema-3 witness window starts only after warm has completed. */
    measure_t0 = now_s();
    hwk_snapshot(e->workers, e->nworkers, measure_before);
    measure_t0 = (measure_t0 + now_s()) / 2;
    h2d_t0 = now_s();
    if (e->h2d && bw_h2d_read(e->h2d, &h2dm0) == 0) h2d_measure_ok = 1;
    h2d_t0 = (h2d_t0 + now_s()) / 2;

    /* ---- 3. measured pass ------------------------------------------------- */
    bw_dev_cfg_t mcfg = wcfg;
    mcfg.loops = loops;
    mcfg.mode  = serialized ? TGEN_MODE_SERIALIZE : 0u;
    /* The CHA shutter brackets THIS pass only (see the header note): snapshots
     * are ~1 ms of preads each, so they sit outside the open window. */
    if (e->cha) {
        plat_cha_snap(e->cha, &cha_a);
        plat_cha_shutter(e->cha, 0);
        cha_t0 = now_s();
    }
    int mrc = bw_dev_stream(e->h, e->dbuf, &mcfg, &res);
    if (e->cha) {
        plat_cha_shutter(e->cha, 1);
        cha_t1 = now_s();
    }
    h2d_t1 = now_s();
    if (h2d_measure_ok && bw_h2d_read(e->h2d, &h2dm1) != 0)
        h2d_measure_ok = 0;
    h2d_t1 = (h2d_t1 + now_s()) / 2;
    measure_t1 = now_s();
    hwk_snapshot(e->workers, e->nworkers, measure_after);
    measure_t1 = (measure_t1 + now_s()) / 2;
    if (e->cha) {
        plat_cha_snap(e->cha, &cha_b);
        plat_cha_delta(&cha_a, &cha_b, &cha_d);
        cha_ok = 1;
    }
    if (mrc != 0 || res.err != 0) {
        fprintf(stderr, "[cell] measured stream failed (err %d)\n", res.err);
        rc = 3;
        goto out;
    }

out:
    double t1 = now_s();
    if (e->h2d && h2d_ok) bw_h2d_read(e->h2d, &h2d1);
    hwk_snapshot(e->workers, e->nworkers, lines_after);
    utc_now(ended, sizeof(ended));

    /* ---- derived quantities --------------------------------------------- */
    double host_seconds = t1 - t0;
    uint64_t dlines[HWK_MAX_PAIRS * 2];
    uint64_t host_lines = 0;
    double min_wgib = -1.0, max_wgib = -1.0;
    for (int i = 0; i < e->nworkers; i++) {
        dlines[i] = lines_after[i] - lines_before[i];
        host_lines += dlines[i];
        double g = (double)dlines[i] * 64.0 / host_seconds / (1ULL << 30);
        if (dlines[i] > 0) {
            if (min_wgib < 0 || g < min_wgib) min_wgib = g;
            if (max_wgib < 0 || g > max_wgib) max_wgib = g;
        }
    }
    double host_gib = (double)host_lines * 64.0 / host_seconds / (1ULL << 30);
    if (host_lines == 0) { min_wgib = 0.0; max_wgib = 0.0; }

    uint64_t measure_lines = 0, measure_min = UINT64_MAX, measure_max = 0;
    for (int i = 0; i < e->nworkers; i++) {
        uint64_t d = measure_after[i] - measure_before[i];
        measure_lines += d;
        if (d < measure_min) measure_min = d;
        if (d > measure_max) measure_max = d;
    }
    if (measure_min == UINT64_MAX) measure_min = 0;
    const double measure_seconds = measure_t1 > measure_t0 ? measure_t1 - measure_t0 : 0.0;
    const uint64_t measure_bytes = measure_lines * HWK_LINE;
    const double host_load_gib = measure_seconds > 0.0
        ? (double)measure_bytes / measure_seconds / (1ULL << 30) : NAN;

    double dev_hw_s    = (double)res.fpga_cycles / HWK_PLD_HZ;
    double dev_wall_s  = res.wall_ns / 1e9;
    double dev_mops    = res.completed_ops ? res.completed_ops / dev_hw_s / 1e6 : 0.0;
    double lat_ns      = serialized && res.completed_ops
                             ? dev_hw_s * 1e9 / (double)res.completed_ops : 0.0;
    double bw_gib      = !serialized && res.completed_ops
                             ? (double)res.completed_ops * 64.0 / dev_hw_s
                               / (1ULL << 30) : 0.0;
    double bw_wall_gib = !serialized && res.completed_ops && dev_wall_s > 0.0
        ? (double)res.completed_ops * HWK_LINE / dev_wall_s / (1ULL << 30) : 0.0;
    double duty = dev_wall_s > 0.0 ? dev_hw_s / dev_wall_s : NAN;

    /* Plan 6.2 overlap_frac: temporal overlap of this cell's [t0, t1]
     * bracket with the workers' release window.  A co cell runs inside the
     * release window by construction (warmup before, park after), so it
     * reads 1.0 when it started after the release; a solo cell has no open
     * window and reads 0.0.  The numeric window end is unknowable at cell
     * time (park happens after the cells), so the open flag + start bound
     * is the honest construction check. */
    double overlap = 0.0;
    if (e->window_open && t0 >= e->active_start) overlap = 1.0;

    /* H2D: max of the two raw counters, per measured op. */
    uint64_t h2d_cxldp = 0, h2d_cxlcm = 0;
    if (e->h2d && h2d_ok) {
        h2d_cxldp = h2d1.cxldp - h2d0.cxldp;
        h2d_cxlcm = h2d1.cxlcm - h2d0.cxlcm;
    }
    double h2d_per = 0.0;
    int h2d_col_ok = e->h2d && h2d_ok;
    if (h2d_col_ok && res.completed_ops) {
        uint64_t m = h2d_cxldp > h2d_cxlcm ? h2d_cxldp : h2d_cxlcm;
        h2d_per = (double)m / (double)res.completed_ops;
    }

    uint64_t h2d_measure_a = 0, h2d_measure_b = 0;
    if (h2d_measure_ok) {
        h2d_measure_a = h2dm1.cxldp - h2dm0.cxldp;
        h2d_measure_b = h2dm1.cxlcm - h2dm0.cxlcm;
    }
    const uint64_t h2d_measure_max = h2d_measure_a > h2d_measure_b
        ? h2d_measure_a : h2d_measure_b;
    const double h2d_seconds = h2d_t1 > h2d_t0 ? h2d_t1 - h2d_t0 : 0;
    const int h2d_window_ok = h2d_measure_ok && h2d_seconds > 0.0 &&
        dev_wall_s > 0.0 && fabs(h2d_seconds - dev_wall_s) / dev_wall_s <= 0.05;
    const double h2d_req_s = h2d_measure_ok && h2d_seconds > 0
        ? h2d_measure_max / h2d_seconds : NAN;
    const double h2d_req_per_op = h2d_window_ok && res.completed_ops
        ? (double)h2d_measure_max / res.completed_ops : NAN;

    const uint64_t bcycles = res.bstat.c[TGEN_BSTAT_BAT_CYCLES];
    const uint64_t ar_valid = tgen_bstat_ch(&res.bstat, 1, TGEN_BSTAT_CH_AR,
                                             TGEN_BSTAT_VALID);
    const uint64_t ar_stall = tgen_bstat_ch(&res.bstat, 1, TGEN_BSTAT_CH_AR,
                                             TGEN_BSTAT_STALL);
    const uint64_t ar_fire = tgen_bstat_ch(&res.bstat, 1, TGEN_BSTAT_CH_AR,
                                            TGEN_BSTAT_FIRE);
    const uint64_t r_fire = tgen_bstat_ch(&res.bstat, 1, TGEN_BSTAT_CH_R,
                                           TGEN_BSTAT_FIRE);
    const uint64_t inflight_acc = res.bstat.c[TGEN_BSTAT_RD_INFLIGHT_ACC];
    const uint64_t inflight_max = res.bstat.c[TGEN_BSTAT_RD_INFLIGHT_MAX];
    const uint64_t inflight_underflow = res.bstat.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW];
    const int bstat_valid = rc == 0 && res.bstat_ok && ar_fire == res.completed_ops &&
        r_fire == ar_fire && !tgen_bstat_ch(&res.bstat, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
    const double axi_mean_ns = !serialized && bstat_valid && ar_fire && !inflight_underflow
        ? (double)inflight_acc / ar_fire / HWK_PLD_HZ * 1e9 : NAN;
    const int worker_imbalance = measure_lines && measure_max &&
        (double)measure_min / ((double)measure_lines / e->nworkers) < 0.7;

    /* ---- the offered-rate verdict (spec 2026-09-11 §3.1 item 6) ---------- */
    /* co cells of a paced run only.  Unpaced and solo rows leave the four
     * derived columns EMPTY, never 0: an empty rate_ok means "not asked". */
    const double tgt = cfg->host_rate_gib_s;
    const int nthr = e->nworkers;
    const int paced_co = (tgt > 0.0 && strcmp(arm, "co") == 0);
    int nstuck = 0;
    for (int i = 0; i < nthr; i++) if (dlines[i] == 0) nstuck++;
    char c_tgt[32], c_ratio[32] = "", c_wratio[32] = "", c_ok[8] = "",
         c_sat[8] = "";
    if (tgt > 0.0) snprintf(c_tgt, sizeof(c_tgt), "%.3f", tgt);
    else           snprintf(c_tgt, sizeof(c_tgt), "-1");
    double ratio = NAN;
    int rate_ok = 0;
    if (paced_co) {
        ratio = host_gib / tgt;
        const double wratio = min_wgib / (tgt / (double)nthr);
        /* host_min_worker_gib_s skips a worker that read nothing (the column
         * keeps its schema-1 meaning), so a STUCK worker is tested apart --
         * it is exactly what "every worker kept its share" has to catch. */
        rate_ok = (ratio >= HWK_RATE_LO && ratio <= HWK_RATE_HI &&
                   wratio >= HWK_WORKER_RATIO_MIN && nstuck == 0);
        snprintf(c_ratio, sizeof(c_ratio), "%.4f", ratio);
        snprintf(c_wratio, sizeof(c_wratio), "%.4f", wratio);
        snprintf(c_ok, sizeof(c_ok), "%d", rate_ok);
        /* `saturated` needs the unpaced prefetch-off ladder at the same W
         * (spec §5.1), which this process never ran.  The campaign driver
         * decides it offline and rewrites this column; C writes 0. */
        snprintf(c_sat, sizeof(c_sat), "0");
    }
    if (strcmp(arm, "co") == 0 && rc == 0 && e->wstat) {
        int wi = -1;
        for (int j = 0; j < cfg->nws; j++)
            if (cfg->ws_values[j] == W) { wi = j; break; }
        if (wi >= 0 && wi < e->nwpt) {
            hwk_wstat_t *ws = &e->wstat[wi];
            if (ws->n < ws->cap) ws->gib[ws->n++] = host_gib;
            if (paced_co) {
                if (!ws->n_paced || ratio < ws->ratio_min) ws->ratio_min = ratio;
                if (!ws->n_paced || ratio > ws->ratio_max) ws->ratio_max = ratio;
                ws->n_paced++;
                ws->n_ok += rate_ok;
            }
        }
    }

    /* ---- raw.csv row (43 columns, names fixed by plan section 6.2) ------ */
    char cpu_list[1024];
    {
        size_t off = 0;
        for (int p = 0; p < e->nworkers && off < sizeof(cpu_list) - 32; p++)
            off += (size_t)snprintf(cpu_list + off, sizeof(cpu_list) - off,
                                    "%s%d", p ? "," : "",
                                    e->workers[p].cpu);
    }
    char p0why[128];
    tgen_p0_verdict_t p0v = tgen_bstat_p0_engaged(&res.bstat, p0why,
                                                  sizeof(p0why));
    char notes[512];
    snprintf(notes, sizeof(notes),
             "cell=%s.%s.%" PRIu64 ".rep%d;err=%d;bstat_ok=%d;"
             "bstat_p0=%d;bstat_mops=%.1f",
             arm, mode, W, rep, res.err, res.bstat_ok,
             (int)p0v, tgen_bstat_mops(&res.bstat));

    char h2d_a[32], h2d_b[32];
    if (h2d_col_ok) {
        snprintf(h2d_a, sizeof(h2d_a), "%" PRIu64, h2d_cxldp);
        snprintf(h2d_b, sizeof(h2d_b), "%" PRIu64, h2d_cxlcm);
    } else {
        h2d_a[0] = '\0';
        h2d_b[0] = '\0';
    }
    /* CHA sums over the HOST socket's CHAs, raw (not WORK-IDLE): the solo
     * cells at the same W are the idle window, so the subtraction is the
     * analysis's job.  Empty columns when --cha-pmon is off, same convention
     * as the h2d pair. */
    char cha_c[4][32];
    for (int s = 0; s < HWK_NSLOTS; s++) {
        if (cha_ok)
            snprintf(cha_c[s], sizeof(cha_c[s]), "%" PRId64,
                     plat_cha_sum(&cha_d, cfg->host_socket, s));
        else
            cha_c[s][0] = '\0';
    }
    char s_h2d_a[32] = "", s_h2d_b[32] = "", s_h2d_s[32] = "",
         s_h2d_rate[32] = "", s_h2d_op[32] = "", gate_flags[128] = "";
    if (h2d_measure_ok) {
        snprintf(s_h2d_a, sizeof(s_h2d_a), "%" PRIu64, h2d_measure_a);
        snprintf(s_h2d_b, sizeof(s_h2d_b), "%" PRIu64, h2d_measure_b);
        snprintf(s_h2d_s, sizeof(s_h2d_s), "%.9f", h2d_seconds);
        if (isfinite(h2d_req_s))
            snprintf(s_h2d_rate, sizeof(s_h2d_rate), "%.6f", h2d_req_s);
    }
    if (h2d_window_ok) {
        snprintf(s_h2d_op, sizeof(s_h2d_op), "%.9f", h2d_req_per_op);
    }
    if (worker_imbalance) snprintf(gate_flags, sizeof(gate_flags), "worker_imbalance");
    if (!h2d_window_ok && h2d_measure_ok)
        snprintf(gate_flags + strlen(gate_flags), sizeof(gate_flags) - strlen(gate_flags),
                 "%swindow_mismatch", gate_flags[0] ? ";" : "");
    if (inflight_underflow)
        snprintf(gate_flags + strlen(gate_flags), sizeof(gate_flags) - strlen(gate_flags),
                 "%sinflight_underflow", gate_flags[0] ? ";" : "");
    if (!bstat_valid)
        snprintf(gate_flags + strlen(gate_flags), sizeof(gate_flags) - strlen(gate_flags),
                 "%sbstat_invalid", gate_flags[0] ? ";" : "");
    if (!h2d_measure_ok)
        snprintf(gate_flags + strlen(gate_flags), sizeof(gate_flags) - strlen(gate_flags),
                 "%sh2d_unavailable", gate_flags[0] ? ";" : "");
    char s_axi[32] = "", s_cha_seconds[32] = "", s_wall_bw[32] = "";
    if (isfinite(axi_mean_ns)) snprintf(s_axi, sizeof(s_axi), "%.6f", axi_mean_ns);
    if (cha_ok) snprintf(s_cha_seconds, sizeof(s_cha_seconds), "%.9f", cha_t1 - cha_t0);
    if (!serialized && rc == 0) snprintf(s_wall_bw, sizeof(s_wall_bw), "%.6f", bw_wall_gib);
    char schema3[2048];
    snprintf(schema3, sizeof(schema3),
             "%d,exact_prefix_v1,%u,%u,%.9f,%" PRIu64 ",%" PRIu64 ",%" PRIu64
             ",%.6f,%" PRIu64 ",%s,%s,%s,%s,%s,%s,%.6f,%s,"
             "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
             "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%s,\"%s\"",
             cfg->host_threads_per_core, HWK_WALK_STRIDE * cfg->host_threads_per_core, HWK_WALK_STRIDE,
             measure_seconds, measure_bytes, measure_min * HWK_LINE,
             measure_max * HWK_LINE, host_load_gib, (W ? W : cfg->ws_start) / cfg->host_threads_per_core,
             s_h2d_a, s_h2d_b, s_h2d_s, s_h2d_rate, s_h2d_op,
             s_wall_bw, duty, s_axi, bcycles, ar_valid, ar_stall,
             ar_fire, r_fire, inflight_acc, inflight_max, inflight_underflow,
             s_cha_seconds, gate_flags);
    char row[8192];
    /* cpu_list and notes are quoted (they can contain commas); the h2d
     * columns are EMPTY when the witness is unavailable, per plan 6.2. */
    snprintf(row, sizeof(row),
             "%d,%s,%d,%d,%s,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.3f,"
             "%d,%d,%d,%d,\"%s\",%s,%s,%s,%" PRIu64 ",%" PRIu64 ",%d,%d,%d,%s,%s,"
             "%d,%.6f,%.6f,%" PRIu64 ",%.4f,%.4f,%.4f,"
             "%" PRIu64 ",%.6f,%.6f,%.3f,%.2f,%.4f,%d,"
             "%s,%s,%.6f,%s,%s,%s,%s,\"%s\","
             "%s,%s,%s,%s,%s,%s,%s",
             HWK_SCHEMA_VERSION, e->run_id, rep, e->order_index, out_arm, mode,
             W, W / 1024, W * (uint64_t)e->npairs,
             (double)W * e->npairs / (1ULL << 20),
             cfg->host_socket, cfg->host_node, e->npairs, e->nworkers,
             cpu_list, cfg->host_range_policy,
             cfg->device_target, cfg->device_hint, cfg->window_bytes,
             cfg->window_bytes / HWK_LINE, loops, 1, serialized,
             started, ended, rc, overlap,
             host_seconds, host_lines, host_gib,
             min_wgib, max_wgib,
             res.completed_ops, dev_hw_s, dev_wall_s, dev_mops,
             serialized ? lat_ns : 0.0, serialized ? 0.0 : bw_gib,
             res.bstat_ok,
             h2d_a, h2d_b,
             h2d_per,
             cha_c[HWK_SLOT_SF_EVICT], cha_c[HWK_SLOT_LLC_VICTIMS],
             cha_c[HWK_SLOT_SF_E], cha_c[HWK_SLOT_SF_S],
             notes,
             c_tgt, c_ratio, c_wratio, c_ok, c_sat, cfg->host_prefetch,
             schema3);
    plat_report_csv_row(e->ctx->rep, "%s", row);

    /* ---- per-cell raw log ------------------------------------------------ */
    char case_name[128];
    snprintf(case_name, sizeof(case_name), "%s.%s.%" PRIu64 ".rep%d.log",
             out_arm, mode, W, rep);
    FILE *lf = plat_report_raw(e->ctx->rep, case_name);
    fprintf(lf, "case=%s mode=%s W=%" PRIu64 " rep=%d rc=%d\n",
            arm, mode, W, rep, rc);
    fprintf(lf, "started=%s ended=%s host_seconds=%.6f\n", started, ended,
            host_seconds);
    fprintf(lf, "host_lines=%" PRIu64 " host_gib_s=%.4f min_worker=%.4f "
            "max_worker=%.4f\n", host_lines, host_gib, min_wgib, max_wgib);
    fprintf(lf, "per_worker_lines:");
    for (int i = 0; i < e->nworkers; i++)
        fprintf(lf, " %" PRIu64, dlines[i]);
    fprintf(lf, "\n");
    fprintf(lf, "device_completed_ops=%" PRIu64 " fpga_cycles=%" PRIu64
            " wall_ns=%.0f hw_s=%.6f mops=%.3f\n",
            res.completed_ops, res.fpga_cycles, res.wall_ns, dev_hw_s, dev_mops);
    fprintf(lf, "latency_ns_avg=%.2f bw_gib_s=%.4f\n", lat_ns, bw_gib);
    fprintf(lf, "bstat_ok=%d p0_verdict=%d(%s) bstat_mops=%.1f "
            "bstat_rd_inflight_max=%" PRIu64 "\n",
            res.bstat_ok, (int)p0v, p0why, tgen_bstat_mops(&res.bstat),
            res.bstat.c[TGEN_BSTAT_RD_INFLIGHT_MAX]);
    fprintf(lf, "h2d_cxldp=%" PRIu64 " h2d_cxlcm=%" PRIu64 " h2d_per_op=%.6f\n",
            h2d_cxldp, h2d_cxlcm, h2d_per);
    fprintf(lf, "host_rate_target=%s host_rate_ratio=%s "
            "host_min_worker_ratio=%s rate_ok=%s stuck_workers=%d "
            "host_prefetch=%s\n",
            c_tgt, c_ratio, c_wratio, c_ok, nstuck, cfg->host_prefetch);
    /* The report owns raw/ FILE*s and closes them in plat_report_close — do
     * NOT fclose here (that double-frees at exit). fflush keeps the per-cell
     * log durable even if a later cell kills the process. */
    fflush(lf);
    char json_name[128];
    snprintf(json_name, sizeof(json_name), "%s.%s.%" PRIu64 ".rep%d.json",
             out_arm, mode, W, rep);
    FILE *jf = plat_report_raw(e->ctx->rep, json_name);
    fprintf(jf, "{\n  \"schema_version\": 3,\n  \"cpu_workers\": [");
    for (int i = 0; i < e->nworkers; i++)
        fprintf(jf, "%s{\"cpu\":%d,\"begin_bytes\":%" PRIu64
                ",\"end_bytes\":%" PRIu64 "}",
                i ? "," : "", e->workers[i].cpu,
                measure_before[i] * HWK_LINE, measure_after[i] * HWK_LINE);
    fprintf(jf, "],\n  \"measure_seconds\": %.9f,\n"
                "  \"host_measure_t0\": %.9f,\n  \"host_measure_t1\": %.9f,\n"
                "  \"h2d_measure_t0\": %.9f,\n  \"h2d_measure_t1\": %.9f,\n"
                "  \"cha_measure_t0\": %.9f,\n  \"cha_measure_t1\": %.9f,\n"
                "  \"host_measure_load_bytes\": %" PRIu64 ",\n"
                "  \"h2d_measure_cxldp\": \"%s\",\n  \"h2d_measure_cxlcm\": \"%s\",\n"
                "  \"bstat\": [",
            measure_seconds, measure_t0, measure_t1, h2d_t0, h2d_t1,
            cha_t0, cha_t1, measure_bytes, s_h2d_a, s_h2d_b);
    for (int i = 0; i < TGEN_BSTAT_N; i++)
        fprintf(jf, "%s%" PRIu64, i ? "," : "", res.bstat.c[i]);
    fprintf(jf, "]\n}\n");
    fflush(jf);

    char rsfx[64] = "";
    if (paced_co)
        snprintf(rsfx, sizeof(rsfx), " ratio=%s ok=%s", c_ratio, c_ok);
    if (serialized)
        printf("[%s] rep%d W=%6.2fMiB lat  rc=%d ops=%" PRIu64 " lat=%.2f ns "
               "host=%.2fGiB/s h2d=%.3f/op%s\n",
               arm, rep, (double)W / (1ULL << 20), rc,
               res.completed_ops, lat_ns, host_gib, h2d_per, rsfx);
    else
        printf("[%s] rep%d W=%6.2fMiB bw   rc=%d ops=%" PRIu64 " bw=%.4f GiB/s "
               "host=%.2fGiB/s h2d=%.3f/op%s\n",
               arm, rep, (double)W / (1ULL << 20), rc,
               res.completed_ops, bw_gib, host_gib, h2d_per, rsfx);
    fflush(stdout);
    return rc;
}

/* Spec 2026-09-11 fixed-rate-ws-rerun §5.3: the table behind the caption's
 * "the offered load was fixed at R".  One line per W, co cells with rc == 0,
 * both modes.  n_sat is decided OFFLINE by the campaign driver against the
 * unpaced prefetch-off ladder (spec §5.1), so this process prints 0. */
static void hwk_rate_table(exp_ctx_t *ctx, const cfg_t *cfg,
                           const hwk_wstat_t *ws, int nwpt)
{
    plat_report_t *rep = ctx->rep;
    const int paced = cfg->host_rate_gib_s > 0.0;
    plat_report_say(rep, "\n# fixed-rate table (spec 2026-09-11 "
                    "fixed-rate-ws-rerun 5.3): co cells, rc == 0, both modes\n");
    if (paced)
        plat_report_say(rep, "# offered %.3f GiB/s aggregate over %d workers, "
                        "host_prefetch %s; n_sat is decided offline and "
                        "reads 0 here\n", cfg->host_rate_gib_s,
                        HWK_REQ_CORES * cfg->host_threads_per_core,
                        cfg->host_prefetch);
    else
        plat_report_say(rep, "# offered: unpaced (free-running), "
                        "host_prefetch %s\n", cfg->host_prefetch);
    plat_report_say(rep, "# %8s %9s %13s %9s %9s %3s %4s %5s\n", "W_MiB",
                    "offered", "achieved_med", "ratio_min", "ratio_max",
                    "n", "n_ok", "n_sat");
    for (int i = 0; i < nwpt; i++) {
        const double wmib = (double)cfg->ws_values[i] / (double)(1ULL << 20);
        plat_dist_t d;
        memset(&d, 0, sizeof(d));
        if (ws[i].n) plat_dist_dbl(ws[i].gib, (size_t)ws[i].n, &d);
        char off[16] = "unpaced", rmin[16] = "-", rmax[16] = "-",
             nok[8] = "-", nsat[8] = "-";
        if (paced) {
            snprintf(off, sizeof(off), "%.3f", cfg->host_rate_gib_s);
            if (ws[i].n_paced) {
                snprintf(rmin, sizeof(rmin), "%.4f", ws[i].ratio_min);
                snprintf(rmax, sizeof(rmax), "%.4f", ws[i].ratio_max);
            }
            snprintf(nok, sizeof(nok), "%d", ws[i].n_ok);
            snprintf(nsat, sizeof(nsat), "0");
        }
        plat_report_say(rep, "  %8.3f %9s %13.3f %9s %9s %3d %4s %5s\n", wmib,
                        off, ws[i].n ? (double)d.p50 : NAN, rmin, rmax,
                        ws[i].n, nok, nsat);
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static const plat_opt_t HWK_OPTS[] = {
    { "bdf",                    PLAT_OPT_STR, 0, "device BDF (default 0000:bd:00.1)" },
    { "host-socket",            PLAT_OPT_INT, 0, 0 },
    { "host-node",              PLAT_OPT_INT, 0, 0 },
    { "host-cpu-pairs",         PLAT_OPT_STR, 0, 0 },
    { "host-ws-start",          PLAT_OPT_STR, 0, 0 },
    { "host-ws-end",            PLAT_OPT_STR, 0, 0 },
    { "host-ws-step",           PLAT_OPT_STR, 0, 0 },
    { "host-ws-list",           PLAT_OPT_STR, 0,
      "explicit comma-separated per-core W ladder; supersedes start/end/step" },
    { "host-max-ws-per-core",   PLAT_OPT_STR, 0, 0 },
    { "host-range-policy",      PLAT_OPT_STR, 0, 0 },
    { "host-warmup-s",          PLAT_OPT_DBL, 0, 0 },
    { "device-target",          PLAT_OPT_STR, 0, 0 },
    { "device-hint",            PLAT_OPT_STR, 0, 0 },
    { "device-window",          PLAT_OPT_STR, 0, 0 },
    { "m-lat",                  PLAT_OPT_INT, 0, 0 },
    { "m-bw",                   PLAT_OPT_INT, 0, 0 },
    { "reps",                   PLAT_OPT_INT, 0, 0 },
    { "pin-uncore",             PLAT_OPT_FLAG, 0, 0 },
    { "h2d-witness",            PLAT_OPT_STR, 0, 0 },
    { "force-shared",           PLAT_OPT_FLAG, 0, 0 },
    { "cha-pmon",               PLAT_OPT_FLAG, 0,
      "arm the 4-slot CHA group (SF_EVICTION, LLC_VICTIMS, LLC_LOOKUP.SF_E/S) "
      "around the measured pass" },
    { "host-rate-gib-s",        PLAT_OPT_DBL, 0,
      "REQUIRED. offered rate of the 64-worker antagonist, GiB/s aggregate; "
      "-1 = unpaced (the 2026-08-14 ladder); 0 is REFUSED" },
    { "host-prefetch",          PLAT_OPT_STR, 0,
      "off|on: HW prefetchers on the antagonist CPUs (default off)" },
    { "host-page",              PLAT_OPT_STR, 0,
      "2m|4k: page policy of the antagonist buffer (default 2m); 4k = 4 KiB "
      "pages faulted in a seeded random order" },
    { "host-page-seed",         PLAT_OPT_U64, 0,
      "seed of the --host-page 4k fault order (default 1)" },
    { "host-threads-per-core",  PLAT_OPT_INT, 0,
      "1|2 host workers per physical core (default 2 for legacy ladders)" },
    { "cha-witness-pass", PLAT_OPT_FLAG, 0,
      "append the 6-point/3-rep CHA pass using the SAME allocated buffers" },
    { NULL, PLAT_OPT_INT, 0, 0 },
};

int main(int argc, char **argv)
{
    cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    /* Declared HERE, not next to its open() call: several early `goto out`
     * jump forward over that point, and closing an indeterminate pointer at
     * the label would be a crash.  Closing it is not optional — plat_cha_close
     * is what UNFREEZES the uncore PMON, and a leaked freeze makes every later
     * `perf` uncore read return 0 until someone clears MSR 0x2ff0 by hand. */
    plat_cha_t *cha = NULL;
    /* The exit status.  Anything that reaches `out` before the sweep ends is
     * a refusal, and it must not exit 0: the campaign driver stops on a
     * non-zero status instead of promoting a directory with no ladder. */
    int run_rc = 2;
    cfg.bdf              = PLAT_DEFAULT_BDF;
    cfg.host_socket      = 1;
    cfg.host_node        = 1;
    cfg.host_ws_start    = "1M";
    cfg.host_ws_end      = "4M";
    cfg.host_ws_step     = "256K";
    cfg.host_ws_list     = NULL;
    cfg.host_max_ws      = "4M";
    cfg.host_range_policy = "per_core_exact_prefix";
    cfg.host_warmup_s    = HWK_WARMUP_S_DEFAULT;
    cfg.device_target    = "dram:1";
    cfg.device_hint      = "shared";
    cfg.device_window    = "256K";
    cfg.m_lat            = HWK_M_LAT_DEFAULT;
    cfg.m_bw             = HWK_M_BW_DEFAULT;
    cfg.reps             = HWK_REPS_DEFAULT;
    cfg.pin_uncore       = 1;
    cfg.h2d_witness      = "auto";
    cfg.host_rate_gib_s  = NAN;      /* required: NAN = not given = REFUSED */
    cfg.host_prefetch    = "off";
    cfg.host_page        = "2m";     /* the 2026-08-14 construction      */
    cfg.host_page_seed   = 1;
    cfg.host_threads_per_core = 2;

    /* The option table needs dst pointers; build it on the stack. */
    plat_opt_t opts[sizeof(HWK_OPTS) / sizeof(HWK_OPTS[0])];
    memcpy(opts, HWK_OPTS, sizeof(opts));
    opts[0].dst  = &cfg.bdf;
    opts[1].dst  = &cfg.host_socket;
    opts[2].dst  = &cfg.host_node;
    opts[3].dst  = &cfg.host_cpu_pairs;
    opts[4].dst  = &cfg.host_ws_start;
    opts[5].dst  = &cfg.host_ws_end;
    opts[6].dst  = &cfg.host_ws_step;
    opts[7].dst  = &cfg.host_ws_list;
    opts[8].dst  = &cfg.host_max_ws;
    opts[9].dst  = &cfg.host_range_policy;
    opts[10].dst = &cfg.host_warmup_s;
    opts[11].dst = &cfg.device_target;
    opts[12].dst = &cfg.device_hint;
    opts[13].dst = &cfg.device_window;
    opts[14].dst = &cfg.m_lat;
    opts[15].dst = &cfg.m_bw;
    opts[16].dst = &cfg.reps;
    opts[17].dst = &cfg.pin_uncore;
    opts[18].dst = &cfg.h2d_witness;
    opts[19].dst = &cfg.force_shared;
    opts[20].dst = &cfg.cha_pmon;
    opts[21].dst = &cfg.host_rate_gib_s;
    opts[22].dst = &cfg.host_prefetch;
    opts[23].dst = &cfg.host_page;
    opts[24].dst = &cfg.host_page_seed;
    opts[25].dst = &cfg.host_threads_per_core;
    opts[26].dst = &cfg.cha_witness_pass;

    static const plat_pre_cfg_t PRE = {
        .need_root      = 1,    /* bw_alloc reads /proc/self/pagemap         */
        .need_msr       = 1,    /* uncore pin writes MSR 0x620               */
        .need_bar       = 1,    /* COMMAND & 0x006, else every MMIO fails    */
        .unfreeze_pmon  = 1,    /* clear the leaked global PMON freeze       */
    };
    exp_ctx_t *ctx = exp_init(argc, argv, "host_ws_knee_probe",
                              "host per-core WS knee vs device RdShared hit-loop "
                              "(plan: sf_cliff_two_sided/host_ws_knee_device_hit_loop_plan.zh.md)",
                              opts, &PRE);
    if (!ctx) return 1;

    /* Resolve sizes early so a typo fails before any hardware is touched. */
    cfg.ws_start  = parse_size(cfg.host_ws_start);
    cfg.ws_end    = parse_size(cfg.host_ws_end);
    cfg.ws_step   = parse_size(cfg.host_ws_step);
    cfg.max_ws    = parse_size(cfg.host_max_ws);
    cfg.window_bytes = parse_size(cfg.device_window);
    if (!cfg.ws_start || !cfg.ws_end || !cfg.ws_step || !cfg.max_ws ||
        !cfg.window_bytes) {
        fprintf(stderr, "REFUSED: cannot parse a size option\n");
        goto out;
    }
    if (cfg.ws_start > cfg.ws_end || cfg.ws_step == 0 ||
        (cfg.ws_end - cfg.ws_start) % cfg.ws_step != 0) {
        fprintf(stderr, "REFUSED: bad ladder: start=%" PRIu64 " end=%" PRIu64
                " step=%" PRIu64 " max=%" PRIu64 "\n",
                cfg.ws_start, cfg.ws_end, cfg.ws_step, cfg.max_ws);
        goto out;
    }
    if (cfg.host_ws_list) {
        cfg.nws = parse_ws_list(cfg.host_ws_list, cfg.ws_values, HWK_MAX_WS_POINTS);
        if (cfg.nws < 0) {
            fprintf(stderr, "REFUSED: --host-ws-list needs ascending, 64-B aligned sizes\n");
            goto out;
        }
        cfg.ws_start = cfg.ws_values[0];
        cfg.ws_end = cfg.ws_values[cfg.nws - 1];
        if (cfg.ws_end > cfg.max_ws) cfg.max_ws = cfg.ws_end;
    } else {
        if (cfg.ws_end > cfg.max_ws) {
            fprintf(stderr, "REFUSED: ladder end exceeds --host-max-ws-per-core\n");
            goto out;
        }
        resolve_default_ladder(&cfg);
    }
    if (cfg.host_threads_per_core != 1 && cfg.host_threads_per_core != 2) {
        fprintf(stderr, "REFUSED: --host-threads-per-core must be 1 or 2\n");
        goto out;
    }
    if (cfg.cha_witness_pass && (cfg.max_ws < 8ULL * 1024 * 1024 || cfg.cha_pmon)) {
        fprintf(stderr, "REFUSED: --cha-witness-pass needs an 8MiB allocation and no --cha-pmon\n");
        goto out;
    }
    if (strcmp(cfg.host_range_policy, "per_core_shared_by_smt_even_odd_lines") != 0 &&
        strcmp(cfg.host_range_policy, "per_core_exact_prefix") != 0) {
        fprintf(stderr, "REFUSED: host_range_policy must be per_core_exact_prefix\n");
        goto out;
    }
    if (strcmp(cfg.device_hint, "shared") != 0 &&
        strcmp(cfg.device_hint, "owned") != 0 &&
        strcmp(cfg.device_hint, "nc") != 0) {
        fprintf(stderr, "REFUSED: device_hint must be shared | owned | nc\n");
        goto out;
    }
    if (strncmp(cfg.device_target, "dram:", 5) != 0) {
        fprintf(stderr, "REFUSED: device_target must be dram:<node>\n");
        goto out;
    }
    cfg.device_node = atoi(cfg.device_target + 5);
    if (cfg.device_node != cfg.host_node) {
        fprintf(stderr, "REFUSED: device_target %s names node %d but the "
                "victim buffer lives on --host-node %d; they must match\n",
                cfg.device_target, cfg.device_node, cfg.host_node);
        goto out;
    }

    /* ---- the offered rate (spec 2026-09-11 fixed-rate-ws-rerun §3.1) ---- */
    /* Checked BEFORE the dry run, so a dry run refuses a misconfiguration
     * before the machine is taken. */
    if (isnan(cfg.host_rate_gib_s)) {
        fprintf(stderr, "REFUSED: --host-rate-gib-s is required (spec "
                "2026-09-11-fixed-rate-ws-rerun §3.1 item 5): the "
                "antagonist's aggregate offered rate in GiB/s, or -1 for the "
                "free-running ladder\n");
        goto out;
    }
    if (cfg.host_rate_gib_s == 0.0) {
        fprintf(stderr, "REFUSED: --host-rate-gib-s 0 is not a rate (spec "
                "§3.1 item 5). \"No traffic\" is BALLAST: a window with no "
                "traffic and no busy core is an idle-neighbour turbo "
                "artifact, not a measurement. Use -1 for unpaced.\n");
        goto out;
    }
    if (cfg.host_rate_gib_s < 0.0 && cfg.host_rate_gib_s != -1.0) {
        fprintf(stderr, "REFUSED: --host-rate-gib-s %g: the only negative "
                "value is -1 (unpaced)\n", cfg.host_rate_gib_s);
        goto out;
    }
    if (strcmp(cfg.host_prefetch, "off") != 0 &&
        strcmp(cfg.host_prefetch, "on") != 0) {
        fprintf(stderr, "REFUSED: --host-prefetch must be off | on\n");
        goto out;
    }
    if (strcmp(cfg.host_page, "2m") != 0 && strcmp(cfg.host_page, "4k") != 0) {
        fprintf(stderr, "REFUSED: --host-page must be 2m | 4k\n");
        goto out;
    }
    const int expected_workers = HWK_REQ_CORES * cfg.host_threads_per_core;
    const int paced = (cfg.host_rate_gib_s > 0.0);
    const int prefetch_off = (strcmp(cfg.host_prefetch, "off") == 0);
    /* exp_init() ran host_timer_calibrate(); plat_pace_token_q16() returns 0
     * for an uncalibrated clock rather than pace against a guess. */
    const double tsc_per_ns = host_timer_tsc_per_ns();
    const uint64_t tok_q16 = paced
        ? plat_pace_token_q16(cfg.host_rate_gib_s * (double)(1ULL << 30),
                              expected_workers, HWK_LINE, HWK_TOKEN_LINES,
                              tsc_per_ns)
        : 0;
    if (paced && tok_q16 == 0) {
        fprintf(stderr, "REFUSED: the pacer token for %.3f GiB/s is 0 "
                "(tsc_per_ns %.4f): the clock is not calibrated\n",
                cfg.host_rate_gib_s, tsc_per_ns);
        goto out;
    }
    plat_report_kv_dbl(ctx->rep, "host_rate_gib_s_target",
                       paced ? cfg.host_rate_gib_s : -1.0);
    plat_report_kv_int(ctx->rep, "host_rate_token_lines", HWK_TOKEN_LINES);
    plat_report_kv_int(ctx->rep, "host_pace_tok_q16", (long long)tok_q16);
    plat_report_kv_dbl(ctx->rep, "tsc_per_ns", tsc_per_ns);
    plat_report_kv(ctx->rep, "host_prefetch", "%s", cfg.host_prefetch);
    plat_report_kv(ctx->rep, "host_page", "%s", cfg.host_page);
    plat_report_kv_int(ctx->rep, "host_page_seed", cfg.host_page_seed);

    if (ctx->dry_run) {
        printf("[dry-run] topology, buffers, workers and cells are skipped\n");
        if (paced)
            printf("[dry-run] offered %.3f GiB/s aggregate = %.4f GiB/s per "
                   "worker x %d, token %d lines, tok_q16 %" PRIu64
                   " (tsc_per_ns %.4f)\n",
                   cfg.host_rate_gib_s,
                   cfg.host_rate_gib_s / expected_workers, expected_workers,
                   HWK_TOKEN_LINES, tok_q16, tsc_per_ns);
        else
            printf("[dry-run] unpaced: the antagonist runs free\n");
        printf("[dry-run] topology: %d physical cores x %d worker(s) = %d workers\n",
               HWK_REQ_CORES, cfg.host_threads_per_core, expected_workers);
        printf("[dry-run] W ladder (%d):", cfg.nws);
        for (int i = 0; i < cfg.nws; i++)
            printf("%s%.2fMiB", i ? "," : " ",
                   (double)cfg.ws_values[i] / (1ULL << 20));
        printf("\n");
        printf("[dry-run] host_prefetch %s\n", cfg.host_prefetch);
        printf("[dry-run] host_page %s (seed %lld)\n", cfg.host_page,
               cfg.host_page_seed);
        plat_report_csv_header(ctx->rep, HWK_CSV_HEADER);
        return exp_finish(ctx);
    }

    /* ---- preflight ----------------------------------------------------- */
    if (exclusivity_check(cfg.force_shared, getpid()) != 0) goto out;

    hwk_pair_t pairs[HWK_MAX_PAIRS];
    int npairs = 0, nthreads = 0;
    if (cfg.host_cpu_pairs) {
        if (parse_cli_pairs(cfg.host_cpu_pairs, pairs, HWK_MAX_PAIRS, &npairs) != 0 ||
            verify_cli_pairs(pairs, npairs) != 0) {
            fprintf(stderr, "REFUSED: bad --host-cpu-pairs\n");
            goto out;
        }
        nthreads = npairs * cfg.host_threads_per_core;
    } else {
        if (discover_pairs(cfg.host_node, pairs, HWK_MAX_PAIRS,
                           &npairs, &nthreads) != 0) {
            fprintf(stderr, "REFUSED: topology check failed\n");
            goto out;
        }
    }
    /* discovery verifies both online SMT siblings; the requested worker
     * count selects one or both of that verified pair. */
    nthreads = npairs * cfg.host_threads_per_core;
    if (npairs != HWK_REQ_CORES || nthreads != expected_workers) {
        fprintf(stderr, "REFUSED: expected %d physical cores x %d worker(s) on "
                "node %d, found %d x %d\n", HWK_REQ_CORES,
                cfg.host_threads_per_core, cfg.host_node, npairs, nthreads);
        goto out;
    }
    /* 0x1a4 AS FOUND on an antagonist cpu, before any worker writes it.  The
     * restore puts back the value read, never a constant (root CLAUDE.md). */
    plat_report_kv_int(ctx->rep, "msr_1a4_before_run",
                       plat_cpu_prefetch_read(pairs[0].cpu[0]));

    if (cfg.pin_uncore) pin_uncore(1);

    /* ---- buffers + PA proofs -------------------------------------------- */
    int hdm_node = -1;
    (void)hdm_discover(&hdm_node);

    /* Reserve BEFORE allocating. Until 2026-09-11 the reservation ran after
     * both buffers were allocated, so a run on an empty pool silently got
     * 4 KiB pages for BOTH (log/sf_cliff_two_sided/20260911_060418_paced A0:
     * its device window thrashed the DCOH, solo 453-468 ns instead of 120).
     * Both buffers are now also CHECKED, and a wrong page size is REFUSED. */
    const int host_4k = (strcmp(cfg.host_page, "4k") == 0);
    reserve_hugepages(cfg.host_node,
                      (host_4k ? 0 : cfg.max_ws * npairs) + 2 * HWK_HP);
    reserve_hugepages(0, 8 * HWK_HP);

    bw_buf_t *hbuf = host_4k
        ? bw_alloc_scatter4k((size_t)cfg.max_ws * npairs, cfg.host_node,
                             (uint64_t)cfg.host_page_seed)
        : bw_alloc((size_t)cfg.max_ws * npairs, cfg.host_node, HWK_HP);
    if (!hbuf) {
        fprintf(stderr, "REFUSED: host buffer allocation failed\n");
        goto out;
    }
    bw_buf_describe(hbuf, "host-antagonist");
    const size_t host_pg = host_4k ? (size_t)BW_HP_4K : (size_t)HWK_HP;
    if (hbuf->hp_bytes != host_pg) {
        fprintf(stderr, "REFUSED: --host-page %s, but the host buffer got "
                "%zu KiB pages\n", cfg.host_page, hbuf->hp_bytes / 1024);
        goto out;
    }
    /* A 4k buffer must really be scattered: bw_alloc merges a chunk only
     * where a virtual neighbour is also the ascending physical neighbour, so
     * a scattered buffer has almost one chunk per page. */
    if (host_4k &&
        (size_t)hbuf->nchunks * 10 < (hbuf->bytes / BW_HP_4K) * 9) {
        fprintf(stderr, "REFUSED: --host-page 4k produced %d chunks for %zu "
                "pages -- the fault order did not scatter them\n",
                hbuf->nchunks, (size_t)(hbuf->bytes / BW_HP_4K));
        goto out;
    }

    bw_buf_t *dbuf = bw_alloc((size_t)(2 * HWK_HP), cfg.host_node, HWK_HP);
    if (!dbuf) {
        fprintf(stderr, "REFUSED: device buffer allocation failed\n");
        goto out;
    }
    bw_buf_describe(dbuf, "device-victim");
    if (!dbuf->used_hugetlb || dbuf->hp_bytes != (size_t)HWK_HP) {
        fprintf(stderr, "REFUSED: the device victim is not on 2 MiB "
                "hugepages -- a 4 KiB-scattered window thrashes the DCOH\n");
        goto out;
    }

    /* target_hdm proof: the victim must be provably OUTSIDE the HDM node. */
    if (hdm_node >= 0) {
        int out = bw_buf_pa_outside_node(dbuf, hdm_node);
        if (out != 1) {
            fprintf(stderr,
                "REFUSED: cannot prove the device buffer is outside the HDM "
                "window of node %d (%d) — target_hdm would be a guess.\n",
                hdm_node, out);
            goto out;
        }
    }
    /* Plan section 5.6: host and device PA ranges must be disjoint. */
    int pa_disjoint = 1;
    for (int h = 0; h < hbuf->nchunks && pa_disjoint; h++) {
        for (int d = 0; d < dbuf->nchunks; d++) {
            uint64_t hlo = hbuf->chunks[h].phys;
            uint64_t hhi = hlo + hbuf->chunks[h].bytes;
            uint64_t dlo = dbuf->chunks[d].phys;
            uint64_t dhi = dlo + dbuf->chunks[d].bytes;
            if (hlo < dhi && dlo < hhi) {
                pa_disjoint = 0;
                fprintf(stderr, "REFUSED: host chunk %d [%#" PRIx64 ",%#" PRIx64
                        ") overlaps device chunk %d [%#" PRIx64 ",%#" PRIx64 ")\n",
                        h, hlo, hhi, d, dlo, dhi);
                break;
            }
        }
    }
    if (!pa_disjoint) goto out;
    printf("[pa] host buffer and device buffer PA ranges are disjoint "
           "(host %d chunks, device %d chunks)\n", hbuf->nchunks, dbuf->nchunks);

    /* Both buffers' page tables, for sf_pair_occupancy.py: which (slice, SF
     * set) pairs a W really reaches depends on them (spec 2026-09-11 rev 4).
     * raw_data/ because the file scales with the page count. virt_off is
     * from the buffer base: core p owns [p*max_ws, (p+1)*max_ws). */
    FILE *pf = plat_report_raw_data(ctx->rep, "host_pages.csv");
    if (pf) {
        fprintf(pf, "buffer,virt_off,phys,bytes\n");
        for (int i = 0; i < hbuf->nchunks; i++)
            fprintf(pf, "host,%zu,%#" PRIx64 ",%zu\n",
                    (size_t)((unsigned char *)hbuf->chunks[i].virt -
                             (unsigned char *)hbuf->base),
                    hbuf->chunks[i].phys, hbuf->chunks[i].bytes);
        for (int i = 0; i < dbuf->nchunks; i++)
            fprintf(pf, "device,%zu,%#" PRIx64 ",%zu\n",
                    (size_t)((unsigned char *)dbuf->chunks[i].virt -
                             (unsigned char *)dbuf->base),
                    dbuf->chunks[i].phys, dbuf->chunks[i].bytes);
    }
    plat_report_kv_int(ctx->rep, "host_page_bytes", (long long)hbuf->hp_bytes);
    plat_report_kv_int(ctx->rep, "host_chunks", hbuf->nchunks);
    plat_report_kv_int(ctx->rep, "host_max_run_bytes",
                       (long long)hbuf->max_chunk_bytes);
    plat_report_kv_int(ctx->rep, "device_page_bytes", (long long)dbuf->hp_bytes);
    plat_report_kv_int(ctx->rep, "device_chunks", dbuf->nchunks);

    /* ---- device handle --------------------------------------------------- */
    tgen_handle_t h;
    if (avmm_check_version(cfg.bdf) != 0 || tgen_open(&h, cfg.bdf) != 0) {
        fprintf(stderr, "REFUSED: FPGA BAR unavailable for %s\n", cfg.bdf);
        goto out;
    }

    /* ---- H2D witness ----------------------------------------------------- */
    bw_h2d_t *h2d = NULL;
    if (strcmp(cfg.h2d_witness, "off") != 0) {
        h2d = bw_h2d_open(cfg.host_socket);
        if (!h2d) fprintf(stderr, "[warn] bw_h2d_open failed — h2d columns empty\n");
    }

    /* ---- CHA PMON -------------------------------------------------------- */
    /* Programmed ONCE for the whole sweep: plat_cha_program() freezes, resets
     * and rewrites every box, which is far too expensive per cell and would
     * also zero the counters mid-ladder.  The uncore clock is NOT pinned here
     * — this probe has its own pin_uncore() on MSR 0x620 and double-pinning
     * would fight it. */
    if (cfg.cha_pmon) {
        cha = plat_cha_open(PLAT_CHA_SOCKETS);
        if (!cha) {
            fprintf(stderr, "[warn] plat_cha_open failed — cha columns empty\n");
        } else {
            int nact = plat_cha_program(cha, HWK_CHA_EVTS, HWK_NSLOTS);
            if (nact <= 0) {
                fprintf(stderr, "[warn] plat_cha_program failed (%d)\n", nact);
                plat_cha_close(cha);
                cha = NULL;
            } else {
                printf("[cha] armed %d CHA(s):", nact);
                for (int s = 0; s < HWK_NSLOTS; s++)
                    printf(" %s", HWK_CHA_EVTS[s].name);
                printf("\n");
                plat_report_kv_int(ctx->rep, "cha_active_total", nact);
                plat_report_kv_int(ctx->rep, "cha_active_host_socket",
                                   plat_cha_nactive(cha, cfg.host_socket));
            }
        }
    }
    plat_report_kv_bool(ctx->rep, "cha_pmon", cha != NULL);

    /* ---- workers --------------------------------------------------------- */
    hwk_ctl_t ctls[HWK_MAX_PAIRS];
    memset(ctls, 0, sizeof(ctls));
    hwk_worker_t workers[HWK_MAX_PAIRS * 2];
    /* b->base is the linear virtual start: chunks[] are "both linear over
     * [0, bytes)" (bw_alloc.c), so core p owns [base + p*max_ws, ...+max_ws). */
    int nworkers = hwk_spawn(workers, ctls, pairs, npairs,
                             cfg.host_threads_per_core,
                             (const char *)hbuf->base, cfg.max_ws,
                             tok_q16, prefetch_off);
    if (nworkers < 0) goto out;
    if (prefetch_off) {
        int bad = 0;
        for (int i = 0; i < nworkers; i++) bad += workers[i].pf_err;
        plat_report_kv_int(ctx->rep, "host_prefetch_off_cpus",
                           plat_cpu_prefetch_count());
        if (bad) {
            fprintf(stderr, "REFUSED: %d antagonist cpu(s) kept their HW "
                    "prefetchers under --host-prefetch off; the ladder would "
                    "mix two constructions\n", bad);
            hwk_quit_join(ctls, npairs, workers, nworkers);
            goto out;
        }
    }
    hwk_set_W(ctls, npairs, cfg.ws_start);
    /* workers stay parked until the first W point releases them */

    /* ---- manifest --------------------------------------------------------- */
    char pairs_json[1024];
    {
        size_t off = 0;
        off += (size_t)snprintf(pairs_json, sizeof(pairs_json), "[");
        for (int i = 0; i < npairs && off < sizeof(pairs_json) - 64; i++)
            off += (size_t)snprintf(pairs_json + off, sizeof(pairs_json) - off,
                                    "%s[%d,%d]", i ? "," : "",
                                    pairs[i].cpu[0], pairs[i].cpu[1]);
        snprintf(pairs_json + off, sizeof(pairs_json) - off, "]");
    }
    char started_utc[64], finished_utc[64];
    utc_now(started_utc, sizeof(started_utc));

    plat_report_kv_int(ctx->rep, "schema_version", HWK_SCHEMA_VERSION);
    plat_report_kv(ctx->rep, "experiment", "host_ws_knee_device_hit_loop");
    plat_report_kv(ctx->rep, "started_utc", "%s", started_utc);
    plat_report_kv(ctx->rep, "finished_utc", "null");
    plat_report_kv_int(ctx->rep, "host_socket", cfg.host_socket);
    plat_report_kv_int(ctx->rep, "host_node", cfg.host_node);
    plat_report_kv_int(ctx->rep, "host_physical_cores", npairs);
    plat_report_kv_int(ctx->rep, "host_threads_per_core", cfg.host_threads_per_core);
    plat_report_kv(ctx->rep, "host_cpu_pairs", "%s", pairs_json);
    plat_report_kv_int(ctx->rep, "host_ws_start_bytes", (long long)cfg.ws_start);
    plat_report_kv_int(ctx->rep, "host_ws_end_bytes", (long long)cfg.ws_end);
    plat_report_kv_int(ctx->rep, "host_ws_step_bytes", (long long)cfg.ws_step);
    plat_report_kv_int(ctx->rep, "host_max_ws_resolved_bytes",
                       (long long)cfg.max_ws);
    plat_report_kv(ctx->rep, "host_layout", "fixed_per_physical_core_exact_prefix");
    plat_report_kv(ctx->rep, "host_walk_version", "exact_prefix_v1");
    plat_report_kv_int(ctx->rep, "host_walk_stride_bytes", HWK_WALK_STRIDE);
    plat_report_kv_int(ctx->rep, "host_walk_bytes_per_iter", HWK_WALK_STRIDE);
    plat_report_kv(ctx->rep, "host_ws_list_resolved", "%s",
                   cfg.host_ws_list ? cfg.host_ws_list : "start:end:step");
    plat_report_kv_bool(ctx->rep, "cha_witness_same_allocation", cfg.cha_witness_pass);
    plat_report_kv(ctx->rep, "device_target", "%s", cfg.device_target);
    plat_report_kv(ctx->rep, "device_hint", "%s", cfg.device_hint);
    plat_report_kv_int(ctx->rep, "device_window_bytes",
                       (long long)cfg.window_bytes);
    plat_report_kv_int(ctx->rep, "device_lines",
                       (long long)(cfg.window_bytes / HWK_LINE));
    plat_report_kv_int(ctx->rep, "m_lat", cfg.m_lat);
    plat_report_kv_int(ctx->rep, "m_bw", cfg.m_bw);
    plat_report_kv_int(ctx->rep, "reps", cfg.reps);
    plat_report_kv_dbl(ctx->rep, "host_warmup_s", cfg.host_warmup_s);
    plat_report_kv_bool(ctx->rep, "uncore_pinned", cfg.pin_uncore);
    plat_report_kv(ctx->rep, "notes",
                   "host and device PA ranges are disjoint");
    if (hdm_node >= 0)
        plat_report_kv_int(ctx->rep, "hdm_node", hdm_node);
    plat_report_kv_int(ctx->rep, "pa_disjoint", pa_disjoint);
    plat_report_kv(ctx->rep, "h2d_witness", "%s", cfg.h2d_witness);

    /* ---- CSV header -------------------------------------------------------- */
    plat_report_csv_header(ctx->rep, HWK_CSV_HEADER);

    /* ---- run id ------------------------------------------------------------ */
    char run_id[128];
    {
        /* log/sf_cliff_two_sided/<timestamp>/D_host_ws_knee -> <timestamp> */
        const char *d = ctx->out_dir ? ctx->out_dir : "";
        const char *slash = strrchr(d, '/');
        const char *base = slash ? slash + 1 : d;
        snprintf(run_id, sizeof(run_id), "%s", base);
    }

    cell_env_t env;
    memset(&env, 0, sizeof(env));
    env.ctx = ctx;
    env.cfg = &cfg;
    env.h   = &h;
    env.hbuf = hbuf;
    env.dbuf = dbuf;
    env.h2d  = h2d;
    env.cha  = cha;
    env.workers = workers;
    env.ctls = ctls;
    env.npairs = npairs;
    env.nworkers = nworkers;
    env.threads_per_core = cfg.host_threads_per_core;
    env.order_index = 0;
    snprintf(env.run_id, sizeof(env.run_id), "%s", run_id);

    /* ---- the sweep (plan section 5) ---------------------------------------- */
    int consec_fail = 0;
    int sweep_rc = 0;

    /* Spec 2026-09-11 §5.3's per-W table: co cells only, both modes. */
    const int nwpt = cfg.nws;
    hwk_wstat_t *wstat = calloc((size_t)nwpt, sizeof(*wstat));
    double *wgib = calloc((size_t)nwpt * (size_t)cfg.reps * 2, sizeof(double));
    if (wstat && wgib) {
        for (int i = 0; i < nwpt; i++) {
            wstat[i].gib = wgib + (size_t)i * (size_t)cfg.reps * 2;
            wstat[i].cap = cfg.reps * 2;
        }
        env.wstat = wstat;
        env.nwpt  = nwpt;
    }

    const uint64_t witness_ws[] = {1ULL<<20, 2ULL<<20, 3ULL<<20,
                                   4ULL<<20, 6ULL<<20, 8ULL<<20};
    for (int pass = 0; pass <= cfg.cha_witness_pass; pass++) {
        env.witness_pass = pass;
        const uint64_t *pass_ws = pass ? witness_ws : cfg.ws_values;
        const int pass_nws = pass ? 6 : cfg.nws;
        const int pass_reps = pass ? 3 : cfg.reps;
        if (pass) {
            env.wstat = NULL;
            cha = plat_cha_open(PLAT_CHA_SOCKETS);
            if (!cha || plat_cha_program(cha, HWK_CHA_EVTS, HWK_NSLOTS) <= 0) {
                fprintf(stderr, "REFUSED: cannot arm same-allocation CHA witness pass\n");
                sweep_rc = 2;
                goto sweep_done;
            }
            env.cha = cha;
            printf("[pass] CHA witness, same allocation, 6 W x 3 reps\n");
        }
    for (int rep = 1; rep <= pass_reps; rep++) {
        int ascending = (rep % 2 == 1);
        const char *m0 = (rep % 2 == 1) ? "lat" : "bw";
        const char *m1 = (rep % 2 == 1) ? "bw"  : "lat";

        /* solo anchors before the ladder: workers parked */
        env.active_start = 0.0; env.window_open = 0;
        for (int k = 0; k < 2; k++) {
            env.order_index++;
            const char *m = k == 0 ? m0 : m1;
            int rc = run_cell(&env, "solo_before", m, 0, rep);
            if (rc) consec_fail++;
            else    consec_fail = 0;
        }

        for (int wi = ascending ? 0 : pass_nws - 1;
             ascending ? wi < pass_nws : wi >= 0;
             wi += ascending ? 1 : -1) {
            uint64_t W = pass_ws[wi];
            hwk_set_W(ctls, npairs, W);
            env.active_start = now_s();
            env.window_open = 1;
            hwk_go(ctls, npairs);
            sleepf(cfg.host_warmup_s);
            for (int k = 0; k < 2; k++) {
                env.order_index++;
                const char *m = k == 0 ? m0 : m1;
                int rc = run_cell(&env, "co", m, W, rep);
                if (rc) {
                    consec_fail++;
                    fprintf(stderr, "[sweep] cell failed (rc %d) — %d in a row\n",
                            rc, consec_fail);
                } else {
                    consec_fail = 0;
                }
            }
            hwk_park(ctls, npairs);
            env.window_open = 0;
            if (consec_fail >= 3) {
                fprintf(stderr,
                    "[sweep] ABORT: 3 consecutive cell failures — the device "
                    "looks wedged (recover via TGEN_SOFT_RESET + the reset "
                    "ladder; a power cycle if DEVICE_READY stays 0)\n");
                sweep_rc = 2;
                goto sweep_done;
            }
        }

        /* solo anchors after the ladder */
        env.active_start = 0.0; env.window_open = 0;
        for (int k = 0; k < 2; k++) {
            env.order_index++;
            const char *m = k == 0 ? m0 : m1;
            int rc = run_cell(&env, "solo_after", m, 0, rep);
            if (rc) consec_fail++;
            else    consec_fail = 0;
        }
    }
    if (!pass && env.wstat) hwk_rate_table(ctx, &cfg, env.wstat, env.nwpt);
    }

sweep_done:
    hwk_quit_join(ctls, npairs, workers, nworkers);
    if (sweep_rc == 0)
        printf("[sweep] done: %d cells (%d rows), no failures\n",
               env.order_index, env.order_index);
    free(wstat);
    free(wgib);
    run_rc = sweep_rc;

out:
    utc_now(finished_utc, sizeof(finished_utc));
    plat_report_kv(ctx->rep, "finished_utc", "%s", finished_utc);
    if (cha) plat_cha_close(cha);   /* unfreezes the uncore PMON */
    if (cfg.pin_uncore) pin_uncore(0);
    const int frc = exp_finish(ctx);
    return frc ? frc : run_rc;
}
