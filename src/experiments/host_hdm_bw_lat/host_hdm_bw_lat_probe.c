/**
 * File: src/experiments/host_hdm_bw_lat/host_hdm_bw_lat_probe.c
 * Author: Peichen Guo
 * Description:
 *   Host -> HDM bandwidth-latency knee probe.  Experiment plan:
 *   doc/specs/2026-08-14-host-hdm-bw-lat-knee-queue-plan.zh.md
 *
 *   WHAT IT MEASURES.  The host-DRAM knee probe (host_bw_lat_probe) with both
 *   actors moved from host DRAM to the device HDM NUMA node: a pinned
 *   dependent-read latency victim on the device socket measures serialized
 *   HDM media read latency (a shuffled pointer chase over a 256 MiB ring,
 *   > LLC and > HDM$) while N paced pressure workers walk a 128 MiB/core HDM
 *   working set at a commanded aggregate bandwidth.  Published figure: x =
 *   ACHIEVED host->HDM read bandwidth (never the CLI target), y = loaded
 *   minus matched-solo chase latency.
 *
 *   THE MEDIA WITNESS.  iMC CAS cannot prove HDM media access (the media is
 *   behind the FPGA EMIF, not the host iMC — plan section 2).  The media
 *   witness is the FPGA HDM-AXI monitor (BAR2 frame 0x300): a host drain
 *   thread pops AR/R/AW/B beats and counts phases.  The drain's measured
 *   pop rate is ~170K beats/s (avmm_mem_read64 is ~1.5 us on this frame,
 *   not the ~50 ns assumed in the plan) — far below the fast chase
 *   (~2.8M beats/s) and any co-run pressure (tens to hundreds of M beats/s),
 *   so the ring overflows in those phases and their drain counts are lossy
 *   lower bounds ONLY.
 *   The one exact per-hop witness gates every cell:
 *     - solo_hdm_rd_lines_per_hop: the SLOW FLUSH WITNESS PASS (one
 *       dependent load per ~100 us, ~10K beats/s), run FIRST in each cell
 *       on a freshly RESET ring (the previous cell's co-run/recovery leaves
 *       the 1024-beat ring jammed for ~13 s of drain time).  Every next
 *       line is CLFLUSHed before the dependent load (a host CLFLUSH on an
 *       HDM line is a coherent invalidation that drains the device copy),
 *       so each hop is a forced cold media miss and the drained AR count
 *       over the pass is an EXACT per-hop request witness — near 1.0 proves
 *       the victim can reach HDM media.  The gate counts AR (request
 *       reaching the EMIF), not R: the R beats of the flush+load pattern
 *       lag their ARs by up to ~86 ms (a DCOH response-pipeline artifact
 *       seen in the beat dump), so an R bracket reads ~0 even though media
 *       access works.
 *
 *   THE CELL SEQUENCE (plan section 6): solo_before (pressure parked: fast
 *   chase latency + slow witness pass), warmup + co-run window (pressure
 *   released; victim fast chase + 100 ms bandwidth bins + counter brackets),
 *   then recovery_after (pressure parked; fast chase again).  delta_p50 =
 *   co - median(solo).  A cell is invalid if overlap < 0.98, short-bin COV
 *   > 3 %, the target overshoots, recovery does not close, the HDM PA proof
 *   fails, or the solo media witness is shallow (< 0.3 beats/hop) or
 *   implausible (> 2.5).
 *
 *   CO-RUN MEDIA RATE IS NOT COUNTABLE HOST-SIDE.  hdm_rd_gib_s is always
 *   -1 in V1: the ring (1024 beats) overflows within microseconds at any
 *   pressure rate, and the drained co-run count is a lossy mixed sample.
 *   A full media-rate witness needs RTL beat counters (not yet built).
 *
 *   OUTPUT (plan section 9): manifest.json, result.csv (one row per
 *   rep x target co-run cell), raw/<cell>.log.  Plot pipeline:
 *   python/experiments/host_hdm_bw_lat/plot_host_hdm_bw_lat.py; published
 *   figures go to doc/writing/plots/host_hdm_bw_lat_queue/.
 */

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include <immintrin.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_sampler.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_pmon.h"
#include "device/avmm.h"
#include "device/clst_monitor_host.h"
#include "device/hdm_discover.h"
#include "device/hdm_monitor.h"

/* bw_pmon.h drags in include/cha_mon.h, the bandwidth workstream's shim onto
 * plat_pmon_sampler.h.  We use its BW_PMON_GROUPS[BW_PMON_OCC] event table
 * (the TOR_OCCUPANCY/INSERTS + SF/LLC witness set) rather than re-declaring
 * the pmon_msr.h encodings a second time — that is the repo's no-second-copy
 * rule applied to CHA programming.  The shim is type-compatible: cha_mon_evt_t
 * IS plat_cha_sampler_evt_t, so the table feeds plat_cha_sampler_start_ex()
 * directly. */

#define HBL_MAX_PAIRS        64
#define HBL_LINE             64u
#define HBL_HP               (2ULL << 20)
#define HBL_MAX_TARGETS      64
#define HBL_MAX_BINS         4096
#define HBL_VBATCH           64          /* victim samples per burst          */
#define HBL_MAX_SAMPLES      65536       /* victim sample array cap           */
/* Per-sample start stride in slot space: sample k starts at slot k*STRIDE mod
 * n.  n is a power of two, STRIDE is odd, so the starts cover the whole ring
 * uniformly.  16777259 odd, ~n/2 with the default 256 MiB ring (n = 2^25). */
#define HBL_START_STRIDE     16777259ull
#define HBL_VICTIM_THROTTLE_S 0.020      /* idle between bursts past minimum  */
#define HBL_VICTIM_TIMEOUT_S 30.0
#define HBL_BIN_S            0.100       /* short-bin width, plan section 2.1 */
#define HBL_SAT_TARGET_FRAC  0.90        /* achieved < 0.9*target => saturated */
#define HBL_OVR_TARGET_FRAC  1.05        /* achieved > 1.05*target => broken   */
#define HBL_TARGET_ERR       0.03        /* pacing acceptance band            */
#define HBL_COV_MAX          0.03        /* short-bin COV acceptance           */
#define HBL_RECOVERY_ABS_NS  20.0
#define HBL_RECOVERY_REL     0.15        /* recovery band = max(abs, rel*p50)  */
/* Media-witness gate (plan section 4.2): solo flush-pass HDM ARs per chase
 * hop.  Near 1.0 when every dependent load really reaches HDM media.  Below
 * HBL_SHALLOW_HOP the chase is being absorbed by a host cache or the HDM$
 * (cell = victim_shallow_hdm, never plotted as media latency).  Above
 * HBL_IMPLAUSIBLE_HOP the monitor granularity / bracketing is wrong — the
 * plan says check the monitor, do not interpret it as queue. */
#define HBL_SHALLOW_HOP      0.30
#define HBL_IMPLAUSIBLE_HOP  2.50
/* --expect hit (path1): the victim ring is cache-resident and the media gates
 * above all invert.  Two witnesses, and the FPGA one is the primary:
 *   - chase AR per hop must be ~0.  On a cold row that bracket is only a
 *     LOSSY LOWER BOUND (the drain pops ~170K beats/s against a ~2.8M/s
 *     chase, so the ring overflows) -- but a lower bound near zero is exactly
 *     what a hit run needs, and with almost no beats the ring cannot overflow,
 *     so the caveat that makes it useless for path2 does not apply here.
 *   - the victim's own retired-load level mix (BW_VCORE_SET_LEVELS),
 *     per-thread and therefore immune to another tenant on the socket.
 * The flush witness pass is SKIPPED under hit: it CLFLUSHes every line before
 * loading it, which is the exact opposite of the residency being measured. */
#define HBL_HIT_AR_HOP       0.05        /* chase AR/hop above this => reached media */
#define HBL_HIT_MISS_HOP     0.20        /* L3 misses/hop above this => not a hit */
#define HBL_HIT_RING_MIN     (64ULL << 10)

/* Retired-load level mix of one victim pass, per hop. */
typedef struct {
    double l1, l2, l3, miss;
    int    ok;
} hbl_lvl_t;
/* Solo-chase p50 plausibility floor: measured on this frame, a cold (media)
 * dependent HDM read costs ~385-395 ns and an HDM$-hit one ~326-332 ns —
 * the 256 MiB ring was absorbed by the device HDM cache (p50 330), the 1 GiB
 * ring clears it (p50 385).  p50 below this floor means the chase never
 * reached media (chase_shallow_latency, invalid) even when the flush witness
 * passes. */
#define HBL_SOLO_P50_MIN_NS  360.0
/* Slow witness chase: one dependent HDM load per HBL_WITNESS_GAP_NS.  The
 * drain pops ~170K beats/s (measured; avmm is ~1.5 us/op on this frame);
 * ~10K beats/s never loses a beat, so the drained count over the pass is
 * exact.  HBL_WITNESS_FLUSH_NS sits between CLFLUSH and the load so the
 * device-side eviction (a CXL round trip, ~1 us) completes before the read. */
#define HBL_WITNESS_GAP_NS   100000ULL
#define HBL_WITNESS_FLUSH_NS 20000ULL
#define HBL_HDM_POLL_NS      20000ULL    /* idle drain poll interval          */

#define HBL_CSV_HEADER \
    "schema_version,run_id,rep,target_bw_gib_s,achieved_bw_gib_s," \
    "achieved_bw_cov,pressure_socket,pressure_node,pressure_cpus," \
    "pressure_threads,pressure_ws_bytes,pressure_chunk_bytes," \
    "pressure_completed_bytes,victim_cpu,victim_socket,victim_node," \
    "victim_target,victim_ws_bytes,victim_ring_seed,victim_hops_per_sample," \
    "victim_samples,lat_p50_ns,lat_p95_ns,lat_p99_ns,lat_mean_ns," \
    "solo_before_p50_ns,solo_after_p50_ns,delta_p50_ns,overlap_frac," \
    "hdm_rd_beats,hdm_wr_beats,solo_hdm_rd_lines_per_hop," \
    "flushed_hdm_rd_lines_per_hop,hdm_rd_gib_s," \
    "cxlmem_rd_beats,cxlmem_wr_beats,tor_inserts,tor_occupancy," \
    "remote_sf_witness,imc_cas_rd,imc_cas_wr,cha_group,cha_ev2,cha_ev3," \
    "rpq_inserts,rpq_occupancy,wpq_inserts,vcore_khz," \
    "vcore_clk,vcore_offc_occ,vcore_offc_ins,vcore_l1d_pend," \
    "valid,window_s,notes,expect,solo_l3_miss_per_hop,chase_hdm_ar_per_hop"

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int         host_socket;
    int         host_node;         /* CPU node (where the cores live)  */
    int         target_node;       /* memory node; -1 = hdm_discover   */
    int         victim_cpu;        /* -1 = auto (first pair's cpu0)   */
    const char *pressure_cpus;     /* optional "a:b,c:d,..." override */
    const char *targets;           /* "0,2,...,unpaced"               */
    const char *chunk_bytes;
    const char *ws_per_core;
    const char *ring_bytes;
    int         hops;
    int         samples;
    int         reps;
    double      window_s;
    double      warmup_s;
    long long   ring_seed_cli;    /* CLI dst (PLAT_OPT_U64 is long long)     */
    int         pin_uncore;
    const char *imc_witness;       /* "auto" | "off"                  */
    const char *bdf;               /* device BDF for the HDM monitor  */
    const char *victim_target;     /* "hdm" (V1; others REFUSED)      */
    /* CHA counter group for the co-window bracket.  "occ" (default) is the
     * historical all-IA TOR residency pair; "tor_drd" swaps in the
     * demand-data-read-miss pair (the victim's class); "ingress" swaps in
     * the pre-TOR RxC.IRQ pair.  One group per run — the three occupancy
     * events are all ctr0-only, so a decomposition takes three runs. */
    const char *cha_group;
    const char *vcore_set;         /* "offcore" | "walk" (bw_pmon.h)  */
    /* dram = the victim reaches HDM media every hop (path2, the original and
     * default).  hit = the ring is cache-resident (path1). */
    const char *expect;
    int         expect_hit;        /* resolved */
    /* AR-trace mode (2026-08-18): instead of the sweep, run two slow
     * per-hop-traced chase passes (pressure parked / unpaced) with the HDM
     * monitor capturing every victim beat, to measure the EMIF media time
     * (R.ts - AR.ts) of each victim hop in the device frame.  The victim's
     * ring must be ONE contiguous PA chunk so the monitor's address filter
     * can window it exactly (use --ring-bytes 256M). */
    int         ar_trace;
    int         trace_hops;        /* timed hops per pass             */
    int         trace_gap_us;     /* idle gap between hops           */
    /* "off" (default) disables the four classic HW prefetchers plus the L2
     * AMP (MSR 0x1a4 |= 0x2f) on every physical core this run uses, and
     * restores them at exit.  "on" leaves the MSR as found.
     *
     * The default is OFF because the pressure walk is a SEQUENTIAL stream:
     * with the prefetchers on, the unpaced ceiling is partly the prefetcher's
     * number, not the core's, and the two are not separable after the fact.
     * The victim is a random pointer chase and is prefetch-immune either way
     * (A/B'd in log/host_hdm_bw_lat/decomp3_nopf: inserts/hop unchanged), so
     * this flag moves the x axis of the figure, not the y axis.
     * Every host bandwidth run in this repo before 2026-08-18 was taken with
     * the prefetchers ON and did not record the MSR -- see
     * msr_1a4_before_run, which is why those runs cannot be compared against
     * these. */
    const char *prefetch;

    /* resolved */
    uint64_t chunk, ws_per_core_b, ring_b;
    uint64_t ring_seed;
    double   target_list[HBL_MAX_TARGETS];
    int      ntargets;
    int      cha_gid;             /* resolved bw_pmon_group_t                */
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

/* "0,2,4,unpaced,10" -> doubles; "unpaced" -> -1 (full throttle). */
static int parse_targets(const char *s, double *out, int max)
{
    int n = 0;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", s ? s : "");
    for (char *tok = strtok(buf, ", \t\n"); tok && n < max;
         tok = strtok(NULL, ", \t\n")) {
        if (strcmp(tok, "unpaced") == 0) out[n++] = -1.0;
        else {
            char *end = NULL;
            errno = 0;
            double v = strtod(tok, &end);
            if (errno || end == tok || *end || v < 0.0) return -1;
            out[n++] = v;
        }
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* sysfs topology (same discovery host_ws_knee_probe uses)             */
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
    if (read_sysfs_first_int(path, &v) != 0) return 1;   /* missing = online */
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

/* One physical core: its two SMT thread ids, ascending. */
typedef struct {
    int cpu[2];
} hbl_pair_t;

/* Every physical core of @node's socket as an SMT pair.  Refuses anything
 * that is not exactly 2 online siblings per core.  NOTE: discovery runs on
 * the CPU node (host_node), never on the CPU-less HDM target node. */
static int discover_pairs(int node, hbl_pair_t *pairs, int max,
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

/* Validate a CLI-given pair list: each pair is one physical core, both
 * members online. */
static int verify_cli_pairs(hbl_pair_t *pairs, int n)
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

/* Parse "--pressure-cpus a:b,c:d,..." into @pairs. */
static int parse_cli_pairs(const char *s, hbl_pair_t *pairs, int max, int *out_n)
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
/* Uncore pin + hugepages                                              */
/* ------------------------------------------------------------------ */

/* Pin (or restore) the uncore clock: MSR 0x620 = 0x1717 (2.3 GHz) and the
 * stock 0x817, written on both sockets (cpus 0 and 32).  Same as the other
 * probes; a failure is a warning, not a refusal. */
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

/* Unfreeze the global PMON freeze bit on both sockets (MSR 0x2ff0).  The CHA
 * sampler freezes on stop, and a frozen bit makes every later perf read 0. */
static void unfreeze_pmon(void)
{
    int fd0, fd32;
    if (open_msr_fd(&fd0, 0) == 0) { pmon_freeze_all(fd0, 0); close(fd0); }
    if (open_msr_fd(&fd32, 32) == 0) { pmon_freeze_all(fd32, 0); close(fd32); }
}

/* Ensure node @node has >= @need_bytes of 2 MiB hugepages free.  Best effort:
 * the HDM node has no cores, and if its hugetlb pool cannot be grown the
 * allocator falls back to 4 KiB pages (the probe is host-side only; PA
 * contiguity is not required). */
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
    int need = (int)((need_bytes + HBL_HP - 1) / HBL_HP) + 32;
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

/* ------------------------------------------------------------------ */
/* Time helpers                                                        */
/* ------------------------------------------------------------------ */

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

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleepf(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------ */
/* Pressure workers                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    volatile uint64_t go;         /* 1 = walk; workers spin on this          */
    char         pad0[64 - sizeof(uint64_t)];
    volatile uint64_t stop;       /* 1 = workers exit                        */
    char         pad1[64 - sizeof(uint64_t)];
    volatile uint64_t start_ns;   /* pacing epoch                            */
    char         pad2[64 - sizeof(uint64_t)];
    volatile uint64_t period_ns;  /* global WAVE period; 0 = unpaced         */
    char         pad3[64 - sizeof(uint64_t)];
    volatile uint64_t chunk_id;   /* fetch_add per completed chunk           */
    char         pad4[64 - sizeof(uint64_t)];
    volatile uint64_t nworkers;   /* workers per wave (integer divide below) */
    char         pad5[64 - sizeof(uint64_t)];
} __attribute__((aligned(64))) hbl_ctl_t;

typedef struct {
    hbl_ctl_t         *ctl;
    const char        *stripe;        /* this worker's stripe base           */
    uint64_t           stripe_bytes;
    uint64_t           chunk_bytes;
    int                cpu;
    pthread_t          thr;
    volatile int       ready;
    volatile int       parked;        /* 1 = waiting at the go spin loop     */
    volatile uint64_t  lines;         /* cumulative lines read               */
} __attribute__((aligned(64))) hbl_worker_t;

static volatile uint64_t g_hbl_sink;

/* The plan's section 4.1 kernel: 8 accumulator chains, two 32 B loads per
 * line, chunked by --chunk-bytes, then a global-deadline wait.  AVX2 scoped
 * to this function like the rest of the bandwidth harness. */
#pragma GCC target("avx2")
static void *hbl_worker_fn(void *argp)
{
    hbl_worker_t *w = argp;
    (void)plat_cpu_pin_and_ramp(w->cpu);
    w->ready = 1;

    __m256i acc[8];
    for (int i = 0; i < 8; i++) acc[i] = _mm256_setzero_si256();

    uint64_t pos = 0;
    uint64_t chunk_lines = w->chunk_bytes / HBL_LINE;

    for (;;) {
        while (!w->ctl->go) {
            w->parked = 1;
            if (w->ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;

        uint64_t my = __atomic_fetch_add(&w->ctl->chunk_id, 1, __ATOMIC_RELAXED);
        /* All workers of the same wave share one deadline: the wave (all n
         * workers in parallel) is the delivery unit.  A per-chunk deadline
         * (my * period) serializes the pipeline to ONE chunk per period —
         * n times slower than the target. */
        uint64_t wave = my / w->ctl->nworkers;
        uint64_t dl = w->ctl->start_ns + wave * w->ctl->period_ns;

        /* One unrolled iteration = 4 lines = 256 B, two loads per line into
         * alternating accumulator chains so the adds never gate the loads. */
        const char *c = w->stripe + pos;
        uint64_t lines_this_chunk = 0;
        for (uint64_t i = 0; i + 4 <= chunk_lines; i += 4) {
            const __m256i *v = (const __m256i *)(c + i * HBL_LINE);
            acc[0] = _mm256_add_epi64(acc[0], _mm256_load_si256(v + 0));
            acc[1] = _mm256_add_epi64(acc[1], _mm256_load_si256(v + 1));
            acc[2] = _mm256_add_epi64(acc[2], _mm256_load_si256(v + 2));
            acc[3] = _mm256_add_epi64(acc[3], _mm256_load_si256(v + 3));
            acc[4] = _mm256_add_epi64(acc[4], _mm256_load_si256(v + 4));
            acc[5] = _mm256_add_epi64(acc[5], _mm256_load_si256(v + 5));
            acc[6] = _mm256_add_epi64(acc[6], _mm256_load_si256(v + 6));
            acc[7] = _mm256_add_epi64(acc[7], _mm256_load_si256(v + 7));
            lines_this_chunk += 4;
        }
        w->lines += lines_this_chunk;

        pos += w->chunk_bytes;
        if (pos >= w->stripe_bytes) pos = 0;

        /* Global-deadline pacing.  A park (go=0) breaks the wait within one
         * chunk period.  period == 0 means unpaced: never wait. */
        uint64_t period = w->ctl->period_ns;
        if (period) {
            uint64_t now = now_ns();
            while (now < dl) {
                if (!w->ctl->go) break;
                if (dl - now > 200000ULL) {
                    struct timespec ts = { 0, (long)(dl - now - 50000ULL) };
                    nanosleep(&ts, NULL);
                    now = now_ns();
                } else {
                    _mm_pause();
                    now = now_ns();
                }
            }
        }
    }
out:
    for (int i = 1; i < 8; i++) acc[0] = _mm256_add_epi64(acc[0], acc[i]);
    g_hbl_sink = (uint64_t)_mm256_extract_epi64(acc[0], 0)
               + (uint64_t)_mm256_extract_epi64(acc[0], 1)
               + (uint64_t)_mm256_extract_epi64(acc[0], 2)
               + (uint64_t)_mm256_extract_epi64(acc[0], 3);
    return NULL;
}

static uint64_t hbl_lines_sum(hbl_worker_t *ws, int n)
{
    uint64_t sum = 0;
    for (int i = 0; i < n; i++) sum += ws[i].lines;
    return sum;
}

/* Release the workers for a cell: 0 = keep parked, period=0 + go=1 = unpaced,
 * else paced at @target_gib_s.  Must be called with workers parked. */
static void hbl_release(hbl_ctl_t *ctl, int n, double target_gib_s,
                        uint64_t chunk_bytes)
{
    if (target_gib_s < 0.0) {                           /* unpaced: full throttle */
        ctl->period_ns = 0;
    } else if (target_gib_s == 0.0) {
        return;                                         /* stays parked */
    } else {
        double target_bps = target_gib_s * (double)(1ULL << 30);
        ctl->period_ns = (uint64_t)((double)chunk_bytes * (double)n * 1e9
                                    / target_bps);
        if (ctl->period_ns < 1) ctl->period_ns = 1;
    }
    ctl->start_ns = now_ns();
    __atomic_store_n(&ctl->chunk_id, 0, __ATOMIC_RELAXED);
    ctl->go = 1;
}

/* Park the workers and wait until every one of them is at the spin loop.
 * Returns 0 when parked, -1 on timeout (a worker stuck mid-window). */
static int hbl_park(hbl_ctl_t *ctl, hbl_worker_t *ws, int n)
{
    ctl->go = 0;
    double t0 = now_s();
    for (;;) {
        int all = 1;
        for (int i = 0; i < n; i++) if (!ws[i].parked) { all = 0; break; }
        if (all) return 0;
        if (now_s() - t0 > 5.0) {
            fprintf(stderr, "[park] timeout waiting for workers\n");
            return -1;
        }
        sleepf(0.001);
    }
}

static void hbl_quit(hbl_ctl_t *ctl, hbl_worker_t *ws, int n)
{
    /* Park first, then stop: a worker only checks ctl->stop from the park
     * spin loop, so releasing with go=1 would let it run chunks and wait on
     * pacing deadlines forever, never re-entering the park loop, and the
     * join below would hang.  With go=0 the pacing wait breaks on
     * !ctl->go, the worker re-parks, and the stop check fires. */
    ctl->go = 0;
    ctl->stop = 1;
    for (int i = 0; i < n; i++) pthread_join(ws[i].thr, NULL);
}

/* ------------------------------------------------------------------ */
/* HDM monitor drain thread                                            */
/* ------------------------------------------------------------------ */

/* Global so run_victim_witness can bracket it; one probe process owns the
 * HDM frame, exactly like the CLST monitor's one-per-process rule. */
static struct {
    struct avmm_mem mem;
    pthread_t     thr;
    volatile int  ready;      /* 1 once armed and running               */
    volatile int  err;        /* MMIO failure: cells must be invalid    */
    volatile int  quit;
    volatile uint64_t ar, r, aw, b;   /* cumulative phase counts        */
    uint64_t      last_seq;   /* drain-thread private                   */
    /* Debug: while set, the drain dumps each popped beat to dump_f (the
     * witness pass only — ≤ a few hundred beats, ring never overflows).
     * Set/cleared around the pass by run_victim_witness. */
    FILE        *dump_f;
    unsigned     dump_limit;
    unsigned     dump_count;
    /* AR-trace in-memory capture: while cap is set, every popped beat that
     * survives the ts bracket is also appended here (the trace passes are
     * ~40K beats/s, far under the ~170K/s drain ceiling). */
    hdm_evt_t   *cap;
    volatile unsigned cap_n;
    unsigned     cap_max;
    /* Witness bracketing in beat-time.  The drain pops the FIFO in ts order
     * (the ring is 1024 deep; the previous cell's chase and its DCOH
     * maintenance beats drain for seconds after the cell ends).  A host-side
     * ar0/r0 bracket counts those stale beats when they pop during the
     * witness window — measured up to 3.15 AR/hop (cell 11, coarse1) even
     * though the media path was clean.  ts_filter+ts_min (shared 48-bit
     * cycle counter, CLST_OFF_GLOBAL_TIMER, same clock as the beat ts) make
     * the bracket exact: only beats created after the pass start count. */
    volatile uint64_t ts_min;
    volatile int      ts_filter;
} g_drain;

/* Pop beats from the HDM-AXI frame (0x300) and count phases.  Protocol per
 * clst_mon.c hdm_drain(): poll STATUS; beat_valid + seq != last -> read
 * LO/HI, write BEAT_DONE, decode.  Idle poll is HBL_HDM_POLL_NS so the BAR
 * is not hammered; a burst pop loop runs back-to-back while beats exist. */
static void *hdm_drain_fn(void *argp)
{
    (void)argp;
    for (;;) {
        if (g_drain.quit) break;
        uint64_t status;
        if (avmm_mem_read64(&g_drain.mem, HDM_BASE + HDM_OFF_STATUS,
                            &status) != 0) {
            fprintf(stderr, "[hdm] STATUS read failed\n");
            g_drain.err = 1;
            break;
        }
        if (!(status & (1ULL << CLST_STATUS_BEAT_VALID_BIT))) {
            struct timespec ts = { 0, HBL_HDM_POLL_NS };
            nanosleep(&ts, NULL);
            continue;
        }
        uint32_t seq = (uint32_t)(status >> CLST_STATUS_SEQ_SHIFT);
        if (seq == g_drain.last_seq) {
            struct timespec ts = { 0, HBL_HDM_POLL_NS };
            nanosleep(&ts, NULL);
            continue;
        }
        uint64_t lo, hi;
        if (avmm_mem_read64(&g_drain.mem, HDM_BASE + HDM_OFF_DATA_LO, &lo) != 0 ||
            avmm_mem_read64(&g_drain.mem, HDM_BASE + HDM_OFF_DATA_HI, &hi) != 0) {
            fprintf(stderr, "[hdm] DATA read failed\n");
            g_drain.err = 1;
            break;
        }
        g_drain.last_seq = seq;
        if (avmm_mem_write64(&g_drain.mem, HDM_BASE + HDM_OFF_BEAT_DONE,
                             1ull) != 0) {
            fprintf(stderr, "[hdm] BEAT_DONE write failed\n");
            g_drain.err = 1;
            break;
        }
        hdm_evt_t h;
        hdm_decode(lo, hi, &h);
        if (g_drain.ts_filter && h.ts < g_drain.ts_min) continue;
        switch (h.phase) {
        case HDM_PH_AR: g_drain.ar++; break;
        case HDM_PH_R:  g_drain.r++;  break;
        case HDM_PH_AW: g_drain.aw++; break;
        case HDM_PH_B:  g_drain.b++;  break;
        default: break;
        }
        if (g_drain.cap && g_drain.cap_n < g_drain.cap_max)
            g_drain.cap[g_drain.cap_n++] = h;
        if (g_drain.dump_f && g_drain.dump_count < g_drain.dump_limit) {
            fprintf(g_drain.dump_f,
                    "beat ph=%d addr=%llu id=%u resp=%u ts=%llu\n",
                    (int)h.phase, (unsigned long long)h.addr,
                    (unsigned)h.id, (unsigned)h.resp,
                    (unsigned long long)h.ts);
            g_drain.dump_count++;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Latency victim                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    void *const     *ring;          /* chase ring base (slot addresses)      */
    unsigned         hops;
    uint64_t         slots;         /* ring slots (power of two, = n)        */
    int              cpu;
    int              min_samples;
    pthread_t        thr;
    volatile int     ready;
    volatile int     waiting;       /* 1 = parked at the go spin loop        */
    volatile int     stop;          /* per-pass: ends the sampling loop      */
    volatile int     quit;          /* permanent: ends the thread (park loop)*/
    volatile int     go;
    volatile uint64_t nsamples;
    uint64_t         k;             /* thread-local sample counter: the      */
                                    /* per-sample start slot is k*STRIDE mod n */
    double           active_t0, active_t1;   /* wall seconds, monotonic     */
    uint64_t         ticks[HBL_MAX_SAMPLES]; /* raw TSC ticks per sample    */
    /* Slow media-witness pass: one dependent load per HBL_WITNESS_GAP_NS.
     * witness_req is set between passes; the thread runs the witness chase
     * (timing discarded — only the drain thread's beat count matters), then
     * parks again with witness_done=1. */
    volatile int     witness_req;
    volatile int     witness_done;
    unsigned         witness_hops;
    /* AR-trace pass: per-hop TIMED cold loads (no CLFLUSH — the caller
     * pre-flushed the chain), one every trace_gap_ns, latencies into
     * ticks[].  Reuses witness_done as the completion flag. */
    volatile int     trace_req;
    unsigned         trace_hops;
    uint64_t         trace_gap_ns;
    const void      *trace_start;   /* slot address the pass starts at */
    uint64_t         tstart[HBL_MAX_SAMPLES];  /* per-hop CLOCK_MONOTONIC
                                                * issue time (ar-trace) */
} hbl_victim_t;

static hbl_victim_t g_victim;

static void *hbl_victim_fn(void *argp)
{
    hbl_victim_t *v = argp;
    (void)plat_cpu_pin_and_ramp(v->cpu);
    v->ready = 1;
    for (;;) {
        while (!v->go) {
            v->waiting = 1;
            if (v->quit) goto out;
            _mm_pause();
        }
        v->waiting = 0;

        if (v->trace_req) {
            const void *p = v->trace_start;
            for (unsigned i = 0; i < v->trace_hops; i++) {
                host_op_result_t r;
                /* One timed dependent load from slot address p (the line was
                 * pre-flushed: host-cold, device-cold -> a real media read),
                 * then advance on a hot re-read of the same line.  The
                 * monotonic issue stamp pairs this hop with its AR beat in
                 * the device clock (see run_ar_trace). */
                v->tstart[i] = now_ns();
                host_load_chase((void *const *)p, 1, &r);
                v->ticks[i] = r.latency_ticks;
                p = *(const void *volatile *)p;
                uint64_t dl = now_ns() + v->trace_gap_ns;
                while (now_ns() < dl) _mm_pause();
            }
            v->nsamples = v->trace_hops;
            v->witness_done = 1;
            v->go = 0;
            continue;
        }

        if (v->witness_req) {
            uint64_t s = (v->k * HBL_START_STRIDE) & (v->slots - 1);
            const void *p = v->ring[s];
            uint64_t hops = v->witness_hops;
            for (uint64_t i = 0; i < hops; i++) {
                /* Flush the NEXT line before reading it.  The slow pass is
                 * the per-hop MEDIA witness, so every dependent load must be
                 * a cold media miss: the fast chase (and earlier cells) may
                 * have left these lines in the device HDM$, and a warm read
                 * is served by the device cache without an EMIF beat — the
                 * gate would then misreport a shallow victim.  A host
                 * CLFLUSH on an HDM line is a coherent invalidation that
                 * drains the device copy, so the following load is forced
                 * to HDM media. */
                _mm_clflush(p);
                _mm_mfence();
                /* The flush's device-side eviction lags the host-side mfence
                 * (a CXL round trip); wait so the load really misses. */
                uint64_t dw = now_ns() + HBL_WITNESS_FLUSH_NS;
                while (now_ns() < dw) _mm_pause();
                p = *(const void *volatile *)p;
                /* ~100 us between dependent loads: the HDM monitor ring is
                 * 1024 beats deep and the drain pops ~170K beats/s, so
                 * ~10K beats/s never loses a beat and the drained AR count
                 * over this pass is an exact per-hop media witness.  (R
                 * beats of this flush+load pattern lag their ARs by up to
                 * ~86 ms in the DCOH response pipeline — informational.) */
                uint64_t dl = now_ns() + HBL_WITNESS_GAP_NS;
                while (now_ns() < dl) _mm_pause();
            }
            v->witness_done = 1;
            v->go = 0;
            continue;
        }

        while (!v->stop) {
            uint64_t n = v->nsamples;
            if (n == 0) v->active_t0 = now_s();
            for (int k = 0; k < HBL_VBATCH && n < HBL_MAX_SAMPLES && !v->stop;
                 k++) {
                host_op_result_t r;
                /* Each sample starts at a different cycle position
                 * (k*STRIDE mod n, n power of two).  A chase from a fixed
                 * start always revisits the same 256 lines, which stay L1
                 * resident and never reach the media; spread starts make the
                 * union of all samples cover the whole ring, so the chase
                 * is a real HDM media probe (>LLC and >HDM$ ring). */
                uint64_t s = (v->k * HBL_START_STRIDE) & (v->slots - 1);
                host_load_chase(&v->ring[s], v->hops, &r);
                v->ticks[n++] = r.latency_ticks;
                v->k++;
            }
            v->nsamples = n;
            /* Past the minimum, idle between bursts so the injection rate
             * stays a few percent of the window.  HBL_MAX_SAMPLES is large
             * enough that a <= 5 s window never exhausts it. */
            if (n >= (uint64_t)v->min_samples) sleepf(HBL_VICTIM_THROTTLE_S);
            if (n >= HBL_MAX_SAMPLES) break;
        }
        v->active_t1 = now_s();
        /* Return to the parked state after a stop; a later pass re-launches
         * with go=1.  The thread only exits on quit (set at sweep end), so a
         * stop can never race a launch and kill the thread. */
        v->go = 0;
    }
out:
    return NULL;
}

/* Start a fresh victim pass; the thread samples until stop is set. */
static void victim_launch(hbl_victim_t *v, int min_samples)
{
    v->min_samples = min_samples;
    v->active_t0 = v->active_t1 = 0.0;
    __atomic_store_n(&v->nsamples, 0, __ATOMIC_RELAXED);
    v->stop = 0;
    v->go = 1;
}

/* Stop the current pass and wait until the thread parks. */
static void victim_stop_wait(hbl_victim_t *v)
{
    v->stop = 1;
    double t0 = now_s();
    while (!v->waiting && now_s() - t0 < HBL_VICTIM_TIMEOUT_S) sleepf(0.001);
}

/* Run one slow media-witness pass and return the drained HDM beat counts
 * (ar/r/aw/b) across it.  If dump_to is non-NULL, every popped beat of the
 * pass is also logged to it (phase/addr/id/resp/timestamp — a few hundred
 * beats, ring never overflows; used to validate the tap vs the ring).  The
 * dump window is kept open ~50 ms past the pass so the last R beats land.
 *
 * The bracket is beat-time, not host-time: ts_min is read from the shared
 * 48-bit cycle counter (CLST_OFF_GLOBAL_TIMER) BEFORE the pass is launched,
 * and the drain skips any beat created before it.  Without this, stale beats
 * from the previous cell's chase and its DCOH maintenance (which drain for
 * seconds after the cell ends) inflate the gate — measured 3.15 AR/hop
 * (coarse1 cell 11) with a clean media path.  Returns 0 on success, -1 if
 * the drain is unavailable or the victim timed out. */
static int run_victim_witness(uint64_t hops,
                              uint64_t *ar, uint64_t *r,
                              uint64_t *aw, uint64_t *b,
                              FILE *dump_to)
{
    if (!g_drain.ready || g_drain.err) return -1;
    uint64_t ar0 = g_drain.ar, r0 = g_drain.r;
    uint64_t aw0 = g_drain.aw, b0 = g_drain.b;
    uint64_t timer;
    if (avmm_mem_read64(&g_drain.mem, CLST_OFF_GLOBAL_TIMER, &timer) != 0) {
        fprintf(stderr, "[hdm] GLOBAL_TIMER read failed\n");
        return -1;
    }
    g_drain.ts_min = timer;
    g_drain.ts_filter = 1;

    if (dump_to) {
        g_drain.dump_f = dump_to;
        g_drain.dump_limit = 4096;
        g_drain.dump_count = 0;
    }
    g_victim.witness_hops = (unsigned)hops;
    g_victim.witness_req = 1;
    g_victim.witness_done = 0;
    g_victim.go = 1;
    double t0 = now_s();
    while (!g_victim.witness_done && now_s() - t0 < HBL_VICTIM_TIMEOUT_S)
        sleepf(0.002);
    int ok = g_victim.witness_done;
    g_victim.witness_req = 0;
    while (!g_victim.waiting && now_s() - t0 < HBL_VICTIM_TIMEOUT_S)
        sleepf(0.001);
    if (!ok) return -1;
    if (dump_to) {
        sleepf(0.05);           /* let the last R beats drain past the pass */
        g_drain.dump_f = NULL;
        g_drain.dump_limit = 0;
    }
    g_drain.ts_filter = 0;

    *ar = g_drain.ar - ar0;
    *r  = g_drain.r - r0;
    *aw = g_drain.aw - aw0;
    *b  = g_drain.b - b0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* AR-trace mode                                                       */
/* ------------------------------------------------------------------ */

static int cmp_u64_at(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* Two slow per-hop-traced chase passes (pressure parked, then unpaced) with
 * the HDM monitor capturing every beat: the per-hop media time (R.ts - AR.ts)
 * in the device frame, matched to the per-hop host latency.  Pass 0 runs
 * UNfiltered and doubles as the PA -> device-offset calibration (the filter
 * window is device-offset space; the delta is discovered by matching the
 * captured AR line addresses against the chain's known PAs).  Pass 1 windows
 * the monitor to the ring so the unpaced pressure stream (~280M beats/s,
 * >1000x the drain ceiling) is dropped in hardware and the victim's ~40K
 * beats/s drain losslessly.  Raw outputs: artrace_beats.csv (pass, phase,
 * addr_line, id, ts@400MHz) and artrace_host.csv (pass, hop, host_ns, pa). */
static int run_ar_trace(exp_ctx_t *ctx, cfg_t *cfg, const bw_buf_t *vring,
                        hbl_ctl_t *ctl, hbl_worker_t *workers, int nworkers)
{
    (void)vring;   /* the trace uses its own buffer; the ring stays idle */
    const unsigned H = (unsigned)cfg->trace_hops;
    const uint64_t gap_ns = (uint64_t)cfg->trace_gap_us * 1000ull;
    if (!g_drain.ready || g_drain.err) {
        fprintf(stderr, "REFUSED: --ar-trace needs the HDM monitor\n");
        return -1;
    }
    /* A DEDICATED one-hugepage buffer: 2 MiB is one bw_alloc chunk by
     * construction (the HDM node's hugepage pool fragments at 2 MiB, so a
     * larger single-chunk buffer is luck), and the monitor filter windows it
     * exactly.  The chain is LINE-granular (one 8-byte slot at the head of
     * each 64 B line, full-cycle affine permutation over the 32768 lines),
     * so every hop is a distinct line and 2 passes x trace_hops never
     * revisit one. */
    const uint64_t tbytes = 2ull << 20;
    const uint64_t nlines = tbytes / HBL_LINE;
    if (H < 64 || 2ull * H > nlines || H > HBL_MAX_SAMPLES) {
        fprintf(stderr, "REFUSED: 64 <= trace-hops <= %llu\n",
                (unsigned long long)(nlines / 2));
        return -1;
    }
    bw_buf_t *tbuf = bw_alloc((size_t)tbytes, cfg->target_node, HBL_HP);
    if (!tbuf || tbuf->nchunks != 1) {
        fprintf(stderr, "REFUSED: ar-trace buffer alloc failed (chunks=%d)\n",
                tbuf ? tbuf->nchunks : -1);
        return -1;
    }
    bw_buf_describe(tbuf, "ar-trace");
    {
        /* splitmix on ring_seed+1 for the line-permutation constants */
        uint64_t z = cfg->ring_seed + 1 + 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        uint64_t a = 4 * (z >> 2) + 1;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        uint64_t b = (z | 1ULL) & (nlines - 1);
        char *tb = (char *)tbuf->base;
        for (uint64_t i = 0; i < nlines; i++) {
            uint64_t f = (a * i + b) & (nlines - 1);
            *(uint64_t *)(tb + i * HBL_LINE) =
                (uint64_t)(uintptr_t)(tb + f * HBL_LINE);
        }
    }
    const uint64_t pa0 = tbuf->chunks[0].phys;
    const char *base = (const char *)tbuf->base;

    FILE *fb = plat_report_raw(ctx->rep, "artrace_beats.csv");
    FILE *fh = plat_report_raw(ctx->rep, "artrace_host.csv");
    fprintf(fb, "pass,phase,addr_line,id,ts\n");
    fprintf(fh, "pass,hop,host_start_ns,host_ns,pa\n");

    g_drain.cap_max = 1u << 18;
    g_drain.cap = malloc(sizeof(hdm_evt_t) * g_drain.cap_max);
    uint64_t *pa = malloc(sizeof(uint64_t) * H);
    uint64_t *pas = malloc(sizeof(uint64_t) * H);
    if (!g_drain.cap || !pa || !pas) { errno = ENOMEM; return -1; }

    const void *p = (const void *)base;          /* chain cursor: line 0 */
    long long delta = 0;                 /* device_offset_byte - PA      */
    int have_delta = 0;
    int rc = -1;

    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            if (!have_delta) {
                fprintf(stderr, "[artrace] no PA->offset delta from pass 0; "
                        "an unfiltered loaded pass would overflow -> ABORT\n");
                goto out;
            }
            uint64_t fstart = (uint64_t)((long long)pa0 + delta);
            uint64_t flines = nlines;
            if (avmm_mem_write64(&g_drain.mem, HDM_BASE + HDM_OFF_FILT_START,
                                 fstart) != 0 ||
                avmm_mem_write64(&g_drain.mem, HDM_BASE + HDM_OFF_FILT_LEN,
                                 flines) != 0 ||
                avmm_mem_write64(&g_drain.mem, HDM_BASE + HDM_OFF_FILT_CTRL,
                                 HDM_FILT_CTRL_ADDR_EN) != 0) {
                fprintf(stderr, "[artrace] filter programming failed\n");
                goto out;
            }
            printf("[artrace] filter on: dev-off %#llx + %llu lines "
                   "(delta %lld)\n", (unsigned long long)fstart,
                   (unsigned long long)flines, delta);
            hbl_release(ctl, nworkers, -1.0, cfg->chunk);
            sleepf(cfg->warmup_s);
        }

        /* Pre-flush the pass's H-slot chain: read (to learn the next hop),
         * CLFLUSH (drain host + device copies), advance.  The timed pass
         * then re-walks the same slots fully cold. */
        const void *q = p;
        for (unsigned i = 0; i < H; i++) {
            pa[i] = pa0 + (uint64_t)((const char *)q - base);
            const void *next = *(const void *const *)q;
            _mm_clflush((void *)(uintptr_t)q);
            q = next;
        }
        _mm_mfence();
        sleepf(0.15);                    /* device-side evictions settle */

        uint64_t timer;
        if (avmm_mem_read64(&g_drain.mem, CLST_OFF_GLOBAL_TIMER, &timer) != 0) {
            fprintf(stderr, "[artrace] GLOBAL_TIMER read failed\n");
            goto out;
        }
        g_drain.ts_min = timer;
        g_drain.cap_n = 0;
        g_drain.ts_filter = 1;

        g_victim.trace_start = p;
        g_victim.trace_hops = H;
        g_victim.trace_gap_ns = gap_ns;
        g_victim.witness_done = 0;
        g_victim.trace_req = 1;
        g_victim.go = 1;
        double t0 = now_s();
        double tmo = 30.0 + (double)H * (gap_ns * 1e-9 + 30e-6);
        while (!g_victim.witness_done && now_s() - t0 < tmo) sleepf(0.005);
        int ok = g_victim.witness_done;
        g_victim.trace_req = 0;
        while (!g_victim.waiting && now_s() - t0 < tmo + 5.0) sleepf(0.001);
        sleepf(0.1);                     /* trailing R beats drain */
        g_drain.ts_filter = 0;
        unsigned nb = g_drain.cap_n;
        if (pass == 1) hbl_park(ctl, workers, nworkers);
        if (!ok) {
            fprintf(stderr, "[artrace] pass %d victim timeout\n", pass);
            goto out;
        }

        for (unsigned i = 0; i < nb; i++) {
            const hdm_evt_t *h = &g_drain.cap[i];
            fprintf(fb, "%d,%u,%llu,%u,%llu\n", pass, h->phase,
                    (unsigned long long)h->addr, (unsigned)h->id,
                    (unsigned long long)h->ts);
        }
        for (unsigned i = 0; i < H; i++)
            fprintf(fh, "%d,%u,%llu,%llu,%llu\n", pass, i,
                    (unsigned long long)g_victim.tstart[i],
                    (unsigned long long)host_tsc_to_ns(g_victim.ticks[i]),
                    (unsigned long long)pa[i]);
        fflush(fb);
        fflush(fh);
        printf("[artrace] pass %d (%s): %u hops, %u beats captured\n",
               pass, pass ? "unpaced" : "solo", H, nb);

        if (pass == 0) {
            /* Delta discovery: try each early AR as hop 0's AR, score the
             * candidate delta against ALL expected PAs, keep the best. */
            memcpy(pas, pa, sizeof(uint64_t) * H);
            qsort(pas, H, sizeof(uint64_t), cmp_u64_at);
            unsigned best = 0;
            for (unsigned c = 0; c < nb && c < 64; c++) {
                if (g_drain.cap[c].phase != HDM_PH_AR) continue;
                long long d = (long long)(g_drain.cap[c].addr << 6)
                              - (long long)pa[0];
                unsigned score = 0;
                for (unsigned i = 0; i < nb; i++) {
                    if (g_drain.cap[i].phase != HDM_PH_AR) continue;
                    uint64_t cand = (uint64_t)((long long)
                                    (g_drain.cap[i].addr << 6) - d);
                    if (bsearch(&cand, pas, H, sizeof(uint64_t), cmp_u64_at))
                        score++;
                }
                if (score > best) { best = score; delta = d; }
            }
            /* The monitor presents only ~every other AR (known capture-path
             * behaviour, see log), so score against the number of CAPTURED
             * ARs, not against H. */
            unsigned nar = 0;
            for (unsigned i = 0; i < nb; i++)
                if (g_drain.cap[i].phase == HDM_PH_AR) nar++;
            have_delta = (nar >= 64 && best >= nar * 8 / 10);
            printf("[artrace] delta=%lld matched %u of %u captured ARs "
                   "(%u hops)%s\n", delta, best, nar, H,
                   have_delta ? "" : "  (TOO FEW - no filter)");
        }
        p = q;                           /* fresh slots for the next pass */
    }
    rc = 0;

out:
    /* Leave the filter off for whoever runs next. */
    avmm_mem_write64(&g_drain.mem, HDM_BASE + HDM_OFF_FILT_CTRL, 0);
    free(pa);
    free(pas);
    free((void *)g_drain.cap);
    g_drain.cap = NULL;
    bw_free(tbuf);
    return rc;
}

/* Distribution over the victim's current sample set. */
typedef struct {
    double   p50, p95, p99, mean;
    uint64_t nsamples;
} dist_summary_t;

static void victim_dist(hbl_victim_t *v, dist_summary_t *out)
{
    uint64_t n = v->nsamples;
    double q[3] = { 0.50, 0.95, 0.99 }, qt[3];
    plat_dist_q_u64(v->ticks, n, q, qt, 3);
    plat_dist_t ds;
    plat_dist_u64(v->ticks, n, &ds);
    out->p50   = host_tsc_to_ns(qt[0]) / (double)v->hops;
    out->p95   = host_tsc_to_ns(qt[1]) / (double)v->hops;
    out->p99   = host_tsc_to_ns(qt[2]) / (double)v->hops;
    out->mean  = host_tsc_to_ns(ds.mean) / (double)v->hops;
    out->nsamples = n;
}

/* ------------------------------------------------------------------ */
/* HDM monitor drain thread                                            */
/* ------------------------------------------------------------------ */

/* Arm the HDM monitor: open BAR2, reset + start the CLST global run control
 * (the HDM frame is gated by it), spawn the drain thread.  Returns 0 on
 * success, -1 on refusal. */
static int hdm_drain_start(const char *bdf)
{
    if (avmm_mem_open(&g_drain.mem, bdf, 2, 1) != 0) {
        fprintf(stderr, "REFUSED: cannot open BAR2 for %s\n", bdf);
        return -1;
    }
    if (clst_global_reset(&g_drain.mem) != 0 ||
        clst_global_start(&g_drain.mem) != 0) {
        fprintf(stderr, "REFUSED: cannot arm the CLST/HDM monitor\n");
        avmm_mem_close(&g_drain.mem);
        return -1;
    }
    if (pthread_create(&g_drain.thr, NULL, hdm_drain_fn, NULL) != 0) {
        fprintf(stderr, "REFUSED: HDM drain thread create failed\n");
        clst_global_stop(&g_drain.mem);
        avmm_mem_close(&g_drain.mem);
        return -1;
    }
    /* The drain thread reports MMIO failures in g_drain.err after its first
     * STATUS read; the cells gate on that flag.  ready is set here — it must
     * never be waited on by the starter (nothing would set it). */
    g_drain.ready = 1;
    printf("[hdm] monitor armed (BAR2 %s, drain thread up)\n", bdf);
    return 0;
}

static void hdm_drain_stop(void)
{
    if (!g_drain.ready) return;
    g_drain.quit = 1;
    pthread_join(g_drain.thr, NULL);
    clst_global_stop(&g_drain.mem);
    avmm_mem_close(&g_drain.mem);
    g_drain.ready = 0;
    printf("[hdm] monitor stopped; drained: ar=%llu r=%llu aw=%llu b=%llu\n",
           (unsigned long long)g_drain.ar, (unsigned long long)g_drain.r,
           (unsigned long long)g_drain.aw, (unsigned long long)g_drain.b);
}

/* ------------------------------------------------------------------ */
/* Counters                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t cas_rd, cas_wr;
    uint64_t tor_ins[2], tor_occ[2];   /* per socket, cumulative             */
    uint64_t cha_ev2[2], cha_ev3[2];   /* group slots 2/3, per socket        */
    uint64_t h2d_cxldp, h2d_cxlcm;     /* CXL.cache H2D request channel      */
    uint64_t rpq_ins, rpq_occ, wpq_ins;   /* host-socket iMC queue (ambient
                                           * control: HDM traffic must not
                                           * land in a DRAM RPQ), cumulative */
    bw_vcore_res_t vc;                 /* victim-core pair, cumulative       */
    int      imc_ok, tor_ok, h2d_ok, rpq_ok, vc_ok;
} witness_t;

/* ------------------------------------------------------------------ */
/* Cell machinery                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    exp_ctx_t    *ctx;
    cfg_t        *cfg;
    const bw_buf_t *pbuf;       /* pressure buffer                          */
    const bw_buf_t *vring;      /* victim ring buffer                       */
    hbl_pair_t   *pairs;
    int           npairs;
    int           victim_pair;
    hbl_ctl_t    *ctl;
    hbl_worker_t *workers;
    int           nworkers;
    bw_imc_t     *imc;
    bw_imc_queue_t *rpq;
    bw_vcore_t   *vcore;
    bw_h2d_t     *h2d;
    plat_cha_sampler_t *tor;
    int           order_index;
    char          run_id[128];
} env_t;

static void witness_read(env_t *e, witness_t *w)
{
    memset(w, 0, sizeof(*w));
    if (e->imc) {
        bw_imc_res_t r;
        if (bw_imc_read(e->imc, &r) == 0) {
            w->cas_rd = r.cas_read;
            w->cas_wr = r.cas_write;
            w->imc_ok = 1;
        }
    }
    if (e->tor) {
        uint64_t s[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS];
        plat_cha_sampler_read_now(e->tor, s);
        for (int k = 0; k < PLAT_CHA_SAMPLER_MAX_SOCKETS; k++) {
            /* Every group keeps the residency pair in slots 0/1 (occupancy-
             * like in 0, its inserts in 1); WHICH pair it is depends on
             * --cha-group and is recorded in the cha_group CSV column. */
            w->tor_ins[k] = s[k][1];
            w->tor_occ[k] = s[k][0];
            w->cha_ev2[k] = s[k][2];
            w->cha_ev3[k] = s[k][3];
        }
        w->tor_ok = 1;
    }
    if (e->h2d) {
        bw_h2d_res_t r;
        if (bw_h2d_read(e->h2d, &r) == 0) {
            w->h2d_cxldp = r.cxldp;
            w->h2d_cxlcm = r.cxlcm;
            w->h2d_ok = 1;
        }
    }
    if (e->rpq) {
        bw_imc_queue_res_t r;
        if (bw_imc_queue_read(e->rpq, &r) == 0) {
            w->rpq_ins = r.rpq_inserts;
            w->rpq_occ = r.rpq_occupancy;
            w->wpq_ins = r.wpq_inserts;
            w->rpq_ok = 1;
        }
    }
    if (e->vcore && bw_vcore_read(e->vcore, &w->vc) == 0)
        w->vc_ok = 1;
}

/* The victim core's pinned frequency in kHz (cycles -> ns for the vcore
 * residency pair).  0 = unknown. */
static uint64_t vcore_khz(int cpu)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long v = 0;
    if (fscanf(f, "%llu", &v) != 1) v = 0;
    fclose(f);
    return (uint64_t)v;
}

static void witness_delta(const witness_t *w0, const witness_t *w1,
                          uint64_t *cas_rd, uint64_t *cas_wr,
                          uint64_t *tor_ins, uint64_t *tor_occ,
                          uint64_t *h2d_cxldp, uint64_t *h2d_cxlcm)
{
    if (w0->imc_ok && w1->imc_ok) {
        *cas_rd = w1->cas_rd - w0->cas_rd;
        *cas_wr = w1->cas_wr - w0->cas_wr;
    }
    if (w0->tor_ok && w1->tor_ok) {
        *tor_ins = w1->tor_ins[1] - w0->tor_ins[1];
        *tor_occ = w1->tor_occ[1] - w0->tor_occ[1];
    }
    if (w0->h2d_ok && w1->h2d_ok) {
        *h2d_cxldp = w1->h2d_cxldp - w0->h2d_cxldp;
        *h2d_cxlcm = w1->h2d_cxlcm - w0->h2d_cxlcm;
    }
}

/* One solo victim pass with a counter bracket: the distribution plus the
 * ambient iMC CAS record.  For the HDM probe the iMC CAS per hop is NOT a
 * gate — the media witness is the HDM monitor (run_victim_witness); the CAS
 * count is recorded to prove nothing leaked to host DRAM.  Any output
 * pointer may be NULL.  Returns 0 on success (the samples arrived), 1 on a
 * victim timeout. */
static int run_victim_solo(env_t *e, dist_summary_t *d, uint64_t *cas_rd,
                           uint64_t *cas_wr, double *elapsed_s, hbl_lvl_t *lv)
{
    cfg_t *cfg = e->cfg;
    witness_t w0, w1;
    memset(&w0, 0, sizeof(w0));
    memset(&w1, 0, sizeof(w1));
    witness_read(e, &w0);
    double t0 = now_s();
    victim_launch(&g_victim, cfg->samples);
    while (g_victim.nsamples < (uint64_t)cfg->samples
           && now_s() - t0 < HBL_VICTIM_TIMEOUT_S) sleepf(0.005);
    int ok = g_victim.nsamples >= (uint64_t)cfg->samples;
    victim_stop_wait(&g_victim);
    if (elapsed_s) *elapsed_s = now_s() - t0;
    witness_read(e, &w1);
    victim_dist(&g_victim, d);
    if (cas_rd) *cas_rd = 0;
    if (cas_wr) *cas_wr = 0;
    if (w0.imc_ok && w1.imc_ok) {
        if (cas_rd) *cas_rd = w1.cas_rd - w0.cas_rd;
        if (cas_wr) *cas_wr = w1.cas_wr - w0.cas_wr;
    }
    if (lv) memset(lv, 0, sizeof(*lv));
    /* Under BW_VCORE_SET_LEVELS the four vcore slots carry the victim
     * thread's retired-load level mix; the struct field names are the
     * OFFCORE set's and do not describe them (bw_pmon.h). */
    if (lv && cfg->expect_hit && w0.vc_ok && w1.vc_ok && d->nsamples) {
        double hops = (double)d->nsamples * (double)cfg->hops;
        lv->l1   = (double)(w1.vc.offc_occ - w0.vc.offc_occ) / hops;
        lv->l2   = (double)(w1.vc.offc_ins - w0.vc.offc_ins) / hops;
        lv->l3   = (double)(w1.vc.clk      - w0.vc.clk)      / hops;
        lv->miss = (double)(w1.vc.l1d_pend - w0.vc.l1d_pend) / hops;
        lv->ok   = 1;
    }
    return ok ? 0 : 1;
}

static double mean_of(const double *v, int n)
{
    if (n <= 0) return 0.0;
    double s = 0.0;
    for (int i = 0; i < n; i++) s += v[i];
    return s / (double)n;
}

static double stdev_of(const double *v, int n)
{
    if (n <= 1) return 0.0;
    double m = mean_of(v, n);
    double s = 0.0;
    for (int i = 0; i < n; i++) s += (v[i] - m) * (v[i] - m);
    return sqrt(s / (double)(n - 1));
}

/* Append to the notes string with bounds. */
static void note(char *notes, size_t cap, const char *fmt, ...)
{
    size_t used = strlen(notes);
    if (used + 16 >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notes + used, cap - used, fmt, ap);
    va_end(ap);
}

/* One rep x target cell: solo_before (fast chase + slow media witness),
 * pressure co-run window, recovery_after, one result.csv row.  Returns 0 on
 * success, 1 on a hard failure. */
static int run_target_cell(env_t *e, double target, int rep)
{
    cfg_t *cfg = e->cfg;
    int rc = 0;
    char started[64], ended[64];
    utc_now(started, sizeof(started));
    int unpaced = (target < 0.0);
    int release = (target != 0.0);

    /* Per-cell raw log opens FIRST so a failed cell is still auditable. */
    char case_name[128];
    snprintf(case_name, sizeof(case_name), "cell.%d.%s.rep%d.log",
             e->order_index, unpaced ? "unpaced" : "t", rep);
    FILE *lf = plat_report_raw(e->ctx->rep, case_name);
    fprintf(lf, "cell=%d target=%.1f rep=%d unpaced=%d started=%s "
            "ring_mib=%llu ring_slots=%llu target_node=%d\n",
            e->order_index, target, rep, unpaced, started,
            (unsigned long long)(e->vring->bytes >> 20),
            (unsigned long long)(e->vring->bytes / 8), cfg->target_node);
    fflush(lf);
    char notes[512];
    notes[0] = '\0';

    /* ---- 1. solo_before: media witness + fast chase latency -------------- */
    /* The 1024-beat HDM ring is left jammed by the previous cell's co-run and
     * recovery chase (chase ~2.8M beats/s vs the drain's measured ~170K/s
     * pop rate — the ring overflows in every non-slow phase).  Reset the
     * ring so the witness pass starts from a clean timeline, then let the
     * drain settle (any in-flight stale beat is popped in the first ms). */
    if (clst_global_reset(&g_drain.mem) != 0 ||
        clst_global_start(&g_drain.mem) != 0) {
        fprintf(stderr, "[cell] HDM ring reset failed\n");
        fprintf(lf, "FAILED: hdm ring reset\n");
        fflush(lf);
        rc = 1;
        goto out;
    }
    sleepf(0.2);

    /* Gate (primary): the slow flush witness pass runs FIRST, on the clean
     * ring.  Every next line is CLFLUSHed before the dependent load (a
     * coherent invalidation drains the device HDM$ copy), so each hop is a
     * forced cold media miss.  The drain keeps up easily (~10K beats/s vs
     * ~170K/s) and the ring never refills, so the drained AR count over the
     * pass is an EXACT per-hop request witness: near 1.0 means every chase
     * load reaches HDM media.  The gate counts AR (the request reaching the
     * EMIF), not R: the R beats of the flush+load pattern lag their ARs by
     * up to ~86 ms (a DCOH response-pipeline artifact seen in the beat dump),
     * so an R-based bracket reads ~0 even though media access works. */
    dist_summary_t db, da, dc;
    uint64_t solo_cas_rd = 0, solo_cas_wr = 0;
    double solo_b_elapsed = -1.0, solo_a_elapsed = -1.0;
    uint64_t w_ar = 0, w_r = 0, w_aw = 0, w_b = 0;
    double solo_hdm_lines_per_hop = -1.0;
    /* --expect hit SKIPS this pass.  It CLFLUSHes every line before loading
     * it, to force a cold media miss -- which would evict exactly the lines
     * a cache-resident victim is supposed to be hitting, and would do it
     * before every cell.  The hit run's media witness is the chase bracket
     * below instead. */
    if (!cfg->expect_hit &&
        run_victim_witness((uint64_t)cfg->hops, &w_ar, &w_r, &w_aw, &w_b,
                           lf) == 0) {
        solo_hdm_lines_per_hop = (double)w_ar / (double)cfg->hops;
        fprintf(lf, "witness_pass hops=%d ar=%llu r=%llu aw=%llu b=%llu "
                "(ar/hop=%.2f)\n",
                cfg->hops, (unsigned long long)w_ar,
                (unsigned long long)w_r, (unsigned long long)w_aw,
                (unsigned long long)w_b, solo_hdm_lines_per_hop);
    } else {
        fprintf(lf, "witness_pass FAILED (drain err=%d ready=%d)\n",
                g_drain.err, g_drain.ready);
    }
    /* R-side of the same pass — informational: R beats of the flush+load
     * pattern lag their ARs (up to ~86 ms), so this reads low even when
     * media access works. */
    double flushed_hdm_lines_per_hop =
        (solo_hdm_lines_per_hop >= 0.0) ? (double)w_r / (double)cfg->hops
                                        : -1.0;

    /* Fast chase latency.  Bracket the drain around it as a LOWER-BOUND media
     * rate only: the drain (~170K beats/s) cannot keep up with the chase
     * (~2.8M beats/s), so the ring overflows and the count is lossy — it is
     * logged, never gated. */
    uint64_t chase_r0 = g_drain.r, chase_ar0 = g_drain.ar;
    hbl_lvl_t lv;
    memset(&lv, 0, sizeof(lv));
    if (run_victim_solo(e, &db, &solo_cas_rd, &solo_cas_wr,
                        &solo_b_elapsed, &lv) != 0) {
        fprintf(stderr, "[cell] solo_before victim timed out\n");
        fprintf(lf, "FAILED: solo_before victim timeout\n");
        fflush(lf);
        rc = 1;
        goto out;
    }
    uint64_t chase_r = g_drain.r - chase_r0;
    uint64_t chase_ar = g_drain.ar - chase_ar0;
    double chase_hdm_lines_per_hop =
        (double)chase_r / ((double)cfg->samples * (double)cfg->hops);
    /* AR, not R: the R beats of this pattern lag their ARs, and --expect hit
     * gates on this one.  Lossy (the ring overflows) whenever the victim is
     * really reaching media -- which is why it is only a gate for the hit
     * run, where the true count is near zero and nothing can overflow. */
    double chase_hdm_ar_per_hop =
        (double)chase_ar / ((double)cfg->samples * (double)cfg->hops);

    /* ---- 2. warmup: arm the pressure and let it settle ------------------ */
    hbl_release(e->ctl, e->nworkers, release ? target : 0.0, cfg->chunk);
    if (release) sleepf(cfg->warmup_s);

    /* ---- 3. co-run window ----------------------------------------------- */
    witness_t w0, w1;
    witness_read(e, &w0);
    uint64_t dr0 = g_drain.r, daw0 = g_drain.aw;
    double t0 = now_s();
    victim_launch(&g_victim, cfg->samples);
    double bins[HBL_MAX_BINS];
    int nbins = 0;
    uint64_t lines0 = hbl_lines_sum(e->workers, e->nworkers);
    uint64_t lines_prev = lines0;
    while (now_s() - t0 < cfg->window_s) {
        sleepf(HBL_BIN_S);
        uint64_t lnow = hbl_lines_sum(e->workers, e->nworkers);
        double bw = (double)(lnow - lines_prev) * (double)HBL_LINE
                    / HBL_BIN_S / (double)(1ULL << 30);
        if (nbins < HBL_MAX_BINS) bins[nbins++] = bw;
        lines_prev = lnow;
    }
    victim_stop_wait(&g_victim);
    double t1 = now_s();
    uint64_t lines1 = hbl_lines_sum(e->workers, e->nworkers);
    witness_read(e, &w1);
    victim_dist(&g_victim, &dc);
    uint64_t dr1 = g_drain.r, daw1 = g_drain.aw;

    double achieved = (double)(lines1 - lines0) * (double)HBL_LINE
                      / (t1 - t0) / (double)(1ULL << 30);
    double bin_mean = mean_of(bins, nbins);
    double bin_sd = stdev_of(bins, nbins);
    double cov = (nbins > 1 && bin_mean > 0.5) ? bin_sd / bin_mean : 0.0;

    uint64_t w_cas_rd = 0, w_cas_wr = 0, w_tor_ins = 0, w_tor_occ = 0;
    uint64_t w_h2d_rd = 0, w_h2d_wr = 0;
    witness_delta(&w0, &w1, &w_cas_rd, &w_cas_wr, &w_tor_ins, &w_tor_occ,
                  &w_h2d_rd, &w_h2d_wr);
    /* Decomposition witnesses (schema v2): CHA slots 2/3 on the CPU socket,
     * the host-socket iMC RPQ pair, the victim-core offcore pair. */
    uint64_t w_ev2 = 0, w_ev3 = 0;
    if (w0.tor_ok && w1.tor_ok) {
        w_ev2 = w1.cha_ev2[1] - w0.cha_ev2[1];
        w_ev3 = w1.cha_ev3[1] - w0.cha_ev3[1];
    }
    uint64_t w_rpq_ins = 0, w_rpq_occ = 0, w_wpq_ins = 0;
    if (w0.rpq_ok && w1.rpq_ok) {
        w_rpq_ins = w1.rpq_ins - w0.rpq_ins;
        w_rpq_occ = w1.rpq_occ - w0.rpq_occ;
        w_wpq_ins = w1.wpq_ins - w0.wpq_ins;
    }
    uint64_t w_vc_clk = 0, w_vc_occ = 0, w_vc_ins = 0, w_vc_l1d = 0;
    if (w0.vc_ok && w1.vc_ok) {
        w_vc_clk = w1.vc.clk      - w0.vc.clk;
        w_vc_occ = w1.vc.offc_occ - w0.vc.offc_occ;
        w_vc_ins = w1.vc.offc_ins - w0.vc.offc_ins;
        w_vc_l1d = w1.vc.l1d_pend - w0.vc.l1d_pend;
    }

    /* Co-run drained media beats: a lossy lower bound — the 1024-deep ring
     * overflows within microseconds at any pressure rate (plan section 8:
     * the co-run media RATE needs RTL counters, not host drain). */
    uint64_t co_rd_beats = dr1 - dr0;
    uint64_t co_wr_beats = daw1 - daw0;

    double overlap = 1.0;
    if (t1 > t0 && g_victim.active_t1 > g_victim.active_t0) {
        double lo = fmax(t0, g_victim.active_t0);
        double hi = fmin(t1, g_victim.active_t1);
        overlap = fmin(1.0, fmax(0.0, (hi - lo) / (t1 - t0)));
    }

    /* ---- 4. recovery_after ---------------------------------------------- */
    if (hbl_park(e->ctl, e->workers, e->nworkers) != 0) {
        fprintf(stderr, "[cell] park timeout — recovery runs under load\n");
        note(notes, sizeof(notes), "park_timeout;");
    }
    if (run_victim_solo(e, &da, NULL, NULL, &solo_a_elapsed, NULL) != 0) {
        fprintf(stderr, "[cell] recovery victim timed out\n");
        fprintf(lf, "FAILED: recovery victim timeout\n");
        fflush(lf);
        rc = 1;
    }

    /* ---- 5. derived + validity ------------------------------------------ */
    double solo_med = (db.p50 + da.p50) / 2.0;
    double delta = dc.p50 - solo_med;

    int valid = 1;
    char nb[128];

    if (overlap < 0.98) {
        valid = 0;
        snprintf(nb, sizeof(nb), "overlap=%.3f;", overlap);
        note(notes, sizeof(notes), "%s", nb);
    }
    if (release && !unpaced) {
        double err = fabs(achieved - target) / target;
        if (err > HBL_TARGET_ERR) {
            if (achieved > HBL_OVR_TARGET_FRAC * target) {
                valid = 0;
                snprintf(nb, sizeof(nb), "over_delivery achieved=%.2f "
                         "target=%.2f;", achieved, target);
                note(notes, sizeof(notes), "%s", nb);
            } else if (achieved >= HBL_SAT_TARGET_FRAC * target) {
                valid = 0;
                snprintf(nb, sizeof(nb), "pacing_error err=%.3f "
                         "achieved=%.2f target=%.2f;", err, achieved, target);
                note(notes, sizeof(notes), "%s", nb);
            } else {
                snprintf(nb, sizeof(nb), "saturated_target err=%.3f "
                         "achieved=%.2f target=%.2f;", err, achieved, target);
                note(notes, sizeof(notes), "%s", nb);
            }
        }
    }
    if (achieved > 0.5 && cov > HBL_COV_MAX) {
        valid = 0;
        snprintf(nb, sizeof(nb), "cov=%.4f;", cov);
        note(notes, sizeof(notes), "%s", nb);
    }
    double rec_band = fmax(HBL_RECOVERY_ABS_NS,
                           HBL_RECOVERY_REL * fmax(db.p50, da.p50));
    if (fabs(da.p50 - db.p50) > rec_band) {
        valid = 0;
        snprintf(nb, sizeof(nb), "recovery_open before=%.1f after=%.1f;",
                 db.p50, da.p50);
        note(notes, sizeof(notes), "%s", nb);
    }
    /* Media gate (flush witness, AR-based): cold reads must reach HDM media.
     * Near 1.0 AR per hop proves the victim can reach media at all; below
     * HBL_SHALLOW_HOP the chase is being absorbed by a host cache or the HDM$
     * (victim_shallow_hdm, never plotted as media latency).  R beats of the
     * same pass are logged only — the flush+load pattern's Rs lag their ARs
     * by up to ~86 ms, so an R-based gate reads ~0 even when access works.
     * The witness validates the media PATH; the solo p50 floor validates
     * that the chase's own working set actually MISSED (measured on this
     * frame: cold HDM read ~385-395 ns, HDM$-hit ~326-332 ns). */
    if (cfg->expect_hit) {
        /* Inverted, and on two independent witnesses: the FPGA says the
         * victim never reached HDM media, and the victim's own retired loads
         * say they never reached memory at all. */
        if (chase_hdm_ar_per_hop > HBL_HIT_AR_HOP) {
            valid = 0;
            snprintf(nb, sizeof(nb), "victim_reached_media ar/hop=%.4f;",
                     chase_hdm_ar_per_hop);
            note(notes, sizeof(notes), "%s", nb);
        } else if (!lv.ok) {
            valid = 0;
            note(notes, sizeof(notes), "no_level_witness;");
        } else if (lv.miss > HBL_HIT_MISS_HOP) {
            valid = 0;
            snprintf(nb, sizeof(nb), "victim_deep l3_miss/hop=%.3f;", lv.miss);
            note(notes, sizeof(notes), "%s", nb);
        } else {
            snprintf(nb, sizeof(nb),
                     "hit_levels l1=%.3f l2=%.3f l3=%.3f miss=%.3f "
                     "chase_ar/hop=%.4f;",
                     lv.l1, lv.l2, lv.l3, lv.miss, chase_hdm_ar_per_hop);
            note(notes, sizeof(notes), "%s", nb);
        }
    } else if (solo_hdm_lines_per_hop >= 0.0) {
        if (solo_hdm_lines_per_hop < HBL_SHALLOW_HOP) {
            valid = 0;
            snprintf(nb, sizeof(nb), "victim_shallow_hdm ar/hop=%.2f;",
                     solo_hdm_lines_per_hop);
            note(notes, sizeof(notes), "%s", nb);
        } else if (solo_hdm_lines_per_hop > HBL_IMPLAUSIBLE_HOP) {
            valid = 0;
            snprintf(nb, sizeof(nb), "hdm_witness_implausible ar/hop=%.2f "
                     "(check monitor granularity/bracketing);",
                     solo_hdm_lines_per_hop);
            note(notes, sizeof(notes), "%s", nb);
        } else if (solo_med < HBL_SOLO_P50_MIN_NS) {
            valid = 0;
            snprintf(nb, sizeof(nb), "chase_shallow_latency solo_p50=%.0f;",
                     solo_med);
            note(notes, sizeof(notes), "%s", nb);
        } else {
            snprintf(nb, sizeof(nb), "solo_ar_per_hop=%.2f "
                     "witness_r_per_hop=%.2f;",
                     solo_hdm_lines_per_hop, flushed_hdm_lines_per_hop);
            note(notes, sizeof(notes), "%s", nb);
        }
    } else {
        valid = 0;
        note(notes, sizeof(notes), "hdm_witness_unavailable;");
    }
    /* Chase-bracket media rate: a lossy lower bound only (the ring overflows
     * while the drain pops ~170K beats/s vs the chase's ~2.8M beats/s). */
    snprintf(nb, sizeof(nb), "chase_rd_lb=%.2f;", chase_hdm_lines_per_hop);
    note(notes, sizeof(notes), "%s", nb);
    if (g_drain.err) {
        valid = 0;
        note(notes, sizeof(notes), "hdm_drain_err;");
    }
    /* The iMC CAS in a co-run window is ambient sanity only: with both
     * actors on HDM, host DRAM CAS should stay ~0.  A big number means the
     * pressure leaked to host DRAM despite the PA proof. */
    if (w_cas_rd > 0) {
        snprintf(nb, sizeof(nb), "imc_cas_rd=%llu;", (unsigned long long)w_cas_rd);
        note(notes, sizeof(notes), "%s", nb);
    }
    /* Co-run media beats are always a lossy lower bound in V1 (ring
     * overflow); the exact witness is the solo pass above. */
    note(notes, sizeof(notes), "co_hdm_rd_lossy;");
    snprintf(nb, sizeof(nb), "win=%.2fs;bins=%d;bin_mean=%.1f;", t1 - t0,
             nbins, bin_mean);
    note(notes, sizeof(notes), "%s", nb);

    /* ---- raw.csv row ---------------------------------------------------- */
    char cpu_list[1024];
    {
        size_t off = 0;
        for (int i = 0; i < e->nworkers && off < sizeof(cpu_list) - 64; i++)
            off += (size_t)snprintf(cpu_list + off, sizeof(cpu_list) - off,
                                    "%s%d", i ? "," : "", e->workers[i].cpu);
    }

    char imc_rd[32], imc_wr[32], tor_ins[32], tor_occ[32];
    if (w0.imc_ok && w1.imc_ok) {
        snprintf(imc_rd, sizeof(imc_rd), "%" PRIu64, w_cas_rd);
        snprintf(imc_wr, sizeof(imc_wr), "%" PRIu64, w_cas_wr);
    } else { imc_rd[0] = imc_wr[0] = '\0'; }
    if (w0.tor_ok && w1.tor_ok) {
        snprintf(tor_ins, sizeof(tor_ins), "%" PRIu64, w_tor_ins);
        snprintf(tor_occ, sizeof(tor_occ), "%" PRIu64, w_tor_occ);
    } else { tor_ins[0] = tor_occ[0] = '\0'; }
    char hdm_rd[32], hdm_wr[32], solo_gate[32], flush_gate[32];
    char h2d_rd[32], h2d_wr[32];
    snprintf(hdm_rd, sizeof(hdm_rd), "%" PRIu64, co_rd_beats);
    snprintf(hdm_wr, sizeof(hdm_wr), "%" PRIu64, co_wr_beats);
    snprintf(solo_gate, sizeof(solo_gate), "%.4f", solo_hdm_lines_per_hop);
    if (flushed_hdm_lines_per_hop >= 0.0)
        snprintf(flush_gate, sizeof(flush_gate), "%.4f",
                 flushed_hdm_lines_per_hop);
    else flush_gate[0] = '\0';
    if (w0.h2d_ok && w1.h2d_ok) {
        snprintf(h2d_rd, sizeof(h2d_rd), "%" PRIu64, w_h2d_rd);
        snprintf(h2d_wr, sizeof(h2d_wr), "%" PRIu64, w_h2d_wr);
    } else { h2d_rd[0] = h2d_wr[0] = '\0'; }

    char ev2[32], ev3[32], rpq_i[32], rpq_o[32], wpq_i[32];
    char vc_clk[32], vc_occ[32], vc_ins[32], vc_l1d[32];
    if (w0.tor_ok && w1.tor_ok) {
        snprintf(ev2, sizeof(ev2), "%" PRIu64, w_ev2);
        snprintf(ev3, sizeof(ev3), "%" PRIu64, w_ev3);
    } else { ev2[0] = ev3[0] = '\0'; }
    if (w0.rpq_ok && w1.rpq_ok) {
        snprintf(rpq_i, sizeof(rpq_i), "%" PRIu64, w_rpq_ins);
        snprintf(rpq_o, sizeof(rpq_o), "%" PRIu64, w_rpq_occ);
        snprintf(wpq_i, sizeof(wpq_i), "%" PRIu64, w_wpq_ins);
    } else { rpq_i[0] = rpq_o[0] = wpq_i[0] = '\0'; }
    if (w0.vc_ok && w1.vc_ok) {
        snprintf(vc_clk, sizeof(vc_clk), "%" PRIu64, w_vc_clk);
        snprintf(vc_occ, sizeof(vc_occ), "%" PRIu64, w_vc_occ);
        snprintf(vc_ins, sizeof(vc_ins), "%" PRIu64, w_vc_ins);
        snprintf(vc_l1d, sizeof(vc_l1d), "%" PRIu64, w_vc_l1d);
    } else { vc_clk[0] = vc_occ[0] = vc_ins[0] = vc_l1d[0] = '\0'; }

    char row[8192];
    snprintf(row, sizeof(row),
             "%d,%s,%d,%.3f,%.4f,%.4f,%d,%d,\"%s\",%d,"
             "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
             "%d,%d,%d,%s,%" PRIu64 ",%llu,%d,%" PRIu64 ","
             "%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.4f,"
             "%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,"
             "%s,%s,%s,%s,%s,%s,%" PRIu64 ",%s,%s,%s,%s,"
             "%d,%.4f,\"%s\",%s,%.4f,%.4f",
             3, e->run_id, rep,
             unpaced ? -1.0 : target, achieved, cov,
             cfg->host_socket, cfg->target_node, cpu_list, e->nworkers,
             (uint64_t)e->pbuf->bytes, cfg->chunk, (lines1 - lines0) * HBL_LINE,
             cfg->victim_cpu,
             cfg->host_socket, cfg->target_node, cfg->victim_target,
             (uint64_t)e->vring->bytes, (unsigned long long)cfg->ring_seed,
             cfg->hops, dc.nsamples,
             dc.p50, dc.p95, dc.p99, dc.mean, db.p50, da.p50, delta, overlap,
             hdm_rd, hdm_wr, solo_gate, flush_gate, "-1",
             h2d_rd, h2d_wr, tor_ins, tor_occ, "",
             imc_rd, imc_wr,
             BW_PMON_GROUP_NAMES[cfg->cha_gid], ev2, ev3,
             rpq_i, rpq_o, wpq_i, vcore_khz(cfg->victim_cpu),
             vc_clk, vc_occ, vc_ins, vc_l1d,
             valid, t1 - t0, notes,
             cfg->expect, lv.ok ? lv.miss : -1.0, chase_hdm_ar_per_hop);
    plat_report_csv_row(e->ctx->rep, "%s", row);

    /* ---- per-cell raw log ------------------------------------------------ */
    fprintf(lf, "rc=%d\n", rc);
    fprintf(lf, "ended=%s window_s=%.3f overlap=%.4f\n",
            ended, t1 - t0, overlap);
    fprintf(lf, "achieved=%.4f GiB/s cov=%.4f bins=%d "
            "completed_bytes=%llu\n",
            achieved, cov, nbins,
            (unsigned long long)(lines1 - lines0) * HBL_LINE);
    fprintf(lf, "bins_gib_s:");
    for (int i = 0; i < nbins; i++) fprintf(lf, " %.2f", bins[i]);
    fprintf(lf, "\n");
    fprintf(lf, "victim samples=%llu p50=%.1f p95=%.1f p99=%.1f mean=%.1f\n",
            (unsigned long long)dc.nsamples, dc.p50, dc.p95, dc.p99, dc.mean);
    fprintf(lf, "solo_before p50=%.1f p95=%.1f p99=%.1f mean=%.1f "
            "(samples=%llu imc_cas_rd=%llu imc_cas_wr=%llu elapsed=%.2fs "
            "us/sample=%.1f)\n",
            db.p50, db.p95, db.p99, db.mean,
            (unsigned long long)db.nsamples,
            (unsigned long long)solo_cas_rd, (unsigned long long)solo_cas_wr,
            solo_b_elapsed,
            solo_b_elapsed > 0 ? solo_b_elapsed * 1e6
                                 / (double)db.nsamples : -1.0);
    fprintf(lf, "solo_hdm_rd_lines_per_hop=%.2f "
            "(flush witness ar=%llu / hops=%d)\n",
            solo_hdm_lines_per_hop, (unsigned long long)w_ar, cfg->hops);
    fprintf(lf, "flushed_hdm_rd_lines_per_hop=%.2f "
            "(flush witness r=%llu / hops=%d; R lags ARs ~86 ms in this "
            "pattern, informational only)\n",
            flushed_hdm_lines_per_hop, (unsigned long long)w_r, cfg->hops);
    fprintf(lf, "chase_rd_lb=%.2f (lossy: drain r=%llu ar=%llu / "
            "(samples=%d x hops=%d))\n",
            chase_hdm_lines_per_hop, (unsigned long long)chase_r,
            (unsigned long long)chase_ar, cfg->samples, cfg->hops);
    fprintf(lf, "solo_after p50=%.1f p95=%.1f p99=%.1f mean=%.1f "
            "(elapsed=%.2fs)\n",
            da.p50, da.p95, da.p99, da.mean, solo_a_elapsed);
    fprintf(lf, "delta_p50=%.1f ns (co - median(solo))\n", delta);
    fprintf(lf, "imc co cas_rd=%llu cas_wr=%llu; cha[%s] s1 ins=%llu occ=%llu "
            "ev2=%llu ev3=%llu; h2d cxldp=%llu cxlcm=%llu\n",
            (unsigned long long)w_cas_rd, (unsigned long long)w_cas_wr,
            BW_PMON_GROUP_NAMES[cfg->cha_gid],
            (unsigned long long)w_tor_ins, (unsigned long long)w_tor_occ,
            (unsigned long long)w_ev2, (unsigned long long)w_ev3,
            (unsigned long long)w_h2d_rd, (unsigned long long)w_h2d_wr);
    fprintf(lf, "imc rpq ins=%llu occ=%llu wpq_ins=%llu; vcore clk=%llu "
            "offc_occ=%llu offc_ins=%llu l1d_pend=%llu khz=%llu\n",
            (unsigned long long)w_rpq_ins, (unsigned long long)w_rpq_occ,
            (unsigned long long)w_wpq_ins, (unsigned long long)w_vc_clk,
            (unsigned long long)w_vc_occ, (unsigned long long)w_vc_ins,
            (unsigned long long)w_vc_l1d,
            (unsigned long long)vcore_khz(cfg->victim_cpu));
    fprintf(lf, "co drained hdm rd_beats=%llu wr_beats=%llu (LOSSY lower "
            "bound: ring overflows under pressure)\n",
            (unsigned long long)co_rd_beats,
            (unsigned long long)co_wr_beats);
    fprintf(lf, "valid=%d notes=%s\n", valid, notes);
    fflush(lf);

    printf("[%s] rep%d target=%5.0f achieved=%6.1f cov=%.2f%% p50=%.1f "
           "p95=%.1f solo=%.1f/%.1f delta=%+.1f ns gates=%.2f/%.2f "
           "valid=%d%s%s\n",
           unpaced ? "unpaced" : "co", rep, target, achieved, cov * 100.0,
           dc.p50, dc.p95, db.p50, da.p50, delta, solo_hdm_lines_per_hop,
           flushed_hdm_lines_per_hop, valid,
           valid ? "" : " INVALID", unpaced ? " (unpaced)" : "");
    fflush(stdout);

out:
    utc_now(ended, sizeof(ended));
    return rc;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static const plat_opt_t HBL_OPTS[] = {
    { "bdf",             PLAT_OPT_STR, 0, "device BDF (default 0000:bd:00.1)" },
    { "host-socket",     PLAT_OPT_INT, 0, 0 },
    { "host-node",       PLAT_OPT_INT, 0, 0 },
    { "target-node",     PLAT_OPT_INT, 0, 0 },
    { "victim-target",   PLAT_OPT_STR, 0, 0 },
    { "victim-cpu",      PLAT_OPT_INT, 0, 0 },
    { "pressure-cpus",   PLAT_OPT_STR, 0, 0 },
    { "targets",         PLAT_OPT_STR, 0, 0 },
    { "chunk-bytes",     PLAT_OPT_STR, 0, 0 },
    { "ws-per-core",     PLAT_OPT_STR, 0, 0 },
    { "ring-bytes",      PLAT_OPT_STR, 0, 0 },
    { "hops",            PLAT_OPT_INT, 0, 0 },
    { "samples",         PLAT_OPT_INT, 0, 0 },
    { "reps",            PLAT_OPT_INT, 0, 0 },
    { "sample-window-s", PLAT_OPT_DBL, 0, 0 },
    { "warmup-s",        PLAT_OPT_DBL, 0, 0 },
    { "ring-seed",       PLAT_OPT_U64, 0, 0 },
    { "pin-uncore",      PLAT_OPT_FLAG, 0, 0 },
    { "imc-witness",     PLAT_OPT_STR, 0, 0 },
    { "cha-group",       PLAT_OPT_STR, 0,
      "CHA counter group for the co-window: occ|tor_drd|ingress" },
    { "vcore-set",       PLAT_OPT_STR, 0,
      "victim-core counter set: offcore (default) | walk (TLB-walk + IRQ "
      "count, the no-miss-window split; vcore_* CSV columns then carry "
      "walk_active/walk_completed/clk/hw_interrupts)" },
    { "ar-trace",        PLAT_OPT_FLAG, 0,
      "instead of the sweep: two slow per-hop-traced chase passes "
      "(solo + unpaced) with the HDM monitor capturing every victim beat "
      "(needs a single-chunk ring, e.g. --ring-bytes 256M)" },
    { "trace-hops",      PLAT_OPT_INT, 0, "ar-trace: timed hops per pass" },
    { "trace-gap-us",    PLAT_OPT_INT, 0, "ar-trace: idle gap between hops" },
    { "prefetch",        PLAT_OPT_STR, 0,
      "on|off - HW prefetchers on this run's cores (default off; a sequential "
      "pressure stream measures the prefetcher otherwise)" },
    { "expect",          PLAT_OPT_STR, 0,
      "dram|hit - where the victim ring is meant to live (default dram). "
      "hit allows a sub-8-MiB ring, SKIPS the flush witness pass, and gates "
      "on chase AR/hop ~ 0 plus the retired-load level mix" },
    { NULL, PLAT_OPT_INT, 0, 0 },
};

int main(int argc, char **argv)
{
    /* Declared at function scope: several REFUSED paths land on `out:`,
     * which writes finished_utc — a label can only use in-scope names. */
    char started_utc[64], finished_utc[64];
    cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bdf            = PLAT_DEFAULT_BDF;
    cfg.host_socket    = 1;
    cfg.host_node      = 1;
    cfg.target_node    = -1;            /* auto: hdm_discover()          */
    cfg.victim_target  = "hdm";
    cfg.victim_cpu     = -1;
    cfg.targets        = "0,2,4,6,8,10,12,14,16,18,20,unpaced";
    cfg.chunk_bytes    = "64K";
    cfg.ws_per_core    = "128M";
    cfg.ring_bytes     = "1G";
    cfg.hops           = 512;
    /* samples x hops x 64 B must cover the ring for the chase to stay media
     * bound: 16000 x 512 x 64 = 524 MiB >= the default 256 MiB ring.  Too few
     * samples => the union of visited lines stays LLC/HDM$-resident and the
     * chase gate flags it chase_shallow_hdm. */
    cfg.samples        = 16000;
    cfg.reps           = 3;
    cfg.window_s       = 2.0;
    cfg.warmup_s       = 2.0;
    cfg.ring_seed_cli  = 0x20260814;
    cfg.pin_uncore     = 1;
    cfg.imc_witness    = "auto";
    cfg.cha_group      = "occ";
    cfg.vcore_set      = "offcore";
    cfg.expect         = "dram";
    cfg.prefetch       = "off";
    cfg.ar_trace       = 0;
    cfg.trace_hops     = 1500;
    cfg.trace_gap_us   = 50;

    plat_opt_t opts[sizeof(HBL_OPTS) / sizeof(HBL_OPTS[0])];
    memcpy(opts, HBL_OPTS, sizeof(opts));
    opts[0].dst  = &cfg.bdf;
    opts[1].dst  = &cfg.host_socket;
    opts[2].dst  = &cfg.host_node;
    opts[3].dst  = &cfg.target_node;
    opts[4].dst  = &cfg.victim_target;
    opts[5].dst  = &cfg.victim_cpu;
    opts[6].dst  = &cfg.pressure_cpus;
    opts[7].dst  = &cfg.targets;
    opts[8].dst  = &cfg.chunk_bytes;
    opts[9].dst  = &cfg.ws_per_core;
    opts[10].dst = &cfg.ring_bytes;
    opts[11].dst = &cfg.hops;
    opts[12].dst = &cfg.samples;
    opts[13].dst = &cfg.reps;
    opts[14].dst = &cfg.window_s;
    opts[15].dst = &cfg.warmup_s;
    opts[16].dst = &cfg.ring_seed_cli;
    opts[17].dst = &cfg.pin_uncore;
    opts[18].dst = &cfg.imc_witness;
    opts[19].dst = &cfg.cha_group;
    opts[20].dst = &cfg.vcore_set;
    opts[21].dst = &cfg.ar_trace;
    opts[22].dst = &cfg.trace_hops;
    opts[23].dst = &cfg.trace_gap_us;
    opts[24].dst = &cfg.prefetch;
    opts[25].dst = &cfg.expect;

    static const plat_pre_cfg_t PRE = {
        .need_root      = 1,    /* bw_alloc pagemap + msr devices            */
        .need_msr       = 1,    /* uncore pin 0x620, CHA sampler, PMON freeze */
        .need_bar       = 1,    /* HDM monitor lives in the FPGA BAR         */
        .unfreeze_pmon  = 1,    /* clear a leaked global PMON freeze         */
    };
    exp_ctx_t *ctx = exp_init(argc, argv, "host_hdm_bw_lat_probe",
                              "host->HDM bw-lat knee queue probe "
                              "(plan: doc/specs/2026-08-14-host-hdm-bw-lat-knee-queue-plan.zh.md)",
                              opts, &PRE);
    if (!ctx) return 1;
    utc_now(started_utc, sizeof(started_utc));

    /* Resolve sizes and targets early so a typo fails before hardware. */
    cfg.chunk = parse_size(cfg.chunk_bytes);
    cfg.ws_per_core_b = parse_size(cfg.ws_per_core);
    cfg.ring_b = parse_size(cfg.ring_bytes);
    cfg.ring_seed = (uint64_t)cfg.ring_seed_cli;
    if (!cfg.chunk || !cfg.ws_per_core_b || !cfg.ring_b) {
        fprintf(stderr, "REFUSED: cannot parse a size option\n");
        goto out;
    }
    if (cfg.chunk % (4 * HBL_LINE) != 0 || cfg.ws_per_core_b % cfg.chunk != 0) {
        fprintf(stderr, "REFUSED: ws-per-core must be a multiple of "
                "chunk-bytes, and chunk-bytes a multiple of 256 B "
                "(chunk=%llu ws/core=%llu)\n",
                (unsigned long long)cfg.chunk,
                (unsigned long long)cfg.ws_per_core_b);
        goto out;
    }
    if (!strcmp(cfg.expect, "hit"))       cfg.expect_hit = 1;
    else if (!strcmp(cfg.expect, "dram"))  cfg.expect_hit = 0;
    else {
        fprintf(stderr, "REFUSED: --expect must be dram or hit\n");
        goto out;
    }
    uint64_t ring_slots = cfg.ring_b / 8;
    uint64_t ring_min = cfg.expect_hit ? HBL_HIT_RING_MIN : (8ULL << 20);
    if (cfg.ring_b < ring_min || (ring_slots & (ring_slots - 1)) != 0) {
        fprintf(stderr, "REFUSED: ring-bytes must be a power-of-two >= 8 MiB "
                "(the chase permutation needs n = 2^k slots)\n");
        goto out;
    }
    cfg.ntargets = parse_targets(cfg.targets, cfg.target_list, HBL_MAX_TARGETS);
    if (cfg.ntargets <= 0) {
        fprintf(stderr, "REFUSED: cannot parse --targets\n");
        goto out;
    }
    if (cfg.hops < 16 || cfg.samples <= 0 || cfg.samples > HBL_MAX_SAMPLES) {
        fprintf(stderr, "REFUSED: hops >= 16, 0 < samples <= %d\n",
                HBL_MAX_SAMPLES);
        goto out;
    }
    if (cfg.reps <= 0 || cfg.window_s <= 0.1 || cfg.warmup_s < 0.0) {
        fprintf(stderr, "REFUSED: reps >= 1, window >= 0.1 s, warmup >= 0\n");
        goto out;
    }
    if (strcmp(cfg.victim_target, "hdm") != 0) {
        fprintf(stderr, "REFUSED: V1 supports only --victim-target hdm "
                "(got '%s')\n", cfg.victim_target);
        goto out;
    }
    if      (strcmp(cfg.cha_group, "occ") == 0)     cfg.cha_gid = BW_PMON_OCC;
    else if (strcmp(cfg.cha_group, "tor_drd") == 0) cfg.cha_gid = BW_PMON_TOR_DRD;
    else if (strcmp(cfg.cha_group, "ingress") == 0) cfg.cha_gid = BW_PMON_INGRESS;
    else {
        fprintf(stderr, "REFUSED: --cha-group %s (occ|tor_drd|ingress)\n",
                cfg.cha_group);
        goto out;
    }
    int prefetch_off;
    if      (strcmp(cfg.prefetch, "off") == 0) prefetch_off = 1;
    else if (strcmp(cfg.prefetch, "on")  == 0) prefetch_off = 0;
    else {
        fprintf(stderr, "REFUSED: --prefetch %s (on|off)\n", cfg.prefetch);
        goto out;
    }

    if (ctx->dry_run) {
        printf("[dry-run] topology, buffers, workers and cells are skipped\n");
        plat_report_csv_header(ctx->rep, HBL_CSV_HEADER);
        return exp_finish(ctx);
    }

    /* The per-cell raw logs and the CSV are the audit trail; a stdout-only
     * run of a sweep probe is not auditable. */
    if (!ctx->out_dir) {
        fprintf(stderr, "REFUSED: --out-dir is required (run-artifact "
                "contract)\n");
        goto out;
    }

    /* ---- HDM node discovery ---------------------------------------------- */
    if (cfg.target_node < 0) {
        if (hdm_discover(&cfg.target_node) != 0) {
            fprintf(stderr, "REFUSED: cannot discover the HDM node "
                    "(pass --target-node explicitly)\n");
            goto out;
        }
    }
    printf("[target] HDM node %d (CPU node %d)\n",
           cfg.target_node, cfg.host_node);

    /* ---- topology (CPU node only: the HDM node has no cpus) ------------- */
    hbl_pair_t pairs[HBL_MAX_PAIRS];
    int npairs = 0, nthreads = 0;
    if (cfg.pressure_cpus) {
        if (parse_cli_pairs(cfg.pressure_cpus, pairs, HBL_MAX_PAIRS, &npairs) != 0 ||
            verify_cli_pairs(pairs, npairs) != 0) {
            fprintf(stderr, "REFUSED: bad --pressure-cpus\n");
            goto out;
        }
        nthreads = npairs * 2;
    } else {
        if (discover_pairs(cfg.host_node, pairs, HBL_MAX_PAIRS,
                           &npairs, &nthreads) != 0) {
            fprintf(stderr, "REFUSED: topology check failed\n");
            goto out;
        }
    }
    if (npairs < 2) {
        fprintf(stderr, "REFUSED: need >= 2 physical cores on node %d "
                "(found %d)\n", cfg.host_node, npairs);
        goto out;
    }

    /* ---- victim core: the pair that owns it is excluded from pressure ---- */
    int victim_pair = -1;
    if (cfg.victim_cpu >= 0) {
        for (int p = 0; p < npairs; p++) {
            if (pairs[p].cpu[0] == cfg.victim_cpu ||
                pairs[p].cpu[1] == cfg.victim_cpu) { victim_pair = p; break; }
        }
        if (victim_pair < 0) {
            fprintf(stderr, "REFUSED: --victim-cpu %d is not on node %d\n",
                    cfg.victim_cpu, cfg.host_node);
            goto out;
        }
        cfg.victim_cpu = (pairs[victim_pair].cpu[0] == cfg.victim_cpu)
                         ? cfg.victim_cpu : pairs[victim_pair].cpu[0];
    } else {
        victim_pair = 0;
        cfg.victim_cpu = pairs[0].cpu[0];
    }
    /* The parent thread: pin it to an idle SMT sibling of a pressure pair so
     * it can never be scheduled onto the victim core. */
    int parent_cpu = pairs[(victim_pair + 1) % npairs].cpu[1];

    int nworkers = npairs - 1;    /* every pair except the victim's           */

    /* ---- HW prefetchers -------------------------------------------------
     * Record 0x1a4 as found BEFORE touching it: it is what makes this run
     * comparable (or provably not) against another.  Then, unless
     * --prefetch on, disable on every physical core the run uses.
     *
     * pairs[p].cpu[0] for every p is exactly that set: the pressure workers
     * are the cpu[0] of each non-victim pair, the victim is the victim
     * pair's cpu[0], and the parent sits on some pair's cpu[1] -- the SMT
     * sibling of a core already in the list, and MSR 0x1a4 is per PHYSICAL
     * core, so one write covers both threads.
     *
     * Serially, from the parent, BEFORE any thread starts: two threads each
     * saving-then-writing the same physical core's MSR can interleave so
     * that the second saves the ALREADY-disabled 0x2f and restores that at
     * exit, leaving the machine unprefetched.  plat_cpu_prefetch_off() also
     * registers the restore on atexit and SIGINT/SIGTERM, so a Ctrl-C in the
     * middle of a long sweep does not leave 0x2f behind. */
    long long msr_1a4_before = plat_cpu_prefetch_read(pairs[0].cpu[0]);
    int pf_cores = 0;
    if (prefetch_off) {
        for (int p = 0; p < npairs; p++)
            if (plat_cpu_prefetch_off(pairs[p].cpu[0]) >= 0) pf_cores++;
    }
    printf("[prefetch] MSR 0x1a4 = %#llx as found; policy = %s",
           msr_1a4_before, prefetch_off ? "DISABLED" : "leave as found");
    if (prefetch_off) printf(" on %d/%d cores", pf_cores, npairs);
    printf("\n");
    if (prefetch_off && pf_cores < npairs)
        fprintf(stderr, "[warn] %d core(s) stayed prefetched — the achieved "
                "bandwidth is a mix of two regimes\n", npairs - pf_cores);

    if (cfg.pin_uncore) pin_uncore(1);
    (void)plat_cpu_pin(parent_cpu);

    /* ---- buffers + PA proof ---------------------------------------------- */
    /* Reserve hugepages BEFORE allocating: bw_alloc needs free 2 MiB pages
     * on the node; it has no fallback of its own that keeps PA contiguity.
     * Best effort — 4 KiB fallback is fine for a host-only probe. */
    reserve_hugepages(cfg.target_node,
                      cfg.ws_per_core_b * (uint64_t)nworkers + cfg.ring_b);
    bw_buf_t *pbuf = bw_alloc((size_t)cfg.ws_per_core_b * nworkers,
                              cfg.target_node, HBL_HP);
    if (!pbuf) {
        fprintf(stderr, "REFUSED: pressure buffer allocation failed\n");
        goto out;
    }
    bw_buf_describe(pbuf, "pressure");
    bw_buf_t *vring = bw_alloc((size_t)cfg.ring_b, cfg.target_node, HBL_HP);
    if (!vring) {
        fprintf(stderr, "REFUSED: victim ring allocation failed\n");
        goto out;
    }
    bw_buf_describe(vring, "victim-ring");

    /* The HDM location proof (plan section 6 reject list): every chunk of
     * both buffers must lie inside the HDM node's PA window.  A -1 means the
     * window could not be read — "cannot prove containment" is a refusal,
     * never a pass. */
    int p_in = bw_buf_pa_within_node(pbuf, cfg.target_node);
    int r_in = bw_buf_pa_within_node(vring, cfg.target_node);
    if (p_in != 1 || r_in != 1) {
        fprintf(stderr, "REFUSED: HDM PA proof failed (pressure within "
                "node%d=%d, ring within node%d=%d)\n",
                cfg.target_node, p_in, cfg.target_node, r_in);
        goto out;
    }
    printf("[pa] pressure and victim-ring are inside HDM node %d window\n",
           cfg.target_node);

    int pa_disjoint = 1;
    for (int h = 0; h < pbuf->nchunks && pa_disjoint; h++) {
        for (int d = 0; d < vring->nchunks; d++) {
            uint64_t hlo = pbuf->chunks[h].phys;
            uint64_t hhi = hlo + pbuf->chunks[h].bytes;
            uint64_t dlo = vring->chunks[d].phys;
            uint64_t dhi = dlo + vring->chunks[d].bytes;
            if (hlo < dhi && dlo < hhi) {
                pa_disjoint = 0;
                fprintf(stderr, "REFUSED: pressure chunk %d overlaps ring "
                        "chunk %d in PA\n", h, d);
                break;
            }
        }
    }
    if (!pa_disjoint) goto out;
    printf("[pa] pressure and victim-ring PA ranges are disjoint\n");

    /* ---- victim ring: random full-cycle affine permutation -------------- */
    /* slot i holds the address of slot f(i), f(i) = (a*i + b) mod n, with a
     * RANDOM odd a ≡ 1 mod 4 and random odd b (Hull-Dobell: f is one cycle
     * of length n).  The ring-seed-split a makes the walk's per-hop steps
     * pseudo-random: a fixed a = n/4+1 collapses (a^j ≡ 1 + j*n/4 mod n) and
     * the union of all samples stays ~63 MiB — LLC-resident, never media.
     * With a random a the union covers ~86% of the ring, so the chase is a
     * real HDM media probe. */
    {
        uint64_t n = ring_slots;
        /* splitmix64 on the seed for two well-mixed constants */
        uint64_t z = cfg.ring_seed + 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        uint64_t a = 4 * (z >> 2) + 1;               /* odd, ≡ 1 mod 4 */
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        uint64_t b = (z | 1ULL) & (n - 1);           /* odd */
        uint64_t *slots = (uint64_t *)vring->base;
        for (uint64_t i = 0; i < n; i++) {
            uint64_t f = (a * i + b) & (n - 1);
            slots[i] = (uint64_t)(uintptr_t)vring->base + f * 8;
        }
        printf("[ring] %llu slots, random affine a=%#llx b=%#llx\n",
               (unsigned long long)n, (unsigned long long)a,
               (unsigned long long)b);
    }

    /* ---- pressure workers ------------------------------------------------ */
    hbl_ctl_t ctl;
    memset(&ctl, 0, sizeof(ctl));
    ctl.nworkers = (uint64_t)(npairs - 1);   /* one worker per pair minus victim */
    hbl_worker_t workers[HBL_MAX_PAIRS];
    memset(workers, 0, sizeof(workers));
    int n = 0;
    for (int p = 0; p < npairs; p++) {
        if (p == victim_pair) continue;
        hbl_worker_t *wk = &workers[n];
        wk->ctl          = &ctl;
        wk->stripe       = (const char *)pbuf->base + (uint64_t)n * cfg.ws_per_core_b;
        wk->stripe_bytes = cfg.ws_per_core_b;
        wk->chunk_bytes  = cfg.chunk;
        wk->cpu          = pairs[p].cpu[0];
        wk->ready = 0; wk->parked = 1; wk->lines = 0;
        n++;
    }
    nworkers = n;
    for (int i = 0; i < nworkers; i++) {
        if (pthread_create(&workers[i].thr, NULL, hbl_worker_fn,
                           &workers[i]) != 0) {
            fprintf(stderr, "REFUSED: pthread_create failed\n");
            goto out;
        }
    }
    for (int i = 0; i < nworkers; i++) {
        while (!workers[i].ready) _mm_pause();
    }
    printf("[workers] %d pressure workers on cpus", nworkers);
    for (int i = 0; i < nworkers; i++) printf(" %d", workers[i].cpu);
    printf(", victim on cpu %d (sibling %d idle)\n",
           cfg.victim_cpu, pairs[victim_pair].cpu[1]);

    /* ---- victim thread --------------------------------------------------- */
    memset(&g_victim, 0, sizeof(g_victim));
    g_victim.ring = (void *const *)vring->base;
    g_victim.hops = (unsigned)cfg.hops;
    /* ring_slots, NOT vring->bytes/8.  bw_alloc rounds the request up to a
     * whole hugepage, so a ring under 2 MiB gets a buffer larger than the
     * region the permutation filled, and walking the surplus chases a zeroed
     * slot.  Unreachable while the floor was 8 MiB; reachable under
     * --expect hit. */
    g_victim.slots = ring_slots;
    g_victim.cpu  = cfg.victim_cpu;
    g_victim.waiting = 1;
    if (pthread_create(&g_victim.thr, NULL, hbl_victim_fn, &g_victim) != 0) {
        fprintf(stderr, "REFUSED: victim thread create failed\n");
        goto out;
    }
    while (!g_victim.ready) _mm_pause();

    /* ---- HDM monitor (the media witness) --------------------------------- */
    if (avmm_check_version(cfg.bdf) != 0) {
        fprintf(stderr, "REFUSED: FPGA BAR2 unreadable for %s\n", cfg.bdf);
        goto out;
    }
    if (hdm_drain_start(cfg.bdf) != 0) goto out;

    /* ---- witnesses ------------------------------------------------------- */
    bw_imc_t *imc = NULL;
    if (strcmp(cfg.imc_witness, "off") != 0) {
        imc = bw_imc_open(cfg.host_socket);
        if (!imc) fprintf(stderr, "[warn] bw_imc_open failed — imc columns empty\n");
    }
    bw_h2d_t *h2d = bw_h2d_open(cfg.host_socket);
    if (!h2d) fprintf(stderr, "[warn] bw_h2d_open failed — cxlmem columns "
                              "empty (CXL.cache H2D channel, not CXL.mem)\n");
    plat_cha_sampler_t *tor = NULL;
    {
        plat_cha_sampler_cfg_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.core_s0 = 0;
        sc.core_s1 = 32;
        sc.interval_ms = 60000;    /* longer than any window: never ticks,
                                      read_now is the only accessor */
        const plat_cha_sampler_evt_t *ev =
            (const plat_cha_sampler_evt_t *)BW_PMON_GROUPS[cfg.cha_gid];
        tor = plat_cha_sampler_start_ex(&sc, ev,
                                        PLAT_CHA_SAMPLER_MAX_EVENTS);
        if (!tor)
            fprintf(stderr, "[warn] cha sampler failed — tor columns empty\n");
        else
            printf("[cha] group %s: %s / %s / %s / %s\n", cfg.cha_group,
                   bw_pmon_slot_name(cfg.cha_gid, 0),
                   bw_pmon_slot_name(cfg.cha_gid, 1),
                   bw_pmon_slot_name(cfg.cha_gid, 2),
                   bw_pmon_slot_name(cfg.cha_gid, 3));
    }
    /* Decomposition witnesses (schema v2). The host-socket RPQ is an ambient
     * control here (HDM traffic must not land in a DRAM read queue); the
     * vcore pair is per-cpu on the victim core. Failure of either is a
     * warning: the columns stay empty, the run stays valid. */
    bw_imc_queue_t *rpq = bw_imc_queue_open(cfg.host_socket);
    if (!rpq) fprintf(stderr, "[warn] bw_imc_queue_open failed — rpq columns empty\n");
    int vset = BW_VCORE_SET_OFFCORE;
    if (strcmp(cfg.vcore_set, "walk") == 0)   vset = BW_VCORE_SET_WALK;
    if (strcmp(cfg.vcore_set, "clears") == 0) vset = BW_VCORE_SET_CLEARS;
    /* --expect hit needs the level mix as its second witness and overrides
     * the selector; the manifest records what actually ran. */
    if (cfg.expect_hit) vset = BW_VCORE_SET_LEVELS;
    bw_vcore_t *vcore = bw_vcore_open_set(cfg.victim_cpu, vset);
    if (!vcore) fprintf(stderr, "[warn] bw_vcore_open failed — vcore columns empty\n");

    /* ---- manifest -------------------------------------------------------- */
    plat_report_kv_int(ctx->rep, "schema_version", 3);
    plat_report_kv(ctx->rep, "experiment", "host_hdm_bw_lat_knee_queue");
    plat_report_kv(ctx->rep, "expect", "%s", cfg.expect);
    plat_report_kv(ctx->rep, "vcore_set_effective", "%s",
                   cfg.expect_hit ? "levels" : cfg.vcore_set);
    plat_report_kv(ctx->rep, "cha_group", "%s", cfg.cha_group);
    plat_report_kv(ctx->rep, "vcore_set", "%s", cfg.vcore_set);
    plat_report_kv_int(ctx->rep, "vcore_khz_at_start",
                       (long long)vcore_khz(cfg.victim_cpu));
    plat_report_kv_bool(ctx->rep, "rpq_witness", rpq != NULL);
    plat_report_kv_bool(ctx->rep, "vcore_witness", vcore != NULL);
    plat_report_kv(ctx->rep, "started_utc", "%s", started_utc);
    plat_report_kv(ctx->rep, "finished_utc", "null");
    plat_report_kv_int(ctx->rep, "host_socket", cfg.host_socket);
    plat_report_kv_int(ctx->rep, "host_node", cfg.host_node);
    plat_report_kv_int(ctx->rep, "target_node", cfg.target_node);
    plat_report_kv(ctx->rep, "victim_target", "%s", cfg.victim_target);
    plat_report_kv(ctx->rep, "bdf", "%s", cfg.bdf);
    plat_report_kv_int(ctx->rep, "victim_cpu", cfg.victim_cpu);
    plat_report_kv(ctx->rep, "victim_pair_cpus", "%d,%d",
                   pairs[victim_pair].cpu[0], pairs[victim_pair].cpu[1]);
    plat_report_kv_int(ctx->rep, "pressure_workers", nworkers);
    plat_report_kv_int(ctx->rep, "pressure_cpu0", workers[0].cpu);
    plat_report_kv(ctx->rep, "targets", "%s", cfg.targets);
    plat_report_kv_int(ctx->rep, "chunk_bytes", (long long)cfg.chunk);
    plat_report_kv_int(ctx->rep, "ws_per_core_bytes", (long long)cfg.ws_per_core_b);
    plat_report_kv_int(ctx->rep, "pressure_ws_bytes",
                       (long long)(cfg.ws_per_core_b * nworkers));
    plat_report_kv_int(ctx->rep, "ring_bytes", (long long)cfg.ring_b);
    plat_report_kv_int(ctx->rep, "ring_seed", (long long)cfg.ring_seed);
    plat_report_kv(ctx->rep, "ring_permutation",
                   "random affine f(i)=(a*i+b) mod n, a odd ≡1 mod 4 from "
                   "ring_seed (splitmix), b odd — one cycle, random walk");
    plat_report_kv_int(ctx->rep, "victim_hops", cfg.hops);
    plat_report_kv_int(ctx->rep, "victim_min_samples", cfg.samples);
    plat_report_kv_int(ctx->rep, "reps", cfg.reps);
    plat_report_kv_dbl(ctx->rep, "sample_window_s", cfg.window_s);
    plat_report_kv_dbl(ctx->rep, "warmup_s", cfg.warmup_s);
    plat_report_kv_bool(ctx->rep, "uncore_pinned", cfg.pin_uncore);
    plat_report_kv_int(ctx->rep, "pressure_buffer_pa0",
                       (long long)pbuf->chunks[0].phys);
    plat_report_kv_int(ctx->rep, "ring_pa0", (long long)vring->chunks[0].phys);
    plat_report_kv_int(ctx->rep, "pa_within_hdm_node", p_in & r_in);
    plat_report_kv_int(ctx->rep, "pa_disjoint", pa_disjoint);
    /* The prefetcher state is part of the measurement, not of the setup: it
     * moves the unpaced ceiling.  msr_1a4_before_run is -1 when the MSR could
     * not be read at all, which is NOT the same as 0 (= all prefetchers on). */
    plat_report_kv(ctx->rep, "prefetch", "%s", cfg.prefetch);
    plat_report_kv_int(ctx->rep, "msr_1a4_before_run", msr_1a4_before);
    plat_report_kv_int(ctx->rep, "prefetch_disabled_cores", pf_cores);
    plat_report_kv(ctx->rep, "imc_witness", "%s", cfg.imc_witness);
    plat_report_kv(ctx->rep, "hdm_witness",
                   "FPGA HDM-AXI monitor (BAR2 0x300): exact solo slow-witness "
                   "gate; co-run drain lossy (ring overflow), hdm_rd_gib_s=-1");
    plat_report_kv(ctx->rep, "cxlmem_witness",
                   "none on SPR: cxlmem columns are CXL.cache H2D request "
                   "beats (bw_h2d), NOT CXL.mem data");

    plat_report_csv_header(ctx->rep, HBL_CSV_HEADER);

    char run_id[128];
    {
        const char *d = ctx->out_dir ? ctx->out_dir : "";
        const char *slash = strrchr(d, '/');
        const char *base = slash ? slash + 1 : d;
        snprintf(run_id, sizeof(run_id), "%s", base);
    }

    env_t env;
    memset(&env, 0, sizeof(env));
    env.ctx = ctx;
    env.cfg = &cfg;
    env.pbuf = pbuf;
    env.vring = vring;
    env.pairs = pairs;
    env.npairs = npairs;
    env.victim_pair = victim_pair;
    env.ctl = &ctl;
    env.workers = workers;
    env.nworkers = nworkers;
    env.imc = imc;
    env.rpq = rpq;
    env.vcore = vcore;
    env.h2d = h2d;
    env.tor = tor;
    env.order_index = 0;
    snprintf(env.run_id, sizeof(env.run_id), "%s", run_id);

    /* ---- the sweep (plan section 7) -------------------------------------- */
    int consec_fail = 0;
    int sweep_rc = 0;

    if (cfg.ar_trace) {
        int trc = run_ar_trace(ctx, &cfg, vring, &ctl, workers, nworkers);
        plat_report_kv_int(ctx->rep, "ar_trace_rc", trc);
        plat_report_kv_int(ctx->rep, "trace_hops", cfg.trace_hops);
        plat_report_kv_int(ctx->rep, "trace_gap_us", cfg.trace_gap_us);
        sweep_rc = trc ? 2 : 0;
        if (sweep_rc == 0)
            printf("[artrace] done: raw/artrace_{beats,host}.csv\n");
        goto sweep_done;
    }

    for (int rep = 1; rep <= cfg.reps; rep++) {
        int ascending = (rep % 2 == 1);
        for (int ti = 0; ti < cfg.ntargets; ti++) {
            int idx = ascending ? ti : cfg.ntargets - 1 - ti;
            env.order_index++;
            int rc = run_target_cell(&env, cfg.target_list[idx], rep);
            if (rc) {
                consec_fail++;
                fprintf(stderr, "[sweep] cell failed — %d in a row\n",
                        consec_fail);
            } else {
                consec_fail = 0;
            }
            if (consec_fail >= 3) {
                fprintf(stderr, "[sweep] ABORT: 3 consecutive cell failures "
                        "(a stuck victim or pacing loop; check the raw logs)\n");
                sweep_rc = 2;
                goto sweep_done;
            }
        }
    }

sweep_done:
    hbl_park(&ctl, workers, nworkers);
    hbl_quit(&ctl, workers, nworkers);
    /* quit (not stop) ends the victim thread: stop only gates a pass, and a
     * parked thread must never die while the sweep could still re-launch. */
    g_victim.quit = 1;
    g_victim.stop = 1;
    g_victim.go = 1;
    pthread_join(g_victim.thr, NULL);
    hdm_drain_stop();
    if (tor) plat_cha_sampler_stop(tor);
    if (rpq) bw_imc_queue_close(rpq);
    if (vcore) bw_vcore_close(vcore);
    if (h2d) bw_h2d_close(h2d);
    if (imc) bw_imc_close(imc);
    unfreeze_pmon();
    if (sweep_rc == 0)
        printf("[sweep] done: %d cells\n", env.order_index);

out:
    utc_now(finished_utc, sizeof(finished_utc));
    plat_report_kv(ctx->rep, "finished_utc", "%s", finished_utc);
    if (cfg.pin_uncore) pin_uncore(0);
    return exp_finish(ctx);
}
