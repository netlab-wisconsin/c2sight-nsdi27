/**
 * File: src/experiments/sf_cliff_two_sided/sf_knee_lifetime_clst_probe.c
 * Description:
 *   State-lifetime census for the host working-set knee.
 *
 *   This differs from host_ws_knee_probe.c on purpose:
 *     seed:   device RdShared seeds a small victim window into DCOH S
 *     expose: host workers run, while the device is idle
 *     probe:  host workers stop, then the device probes the victim window
 *
 *   A post-stop hit-rate drop is persistent state loss, not an active DRAM
 *   queue.  The primary SF witness is CLST-filtered:
 *     source == Host && ip_original == Shared && ip_final == Invalid
 */

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

#include <immintrin.h>

#include "exp.h"
#include "device/avmm.h"
#include "device/clst_mon.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_timer.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_host.h"
#include "bandwidth/bw_pmon.h"
#include "bandwidth/bw_tgen.h"

#include "sfl_walk.h"

#define SFL_LINE              64u
#define SFL_HP                (2ULL << 20)
#define SFL_MAX_PAIRS         128
#define SFL_WALK_STRIDE       (8 * 128u)
#define SFL_PLD_HZ            400000000.0

/* ---- CHA PMON over the EXPOSURE window (added 2026-08-18) ---------------
 * Same 4-slot group as host_ws_knee_probe: the A/B analysis anchors each W
 * rung to the SF_EVICTION onset, so the rung's own eviction rate must ride
 * in the row.  Shutter is open for the exposure window ONLY (seed and probes
 * sit outside it).
 *
 * LLC_LOOKUP (0x34) state bits are low->high, NOT descending MESIF:
 *   I 0x01  SF_S 0x02  SF_E 0x04  SF_H 0x08  LLC_S 0x10  LLC_E 0x20
 *   LLC_M 0x40  LLC_F 0x80 (dead on this part, folds into LLC_S)
 * The ext request filter is MANDATORY — without it the event counts nothing.
 * Authority: uncore PMON guide (639667) Table 2-89, and
 * reference_llc_lookup_state_umask. */
#define SFL_LOOKUP_EXT      (0x1FE0ULL << 32)   /* any request, all sources */
#define SFL_UM_SF_EVICTION  0x07
#define SFL_UM_LLC_VICTIMS  0x0F
#define SFL_UM_SF_S         0x02
#define SFL_UM_SF_E         0x04
#define SFL_UM_LLC_S        0x10
#define SFL_UM_LLC_E        0x20

enum { SFL_SLOT_SF_EVICT = 0, SFL_SLOT_LLC_VICTIMS, SFL_SLOT_SF_E,
       SFL_SLOT_SF_S, SFL_NSLOTS };

static const plat_cha_evt_t SFL_CHA_EVTS[SFL_NSLOTS] = {
    { "SF_EVICTION",      CHA_EV_SF_EVICTION, SFL_UM_SF_EVICTION, 0 },
    { "LLC_VICTIMS",      CHA_EV_LLC_VICTIMS, SFL_UM_LLC_VICTIMS, 0 },
    { "LLC_LOOKUP.SF_E",  CHA_EV_LLC_LOOKUP,  SFL_UM_SF_E, SFL_LOOKUP_EXT },
    { "LLC_LOOKUP.SF_S",  CHA_EV_LLC_LOOKUP,  SFL_UM_SF_S, SFL_LOOKUP_EXT },
};

/* ---- CHA PMON for the RESIDENCE CENSUS (added 2026-08-18) ---------------
 * The construction gate that doc/opened_issues/sf_ed_td_discrimination.md §4
 * Phase 1 requires: prove that host_e and host_llc really differ in WHERE the
 * entry lives before comparing their cliffs.
 *
 * The census does not watch the victim being built — it watches a THIRD PARTY
 * read it.  A holder re-reading its own line hits its private cache and never
 * reaches a CHA, so the seed window carries no usable signal.  One read from a
 * different physical core does:
 *
 *   victim tracked in SF (ED, private E/M)  -> LLC_LOOKUP.SF_E  ~ 1/line
 *   victim tracked in SF as shared          -> LLC_LOOKUP.SF_S  ~ 1/line
 *   victim resident in the LLC (TD), clean E-> LLC_LOOKUP.LLC_E ~ 1/line
 *   victim resident in the LLC (TD), shared -> LLC_LOOKUP.LLC_S ~ 1/line
 *
 * SF_E merges E and M (there is no SF_M), so host_e and host_m are expected to
 * read identically here — that is a property of the counter, not a null result.
 * On socket 1 the SF also tracks the CXL DEVICE as a local agent, so an SF hit
 * means "some socket-1 agent held it privately", core or device. */
enum { SFL_CEN_SF_E = 0, SFL_CEN_SF_S, SFL_CEN_LLC_E, SFL_CEN_LLC_S,
       SFL_CEN_NSLOTS };

static const plat_cha_evt_t SFL_CENSUS_EVTS[SFL_CEN_NSLOTS] = {
    { "LLC_LOOKUP.SF_E",  CHA_EV_LLC_LOOKUP, SFL_UM_SF_E,  SFL_LOOKUP_EXT },
    { "LLC_LOOKUP.SF_S",  CHA_EV_LLC_LOOKUP, SFL_UM_SF_S,  SFL_LOOKUP_EXT },
    { "LLC_LOOKUP.LLC_E", CHA_EV_LLC_LOOKUP, SFL_UM_LLC_E, SFL_LOOKUP_EXT },
    { "LLC_LOOKUP.LLC_S", CHA_EV_LLC_LOOKUP, SFL_UM_LLC_S, SFL_LOOKUP_EXT },
};

#define SFL_CSV_HEADER \
    "schema_version,run_id,rep,order_index,variant,host_ws_bytes," \
    "host_ws_mib_per_core,host_total_active_bytes,exposure_s,seed_lines," \
    "seed_clst_total,seed_clst_dev_i_to_s,seed_clst_host_events," \
    "exposure_clst_total,exposure_clst_host_s_to_i," \
    "exposure_clst_host_valid_to_i,exposure_clst_host_valid_any," \
    "exposure_clst_dev_events,exposure_clst_imprecise_ip," \
    "probe1_clst_total,probe1_clst_dev_i_to_s,probe1_clst_host_events," \
    "probe2_clst_total,probe2_clst_dev_i_to_s,probe2_clst_host_events," \
    "control_lines,control_clst_host_s_to_i,clst_capture_eff," \
    "probe1_mean_cycles,probe1_median_cycles,probe1_p95_cycles," \
    "probe2_mean_cycles,probe2_median_cycles,probe2_p95_cycles," \
    "hit_threshold_cycles,probe_hit_rate,probe_refill_rate," \
    "host_seconds,host_completed_lines,host_gib_s,h2d_exposure_cxldp," \
    "h2d_exposure_cxlcm,h2d_probe_cxldp,h2d_probe_cxlcm,valid,reject_reason," \
    "victim_arm,victim_state,probe_unit,holder_cpu,pressure_pairs," \
    "cha_exp_sf_evict,cha_exp_llc_victims,cha_exp_sf_lookup_e,cha_exp_sf_lookup_s," \
    "residence,seed_kind,co_holder_cpu," \
    "frac_priv,frac_llc,frac_dram,drop_resident," \
    "band_t_pl_ns,band_t_ld_ns," \
    "seed_median,seed_p25,seed_p75,probe1_p25,probe1_p75," \
    "cha_exp_sf_evict_max,cha_exp_sf_evict_maxcha,cha_active_n," \
    "pressure_mode," \
    "prefill_mode,prefill_bytes,prefill_mib_per_core," \
    "prefill_frac_priv,prefill_frac_llc,prefill_frac_dram,prefill_sample_lines," \
    "prefill_clst_host_s_to_i,no_device,victim_node"

typedef struct {
    int cpu[2];
} cpu_pair_t;

/* The driver writes active_w / arena / mode, THEN sets go; a worker that has
 * observed go == 1 therefore observes all three (x86 stores retire in order,
 * and the existing code already relied on exactly this for active_w).  They
 * share one cache line because they are read together, once, at the top of
 * each phase -- go and quit keep their own lines because they are polled. */
typedef struct {
    uint64_t active_w;
    volatile int arena;                 /* 0 = pressure buffer, 1 = prefill */
    volatile int mode;                  /* enum sfl_walk_mode for this phase */
    char pad0[64 - sizeof(uint64_t) - 2 * sizeof(int)];
    volatile int go;
    char pad1[64 - sizeof(int)];
    volatile int quit;
    char pad2[64 - sizeof(int)];
} __attribute__((aligned(64))) host_ctl_t;

typedef struct {
    host_ctl_t *ctl;
    const char *base;          /* arena 0: the pressure buffer, this core's slice */
    const char *base_prefill;  /* arena 1: the prefill buffer; NULL = no prefill  */
    uint64_t block_bytes;      /* arena 0: blocked pressure modes' block size     */
    uint64_t pf_block_bytes;   /* arena 1: the prefill's CLDEMOTE block            */
    uint32_t cycles;           /* block_cycle: laps inside a block                */
    volatile int busy;         /* 1 = inside a walk; host_park waits on it        */
    int cpu;
    int smt;
    int no_prefetch;
    long long pf_saved;
    pthread_t thr;
    volatile int ready;
    volatile uint64_t lines;
} __attribute__((aligned(64))) host_worker_t;

typedef struct {
    uint64_t pa;
    char *va;
} victim_line_t;

/* ---- Victim variants (2026-08-18) ---------------------------------------
 *
 * One cell = one victim construction.  The pressure side is IDENTICAL in every
 * variant — same pairs, same clean-read cycling working set — so the only
 * moving part is what the victim itself is.  That is what makes the comparison
 * a controlled one; changing the pressure's state as well would change install
 * cost, writeback traffic and LLC_VICTIMS composition all at once, and no
 * single-variable reading would survive.
 *
 *   device_s  TGEN RdShared      -> device holds S,        SF-tracked
 *   device_e  TGEN RdOwn         -> device holds E,        SF-tracked
 *   host_e    holder load        -> core holds E,          SF-tracked (ED)
 *   host_m    holder store       -> core holds M,          SF-tracked (ED)
 *   host_llc  holder load+demote -> nobody holds it, LLC-resident E (TD)
 *   host_s2   holder + co-holder -> S in two L2s AND LLC   (TD)
 *
 * device_e vs host_e is the IDENTITY test (same state, same sharer count,
 * different agent kind).  host_e vs host_m is the STATE test on the host side
 * (dirty victims cost a writeback to evict) — settled null 2026-08-18, kept as
 * a running control.
 *
 * host_llc and host_s2 are the RESIDENCE test added for
 * doc/opened_issues/sf_ed_td_discrimination.md Phase 1.  Per [Z24]'s allocation
 * rule (field guide §4.1.2) a line that is E/M in a private cache is tracked by
 * the SF and is NOT in the LLC, while a line that is S in >=1 private cache is
 * inserted into the LLC and its SF entry is freed.  So:
 *
 *   host_llc  changes residence WITHOUT changing sharer count (CLDEMOTE leaves
 *             zero private sharers and one clean LLC copy).  Primary control.
 *   host_s2   changes residence BY changing sharer count (two readers on two
 *             physical cores).  Secondary control; the pair separates
 *             "residence" from "sharer count" if the two disagree.
 *
 * Neither is a state test: host_llc keeps E (CLDEMOTE preserves the coherence
 * state), host_s2 is S.  §6.6 already showed state is null on both sides.
 */
enum {
    SEED_LOAD = 0,     /* one load per line          -> private clean E      */
    SEED_STORE,        /* one store per line         -> private M            */
    SEED_DEMOTE,       /* blocked load -> CLDEMOTE   -> clean LLC E, no owner */
    SEED_TWO_CORE,     /* holder load, then co-holder load -> S in two L2s   */
    SEED_DEVICE,       /* TGEN, hint4 decides the state                      */
};

static const char *seed_kind_name(int k)
{
    switch (k) {
    case SEED_LOAD:     return "load";
    case SEED_STORE:    return "store";
    case SEED_DEMOTE:   return "load_cldemote";
    case SEED_TWO_CORE: return "load_two_core";
    default:            return "device_tgen";
    }
}

typedef struct {
    const char *name;      /* device_s|device_e|host_e|host_m|host_llc|host_s2 */
    int         is_host;
    uint8_t     hint4;     /* device arm: seed/probe/cold hint               */
    int         seed_kind; /* SEED_*                                        */
    const char *state;     /* s | e | m — what the victim ends up in         */
    const char *residence; /* expected tracking structure: sf | llc | dev    */
    int         needs_co;  /* 1 = this variant's seed needs the co-holder    */
} variant_t;

static const variant_t SFL_VARIANTS[] = {
    { "device_s", 0, TGEN_HINT_RD_SHARED, SEED_DEVICE,   "s", "dev", 0 },
    { "device_e", 0, TGEN_HINT_RD_OWNED,  SEED_DEVICE,   "e", "dev", 0 },
    { "host_e",   1, 0,                   SEED_LOAD,     "e", "sf",  0 },
    { "host_m",   1, 0,                   SEED_STORE,    "m", "sf",  0 },
    { "host_llc", 1, 0,                   SEED_DEMOTE,   "e", "llc", 0 },
    { "host_s2",  1, 0,                   SEED_TWO_CORE, "s", "llc", 1 },
};
#define SFL_NVARIANTS (sizeof(SFL_VARIANTS) / sizeof(SFL_VARIANTS[0]))

static const variant_t *variant_by_name(const char *n)
{
    for (size_t i = 0; i < SFL_NVARIANTS; i++)
        if (strcmp(SFL_VARIANTS[i].name, n) == 0) return &SFL_VARIANTS[i];
    return NULL;
}

/* ---- Prefill: fill one tracker before the pressure beats on the other ---
 *
 * Design spec: doc/specs/2026-08-18-ed-td-shared-structure-ds.zh.md Section 2.
 * The prefill and the pressure share ONE worker pool; they differ only in
 * which buffer they walk and which walk mode they use.
 *
 *   llc       DEMOTE over the prefill buffer -> LLC-resident, no private
 *             owner.  This is Arm E's f_TD ladder.
 *   sf_stale  READ over the prefill buffer, then park.  The lines fall out of
 *             the L2 silently, but the SF entries stay behind
 *             (local_sf_capacity_cross_rig.md Section 4.2, 2026-08-18
 *             update).  This is Arm T's f_SF ladder.
 *
 * ASYMMETRIC READOUT, and this is not an oversight.  An `llc` prefill's
 * survival can be read by latency (58-61 ns alive, ~130 ns dead), because a
 * witness read of a dead line is a fill and a fill does NOT come back at LLC
 * latency.  An `sf_stale` prefill's cannot be read that way, nor by census:
 * the witness read of a dead line is a fill, and SF_E carries a ~1/line
 * baseline on this die's fill path (ed_td_two_trackers.md Section 9-3), so
 * "entry still there" and "entry gone, this read is a fill" both read 1.0.
 * The sf_stale survival signal is cha_exp_sf_evict over the exposure window,
 * which is already a column.  So sf_stale writes the prefill_frac_* columns
 * EMPTY and does not read the buffer at all -- reading it would itself
 * refill the entries the next cell is supposed to find stale. */
enum { SFL_PREFILL_NONE = 0, SFL_PREFILL_LLC, SFL_PREFILL_SF_STALE };

static const char *const SFL_PREFILL_NAMES[] = { "none", "llc", "sf_stale" };

static int prefill_mode_parse(const char *s)
{
    if (!s || !*s) return -1;
    for (int i = 0; i < (int)(sizeof(SFL_PREFILL_NAMES) /
                              sizeof(SFL_PREFILL_NAMES[0])); i++)
        if (strcmp(s, SFL_PREFILL_NAMES[i]) == 0) return i;
    return -1;
}

static const char *prefill_mode_name(int m)
{
    if (m < 0 || m >= (int)(sizeof(SFL_PREFILL_NAMES) /
                            sizeof(SFL_PREFILL_NAMES[0]))) return "?";
    return SFL_PREFILL_NAMES[m];
}

/* Lines per survival sample.  A destructive read (it pulls the line into the
 * reader's cache), so a slice is used ONCE -- run_cell advances the start by
 * this much per cell.  4096 lines against a MB/CHA-scale footprint is a ~0.4%
 * sampling rate: the result is a PROPORTION, not a census. */
#define SFL_PREFILL_SAMPLE 4096u

typedef struct {
    const char *bdf;
    int host_node;
    int host_mem_node;
    int host_socket;
    int device_node;
    const char *host_cpu_pairs;
    int expect_pairs;
    const char *host_max_ws_s;
    const char *host_page_size_s;
    int host_contiguous_range;
    const char *host_ws_list_s;
    const char *victim_window_s;
    double exposure_s;
    int reps;
    int pin_uncore;
    int force_shared;
    int clst_log;
    int trace;
    int settle_us;
    int control_lines;
    int flush_cpu;
    double hit_ratio;
    int hit_threshold_cycles;
    const char *h2d_witness;
    const char *variants_s;      /* comma list of variant names             */
    int holder_cpu;              /* -1 = auto (last pair's cpu[0])           */
    int co_holder_cpu;           /* -1 = auto (second-to-last pair), -2 = off */
    int witness_cpu;             /* -1 = auto (third-to-last pair), -2 = off  */
    int cha_pmon;                /* 1 = arm the 4-slot exposure CHA group    */
    int census;                  /* 1 = run the residence census first       */
    int band_cal;                /* 1 = calibrate the residence bands first   */
    int cal_reps;                /* reps for census / band calibration        */
    const char *demote_block_s;  /* CLDEMOTE pipeline block                  */
    int no_prefetch;             /* disable HW prefetchers on our cores       */
    const char *pf_scope;        /* all | probes                              */
    int max_busy_cpus;           /* ambient-load gate; -1 disables            */
    int no_device;               /* host-only: never open the FPGA at all     */
    const char *pressure_mode_s; /* read | demote | block_cycle | nta          */
    const char *pressure_block_s;/* blocked modes: block size                  */
    int pressure_cycles;         /* block_cycle: laps inside one block         */
    const char *prefill_mode_s;  /* none | llc | sf_stale                      */
    const char *prefill_bytes_s; /* prefill footprint per physical core        */
    double prefill_s;            /* how long the prefill phase walks           */
    const char *prefill_block_s; /* the prefill's own CLDEMOTE block            */
    const char *census_target;   /* victim | pressure | prefill                */

    uint64_t host_max_ws;
    uint64_t host_page_size;
    uint64_t victim_window;
    uint64_t demote_block;
    uint64_t pressure_block;
    uint64_t prefill_bytes;
    uint64_t prefill_block;
    int pressure_mode;           /* enum sfl_walk_mode, resolved from the name */
    int prefill_mode;            /* SFL_PREFILL_*, resolved from the name      */
    uint64_t *ws;
    int nws;

    /* filled by band_cal(); 0 = not calibrated, band columns stay empty */
    uint32_t ref_priv_ns;
    uint32_t ref_llc_ns;
    uint32_t ref_dram_ns;
    uint32_t band_t_pl_ns;       /* private | LLC cut                        */
    uint32_t band_t_ld_ns;       /* LLC | DRAM cut                           */
    int      cldemote_ok;        /* the gate: llc ref sits between the others */
} cfg_t;

static volatile uint64_t g_sink;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleepf(double s)
{
    if (s <= 0) return;
    struct timespec ts = { (time_t)s, (long)((s - (time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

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
        else if (*end == 'M' || *end == 'm') mult = 1024ULL * 1024ULL;
        else if (*end == 'G' || *end == 'g') mult = 1024ULL * 1024ULL * 1024ULL;
        else return 0;
        end++;
        if (*end == 'i') end++;
        if (*end == 'B' || *end == 'b') end++;
        while (*end == ' ' || *end == '\t') end++;
        if (*end) return 0;
    }
    if (errno || v <= 0) return 0;
    return (uint64_t)(v * (double)mult);
}

static int parse_ws_list(const char *s, uint64_t **out, int *out_n)
{
    char buf[1024];
    uint64_t *v = NULL;
    int n = 0, cap = 0;

    if (!s || !*s || !out || !out_n) return -1;
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *tok = strtok(buf, ", \t\n"); tok; tok = strtok(NULL, ", \t\n")) {
        /* W = 0 is a real rung, not a parse error: it is the ZERO-PRESSURE
         * baseline.  A clean LLC line has no owner defending it, so ambient
         * socket traffic erodes a host_llc victim even with the pressure
         * workers parked (bw_host.c measured 45-95 % residency at identical
         * settings).  Without this rung a host_llc drop curve cannot be told
         * from its own floor. */
        if (strcmp(tok, "0") == 0) {
            if (n == cap) {
                int ncap = cap ? cap * 2 : 8;
                uint64_t *nv = realloc(v, (size_t)ncap * sizeof(*nv));
                if (!nv) { free(v); return -1; }
                v = nv;
                cap = ncap;
            }
            v[n++] = 0;
            continue;
        }
        uint64_t x = parse_size(tok);
        if (!x) { free(v); return -1; }
        if (n == cap) {
            int ncap = cap ? cap * 2 : 8;
            uint64_t *nv = realloc(v, (size_t)ncap * sizeof(*nv));
            if (!nv) { free(v); return -1; }
            v = nv;
            cap = ncap;
        }
        v[n++] = x;
    }
    if (n <= 0) { free(v); return -1; }
    *out = v;
    *out_n = n;
    return 0;
}

static int read_sysfs_first_int(const char *path, int *out)
{
    FILE *f = fopen(path, "r");
    int v = -1;
    if (!f) return -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    if (v < 0) return -1;
    *out = v;
    return 0;
}

static int cpu_online(int cpu)
{
    char path[192];
    int v = 1;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu);
    if (read_sysfs_first_int(path, &v) != 0) return 1;
    return v == 1;
}

static int parse_cpulist(const char *line, int *out, int max)
{
    char buf[4096];
    int n = 0;
    snprintf(buf, sizeof(buf), "%s", line ? line : "");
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

/* Which physical package a NUMA node's CPUs sit on, or -1 if it cannot be
 * read.  Used to refuse a --host-socket that does not match --host-node:
 * every CHA counter in this probe is read per SOCKET, so a mismatch silently
 * reports the OTHER socket's coherence traffic while the pressure runs here.
 * --no-device exists precisely to move a run to socket 0, which makes getting
 * this pair wrong newly easy. */
static int node_package(int node)
{
    char path[192], line[4096];
    int cpus[1024], n = 0, pkg = -1;
    snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", node);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (fgets(line, sizeof(line), f)) n = parse_cpulist(line, cpus, 1024);
    fclose(f);
    if (n <= 0) return -1;
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id",
             cpus[0]);
    if (read_sysfs_first_int(path, &pkg) != 0) return -1;
    return pkg;
}

static int discover_pairs(int node, cpu_pair_t *pairs, int max, int *out_n)
{
    char path[192], line[4096];
    int all[1024], nall = 0, npairs = 0;

    snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", node);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (fgets(line, sizeof(line), f)) nall = parse_cpulist(line, all, 1024);
    fclose(f);
    if (nall <= 0) return -1;

    for (int i = 0; i < nall; i++) {
        int first = all[i];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
                 all[i]);
        if (read_sysfs_first_int(path, &first) != 0) return -1;
        if (first != all[i]) continue;

        FILE *sf = fopen(path, "r");
        if (!sf || !fgets(line, sizeof(line), sf)) {
            if (sf) fclose(sf);
            return -1;
        }
        fclose(sf);
        int sibs[8];
        int ns = parse_cpulist(line, sibs, 8);
        if (ns != 2 || !cpu_online(sibs[0]) || !cpu_online(sibs[1]))
            return -1;
        if (npairs >= max) return -1;
        pairs[npairs].cpu[0] = sibs[0] < sibs[1] ? sibs[0] : sibs[1];
        pairs[npairs].cpu[1] = sibs[0] < sibs[1] ? sibs[1] : sibs[0];
        npairs++;
    }
    *out_n = npairs;
    return 0;
}

static int verify_cli_pairs(cpu_pair_t *pairs, int n)
{
    for (int i = 0; i < n; i++) {
        int a = pairs[i].cpu[0], b = pairs[i].cpu[1];
        char path[192], line[4096];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", a);
        FILE *f = fopen(path, "r");
        if (!f || !fgets(line, sizeof(line), f)) {
            if (f) fclose(f);
            return -1;
        }
        fclose(f);
        int sibs[8], found = 0;
        int ns = parse_cpulist(line, sibs, 8);
        for (int k = 0; k < ns; k++) if (sibs[k] == b) found = 1;
        if (!found || !cpu_online(a) || !cpu_online(b)) return -1;
    }
    return 0;
}

static int parse_cli_pairs(const char *s, cpu_pair_t *pairs, int max, int *out_n)
{
    char buf[4096];
    int n = 0;
    snprintf(buf, sizeof(buf), "%s", s ? s : "");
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

static int pin_uncore(int on)
{
    int fd0 = -1, fd32 = -1, rc = 0;
    uint64_t v = on ? 0x1717ULL : 0x817ULL;
    if (open_msr_fd(&fd0, 0) != 0) return -1;
    if (open_msr_fd(&fd32, 32) != 0) { close(fd0); return -1; }
    if (write_msr(fd0, 0x620, v) != 0) rc = -1;
    if (write_msr(fd32, 0x620, v) != 0) rc = -1;
    close(fd0);
    close(fd32);
    printf("[uncore] %s %s\n", on ? "pinned" : "restored",
           rc ? "(write failed)" : "0x620");
    return rc;
}

static const char *EXCLUSIVE_COMMS[] = {
    "bw_run", "cacheline_state", "coh_runner", "tgen_test",
    "clst_monitor", "cha_monitor", "cha_hash_probe", "dcoh_dir_probe",
    "hdm_xsocket_sno", "hdm_pingpong_pe", "tgen_run",
    /* These are matched against /proc/<pid>/comm, which the kernel truncates
     * to TASK_COMM_LEN-1 = 15 characters.  An entry of 16 or more can never
     * match, so it silently disables the check for that binary --
     * "host_ws_knee_pro" was 16 and never fired. */
    "host_ws_knee_pr", "sf_knee_lifetim", "bw_sweep", "bw_contention",
};

static int exclusivity_check(int force, pid_t self_pid)
{
    if (force) return 0;
    char path[192], comm[64];
    for (long pid = 1; pid < 1000000L; pid++) {
        snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(comm, sizeof(comm), f)) { fclose(f); continue; }
        fclose(f);
        comm[strcspn(comm, "\n")] = 0;
        if ((pid_t)pid == self_pid) continue;
        for (size_t e = 0; e < sizeof(EXCLUSIVE_COMMS) / sizeof(EXCLUSIVE_COMMS[0]); e++) {
            if (strcmp(comm, EXCLUSIVE_COMMS[e]) == 0) {
                fprintf(stderr, "REFUSED: another device process is running "
                        "(pid %ld, comm %s)\n", pid, comm);
                return -1;
            }
        }
    }
    return 0;
}

/* ---- Ambient-load gate (added 2026-08-18) --------------------------------
 *
 * A competing CPU-bound job on the host node ruins this experiment twice over:
 * it steals cycles from the pressure workers, and its uncore traffic lands in
 * the CHA counters, which have NO PA filter — LLC_LOOKUP with the any-request
 * ext mask counts every lookup on every CHA of the socket, whoever caused it.
 *
 * MEASURED 2026-08-18: with eight unrelated processes busy on the box, the
 * residence census read 14-36 LLC_LOOKUP hits per victim line instead of ~1.0.
 * The inflation fitted 24.8k + 73k per millisecond of open shutter, i.e. it was
 * pure ambient, and it scaled with the witness window rather than with anything
 * about the victim. The run had to be thrown away.
 *
 * exclusivity_check() above catches competing DEVICE processes, by name. This
 * catches everything else, by measurement. */
static int busy_cpus_on_node(int node, double win_s, int *busy, int max,
                             int *out_n)
{
    char path[192], line[4096];
    int cpus[1024], ncpu = 0;
    static unsigned long long b0[1024], t0[1024];

    snprintf(path, sizeof(path), "/sys/devices/system/node/node%d/cpulist", node);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (fgets(line, sizeof(line), f)) ncpu = parse_cpulist(line, cpus, 1024);
    fclose(f);
    if (ncpu <= 0) return -1;

    for (int pass = 0; pass < 2; pass++) {
        FILE *st = fopen("/proc/stat", "r");
        if (!st) return -1;
        while (fgets(line, sizeof(line), st)) {
            int c;
            unsigned long long v[10] = {0};
            if (sscanf(line, "cpu%d %llu %llu %llu %llu %llu %llu %llu %llu",
                       &c, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
                       &v[7]) < 5)
                continue;
            int idx = -1;
            for (int i = 0; i < ncpu; i++) if (cpus[i] == c) { idx = i; break; }
            if (idx < 0) continue;
            unsigned long long tot = 0;
            for (int k = 0; k < 8; k++) tot += v[k];
            unsigned long long bsy = tot - v[3] - v[4];   /* minus idle+iowait */
            if (pass == 0) { b0[idx] = bsy; t0[idx] = tot; continue; }
            unsigned long long db = bsy - b0[idx], dt = tot - t0[idx];
            if (dt && (double)db / (double)dt > 0.5 && *out_n < max)
                busy[(*out_n)++] = c;
        }
        fclose(st);
        if (pass == 0) sleepf(win_s);
    }
    return 0;
}

/* Arm the next phase.  Same three-piece handshake as before (set parameters,
 * host_go, host_park) -- only the parameter set grew.  Do NOT invent a second
 * handshake for the prefill phase: the holder's lost-wakeup deadlock
 * (sf_ed_td_discrimination.md Section 5) came from exactly that. */
static void host_phase(host_ctl_t *ctls, int n, int arena, int mode,
                       uint64_t W)
{
    for (int i = 0; i < n; i++) {
        ctls[i].arena = arena;
        ctls[i].mode = mode;
        ctls[i].active_w = W;
    }
}

static void host_go(host_ctl_t *ctls, int n)
{
    for (int i = 0; i < n; i++) ctls[i].go = 1;
}

/* Lower go AND WAIT for every worker to be provably out of its walk.
 *
 * The ladder used to get away without any wait: a cell's next host_go was
 * hundreds of milliseconds and a full cold-purge-and-seed away.  The prefill
 * phase is not -- it hands straight over to the exposure with nothing in
 * between, and a worker reads its arena, mode and W ONCE per phase.  A worker
 * still inside the old walk when host_phase() rewrites those three can read a
 * MIX of the two phases: the new arena with the old W walks the prefill
 * buffer, whose per-core slice is --prefill-bytes, for the exposure's W --
 * i.e. off the end of the buffer.  That is a memory-safety hole, not just a
 * dirty counter.
 *
 * This is Dekker's mutual exclusion and it needs BOTH fences.  The store of
 * go=0 here and the load of busy below, and the store of busy=1 in the worker
 * and its re-check of go, are each a store followed by a load of the other
 * flag -- the one x86 reordering TSO does allow.  With the fences, either the
 * driver observes busy==1 and waits, or the worker observes go==0 and does
 * not start.  Without them BOTH can miss, which is exactly the window a
 * two-pass poll cannot close (it has no synchronising edge at all). */
static void host_park(host_ctl_t *ctls, int n, host_worker_t *w, int nw)
{
    for (int i = 0; i < n; i++) ctls[i].go = 0;
    _mm_mfence();
    for (int i = 0; i < nw; i++)
        while (w[i].busy) _mm_pause();
}

static void *host_worker_fn(void *argp)
{
    host_worker_t *w = argp;
    (void)plat_cpu_pin_and_ramp(w->cpu);
    /* The pressure walk is a sequential stream, so the HW prefetchers decide
     * how much of W is actually resident and how fast the stream cycles — both
     * of which move the MB/CHA axis this experiment measures.  Repo convention
     * (CLAUDE.md): disable them for every sequential-access measurement.
     *
     * ONLY THE SMT-0 THREAD TOUCHES THE MSR.  0x1a4 is per PHYSICAL core, so
     * both siblings would otherwise disable it and the second one would save
     * the ALREADY-DISABLED value as its "original" — leaving the core at 0x2f
     * forever if it happened to restore last.  Measured 2026-08-18: a run that
     * found 0x20 left the whole machine at 0x2f. */
    w->pf_saved = -1;
    if (w->no_prefetch && w->smt == 0)
        w->pf_saved = plat_cpu_prefetch_disable(w->cpu);
    w->ready = 1;

    uint64_t acc = 0;
    for (;;) {
        if (w->ctl->quit) goto out;
        w->busy = 0;
        while (!w->ctl->go) {
            if (w->ctl->quit) goto out;
            _mm_pause();
        }
        w->busy = 1;
        _mm_mfence();                 /* pairs with host_park's fence */
        /* Re-read go AFTER announcing busy: if the driver lowered it between
         * our read above and this store, it may already be rewriting the
         * phase parameters, and starting now would read a mix of two phases. */
        if (!w->ctl->go) continue;
        if (w->ctl->quit) goto out;
        uint64_t W = w->ctl->active_w;
        int mode = w->ctl->mode;
        int arena = w->ctl->arena;
        const char *base = arena ? w->base_prefill : w->base;
        /* THE BLOCK SIZE FOLLOWS THE ARENA, not the mode.  The prefill's
         * CLDEMOTE walk needs a block small enough to still be resident when
         * its demote pass runs (<= 256 KiB, bw_host.c:318); a block_cycle
         * pressure walk needs one as big as the L2 allows.  One shared field
         * gave the prefill whatever the pressure asked for -- and Arm E pairs
         * `--prefill llc` with `--pressure-mode block_cycle`, so the prefill
         * would have demoted in 1 MiB blocks and quite possibly placed
         * nothing at all. */
        uint64_t blk = arena ? w->pf_block_bytes : w->block_bytes;
        uint64_t lines = 0;
        if (!base) {          /* arena not allocated: idle until the park */
            while (w->ctl->go && !w->ctl->quit) _mm_pause();
            continue;
        }

        /* Every mode re-checks go/quit at least once per block or once per
         * 1 KiB stride.  A mode that ran a whole W to completion would hold
         * the ladder at park time for as long as its slowest lap. */
        switch (mode) {
        default:
        case SFL_WALK_READ:
            /* THE LEGACY STREAM, BYTE FOR BYTE.  Every historical rung of
             * this experiment was measured with this loop; changing its
             * unrolling, stride or SMT phase makes old and new runs
             * incomparable for a reason that has nothing to do with the
             * victim. */
            for (uint64_t off = (uint64_t)w->smt * SFL_LINE;
                 off + SFL_WALK_STRIDE <= W;
                 off += SFL_WALK_STRIDE) {
                if (!w->ctl->go || w->ctl->quit) break;
                const volatile uint64_t *p =
                    (const volatile uint64_t *)(base + off);
                acc += p[0 * 16];
                acc += p[1 * 16];
                acc += p[2 * 16];
                acc += p[3 * 16];
                acc += p[4 * 16];
                acc += p[5 * 16];
                acc += p[6 * 16];
                acc += p[7 * 16];
                lines += 8;
            }
            break;

        case SFL_WALK_NTA:
            /* PREFETCHNTA the whole 1 KiB stride, then read it.  The hint is
             * issued a stride ahead of the loads rather than one instruction
             * ahead, so the fill has a chance to land before the demand read
             * that would otherwise miss and fill normally -- a prefetch
             * immediately followed by a load of the same line buys nothing.
             *
             * UNVERIFIED ON THIS PART.  The bet is that an NTA fill lands in
             * L1 and its victim is not inserted into the LLC, which would
             * make this an ED-pure stream.  The repo has no precedent for NTA
             * loads on SPR; Phase Q qualifies it or discards it. */
            for (uint64_t off = (uint64_t)w->smt * SFL_LINE;
                 off + SFL_WALK_STRIDE <= W;
                 off += SFL_WALK_STRIDE) {
                if (!w->ctl->go || w->ctl->quit) break;
                const char *q = base + off;
                for (int k = 0; k < 8; k++)
                    _mm_prefetch(q + k * 128, _MM_HINT_NTA);
                const volatile uint64_t *p = (const volatile uint64_t *)q;
                acc += p[0 * 16];
                acc += p[1 * 16];
                acc += p[2 * 16];
                acc += p[3 * 16];
                acc += p[4 * 16];
                acc += p[5 * 16];
                acc += p[6 * 16];
                acc += p[7 * 16];
                lines += 8;
            }
            break;

        case SFL_WALK_DEMOTE: {
            /* Blocked load -> CLDEMOTE, the same recipe holder_do() uses for
             * the host_llc victim, run over the pressure footprint instead of
             * the victim window.
             *
             * THE BLOCKING IS LOAD-BEARING (bw_host.c:318, measured
             * 2026-08-08): this L3 is non-inclusive, so a clean private-cache
             * victim is dropped rather than filled into L3, and CLDEMOTE on a
             * line the core no longer holds is a documented NOP.  A
             * whole-window load pass followed by a whole-window demote pass
             * places NOTHING.  Inline asm rather than _cldemote(): the
             * project CFLAGS carry no -mcldemote.
             *
             * THE SMT PHASE IS ON THE ADDRESS, not on the loop start.  With
             * `off = boff + smt*64` and the same `off + STRIDE <= end` bound,
             * sibling 1 runs one stride FEWER per block, so the tail 1 KiB of
             * every block would be covered by sibling 0 only -- 64 blocks of
             * a 4 MiB W is ~0.8% of the footprint half-walked.  The legacy
             * READ loop has the same asymmetry but only ONE tail for the
             * whole buffer, and it is frozen for comparability. */
            uint64_t nb = sfl_walk_nblocks(W, blk);
            for (uint64_t b = 0; b < nb; b++) {
                uint64_t boff, blen, end;
                if (!w->ctl->go || w->ctl->quit) break;
                if (sfl_walk_block_range(W, blk, b, &boff, &blen))
                    break;
                end = boff + blen;
                for (uint64_t off = boff; off + SFL_WALK_STRIDE <= end;
                     off += SFL_WALK_STRIDE) {
                    const volatile uint64_t *p = (const volatile uint64_t *)
                        (base + off + (uint64_t)w->smt * SFL_LINE);
                    acc += p[0 * 16];
                    acc += p[1 * 16];
                    acc += p[2 * 16];
                    acc += p[3 * 16];
                    acc += p[4 * 16];
                    acc += p[5 * 16];
                    acc += p[6 * 16];
                    acc += p[7 * 16];
                    lines += 8;
                }
                /* The loads must have retired before the demotes. */
                _mm_mfence();
                for (uint64_t off = boff; off + SFL_WALK_STRIDE <= end;
                     off += SFL_WALK_STRIDE) {
                    const char *q = base + off + (uint64_t)w->smt * SFL_LINE;
                    for (int k = 0; k < 8; k++)
                        __asm__ __volatile__("cldemote (%0)"
                                             :: "r"(q + k * 128) : "memory");
                }
                _mm_mfence();
            }
            break;
        }

        case SFL_WALK_BLOCK_CYCLE: {
            /* Cycle a block that fits in L2, then advance.  Same number of
             * LLC installs per line per lap as READ, but the lap rate is
             * throttled by the in-block L2 hits, so the LLC-install RATE
             * falls at the same W.  ED-HEAVY, not ED-pure. */
            uint64_t nb = sfl_walk_nblocks(W, blk);
            for (uint64_t b = 0; b < nb; b++) {
                uint64_t boff, blen, end;
                if (!w->ctl->go || w->ctl->quit) break;
                if (sfl_walk_block_range(W, blk, b, &boff, &blen))
                    break;
                end = boff + blen;
                for (uint32_t c = 0; c < w->cycles; c++) {
                    if (!w->ctl->go || w->ctl->quit) break;
                    for (uint64_t off = boff; off + SFL_WALK_STRIDE <= end;
                         off += SFL_WALK_STRIDE) {
                        const volatile uint64_t *p = (const volatile uint64_t *)
                            (base + off + (uint64_t)w->smt * SFL_LINE);
                        acc += p[0 * 16];
                        acc += p[1 * 16];
                        acc += p[2 * 16];
                        acc += p[3 * 16];
                        acc += p[4 * 16];
                        acc += p[5 * 16];
                        acc += p[6 * 16];
                        acc += p[7 * 16];
                        lines += 8;
                    }
                }
            }
            break;
        }
        }
        w->lines += lines;
    }
out:
    w->busy = 0;      /* never leave it latched: host_park spins on it */
    if (w->no_prefetch && w->smt == 0)
        plat_cpu_prefetch_restore(w->cpu, w->pf_saved);
    g_sink ^= acc;
    return NULL;
}

/* Both SMT siblings of a physical core share one ctl and one per-core slice
 * of each arena; they cover complementary 64 B line phases of it (see the
 * READ loop's smt term).  @pf_base NULL means "no prefill buffer", which is
 * what --prefill none leaves behind. */
static int host_spawn(host_worker_t *w, host_ctl_t *ctls, cpu_pair_t *pairs,
                      int npairs, const char *base, uint64_t per_core,
                      const char *pf_base, uint64_t pf_per_core,
                      uint64_t block_bytes, uint64_t pf_block_bytes,
                      uint32_t cycles, int no_prefetch)
{
    int n = 0;
    for (int p = 0; p < npairs; p++) {
        for (int s = 0; s < 2; s++) {
            memset(&w[n], 0, sizeof(w[n]));
            w[n].ctl = &ctls[p];
            w[n].base = base + (uint64_t)p * per_core;
            w[n].base_prefill = pf_base
                ? pf_base + (uint64_t)p * pf_per_core : NULL;
            w[n].block_bytes = block_bytes;
            w[n].pf_block_bytes = pf_block_bytes;
            w[n].cycles = cycles;
            w[n].cpu = pairs[p].cpu[s];
            w[n].smt = s;
            w[n].no_prefetch = no_prefetch;
            n++;
        }
    }
    for (int i = 0; i < n; i++) {
        if (pthread_create(&w[i].thr, NULL, host_worker_fn, &w[i]) != 0)
            return -1;
    }
    for (int i = 0; i < n; i++)
        while (!w[i].ready) _mm_pause();
    return n;
}

static void host_quit(host_ctl_t *ctls, int npairs, host_worker_t *workers,
                      int nworkers)
{
    for (int i = 0; i < npairs; i++) {
        ctls[i].quit = 1;
        ctls[i].go = 1;
    }
    for (int i = 0; i < nworkers; i++)
        pthread_join(workers[i].thr, NULL);
}

static uint64_t host_lines_snapshot(host_worker_t *workers, int nworkers)
{
    uint64_t n = 0;
    for (int i = 0; i < nworkers; i++) n += workers[i].lines;
    return n;
}

/* ---- host-victim holder (victim-arm host, added 2026-08-18) --------------
 *
 * The A/B twin of the device seed: ONE core seeds the same victim window
 * private-clean-E and later re-reads it per line under the same timing frame
 * the a1 capacity probe uses (host_load_cacheable, lfence/rdtscp bracket).
 * The holder busy-waits between commands — a holder that sleeps is demoted
 * into C1E/C6 and sheds its clean lines, which would fake a 100% drop
 * (re_local_sf_capacity.c learned this the hard way).
 *
 * Its SMT pair is excluded from the pressure set in BOTH arms, so the
 * pressure topology is identical and the only difference between arms is
 * where the victim lines live.
 */
enum { HCMD_SEED_LOAD = 1, HCMD_SEED_STORE, HCMD_SEED_DEMOTE, HCMD_PROBE,
       HCMD_PROBE_ALT, HCMD_WARM_ALT, HCMD_QUIT };

typedef struct {
    /* REQUEST/ACK GENERATION HANDSHAKE, not a command flag.
     *
     * The flag version this replaces (cmd set to IDLE by the driver after the
     * worker set done) loses a wakeup whenever two commands are issued back to
     * back: the worker can still be spinning on "cmd == my_cmd" when the driver
     * has already written the next command, so it never observes the IDLE that
     * would release it, and both sides hang.  Measured deadlock 2026-08-18, on
     * the very first back-to-back pair (host_s2 seeds the holder and then the
     * co-holder with nothing in between).  A monotonic request number the
     * worker echoes into ack has no such window. */
    volatile uint32_t req;
    volatile uint32_t ack;
    int         op;              /* HCMD_*; stable while req != ack          */
    uint32_t   *dst;             /* per-line ns by line index; may be NULL   */
    const victim_line_t *vlines;
    const uint32_t *order;
    uint64_t    nlines;
    /* HCMD_PROBE_ALT reads THESE instead: the prefill-survival slice, which
     * is a different buffer and a different length from the victim window.
     * Set them with holder_exec_alt(), never by hand -- they must be stable
     * before req is bumped. */
    const victim_line_t *alt_lines;
    const uint32_t *alt_order;
    uint64_t    alt_nlines;
    uint64_t    demote_block;    /* CLDEMOTE pipeline block, bytes           */
    int         cpu;
    int         no_prefetch;
    long long   pf_saved;
    volatile int ready;
    pthread_t   thr;
    uint64_t    ramp_floor_ticks;
} holder_t;

static void holder_do(holder_t *ho, int op)
{
    host_op_result_t r;
    /* HCMD_PROBE_ALT swaps the target list; every other op reads the victim
     * window.  The demote seed below is victim-only by construction. */
    int alt = (op == HCMD_PROBE_ALT || op == HCMD_WARM_ALT);
    const victim_line_t *L = alt ? ho->alt_lines : ho->vlines;
    const uint32_t      *O = alt ? ho->alt_order : ho->order;
    uint64_t             N = alt ? ho->alt_nlines : ho->nlines;
    if (alt && (!L || !O || !N)) return;

    /* WARM THE OUTPUT ARRAY BEFORE TIMING ANYTHING.
     *
     * MEASURED 2026-08-18: without this, the first ~1500 visits of every timed
     * pass carry a 16 % inflated latency, which shows up as a flat ~6.3 % "DRAM
     * band" floor even at ZERO pressure — and it is the SAME 256 lines every
     * time, in every rep, in separate processes.  The cause is this array, not
     * the victim: dst is 4096 x 4 B = 16 KiB of cold lines, and the store that
     * records each sample misses and stalls the load that follows it.  Steady
     * state (visits past ~1536) reads a 0.00-0.12 % floor instead.
     *
     * Pre-touching it costs 16 KiB of L1 fill once per pass and removes the
     * artifact.  Runs before this date carry it; the floor is measurable and
     * subtractable (analyze_sf_ed_td.py --skip-visits), but it is not erosion
     * and must not be read as such. */
    if (ho->dst)
        for (uint64_t i = 0; i < N; i++) ho->dst[i] = 0;

    if (op == HCMD_WARM_ALT) {
        /* PULL THE BOOKKEEPING ARRAYS INTO THIS CORE, AND NOTHING ELSE.
         *
         * The census opens the CHA shutter around one witness pass, and the
         * arrays that pass walks -- the line list, the visit order, the
         * output -- are themselves cold memory: ~1536 lines against a
         * 4096-line denominator, i.e. up to ~0.37 extra LLC_LOOKUPs per
         * victim line, measured against a criterion whose other-side bar is
         * 0.10.  Warming them OUTSIDE the shutter removes a common-mode
         * offset that is bigger than the thing being measured.
         *
         * It must not dereference the sampled lines: reading one is exactly
         * the destructive act the sample is spending itself on.  Only the
         * pointer VALUE is touched. */
        uint64_t sink = 0;
        for (uint64_t i = 0; i < N; i++) sink += (uint64_t)(uintptr_t)L[O[i]].va;
        g_sink ^= sink;
        _mm_mfence();
        return;
    }

    if (op == HCMD_SEED_DEMOTE) {
        /* Blocked load -> CLDEMOTE, one block at a time.
         *
         * THE BLOCKING IS LOAD-BEARING, MEASURED 2026-08-08 (bw_host.c:318):
         * a whole-window load pass followed by a whole-window demote pass
         * places NOTHING.  This L3 is non-inclusive, so a clean private-cache
         * victim is DROPPED rather than filled into L3, and CLDEMOTE on a line
         * the core no longer holds is a documented NOP.  The block must be
         * small enough that every line of it is still resident when its demote
         * pass runs.  bw_host measured 4/16/32/64/256 KiB all equivalent.
         *
         * CLDEMOTE keeps the coherence state and does not write back, so the
         * victim ends as a clean E line in the LLC with NO private owner —
         * residence changed, sharer count unchanged.  Inline asm rather than
         * _cldemote() because the project CFLAGS carry no -mcldemote; the
         * mnemonic goes straight to GAS. */
        uint64_t blk = ho->demote_block / SFL_LINE;
        if (blk == 0) blk = 1;
        for (uint64_t b = 0; b < ho->nlines; b += blk) {
            uint64_t e = b + blk;
            if (e > ho->nlines) e = ho->nlines;
            for (uint64_t k = b; k < e; k++) {
                uint32_t idx = ho->order[k];
                host_load_cacheable((volatile uint64_t *)ho->vlines[idx].va, &r);
                if (ho->dst)
                    ho->dst[idx] = (uint32_t)host_tsc_to_ns(r.latency_ticks);
            }
            /* The loads must have retired before the demotes: CLDEMOTE only
             * moves a line the core actually holds. */
            _mm_mfence();
            for (uint64_t k = b; k < e; k++)
                __asm__ __volatile__("cldemote (%0)"
                                     :: "r"(ho->vlines[ho->order[k]].va)
                                     : "memory");
            _mm_mfence();
        }
        return;
    }

    /* A SEED may be a store (leaves the line M); a PROBE is always a load, so
     * an M line still reads as a private-cache hit. */
    int store = (op == HCMD_SEED_STORE);
    for (uint64_t k = 0; k < N; k++) {
        uint32_t idx = O[k];
        volatile uint64_t *v = (volatile uint64_t *)L[idx].va;
        if (store) host_store_cacheable(v, (uint64_t)idx + 1, &r);
        else       host_load_cacheable(v, &r);
        if (ho->dst)
            ho->dst[idx] = (uint32_t)host_tsc_to_ns(r.latency_ticks);
    }
    _mm_mfence();
}

static void *holder_fn(void *argp)
{
    holder_t *ho = argp;
    ho->ramp_floor_ticks = plat_cpu_pin_and_ramp(ho->cpu);
    ho->pf_saved = -1;
    if (ho->no_prefetch) ho->pf_saved = plat_cpu_prefetch_disable(ho->cpu);
    ho->ready = 1;

    uint32_t served = 0;
    for (;;) {
        uint32_t r = __atomic_load_n(&ho->req, __ATOMIC_ACQUIRE);
        if (r == served) { _mm_pause(); continue; }
        int op = ho->op;
        if (op != HCMD_QUIT) holder_do(ho, op);
        served = r;
        __atomic_store_n(&ho->ack, served, __ATOMIC_RELEASE);
        if (op == HCMD_QUIT) break;
    }
    if (ho->no_prefetch) plat_cpu_prefetch_restore(ho->cpu, ho->pf_saved);
    return NULL;
}

/* Run one holder command to completion. @dst receives per-line ns (by line
 * index, not visit order) or NULL to discard. */
static void holder_exec(holder_t *ho, int op, uint32_t *dst)
{
    if (!ho->ready) return;
    ho->dst = dst;
    ho->op  = op;
    uint32_t want = ho->req + 1;
    __atomic_store_n(&ho->req, want, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ho->ack, __ATOMIC_ACQUIRE) != want) _mm_pause();
}

/* Time one pass over @lines (a slice that is NOT the victim window) on the
 * holder's core.  Used for the prefill-survival sample, which must be read by
 * a core that holds none of it -- pass the WITNESS holder, not the one that
 * built the victim. */
static void holder_exec_alt(holder_t *ho, const victim_line_t *lines,
                            const uint32_t *order, uint64_t n, uint32_t *dst)
{
    if (!ho->ready) return;
    ho->alt_lines = lines;
    ho->alt_order = order;
    ho->alt_nlines = n;
    holder_exec(ho, HCMD_PROBE_ALT, dst);
}

/* Same target, but only the bookkeeping arrays are touched.  Call it OUTSIDE
 * any counter window that the following holder_exec_alt() will sit inside. */
static void holder_warm_alt(holder_t *ho, const victim_line_t *lines,
                            const uint32_t *order, uint64_t n, uint32_t *dst)
{
    if (!ho->ready) return;
    ho->alt_lines = lines;
    ho->alt_order = order;
    ho->alt_nlines = n;
    holder_exec(ho, HCMD_WARM_ALT, dst);
}

static void holder_quit(holder_t *ho)
{
    if (!ho->ready) return;
    holder_exec(ho, HCMD_QUIT, NULL);
    pthread_join(ho->thr, NULL);
    ho->ready = 0;
}

static int collect_victim_lines(const bw_buf_t *buf, uint64_t window_bytes,
                                victim_line_t **out, uint64_t *out_n)
{
    uint64_t need = window_bytes / SFL_LINE;
    victim_line_t *v = calloc((size_t)need, sizeof(*v));
    uint64_t n = 0;
    if (!v) return -1;
    for (int c = 0; c < buf->nchunks && n < need; c++) {
        uint64_t lines = buf->chunks[c].bytes / SFL_LINE;
        for (uint64_t i = 0; i < lines && n < need; i++) {
            v[n].pa = buf->chunks[c].phys + i * SFL_LINE;
            v[n].va = (char *)buf->chunks[c].virt + i * SFL_LINE;
            n++;
        }
    }
    if (n != need) { free(v); return -1; }
    *out = v;
    *out_n = n;
    return 0;
}

/* Sample @n lines spread evenly over the ACTIVE footprint of a worker-pool
 * buffer: for each of @npairs cores, the first @w bytes of its @per_core
 * slice.  Returns how many it wrote (0 if the footprint is empty).
 *
 * Spread, not contiguous.  A run of 4096 adjacent lines is 256 KiB -- less
 * than one core's slice -- so it would report ONE core's private cache
 * rather than the state of the structure the whole pool built.  It also
 * skips the inactive tail of each slice (per_core is the allocation, w is
 * what this rung actually walks), which would otherwise dilute the sample
 * with lines nobody ever touched.
 *
 * @start is a CELL COUNTER, not a line offset: every read of a sample is
 * destructive (it pulls the line into the reader's cache), so each cell must
 * take a fresh one.  `step` disjoint samples are available before they
 * repeat, which for a MB/CHA-scale footprint is a couple of hundred cells. */
static uint32_t active_slice(const bw_chunk_t *ch, uint64_t per_core,
                             uint64_t w, int npairs, uint64_t start,
                             victim_line_t *out, uint32_t n)
{
    uint64_t per = w / SFL_LINE;                 /* active lines per core */
    if (!per || npairs <= 0 || !n) return 0;
    uint64_t total = per * (uint64_t)npairs;
    uint64_t step = total / n;
    if (!step) step = 1;
    /* ROTATE WITHIN THE LATTICE, not by whole samples.  The sampled set is an
     * arithmetic progression of stride `step`; advancing @start by a multiple
     * of `step` lands on the SAME lattice and re-reads the same lines.  With
     * total = 2^k * n that is exactly what happens, and a re-read line is
     * still in the witness's own cache, so it scores "alive" no matter what
     * the pressure did.  Taking the phase modulo `step` gives `step` disjoint
     * samples before anything repeats. */
    uint64_t phase = step > 1 ? start % step : 0;
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t idx = (phase + (uint64_t)i * step) % total;
        uint64_t off = (idx / per) * per_core + (idx % per) * SFL_LINE;
        if (off + SFL_LINE > ch->bytes) continue;
        out[k].pa = ch->phys + off;
        out[k].va = (char *)ch->virt + off;
        k++;
    }
    return k;
}

static void shuffle_u32(uint32_t *a, uint32_t n, uint64_t seed)
{
    uint64_t x = seed ? seed : 0x9e3779b97f4a7c15ULL;
    for (uint32_t i = n - 1; i > 0; i--) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        uint64_t r = x * 2685821657736338717ULL;
        uint32_t j = (uint32_t)(r % (uint64_t)(i + 1));
        uint32_t t = a[i];
        a[i] = a[j];
        a[j] = t;
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

typedef struct {
    double mean;
    uint32_t median;
    uint32_t p25;
    uint32_t p75;
    uint32_t p95;
} cycle_stats_t;

static cycle_stats_t cycle_stats(const uint32_t *v, uint64_t n)
{
    cycle_stats_t s = {0};
    if (!v || !n) return s;
    uint64_t sum = 0;
    uint32_t *tmp = malloc((size_t)n * sizeof(*tmp));
    if (!tmp) return s;
    for (uint64_t i = 0; i < n; i++) {
        tmp[i] = v[i];
        sum += v[i];
    }
    qsort(tmp, (size_t)n, sizeof(*tmp), cmp_u32);
    s.mean = (double)sum / (double)n;
    s.median = tmp[n / 2];
    s.p25 = tmp[((n - 1) * 25) / 100];
    s.p75 = tmp[((n - 1) * 75) / 100];
    s.p95 = tmp[((n - 1) * 95) / 100];
    free(tmp);
    return s;
}

/* ---- Residence bands (added 2026-08-18) ---------------------------------
 *
 * The legacy hit test ("faster than 1.5x the probe2 median") separates "still
 * in the holder's private cache" from everything else.  That is the right cut
 * for host_e / host_m, where §6.6 measured ZERO surviving lines in the LLC
 * band — for those variants "left the private cache" and "went to DRAM" are
 * the same event.  It is the WRONG cut for host_llc, whose victim is
 * LLC-resident by construction: every surviving line reads at LLC latency and
 * would be scored as dropped.
 *
 * So classify each probed line into three residence bands instead, against
 * cuts measured on this rig in this run (band_cal()).  drop_resident — the
 * fraction that fell out of the on-chip hierarchy entirely — is then the one
 * metric that means the same thing for every host variant. */
static void band_split(const uint32_t *v, uint64_t n, uint32_t t_pl,
                       uint32_t t_ld, double *fp, double *fl, double *fd)
{
    uint64_t p = 0, l = 0, d = 0;
    *fp = *fl = *fd = -1.0;
    if (!v || !n || !t_pl || !t_ld || t_pl >= t_ld) return;
    for (uint64_t i = 0; i < n; i++) {
        if (v[i] <= t_pl)      p++;
        else if (v[i] <= t_ld) l++;
        else                   d++;
    }
    *fp = (double)p / (double)n;
    *fl = (double)l / (double)n;
    *fd = (double)d / (double)n;
}

static clst_mon_counts_t counts_delta(clst_mon_counts_t a, clst_mon_counts_t b)
{
    clst_mon_counts_t d;
    d.total_frames   = b.total_frames   - a.total_frames;
    d.host_events    = b.host_events    - a.host_events;
    d.host_s_to_i    = b.host_s_to_i    - a.host_s_to_i;
    d.host_valid_to_i= b.host_valid_to_i- a.host_valid_to_i;
    d.host_valid_any = b.host_valid_any - a.host_valid_any;
    d.dev_events     = b.dev_events     - a.dev_events;
    d.dev_i_to_s     = b.dev_i_to_s     - a.dev_i_to_s;
    d.dev_valid_to_i = b.dev_valid_to_i - a.dev_valid_to_i;
    d.imprecise_ip   = b.imprecise_ip   - a.imprecise_ip;
    return d;
}

static int seed_window(tgen_handle_t *h, const victim_line_t *lines,
                       const uint32_t *order, uint64_t nlines, uint8_t hint4)
{
    for (uint64_t k = 0; k < nlines; k++) {
        uint32_t idx = order[k];
        tgen_status_t st = TGEN_STATUS_INVALID;
        if (tgen_run_read(h, lines[idx].pa, 1, SFL_LINE, hint4,
                          0, &st) != 0 ||
            st != TGEN_STATUS_SUCCESS) {
            fprintf(stderr, "[seed] line %" PRIu64 " pa=%#" PRIx64
                    " failed: %s\n", k, lines[idx].pa, tgen_status_str(st));
            return -1;
        }
    }
    return 0;
}

static int probe_pass(tgen_handle_t *h, const victim_line_t *lines,
                      const uint32_t *order, uint64_t n, uint32_t *cycles,
                      uint8_t hint4)
{
    for (uint64_t k = 0; k < n; k++) {
        uint32_t idx = order[k];
        tgen_status_t st = TGEN_STATUS_INVALID;
        uint32_t cyc = 0;
        if (tgen_run_read_timed(h, lines[idx].pa, hint4, 0,
                                &st, &cyc) != 0 ||
            st != TGEN_STATUS_SUCCESS) {
            fprintf(stderr, "[probe] line %" PRIu64 " pa=%#" PRIx64
                    " failed: %s\n", k, lines[idx].pa, tgen_status_str(st));
            return -1;
        }
        cycles[idx] = cyc;
    }
    return 0;
}

static void clflush_control(const victim_line_t *lines, int n, int flush_cpu)
{
    if (flush_cpu >= 0)
        (void)plat_cpu_pin(flush_cpu);
    _mm_mfence();
    for (int i = 0; i < n; i++)
        _mm_clflush(lines[i].va);
    _mm_mfence();
}

/* ---- Cold state at the start of every cell ------------------------------
 *
 * The device arm gets it from bw_setup_state(h, dbuf, "cold", ...), which is
 * two halves: one D2H Flush-Host ext-op that purges the DCOH host cache, then
 * a CLFLUSH of every line so the window starts Invalid everywhere
 * (bw_host.c's file comment, "cold").
 *
 * Under --no-device there is no DCOH to purge, so the second half is the
 * whole job -- and it must still happen, because the previous cell left the
 * victim window in some host cache and a seed that starts from a warm line
 * measures nothing.  clflush_control() already pins and fences; the count is
 * an int there, so the window (4096 lines at the 256 KiB default) is checked
 * against that rather than silently truncated by the cast. */
static void host_cold_purge(const victim_line_t *lines, uint64_t n, int cpu)
{
    if (n > (uint64_t)INT_MAX) n = (uint64_t)INT_MAX;   /* never reached */
    clflush_control(lines, (int)n, cpu);
    _mm_mfence();
}

static int cold_purge(const cfg_t *cfg, tgen_handle_t *h, const bw_buf_t *dbuf,
                      const victim_line_t *vlines, uint64_t nlines,
                      uint8_t hint4)
{
    if (!cfg->no_device)
        return bw_setup_state(h, dbuf, "cold", hint4, cfg->victim_window,
                              0, NULL);
    host_cold_purge(vlines, nlines, cfg->flush_cpu);
    return 0;
}

static int pa_disjoint(const bw_buf_t *a, const bw_buf_t *b)
{
    for (int i = 0; i < a->nchunks; i++) {
        uint64_t alo = a->chunks[i].phys, ahi = alo + a->chunks[i].bytes;
        for (int j = 0; j < b->nchunks; j++) {
            uint64_t blo = b->chunks[j].phys, bhi = blo + b->chunks[j].bytes;
            if (alo < bhi && blo < ahi) return 0;
        }
    }
    return 1;
}

/* Build the victim in whatever structure @var names. ONE implementation, used
 * by the ladder, the band calibration and the residence census alike — if the
 * census seeded differently from the ladder it would certify a construction
 * the ladder never runs. Returns NULL on success, else a reject reason.
 * @pseed (may be NULL) receives the per-line seed latency: the cell starts from
 * a CLFLUSHed window, so on the host arm that is a free all-miss DRAM
 * reference. */
static const char *seed_victims(tgen_handle_t *h, const victim_line_t *vlines,
                                const uint32_t *order, uint64_t nlines,
                                const variant_t *var, holder_t *holder,
                                holder_t *coholder, uint32_t *pseed)
{
    if (!var->is_host) {
        if (seed_window(h, vlines, order, nlines, var->hint4) != 0)
            return "seed_failed";
        return NULL;
    }
    if (!holder || !holder->ready) return "no_holder";

    switch (var->seed_kind) {
    case SEED_STORE:
        holder_exec(holder, HCMD_SEED_STORE, pseed);
        return NULL;
    case SEED_DEMOTE:
        holder_exec(holder, HCMD_SEED_DEMOTE, pseed);
        return NULL;
    case SEED_TWO_CORE:
        /* Two readers on two DIFFERENT PHYSICAL CORES. SMT siblings share an
         * L2, so a sibling pair would leave the line in ONE private cache and
         * never reach S — see project_two_core_host_s_default. */
        if (!coholder || !coholder->ready) return "no_co_holder";
        holder_exec(holder, HCMD_SEED_LOAD, pseed);
        holder_exec(coholder, HCMD_SEED_LOAD, NULL);
        return NULL;
    default:
        holder_exec(holder, HCMD_SEED_LOAD, pseed);
        return NULL;
    }
}

static FILE *phase_log(exp_ctx_t *ctx, int enable, const char *phase,
                       int rep, int order_index, uint64_t W)
{
    if (!enable) return NULL;
    char name[160];
    snprintf(name, sizeof(name), "rep%d.%03d.W%" PRIu64 ".%s.clst",
             rep, order_index, W, phase);
    return plat_report_raw(ctx->rep, name);
}

static int run_cell(exp_ctx_t *ctx, cfg_t *cfg, tgen_handle_t *h,
                    const bw_buf_t *dbuf, const victim_line_t *vlines,
                    uint64_t nlines, const uint32_t *order,
                    host_ctl_t *ctls, int npairs, host_worker_t *workers,
                    int nworkers, bw_h2d_t *h2d, const char *run_id,
                    int rep, int order_index, uint64_t W,
                    const variant_t *var, holder_t *holder, holder_t *coholder,
                    holder_t *witness, const bw_chunk_t *pf_range,
                    plat_cha_t *cha)
{
    int valid = 1;
    int is_host = var->is_host;
    const char *arm = is_host ? "host" : "device";
    char reject[256] = "";

    /* Both arms start from the same cold state: DCOH host cache purged AND
     * the window CLFLUSHed out of every host cache. */
    if (cold_purge(cfg, h, dbuf, vlines, nlines, var->hint4) != 0) {
        snprintf(reject, sizeof(reject), "cold_setup_failed");
        valid = 0;
    }

    clst_mon_cfg_t mcfg = {
        .bdf = cfg->bdf,
        .filter_addr = nlines ? vlines[0].pa : 0,
        .filter_size = cfg->victim_window,
        .filter_noise = 1,
        /* cfg->clst_log && !no_device: phase_log() CREATES the raw file, so
         * asking for one with no monitor to fill it leaves an empty file per
         * cell -- hundreds of them over a ladder. */
        .beat_log = phase_log(ctx, cfg->clst_log && !cfg->no_device, "seed",
                              rep, order_index, W),
        .trace = cfg->trace,
    };
    /* --no-device runs with no CLST monitor at all: the monitor is a window
     * into the DEVICE's coherence port, and a host-only cell has no device
     * side to watch.  Everything downstream keys off `mon == NULL`, so the
     * CLST columns come out as zeros -- which is what they already mean on
     * the host arm today, where the filter covers a window the device never
     * touches.  The settle sleeps stay: they are what lets the victim state
     * settle between phases, and dropping them on one arm only would make the
     * two arms' timing incomparable. */
    clst_mon_t *mon = (valid && !cfg->no_device) ? clst_mon_start(&mcfg) : NULL;
    if (valid && !cfg->no_device && !mon) {
        snprintf(reject, sizeof(reject), "clst_start_failed");
        valid = 0;
    }
    if (valid) usleep((useconds_t)cfg->settle_us);

    clst_mon_counts_t c0 = {0}, c_seed = {0}, c_prefill = {0}, c_exp = {0};
    clst_mon_counts_t c_probe1 = {0}, c_probe2 = {0};
    clst_mon_counts_t c_control_seed = {0}, c_control = {0};
    if (valid && mon) clst_mon_counts(mon, &c0);

    uint32_t *pseed = calloc((size_t)nlines, sizeof(*pseed));
    if (valid) {
        const char *why = seed_victims(h, vlines, order, nlines, var, holder,
                                       coholder, pseed);
        if (why) { snprintf(reject, sizeof(reject), "%s", why); valid = 0; }
    }
    if (valid) {
        usleep((useconds_t)cfg->settle_us);
        if (mon) {
            clst_mon_counts(mon, &c_seed);
            clst_mon_set_beat_log(mon, phase_log(ctx, cfg->clst_log, "exposure",
                                                 rep, order_index, W));
        }
    }

    /* ---- Prefill phase -------------------------------------------------
     *
     * AFTER the victim seed, BEFORE the exposure, and OUTSIDE the CHA
     * shutter (which opens below).  Inside the shutter its own evictions
     * would land in cha_exp_*, which is the column Arm T reads as its main
     * verdict.
     *
     * After the seed rather than before it because the prefill must be the
     * LAST thing to touch the hierarchy before the exposure.  Seeding second
     * would let each variant's own seed (a load pass for host_e, a blocked
     * demote for host_llc) evict a different amount of the prefill, making
     * the prefill level variant-dependent -- and the whole comparison rests
     * on every variant seeing byte-identical conditions apart from the
     * victim.  Whatever the prefill itself costs the victim is measured by
     * this f level's own W = 0 rung, which is why every prefill ladder
     * carries one (spec Section 7-3). */
    if (cfg->prefill_mode != SFL_PREFILL_NONE && valid) {
        host_phase(ctls, npairs, 1 /* prefill arena */,
                   cfg->prefill_mode == SFL_PREFILL_LLC ? SFL_WALK_DEMOTE
                                                        : SFL_WALK_READ,
                   cfg->prefill_bytes);
        host_go(ctls, npairs);
        sleepf(cfg->prefill_s);
        host_park(ctls, npairs, workers, nworkers);
        /* CLOSE THE CLST WINDOW ON THE PREFILL.  Without this the prefill's
         * own pressure -- which back-invalidates a device-held victim exactly
         * as the exposure does -- is charged to exposure_clst_host_s_to_i,
         * this file's primary SF witness.  It gets its own column instead. */
        if (mon) {
            usleep((useconds_t)cfg->settle_us);
            clst_mon_counts(mon, &c_prefill);
        }
    }
    if (!mon || cfg->prefill_mode == SFL_PREFILL_NONE) c_prefill = c_seed;

    bw_h2d_res_t h2d_e0 = {0}, h2d_e1 = {0}, h2d_p0 = {0}, h2d_p1 = {0};
    int h2d_ok = h2d && bw_h2d_read(h2d, &h2d_e0) == 0;
    static plat_cha_snap_t cha_a, cha_b;      /* 12 KiB each — not stack */
    static plat_cha_delta_t cha_d;
    static int cha_list[PLAT_CHA_MAX];
    int cha_list_n = cha ? plat_cha_active_list(cha, cfg->host_socket,
                                                cha_list, PLAT_CHA_MAX) : 0;
    int cha_ok = 0;
    uint64_t host0 = host_lines_snapshot(workers, nworkers);
    double t0 = now_s();
    if (valid) {
        if (cha) { plat_cha_snap(cha, &cha_a); plat_cha_shutter(cha, 0); }
        /* W == 0 is the ZERO-PRESSURE baseline rung: the exposure window still
         * runs for its full duration, but the workers never leave the park, so
         * whatever the victim loses here it lost to the ambient machine.  A
         * host_llc victim needs this: a clean LLC line has no owner defending
         * it and erodes on its own. */
        if (W > 0) {
            host_phase(ctls, npairs, 0 /* pressure arena */,
                       cfg->pressure_mode, W);
            host_go(ctls, npairs);
        }
        sleepf(cfg->exposure_s);
        if (W > 0) host_park(ctls, npairs, workers, nworkers);
        if (cha) {
            plat_cha_shutter(cha, 1);
            plat_cha_snap(cha, &cha_b);
            plat_cha_delta(&cha_a, &cha_b, &cha_d);
            cha_ok = 1;
        }
    }
    double t1 = now_s();
    uint64_t host1 = host_lines_snapshot(workers, nworkers);
    if (h2d_ok) bw_h2d_read(h2d, &h2d_e1);

    if (valid) {
        usleep((useconds_t)cfg->settle_us);
        if (mon) {
            clst_mon_counts(mon, &c_exp);
            clst_mon_set_beat_log(mon, phase_log(ctx, cfg->clst_log, "probe",
                                                 rep, order_index, W));
        }
    }

    uint32_t *p1 = calloc((size_t)nlines, sizeof(*p1));
    uint32_t *p2 = calloc((size_t)nlines, sizeof(*p2));
    if (!p1 || !p2) {
        snprintf(reject, sizeof(reject), "alloc_probe_cycles_failed");
        valid = 0;
    }

    if (valid && h2d) bw_h2d_read(h2d, &h2d_p0);
    if (valid) {
        if (is_host) holder_exec(holder, HCMD_PROBE, p1);
        else if (probe_pass(h, vlines, order, nlines, p1, var->hint4) != 0) {
            snprintf(reject, sizeof(reject), "probe1_failed");
            valid = 0;
        }
    }
    if (valid) {
        usleep((useconds_t)cfg->settle_us);
        if (mon) clst_mon_counts(mon, &c_probe1);
    }
    if (valid) {
        if (is_host) holder_exec(holder, HCMD_PROBE, p2);
        else if (probe_pass(h, vlines, order, nlines, p2, var->hint4) != 0) {
            snprintf(reject, sizeof(reject), "probe2_failed");
            valid = 0;
        }
    }
    if (valid) {
        usleep((useconds_t)cfg->settle_us);
        if (mon) clst_mon_counts(mon, &c_probe2);
        if (h2d) bw_h2d_read(h2d, &h2d_p1);
        if (mon)
            clst_mon_set_beat_log(mon, phase_log(ctx, cfg->clst_log, "control",
                                                 rep, order_index, W));
    }

    /* The CLFLUSH capture-efficiency control needs device-held lines, so it
     * only runs on the device arm. */
    int ctl = is_host ? 0 : cfg->control_lines;
    if (ctl < 0) ctl = 0;
    if ((uint64_t)ctl > nlines) ctl = (int)nlines;
    if (valid && ctl > 0) {
        tgen_status_t st = TGEN_STATUS_INVALID;
        if (tgen_ext_flush_host(h, &st) != 0 || st != TGEN_STATUS_SUCCESS) {
            snprintf(reject, sizeof(reject), "control_flush_host_failed");
            valid = 0;
        }
    }
    if (valid && ctl > 0) {
        for (int i = 0; i < ctl; i++) {
            tgen_status_t st = TGEN_STATUS_INVALID;
            if (tgen_run_read(h, vlines[i].pa, 1, SFL_LINE, var->hint4,
                              0, &st) != 0 ||
                st != TGEN_STATUS_SUCCESS) {
                snprintf(reject, sizeof(reject), "control_seed_failed");
                valid = 0;
                break;
            }
        }
    }
    if (valid && ctl > 0 && mon) {
        usleep((useconds_t)cfg->settle_us);
        clst_mon_counts(mon, &c_control_seed);
        clflush_control(vlines, ctl, cfg->flush_cpu);
        usleep((useconds_t)cfg->settle_us);
        clst_mon_counts(mon, &c_control);
    }

    if (mon) clst_mon_stop(mon);

    /* ---- Prefill survival sample ---------------------------------------
     *
     * AFTER both victim probes, never before: the read pulls the sampled
     * lines into the reader's cache, and doing that ahead of the measurement
     * would put MB-scale traffic between the exposure and the probe it is
     * supposed to be read against.
     *
     * `llc` only.  See the SFL_PREFILL_* comment: an sf_stale prefill cannot
     * be read this way (a witness read of a dead line is a fill, and the fill
     * path carries its own ~1/line SF_E baseline), and reading it would
     * refill the very entries the next cell needs to find stale.  Its
     * survival signal is cha_exp_sf_evict, already in this row. */
    double pf_p = -1.0, pf_l = -1.0, pf_d = -1.0;
    uint32_t pf_sampled = 0;
    if (valid && cfg->prefill_mode == SFL_PREFILL_LLC && pf_range && witness &&
        witness->ready && cfg->band_t_pl_ns && cfg->band_t_ld_ns) {
        uint32_t n = SFL_PREFILL_SAMPLE;
        victim_line_t *sl = calloc(n, sizeof(*sl));
        uint32_t *so = malloc((size_t)n * sizeof(*so));
        uint32_t *sv = calloc(n, sizeof(*sv));
        if (sl && so && sv &&
            (n = active_slice(pf_range, cfg->prefill_bytes, cfg->prefill_bytes,
                              npairs, (uint64_t)order_index, sl, n)) > 0) {
            for (uint32_t i = 0; i < n; i++) so[i] = i;
            /* Shuffled visit order, like the victim probe: a sequential walk
             * of 4096 adjacent lines is exactly what a streaming prefetcher
             * would rescue, and --prefetch-scope probes only silences the
             * probe cores when --no-prefetch is on. */
            shuffle_u32(so, n, 0x7066696c6cULL + (uint64_t)order_index);
            /* Arrays first: the timed pass must measure the sampled lines,
             * not this cell's own cold bookkeeping (the same artifact
             * holder_do() pre-warms dst for -- see HCMD_WARM_ALT). */
            holder_warm_alt(witness, sl, so, n, sv);
            holder_exec_alt(witness, sl, so, n, sv);
            band_split(sv, n, cfg->band_t_pl_ns, cfg->band_t_ld_ns,
                       &pf_p, &pf_l, &pf_d);
            pf_sampled = n;
        }
        free(sl); free(so); free(sv);
    }
    char pf_p_s[24] = "", pf_l_s[24] = "", pf_d_s[24] = "";
    if (pf_d >= 0.0) {
        snprintf(pf_p_s, sizeof(pf_p_s), "%.6f", pf_p);
        snprintf(pf_l_s, sizeof(pf_l_s), "%.6f", pf_l);
        snprintf(pf_d_s, sizeof(pf_d_s), "%.6f", pf_d);
    }

    clst_mon_counts_t seed = counts_delta(c0, c_seed);
    clst_mon_counts_t prefill_w = counts_delta(c_seed, c_prefill);
    clst_mon_counts_t exp = counts_delta(c_prefill, c_exp);
    clst_mon_counts_t probe1 = counts_delta(c_exp, c_probe1);
    clst_mon_counts_t probe2 = counts_delta(c_probe1, c_probe2);
    clst_mon_counts_t control = counts_delta(c_control_seed, c_control);

    cycle_stats_t s1 = cycle_stats(p1, nlines);
    cycle_stats_t s2 = cycle_stats(p2, nlines);
    uint32_t threshold = cfg->hit_threshold_cycles > 0
        ? (uint32_t)cfg->hit_threshold_cycles
        : (uint32_t)((double)s2.median * cfg->hit_ratio + 0.999);
    uint64_t hits = 0;
    if (valid && threshold > 0) {
        for (uint64_t i = 0; i < nlines; i++)
            if (p1[i] <= threshold) hits++;
    }
    double hit_rate = valid && nlines ? (double)hits / (double)nlines : 0.0;
    double refill_rate = nlines ? (double)probe1.dev_i_to_s / (double)nlines : 0.0;
    double capture_eff = ctl ? (double)control.host_s_to_i / (double)ctl : 0.0;

    /* RdShared lands the device in S (dev_i_to_s); RdOwn lands it in E, which
     * that counter does not see — use the generic device-event count there. */
    uint64_t seed_dev = (var->hint4 == TGEN_HINT_RD_SHARED)
                            ? seed.dev_i_to_s : seed.dev_events;
    uint64_t p2_dev   = (var->hint4 == TGEN_HINT_RD_SHARED)
                            ? probe2.dev_i_to_s : probe2.dev_events;
    if (valid && !is_host && seed_dev == 0)
        snprintf(reject, sizeof(reject), "warn_seed_no_dev_install");
    if (valid && !is_host && p2_dev > nlines / 16)
        snprintf(reject, sizeof(reject), "warn_probe2_not_hot");
    /* Host arm: the CLST filter covers the victim window and the device never
     * touches it, so ANY device-visible activity there is a wiring error. */
    if (valid && is_host && (seed.dev_i_to_s || exp.dev_events))
        snprintf(reject, sizeof(reject), "warn_host_arm_saw_dev_beats");

    double host_seconds = t1 - t0;
    uint64_t host_lines = host1 - host0;
    double host_gib_s = host_seconds > 0
        ? (double)host_lines * 64.0 / host_seconds / (1ULL << 30)
        : 0.0;

    uint64_t h2d_exp_dp = h2d_ok ? h2d_e1.cxldp - h2d_e0.cxldp : 0;
    uint64_t h2d_exp_cm = h2d_ok ? h2d_e1.cxlcm - h2d_e0.cxlcm : 0;
    uint64_t h2d_prb_dp = h2d_ok ? h2d_p1.cxldp - h2d_p0.cxldp : 0;
    uint64_t h2d_prb_cm = h2d_ok ? h2d_p1.cxlcm - h2d_p0.cxlcm : 0;

    char h2d_exp_dp_s[32] = "", h2d_exp_cm_s[32] = "";
    char h2d_prb_dp_s[32] = "", h2d_prb_cm_s[32] = "";
    if (h2d_ok) {
        snprintf(h2d_exp_dp_s, sizeof(h2d_exp_dp_s), "%" PRIu64, h2d_exp_dp);
        snprintf(h2d_exp_cm_s, sizeof(h2d_exp_cm_s), "%" PRIu64, h2d_exp_cm);
        snprintf(h2d_prb_dp_s, sizeof(h2d_prb_dp_s), "%" PRIu64, h2d_prb_dp);
        snprintf(h2d_prb_cm_s, sizeof(h2d_prb_cm_s), "%" PRIu64, h2d_prb_cm);
    }

    char cha_c[SFL_NSLOTS][32];
    for (int s = 0; s < SFL_NSLOTS; s++) {
        if (cha_ok)
            snprintf(cha_c[s], sizeof(cha_c[s]), "%" PRId64,
                     plat_cha_sum(&cha_d, cfg->host_socket, s));
        else
            cha_c[s][0] = '\0';
    }

    /* ---- PER-CHA, not just the sum ---------------------------------------
     * §4.5/§5.2 of local_sf_capacity_cross_rig: what overflows first is the
     * BUSIEST CHA, not the average one, so a summed counter cannot tell an
     * imbalanced address layout from an overloaded structure — which is
     * exactly the ambiguity that produced the 310x fragmented-vs-contiguous
     * artifact.  One appended row per (cell, CHA) in raw/cha_per_cha.csv, plus
     * the max and its CHA id in the result row. */
    int64_t sf_evict_max = 0;
    int     sf_evict_maxcha = -1;
    int     cha_n = 0;
    if (cha_ok && cha_list_n > 0) {
        FILE *cf = plat_report_raw(ctx->rep, "cha_per_cha.csv");
        if (cf && ftell(cf) == 0)
            fprintf(cf, "rep,order_index,variant,host_ws_bytes,sock,cha,"
                        "sf_evict,llc_victims,sf_lookup_e,sf_lookup_s\n");
        for (int i = 0; i < cha_list_n; i++) {
            int c = cha_list[i];
            int64_t ev = plat_cha_at(&cha_d, cfg->host_socket, c,
                                     SFL_SLOT_SF_EVICT);
            if (ev > sf_evict_max) { sf_evict_max = ev; sf_evict_maxcha = c; }
            cha_n++;
            if (cf)
                fprintf(cf, "%d,%d,%s,%" PRIu64 ",%d,%d,%" PRId64 ",%" PRId64
                            ",%" PRId64 ",%" PRId64 "\n",
                        rep, order_index, var->name, W, cfg->host_socket, c, ev,
                        plat_cha_at(&cha_d, cfg->host_socket, c,
                                    SFL_SLOT_LLC_VICTIMS),
                        plat_cha_at(&cha_d, cfg->host_socket, c, SFL_SLOT_SF_E),
                        plat_cha_at(&cha_d, cfg->host_socket, c, SFL_SLOT_SF_S));
        }
        if (cf) fflush(cf);   /* report owns the FILE*; no fclose here */
    }

    /* Residence bands. Host arm only — the device arm's probe unit is PLD
     * cycles, which the ns cuts do not describe. */
    double fp = -1.0, fl = -1.0, fd = -1.0;
    if (valid && is_host)
        band_split(p1, nlines, cfg->band_t_pl_ns, cfg->band_t_ld_ns,
                   &fp, &fl, &fd);
    char frac_p_s[24] = "", frac_l_s[24] = "", frac_d_s[24] = "",
         drop_res_s[24] = "";
    if (fd >= 0.0) {
        snprintf(frac_p_s, sizeof(frac_p_s), "%.6f", fp);
        snprintf(frac_l_s, sizeof(frac_l_s), "%.6f", fl);
        snprintf(frac_d_s, sizeof(frac_d_s), "%.6f", fd);
        snprintf(drop_res_s, sizeof(drop_res_s), "%.6f", fd);
    }

    cycle_stats_t sseed = cycle_stats(pseed, is_host ? nlines : 0);

    plat_report_csv_row(ctx->rep,
        "7,%s,%d,%d,%s,%" PRIu64 ",%.3f,%" PRIu64 ",%.6f,%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%d,%" PRIu64 ",%.6f,"
        "%.3f,%" PRIu32 ",%" PRIu32 ",%.3f,%" PRIu32 ",%" PRIu32 ","
        "%" PRIu32 ",%.6f,%.6f,"
        "%.6f,%" PRIu64 ",%.6f,%s,%s,%s,%s,%d,%s,"
        "%s,%s,%s,%d,%d,%s,%s,%s,%s,"
        "%s,%s,%d,"
        "%s,%s,%s,%s,"
        "%" PRIu32 ",%" PRIu32 ","
        "%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ","
        "%" PRId64 ",%d,%d,"
        "%s,"
        "%s,%" PRIu64 ",%.3f,%s,%s,%s,%" PRIu32 ","
        "%" PRIu64 ",%d,%d",
        run_id, rep, order_index, var->name, W, (double)W / (1ULL << 20),
        W * (uint64_t)npairs, cfg->exposure_s, nlines,
        seed.total_frames, seed.dev_i_to_s, seed.host_events,
        exp.total_frames, exp.host_s_to_i, exp.host_valid_to_i,
        exp.host_valid_any, exp.dev_events, exp.imprecise_ip,
        probe1.total_frames, probe1.dev_i_to_s, probe1.host_events,
        probe2.total_frames, probe2.dev_i_to_s, probe2.host_events,
        ctl, control.host_s_to_i, capture_eff,
        s1.mean, s1.median, s1.p95, s2.mean, s2.median, s2.p95,
        threshold, hit_rate, refill_rate,
        host_seconds, host_lines, host_gib_s,
        h2d_exp_dp_s, h2d_exp_cm_s, h2d_prb_dp_s, h2d_prb_cm_s,
        valid, reject,
        arm, var->state, is_host ? "tsc_ns" : "pld_cycles",
        holder ? holder->cpu : -1, npairs,
        cha_c[SFL_SLOT_SF_EVICT], cha_c[SFL_SLOT_LLC_VICTIMS],
        cha_c[SFL_SLOT_SF_E], cha_c[SFL_SLOT_SF_S],
        var->residence, seed_kind_name(var->seed_kind),
        coholder ? coholder->cpu : -1,
        frac_p_s, frac_l_s, frac_d_s, drop_res_s,
        cfg->band_t_pl_ns, cfg->band_t_ld_ns,
        sseed.median, sseed.p25, sseed.p75, s1.p25, s1.p75,
        sf_evict_max, sf_evict_maxcha, cha_n,
        sfl_walk_mode_name(cfg->pressure_mode),
        prefill_mode_name(cfg->prefill_mode), cfg->prefill_bytes,
        (double)cfg->prefill_bytes / (double)(1ULL << 20),
        pf_p_s, pf_l_s, pf_d_s, pf_sampled,
        prefill_w.host_s_to_i, cfg->no_device,
        cfg->no_device ? cfg->host_mem_node : cfg->device_node);

    /* Per-line latency dump: seed (miss reference on the host arm), probe1
     * (the measurement) and probe2 (hit reference), by line index. Units are
     * probe_unit's. Lets the analysis re-threshold offline. */
    {
        char name[160];
        snprintf(name, sizeof(name), "rep%d.%03d.W%" PRIu64 ".%s.lat.csv",
                 rep, order_index, W, var->name);
        FILE *lf = plat_report_raw(ctx->rep, name);
        if (lf) {
            fprintf(lf, "idx,pa,seed,probe1,probe2\n");
            for (uint64_t i = 0; i < nlines; i++)
                fprintf(lf, "%" PRIu64 ",%#" PRIx64 ",%" PRIu32 ",%" PRIu32
                        ",%" PRIu32 "\n", i, vlines[i].pa,
                        pseed ? pseed[i] : 0, p1 ? p1[i] : 0, p2 ? p2[i] : 0);
            fflush(lf);   /* report owns the FILE*; no fclose here */
        }
    }

    if (is_host && fd >= 0.0)
        printf("[cell] %-8s rep%d W=%.2fMiB  bands priv/llc/dram="
               "%.3f/%.3f/%.3f  legacy_hit=%.3f  host=%.2fGiB/s"
               "  sf_ev=%s (max %" PRId64 " @cha%d) %s\n",
               var->name, rep, (double)W / (1ULL << 20), fp, fl, fd,
               hit_rate, host_gib_s,
               cha_ok ? cha_c[SFL_SLOT_SF_EVICT] : "-",
               sf_evict_max, sf_evict_maxcha, reject[0] ? reject : "");
    else
        printf("[cell] %-8s rep%d W=%.2fMiB host_s2i=%" PRIu64 "/%" PRIu64
               " hit=%.3f refill=%.3f host=%.2fGiB/s ctl_eff=%.3f"
               " sf_ev=%s (max %" PRId64 " @cha%d) %s\n",
               var->name, rep, (double)W / (1ULL << 20), exp.host_s_to_i, nlines,
               hit_rate, refill_rate, host_gib_s, capture_eff,
               cha_ok ? cha_c[SFL_SLOT_SF_EVICT] : "-",
               sf_evict_max, sf_evict_maxcha, reject[0] ? reject : "");
    fflush(stdout);

    free(pseed);
    free(p1);
    free(p2);
    return valid ? 0 : -1;
}

/* ======================================================================== *
 * Phase 0a — residence-band calibration
 *
 * MEASURED 2026-08-18, AND THE REASON --prefetch-scope EXISTS: with the HW
 * prefetchers ON, this calibration collapses to priv 35 / llc 36 / dram 36 ns.
 * The DRAM reference is a CLFLUSHed window read cold, and it comes back at
 * 36 ns — the prefetchers refill the victim window faster than the probe walks
 * it, so the host-side probe CANNOT SEE A DEAD LINE AT ALL.  The device-side
 * probe is a TGEN read and is immune.  Any host-vs-device victim comparison
 * taken with the prefetchers on therefore flatters the host by an unknown
 * amount.  Run the pressure prefetched if that is the regime of interest, but
 * keep the probe cores unprefetched (--no-prefetch --prefetch-scope probes):
 * the probe cores carry no pressure, so silencing them changes the experiment's
 * stimulus not at all and restores the instrument.
 *
 * Measures, on this rig, in this run, under this run's clock and prefetcher
 * settings, the three latencies a probed victim line can come back with:
 *
 *   priv  the holder re-reading a line it still holds      (L1/L2 hit)
 *   llc   the holder reading a line it CLDEMOTEd away      (L3 hit)
 *   dram  the holder reading a CLFLUSHed line              (memory)
 *
 * and puts the two cuts at the geometric midpoints. Geometric, not
 * arithmetic: these three sit roughly a constant FACTOR apart, so the
 * arithmetic midpoint of llc and dram lands much closer to llc and would
 * classify a slow LLC hit as a DRAM read.
 *
 * It is also the CLDEMOTE gate. CLDEMOTE is architecturally a hint; a part
 * that drops it leaves the line in the L2 and llc collapses onto priv. The
 * repo's established predicate (re_cache_geom_probe) is llc clearly above priv
 * and clearly below dram — if that fails, host_llc is not an LLC victim and
 * nothing downstream of it means anything.
 * ======================================================================== */
static int band_cal(exp_ctx_t *ctx, cfg_t *cfg, tgen_handle_t *h,
                    const bw_buf_t *dbuf, const victim_line_t *vlines,
                    uint64_t nlines, const uint32_t *order, holder_t *holder)
{
    const variant_t *v_e   = variant_by_name("host_e");
    const variant_t *v_llc = variant_by_name("host_llc");
    uint32_t *seed = calloc((size_t)nlines, sizeof(*seed));
    uint32_t *p1   = calloc((size_t)nlines, sizeof(*p1));
    uint32_t *p2   = calloc((size_t)nlines, sizeof(*p2));
    uint32_t *dm   = calloc((size_t)nlines, sizeof(*dm));
    uint32_t *dp   = calloc((size_t)nlines, sizeof(*dp));
    uint32_t *acc_priv = NULL, *acc_llc = NULL, *acc_dram = NULL;
    int reps = cfg->cal_reps > 0 ? cfg->cal_reps : 3;
    int rc = -1;

    if (!seed || !p1 || !p2 || !dm || !dp || !v_e || !v_llc) goto out;
    acc_priv = calloc((size_t)reps, sizeof(*acc_priv));
    acc_llc  = calloc((size_t)reps, sizeof(*acc_llc));
    acc_dram = calloc((size_t)reps, sizeof(*acc_dram));
    if (!acc_priv || !acc_llc || !acc_dram) goto out;

    FILE *bf = plat_report_raw(ctx->rep, "band_cal.csv");
    if (bf) fprintf(bf, "rep,idx,pa,dram_seed,priv_p1,priv_p2,llc_seed,llc_p1\n");

    for (int r = 0; r < reps; r++) {
        /* private + DRAM references */
        if (cold_purge(cfg, h, dbuf, vlines, nlines, v_e->hint4) != 0)
            goto out;
        usleep((useconds_t)cfg->settle_us);
        if (seed_victims(h, vlines, order, nlines, v_e, holder, NULL, seed))
            goto out;
        holder_exec(holder, HCMD_PROBE, p1);
        holder_exec(holder, HCMD_PROBE, p2);

        /* LLC reference */
        if (cold_purge(cfg, h, dbuf, vlines, nlines, v_llc->hint4) != 0)
            goto out;
        usleep((useconds_t)cfg->settle_us);
        if (seed_victims(h, vlines, order, nlines, v_llc, holder, NULL, dm))
            goto out;
        holder_exec(holder, HCMD_PROBE, dp);

        acc_dram[r] = cycle_stats(seed, nlines).median;
        acc_priv[r] = cycle_stats(p2, nlines).median;
        acc_llc[r]  = cycle_stats(dp, nlines).median;
        printf("[bandcal] rep%d  priv %u  llc %u  dram %u ns\n",
               r + 1, acc_priv[r], acc_llc[r], acc_dram[r]);
        if (bf)
            for (uint64_t i = 0; i < nlines; i++)
                fprintf(bf, "%d,%" PRIu64 ",%#" PRIx64
                            ",%u,%u,%u,%u,%u\n",
                        r + 1, i, vlines[i].pa, seed[i], p1[i], p2[i],
                        dm[i], dp[i]);
    }
    if (bf) fflush(bf);

    qsort(acc_priv, (size_t)reps, sizeof(*acc_priv), cmp_u32);
    qsort(acc_llc,  (size_t)reps, sizeof(*acc_llc),  cmp_u32);
    qsort(acc_dram, (size_t)reps, sizeof(*acc_dram), cmp_u32);
    cfg->ref_priv_ns = acc_priv[reps / 2];
    cfg->ref_llc_ns  = acc_llc[reps / 2];
    cfg->ref_dram_ns = acc_dram[reps / 2];

    cfg->cldemote_ok = (cfg->ref_llc_ns > cfg->ref_priv_ns + 10 &&
                        cfg->ref_llc_ns + 20 < cfg->ref_dram_ns);
    if (cfg->cldemote_ok) {
        cfg->band_t_pl_ns = (uint32_t)(sqrt((double)cfg->ref_priv_ns *
                                            (double)cfg->ref_llc_ns) + 0.5);
        cfg->band_t_ld_ns = (uint32_t)(sqrt((double)cfg->ref_llc_ns *
                                            (double)cfg->ref_dram_ns) + 0.5);
    }
    printf("[bandcal] priv %u  llc %u  dram %u ns  ->  cuts %u / %u  [%s]\n",
           cfg->ref_priv_ns, cfg->ref_llc_ns, cfg->ref_dram_ns,
           cfg->band_t_pl_ns, cfg->band_t_ld_ns,
           cfg->cldemote_ok ? "CLDEMOTE LANDS" : "CLDEMOTE DROPPED — host_llc "
                                                 "is NOT an LLC victim");
    rc = 0;
out:
    free(seed); free(p1); free(p2); free(dm); free(dp);
    free(acc_priv); free(acc_llc); free(acc_dram);
    return rc;
}

/* ======================================================================== *
 * Phase 0b — residence census
 *
 * The construction gate. For each variant: build the victim, then have ONE
 * read from a third party (the co-holder, a different physical core) walk the
 * window with the CHA counters open. Where the lookup hits says where the
 * entry lives — see the SFL_CENSUS_EVTS comment.
 *
 * This is destructive to the state it measures (the witness read demotes an E
 * line to S and pulls it into the LLC), which is exactly why it is its own
 * phase before the ladder and never runs inside a ladder cell.
 * ======================================================================== */
static int census(exp_ctx_t *ctx, cfg_t *cfg, tgen_handle_t *h,
                  const bw_buf_t *dbuf, const victim_line_t *vlines,
                  uint64_t nlines, const uint32_t *order,
                  const variant_t **want, int nwant,
                  holder_t *holder, holder_t *coholder, holder_t *wit,
                  plat_cha_t *cha)
{
    static plat_cha_snap_t a, b;
    static plat_cha_delta_t d;
    static int cha_list[PLAT_CHA_MAX];
    uint32_t *wv = calloc((size_t)nlines, sizeof(*wv));
    int reps = cfg->cal_reps > 0 ? cfg->cal_reps : 3;
    int rc = -1;

    if (!wv || !cha || !wit || !wit->ready) {
        fprintf(stderr, "[census] skipped: needs CHA PMON and a witness core\n");
        free(wv);
        return -1;
    }
    if (plat_cha_program(cha, SFL_CENSUS_EVTS, SFL_CEN_NSLOTS) <= 0) {
        fprintf(stderr, "[census] plat_cha_program failed\n");
        goto out;
    }
    int nc = plat_cha_active_list(cha, cfg->host_socket, cha_list,
                                  PLAT_CHA_MAX);

    FILE *cf = plat_report_raw(ctx->rep, "census.csv");
    if (cf)
        fprintf(cf, "variant,residence_expected,seed_kind,rep,lines,"
                    "sf_e,sf_s,llc_e,llc_s,sf_e_pl,sf_s_pl,llc_e_pl,llc_s_pl,"
                    "witness_p25_ns,witness_med_ns,witness_p75_ns,verdict\n");
    FILE *pf = plat_report_raw(ctx->rep, "census_per_cha.csv");
    if (pf) fprintf(pf, "variant,rep,sock,cha,sf_e,sf_s,llc_e,llc_s\n");

    printf("[census] one third-party read per victim, %d rep(s), %d CHA(s)\n",
           reps, nc);
    printf("[census] %-9s %-10s %8s %8s %8s %8s  %9s  %s\n",
           "variant", "expected", "SF_E/ln", "SF_S/ln", "LLC_E/ln", "LLC_S/ln",
           "wit_med", "verdict");

    for (int vi = 0; vi < nwant; vi++) {
        const variant_t *var = want[vi];
        for (int r = 0; r < reps; r++) {
            if (cold_purge(cfg, h, dbuf, vlines, nlines, var->hint4) != 0)
                continue;
            usleep((useconds_t)cfg->settle_us);
            if (seed_victims(h, vlines, order, nlines, var, holder, coholder,
                             NULL)) continue;
            usleep((useconds_t)cfg->settle_us);

            plat_cha_snap(cha, &a);
            plat_cha_shutter(cha, 0);
            holder_exec(wit, HCMD_PROBE, wv);
            plat_cha_shutter(cha, 1);
            plat_cha_snap(cha, &b);
            plat_cha_delta(&a, &b, &d);

            int64_t s[SFL_CEN_NSLOTS];
            for (int k = 0; k < SFL_CEN_NSLOTS; k++)
                s[k] = plat_cha_sum(&d, cfg->host_socket, k);
            double pl[SFL_CEN_NSLOTS];
            for (int k = 0; k < SFL_CEN_NSLOTS; k++)
                pl[k] = (double)s[k] / (double)nlines;
            cycle_stats_t ws = cycle_stats(wv, nlines);

            double sf = pl[SFL_CEN_SF_E] + pl[SFL_CEN_SF_S];
            double llc = pl[SFL_CEN_LLC_E] + pl[SFL_CEN_LLC_S];
            const char *found = (sf < 0.25 && llc < 0.25) ? "neither"
                              : (sf > 2.0 * llc) ? "sf"
                              : (llc > 2.0 * sf) ? "llc" : "mixed";
            int pass = (strcmp(var->residence, "dev") == 0)
                         ? (strcmp(found, "sf") == 0)
                         : (strcmp(found, var->residence) == 0);

            if (r == 0)
                printf("[census] %-9s %-10s %8.2f %8.2f %8.2f %8.2f  %6u ns"
                       "  %s (found %s)\n",
                       var->name, var->residence,
                       pl[SFL_CEN_SF_E], pl[SFL_CEN_SF_S],
                       pl[SFL_CEN_LLC_E], pl[SFL_CEN_LLC_S],
                       ws.median, pass ? "PASS" : "FAIL", found);
            if (cf)
                fprintf(cf, "%s,%s,%s,%d,%" PRIu64 ",%" PRId64 ",%" PRId64
                            ",%" PRId64 ",%" PRId64
                            ",%.4f,%.4f,%.4f,%.4f,%u,%u,%u,%s\n",
                        var->name, var->residence, seed_kind_name(var->seed_kind),
                        r + 1, nlines, s[SFL_CEN_SF_E], s[SFL_CEN_SF_S],
                        s[SFL_CEN_LLC_E], s[SFL_CEN_LLC_S],
                        pl[SFL_CEN_SF_E], pl[SFL_CEN_SF_S],
                        pl[SFL_CEN_LLC_E], pl[SFL_CEN_LLC_S],
                        ws.p25, ws.median, ws.p75,
                        pass ? found : "MISMATCH");
            if (pf)
                for (int i = 0; i < nc; i++)
                    fprintf(pf, "%s,%d,%d,%d,%" PRId64 ",%" PRId64 ",%" PRId64
                                ",%" PRId64 "\n",
                            var->name, r + 1, cfg->host_socket, cha_list[i],
                            plat_cha_at(&d, cfg->host_socket, cha_list[i],
                                        SFL_CEN_SF_E),
                            plat_cha_at(&d, cfg->host_socket, cha_list[i],
                                        SFL_CEN_SF_S),
                            plat_cha_at(&d, cfg->host_socket, cha_list[i],
                                        SFL_CEN_LLC_E),
                            plat_cha_at(&d, cfg->host_socket, cha_list[i],
                                        SFL_CEN_LLC_S));
        }
    }
    if (cf) fflush(cf);
    if (pf) fflush(pf);
    rc = 0;
out:
    /* Hand the box back to the ladder's event group. */
    if (plat_cha_program(cha, SFL_CHA_EVTS, SFL_NSLOTS) <= 0)
        fprintf(stderr, "[census] WARNING: could not restore the ladder CHA "
                        "group; the cha_exp_* columns will be wrong\n");
    free(wv);
    return rc;
}

/* ======================================================================== *
 * Phase Q — pressure / prefill census
 *
 * The victim census (above) answers "where does this VICTIM live".  This one
 * answers the question Phase Q of the design spec is built on: does the
 * chosen --pressure-mode install into ONE structure only?  Without a
 * one-sided pressure source the cross-prefill matrix discriminates nothing --
 * ordinary capacity competition evicts the prefill set whether or not the two
 * trackers share hardware.
 *
 * One sample = build, then read:
 *
 *   1. Ladder CHA group open over the BUILD.  SF_EVICTION and LLC_VICTIMS
 *      here are the "does the other side move at all" half of the criterion,
 *      and they are also what the relaxed block_cycle bar is measured
 *      against (installs down >= 10x versus read at the same W).  The read
 *      reference row is emitted for every non-read mode so the analysis can
 *      take that ratio without a second run.
 *   2. Census CHA group open over ONE third-party read of a spread sample.
 *      Where the lookup hits is where the entry lives.
 *
 * PASS = >= 0.9 hits per line on the target structure and <= 0.1 on the
 * other.  `read` is the BASELINE, not a candidate: it installs into both by
 * construction, so its row is reported with no verdict.
 * ======================================================================== */
static int census_stream(cfg_t *cfg, host_ctl_t *ctls,
                         int npairs, host_worker_t *workers, int nworkers,
                         const bw_chunk_t *range, uint64_t per_core,
                         uint64_t w, int arena, int mode, const char *tag,
                         double build_s, holder_t *wit, plat_cha_t *cha,
                         FILE *cf, uint64_t *slice_phase)
{
    static plat_cha_snap_t a, b;
    static plat_cha_delta_t d;
    uint32_t n = SFL_PREFILL_SAMPLE;
    victim_line_t *sl = calloc(n, sizeof(*sl));
    uint32_t *so = malloc((size_t)n * sizeof(*so));
    uint32_t *sv = calloc(n, sizeof(*sv));
    int rc = -1;

    if (!sl || !so || !sv || !range || !wit || !wit->ready || !cha) goto out;
    n = active_slice(range, per_core, w, npairs, *slice_phase, sl, n);
    if (!n) goto out;
    *slice_phase += 1;
    for (uint32_t i = 0; i < n; i++) so[i] = i;
    shuffle_u32(so, n, 0x63656e737573ULL + *slice_phase);

    /* ---- build, with the ladder group watching ------------------------ */
    if (plat_cha_program(cha, SFL_CHA_EVTS, SFL_NSLOTS) <= 0) goto out;
    plat_cha_snap(cha, &a);
    plat_cha_shutter(cha, 0);
    host_phase(ctls, npairs, arena, mode, w);
    host_go(ctls, npairs);
    sleepf(build_s);
    host_park(ctls, npairs, workers, nworkers);
    plat_cha_shutter(cha, 1);
    plat_cha_snap(cha, &b);
    plat_cha_delta(&a, &b, &d);
    int64_t sf_ev = plat_cha_sum(&d, cfg->host_socket, SFL_SLOT_SF_EVICT);
    int64_t llc_vic = plat_cha_sum(&d, cfg->host_socket, SFL_SLOT_LLC_VICTIMS);

    /* ---- one third-party read, with the census group watching --------- */
    if (plat_cha_program(cha, SFL_CENSUS_EVTS, SFL_CEN_NSLOTS) <= 0) goto out;
    holder_warm_alt(wit, sl, so, n, sv);   /* arrays in, BEFORE the shutter */
    plat_cha_snap(cha, &a);
    plat_cha_shutter(cha, 0);
    holder_exec_alt(wit, sl, so, n, sv);
    plat_cha_shutter(cha, 1);
    plat_cha_snap(cha, &b);
    plat_cha_delta(&a, &b, &d);

    double pl[SFL_CEN_NSLOTS];
    for (int k = 0; k < SFL_CEN_NSLOTS; k++)
        pl[k] = (double)plat_cha_sum(&d, cfg->host_socket, k) / (double)n;
    cycle_stats_t ws = cycle_stats(sv, n);
    double sf = pl[SFL_CEN_SF_E] + pl[SFL_CEN_SF_S];
    double llc = pl[SFL_CEN_LLC_E] + pl[SFL_CEN_LLC_S];

    /* Which structure this stream is SUPPOSED to have installed into, taken
     * from the WALK MODE -- what actually touched memory -- and not from the
     * arena.  An sf_stale prefill walks READ, which installs into both. */
    const char *want = (mode == SFL_WALK_DEMOTE) ? "llc"
                     : (mode == SFL_WALK_READ)   ? "both"
                                                 : "sf";
    const char *verdict;
    if (arena == 1 && cfg->prefill_mode == SFL_PREFILL_SF_STALE) {
        /* THE CHANNEL MIX CANNOT ANSWER THIS ONE, so it must not pretend to.
         * A witness read of a dead line is a FILL, and LLC_LOOKUP.SF_E
         * carries a ~1/line baseline on this die's fill path
         * (ed_td_two_trackers.md Section 9-3) -- "the entry is still there"
         * and "the entry is gone and this read is a fill" both come back 1.0.
         * A PASS printed here would be unfalsifiable.  The build counters
         * beside it (SF_EVICTION over the walk) are the readable half. */
        verdict = "UNREADABLE";
    } else if (strcmp(want, "both") == 0) {
        verdict = "BASELINE";
    } else if (strcmp(want, "llc") == 0) {
        verdict = (llc >= 0.9 && sf <= 0.1) ? "PASS" : "FAIL";
    } else {
        verdict = (sf >= 0.9 && llc <= 0.1) ? "PASS" : "FAIL";
    }

    printf("[censusQ] %-22s W=%7.3f MiB/core  SF/ln %.2f  LLC/ln %.2f  "
           "build sf_ev=%" PRId64 " llc_vic=%" PRId64 "  wit %u ns  %s (want %s)\n",
           tag, (double)w / (double)(1ULL << 20), sf, llc, sf_ev, llc_vic,
           ws.median, verdict, want);
    if (cf)
        fprintf(cf, "%s,%s,%s,%" PRIu64 ",%" PRIu32 ",%.4f,%.4f,%.4f,%.4f,"
                    "%u,%u,%u,%s,%" PRId64 ",%" PRId64 "\n",
                tag, want, sfl_walk_mode_name(mode), w, n,
                pl[SFL_CEN_SF_E], pl[SFL_CEN_SF_S],
                pl[SFL_CEN_LLC_E], pl[SFL_CEN_LLC_S],
                ws.p25, ws.median, ws.p75, verdict, sf_ev, llc_vic);
    rc = 0;
out:
    if (rc != 0)
        fprintf(stderr, "[censusQ] %s: SAMPLE FAILED (no witness core, no CHA "
                "PMON, an empty footprint, or plat_cha_program refused). No "
                "row was written for it.\n", tag);
    free(sl); free(so); free(sv);
    return rc;
}

/* Walk the census-target's samples.  For a pressure target that is one sample
 * per non-zero W rung, plus a `read` reference at the same W whenever the
 * mode under test is not read itself -- the relaxed block_cycle bar is a
 * RATIO against that reference, and taking it from a separate run would fold
 * in every difference between the two runs' allocations.
 *
 * Each sample builds for as long as the phase it stands in for actually runs:
 * a pressure sample for --exposure-s, a prefill sample for --prefill-s.  The
 * build's SF_EVICTION / LLC_VICTIMS are compared against the ladder's own
 * cha_exp_* columns, and those are integrated over one exposure -- a sample
 * built for a different length is not comparable with them. */
static void census_streams(exp_ctx_t *ctx, cfg_t *cfg, host_ctl_t *ctls,
                           int npairs, host_worker_t *workers, int nworkers,
                           const bw_chunk_t *host_range,
                           const bw_chunk_t *pf_range, holder_t *wit,
                           plat_cha_t *cha)
{
    FILE *cf = plat_report_raw(ctx->rep, "census_stream.csv");
    uint64_t phase = 0;
    if (cf)
        fprintf(cf, "target,want,walk_mode,w_bytes,lines,"
                    "sf_e_pl,sf_s_pl,llc_e_pl,llc_s_pl,"
                    "witness_p25_ns,witness_med_ns,witness_p75_ns,verdict,"
                    "build_sf_evict,build_llc_victims\n");

    if (strcmp(cfg->census_target, "prefill") == 0) {
        census_stream(cfg, ctls, npairs, workers, nworkers, pf_range,
                      cfg->prefill_bytes, cfg->prefill_bytes, 1,
                      cfg->prefill_mode == SFL_PREFILL_LLC ? SFL_WALK_DEMOTE
                                                           : SFL_WALK_READ,
                      "prefill", cfg->prefill_s, wit, cha, cf, &phase);
    } else {
        char tag[64];
        for (int i = 0; i < cfg->nws; i++) {
            if (cfg->ws[i] == 0) continue;      /* nothing to sample at W=0 */
            snprintf(tag, sizeof(tag), "pressure:%s",
                     sfl_walk_mode_name(cfg->pressure_mode));
            census_stream(cfg, ctls, npairs, workers, nworkers, host_range,
                          cfg->host_max_ws, cfg->ws[i], 0, cfg->pressure_mode,
                          tag, cfg->exposure_s, wit, cha, cf, &phase);
            if (cfg->pressure_mode != SFL_WALK_READ)
                census_stream(cfg, ctls, npairs, workers, nworkers, host_range,
                              cfg->host_max_ws, cfg->ws[i], 0, SFL_WALK_READ,
                              "pressure:read", cfg->exposure_s, wit, cha, cf,
                              &phase);
        }
    }
    if (cfg->census_target[0] == 'p' && cfg->pressure_mode == SFL_WALK_BLOCK_CYCLE)
        printf("[censusQ] NOTE: block_cycle is ED-HEAVY by construction, so the "
               "strict 0.9/0.1 channel bar above will read FAIL. Its real "
               "Phase-Q bar is the RATIO of build_llc_victims against the "
               "pressure:read row at the same W (>= 10x down); the analysis "
               "takes it from raw/census_stream.csv.\n");
    if (cf) fflush(cf);
    /* Hand the box back to the ladder's event group. */
    if (plat_cha_program(cha, SFL_CHA_EVTS, SFL_NSLOTS) <= 0)
        fprintf(stderr, "[censusQ] WARNING: could not restore the ladder CHA "
                        "group; the cha_exp_* columns will be wrong\n");
}

static const plat_opt_t SFL_OPTS_TEMPLATE[] = {
    { "bdf", PLAT_OPT_STR, 0, "device BDF" },
    { "host-node", PLAT_OPT_INT, 0, "NUMA node whose CPUs run host pressure" },
    { "host-mem-node", PLAT_OPT_INT, 0, "NUMA node backing host pressure ranges" },
    { "host-socket", PLAT_OPT_INT, 0, "socket for H2D PMON" },
    { "device-node", PLAT_OPT_INT, 0, "NUMA node backing device victim" },
    { "host-cpu-pairs", PLAT_OPT_STR, 0, "optional a:b,c:d SMT pair list" },
    { "expect-pairs", PLAT_OPT_INT, 0, "expected physical core count; 0 disables" },
    { "host-max-ws-per-core", PLAT_OPT_STR, 0, "host allocation per physical core" },
    { "host-page-size", PLAT_OPT_STR, 0, "host pressure allocation page size: 1G | 2M | 4K" },
    { "host-contiguous-range", PLAT_OPT_FLAG, 0, "require host pressure to occupy one PA-contiguous range" },
    { "host-ws-list", PLAT_OPT_STR, 0, "comma-separated W ladder" },
    { "victim-window", PLAT_OPT_STR, 0, "device victim window" },
    { "exposure-s", PLAT_OPT_DBL, 0, "host-only exposure seconds" },
    { "reps", PLAT_OPT_INT, 0, "repetitions" },
    { "pin-uncore", PLAT_OPT_FLAG, 0, "pin uncore MSR 0x620 to 0x1717" },
    { "force-shared", PLAT_OPT_FLAG, 0, "skip process exclusivity check" },
    { "clst-log", PLAT_OPT_FLAG, 0, "write per-phase CLST raw logs" },
    { "trace", PLAT_OPT_FLAG, 0, "enable unified trace in CLST monitor" },
    { "settle-us", PLAT_OPT_INT, 0, "CLST drain settle after each phase" },
    { "control-lines", PLAT_OPT_INT, 0, "CLFLUSH positive-control line count" },
    { "flush-cpu", PLAT_OPT_INT, 0, "CPU issuing CLFLUSH control; -1 = current" },
    { "hit-ratio", PLAT_OPT_DBL, 0, "auto hit threshold = pass2 median * ratio" },
    { "hit-threshold-cycles", PLAT_OPT_INT, 0, "fixed hit threshold; 0 = auto" },
    { "h2d-witness", PLAT_OPT_STR, 0, "auto | off" },
    { "variants", PLAT_OPT_STR, 0, "comma list of device_s,device_e,host_e,host_m,host_llc,host_s2 (run per W rung)" },
    { "holder-cpu", PLAT_OPT_INT, 0, "host-arm holder cpu; -1 = last pair; its SMT pair is excluded from pressure in EVERY variant" },
    { "co-holder-cpu", PLAT_OPT_INT, 0, "second physical core: host_s2's second sharer; -1 = auto, -2 = none" },
    { "witness-cpu", PLAT_OPT_INT, 0, "third physical core: the census's third-party reader, which must hold none of the victim; -1 = auto, -2 = none" },
    { "cha-pmon", PLAT_OPT_INT, 0, "1 = arm SF_EVICTION/LLC_VICTIMS/SF_E/SF_S over the exposure window" },
    { "census", PLAT_OPT_INT, 0, "1 = run the residence census (third-party read + LLC_LOOKUP) before the ladder" },
    { "band-cal", PLAT_OPT_INT, 0, "1 = calibrate the private/LLC/DRAM latency cuts and gate CLDEMOTE before the ladder" },
    { "cal-reps", PLAT_OPT_INT, 0, "reps for the census and band calibration" },
    { "demote-block", PLAT_OPT_STR, 0, "CLDEMOTE pipeline block; a whole-window demote pass places NOTHING" },
    { "no-prefetch", PLAT_OPT_FLAG, 0, "disable the HW prefetchers on this run's cores, and restore them after" },
    { "max-busy-cpus", PLAT_OPT_INT, 0, "refuse if more than this many CPUs on --host-node are already >50% busy; -1 disables the check" },
    { "prefetch-scope", PLAT_OPT_STR, 0, "with --no-prefetch: all = pressure workers AND probe cores; probes = probe cores only, leaving the pressure stream prefetched" },
    { "pressure-mode", PLAT_OPT_STR, 0, "which host structure the pressure stream installs into: read (both, the legacy stream) | demote (LLC only) | block_cycle (SF-heavy) | nta (SF only, unverified on SPR)" },
    { "pressure-block", PLAT_OPT_STR, 0, "block size for --pressure-mode demote and block_cycle; auto = 64K for demote (the size bw_host measured CLDEMOTE actually placing at) and 1M for block_cycle (big, but still inside the 2 MiB L2)" },
    { "pressure-cycles", PLAT_OPT_INT, 0, "--pressure-mode block_cycle: laps inside one block before advancing" },
    { "prefill", PLAT_OPT_STR, 0, "fill one tracker before each exposure: none | llc (blocked CLDEMOTE -> LLC-resident, no owner) | sf_stale (read then park -> SF entries with no private copy)" },
    { "prefill-bytes", PLAT_OPT_STR, 0, "prefill footprint per physical core; 0 disables the prefill phase" },
    { "prefill-s", PLAT_OPT_DBL, 0, "seconds the prefill phase walks before the exposure starts" },
    { "prefill-block", PLAT_OPT_STR, 0, "the llc prefill's CLDEMOTE block; separate from --pressure-block because the two want opposite sizes. Default 64K, the size bw_host measured CLDEMOTE actually placing at" },
    { "census-target", PLAT_OPT_STR, 0, "what the residence census samples: victim (per variant, the construction gate) | pressure (Phase Q: does --pressure-mode install into one structure only?) | prefill (did the prefill land where it was aimed?)" },
    { "no-device", PLAT_OPT_FLAG, 0, "host-only: do not open the FPGA at all; the victim lives in host DRAM (--host-mem-node) and the cold purge is a host CLFLUSH pass. Refuses the device_* variants." },
    { NULL, PLAT_OPT_INT, 0, NULL },
};

/* ---- Bind a destination BY NAME, not by subscript -----------------------
 *
 * This table used to be wired with hand-written consecutive subscripts
 * (opts[0] ... opts[35]), and by the time it reached 36 entries two of them
 * had drifted: template 34/35 are max-busy-cpus (INT) and prefetch-scope
 * (STR), while the assignments read opts[34] = &cfg.pf_scope and
 * opts[35] = &cfg.max_busy_cpus -- crossed.  The kinds decide the C type
 * written through dst, so `--max-busy-cpus 8` stored an int into the low half
 * of a char pointer and `--prefetch-scope probes` stored an 8-byte pointer
 * over a 4-byte int.  Neither option worked, and NEITHER FAILED LOUDLY: the
 * manifest dump reads back through the same crossed entries, so it printed
 * both values correctly while the program logic used garbage.  Runs that
 * passed either flag are suspect; runs that passed neither kept the defaults
 * and are fine.
 *
 * That is precisely the failure mode plat_cli exists to remove from argv
 * parsing, so remove it from the binding too: name the option, get its slot,
 * and abort on a typo.  The abort is reachable from any invocation including
 * --help, so `make check`'s dry-run smoke is the gate. */
static void bind_opt(plat_opt_t *o, const char *name, void *dst)
{
    for (; o->name; o++)
        if (strcmp(o->name, name) == 0) { o->dst = dst; return; }
    fprintf(stderr, "BUG: no option named --%s in SFL_OPTS_TEMPLATE\n", name);
    abort();
}

int main(int argc, char **argv)
{
    cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bdf = PLAT_DEFAULT_BDF;
    cfg.host_node = 1;
    cfg.host_mem_node = 1;
    cfg.host_socket = 1;
    cfg.device_node = 1;
    cfg.expect_pairs = 32;
    cfg.host_max_ws_s = "4M";
    cfg.host_page_size_s = "2M";
    cfg.host_ws_list_s = "1M,2M,3M,3584K,3840K,4M";
    cfg.victim_window_s = "256K";
    cfg.exposure_s = 5.0;
    cfg.reps = 3;
    cfg.pin_uncore = 1;
    cfg.settle_us = 200000;
    cfg.control_lines = 1024;
    cfg.flush_cpu = -1;
    cfg.hit_ratio = 1.5;
    cfg.h2d_witness = "auto";
    cfg.variants_s = "device_s,device_e,host_e,host_m";
    cfg.holder_cpu = -1;
    cfg.co_holder_cpu = -1;
    cfg.witness_cpu = -1;
    cfg.cha_pmon = 1;
    cfg.census = 1;
    cfg.band_cal = 1;
    cfg.cal_reps = 3;
    cfg.demote_block_s = "64K";
    cfg.pf_scope = "all";
    cfg.max_busy_cpus = 2;
    cfg.pressure_mode_s = "read";      /* backward compatible: the legacy stream */
    cfg.pressure_block_s = "auto";     /* per-mode; see the resolution below     */
    cfg.pressure_cycles = 64;
    cfg.prefill_mode_s = "none";
    cfg.prefill_bytes_s = "0";
    cfg.prefill_s = 3.0;
    cfg.prefill_block_s = "64K";
    cfg.census_target = "victim";

    plat_opt_t opts[sizeof(SFL_OPTS_TEMPLATE) / sizeof(SFL_OPTS_TEMPLATE[0])];
    memcpy(opts, SFL_OPTS_TEMPLATE, sizeof(opts));
    bind_opt(opts, "bdf",                  &cfg.bdf);
    bind_opt(opts, "host-node",            &cfg.host_node);
    bind_opt(opts, "host-mem-node",        &cfg.host_mem_node);
    bind_opt(opts, "host-socket",          &cfg.host_socket);
    bind_opt(opts, "device-node",          &cfg.device_node);
    bind_opt(opts, "host-cpu-pairs",       &cfg.host_cpu_pairs);
    bind_opt(opts, "expect-pairs",         &cfg.expect_pairs);
    bind_opt(opts, "host-max-ws-per-core", &cfg.host_max_ws_s);
    bind_opt(opts, "host-page-size",       &cfg.host_page_size_s);
    bind_opt(opts, "host-contiguous-range", &cfg.host_contiguous_range);
    bind_opt(opts, "host-ws-list",         &cfg.host_ws_list_s);
    bind_opt(opts, "victim-window",        &cfg.victim_window_s);
    bind_opt(opts, "exposure-s",           &cfg.exposure_s);
    bind_opt(opts, "reps",                 &cfg.reps);
    bind_opt(opts, "pin-uncore",           &cfg.pin_uncore);
    bind_opt(opts, "force-shared",         &cfg.force_shared);
    bind_opt(opts, "clst-log",             &cfg.clst_log);
    bind_opt(opts, "trace",                &cfg.trace);
    bind_opt(opts, "settle-us",            &cfg.settle_us);
    bind_opt(opts, "control-lines",        &cfg.control_lines);
    bind_opt(opts, "flush-cpu",            &cfg.flush_cpu);
    bind_opt(opts, "hit-ratio",            &cfg.hit_ratio);
    bind_opt(opts, "hit-threshold-cycles", &cfg.hit_threshold_cycles);
    bind_opt(opts, "h2d-witness",          &cfg.h2d_witness);
    bind_opt(opts, "variants",             &cfg.variants_s);
    bind_opt(opts, "holder-cpu",           &cfg.holder_cpu);
    bind_opt(opts, "co-holder-cpu",        &cfg.co_holder_cpu);
    bind_opt(opts, "witness-cpu",          &cfg.witness_cpu);
    bind_opt(opts, "cha-pmon",             &cfg.cha_pmon);
    bind_opt(opts, "census",               &cfg.census);
    bind_opt(opts, "band-cal",             &cfg.band_cal);
    bind_opt(opts, "cal-reps",             &cfg.cal_reps);
    bind_opt(opts, "demote-block",         &cfg.demote_block_s);
    bind_opt(opts, "no-prefetch",          &cfg.no_prefetch);
    bind_opt(opts, "max-busy-cpus",        &cfg.max_busy_cpus);
    bind_opt(opts, "prefetch-scope",       &cfg.pf_scope);
    bind_opt(opts, "pressure-mode",        &cfg.pressure_mode_s);
    bind_opt(opts, "pressure-block",       &cfg.pressure_block_s);
    bind_opt(opts, "pressure-cycles",      &cfg.pressure_cycles);
    bind_opt(opts, "prefill",              &cfg.prefill_mode_s);
    bind_opt(opts, "prefill-bytes",        &cfg.prefill_bytes_s);
    bind_opt(opts, "prefill-s",            &cfg.prefill_s);
    bind_opt(opts, "prefill-block",        &cfg.prefill_block_s);
    bind_opt(opts, "census-target",        &cfg.census_target);
    bind_opt(opts, "no-device",            &cfg.no_device);

    /* --no-device is read out of argv BY HAND, before exp_init parses
     * anything.  The preflight requirement table is an INPUT to exp_init, so
     * need_bar has to be settled before the option table is ever walked;
     * there is no later point at which it can still be lowered, and a
     * host-only run has no BAR to arm.  This is the ONLY place in this file
     * allowed to look at argv directly -- everything else goes through
     * plat_cli, which is what stops a typo'd option from being silently
     * ignored.  A typo here degrades to need_bar = 1, i.e. the strict
     * setting, so the mistake refuses rather than measuring. */
    int argv_no_device = 0;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--no-device") == 0) argv_no_device = 1;

    const plat_pre_cfg_t PRE = {
        .need_root = 1,
        .need_msr = 1,
        .need_bar = !argv_no_device,
        .unfreeze_pmon = 1,
    };
    exp_ctx_t *ctx = exp_init(argc, argv, "sf_knee_lifetime_clst_probe",
                              "seed device S lines, expose to host WS pressure, "
                              "then post-stop probe hit rate and CLST host S->I",
                              opts, &PRE);
    if (!ctx) return 1;
    /* Record that the BAR requirement was lowered, and by how much: this is
     * the one preflight input that --no-device changes, and a run directory
     * that does not say so cannot be told apart from one where the BAR check
     * silently passed. */
    plat_report_kv_bool(ctx->rep, "preflight_need_bar", PRE.need_bar);
    /* The hand scan above ran before plat_cli did, and it matches the token
     * anywhere in argv -- including in a VALUE position, e.g.
     * `--bdf --no-device`, where plat_cli would never see the flag.  If the
     * two disagree, the preflight requirement and the run mode disagree too,
     * so refuse rather than run half in one mode. */
    if (argv_no_device != !!cfg.no_device) {
        fprintf(stderr, "REFUSED: the token --no-device is in argv, but the "
                "option parser did not read it as the flag\n"
                "  (it landed in a value slot, e.g. `--bdf --no-device`). The "
                "preflight BAR requirement was lowered\n"
                "  on the strength of that token, so the run mode and the "
                "preflight now disagree. Fix the command line.\n");
        return exp_finish(ctx) ? 1 : 2;
    }

    cfg.host_max_ws = parse_size(cfg.host_max_ws_s);
    cfg.host_page_size = parse_size(cfg.host_page_size_s);
    cfg.victim_window = parse_size(cfg.victim_window_s);
    cfg.demote_block = parse_size(cfg.demote_block_s);
    if (!cfg.demote_block || cfg.demote_block % SFL_LINE) {
        fprintf(stderr, "REFUSED: bad --demote-block\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    cfg.pressure_mode = sfl_walk_mode_parse(cfg.pressure_mode_s);
    if (cfg.pressure_mode < 0) {
        fprintf(stderr, "REFUSED: unknown --pressure-mode \"%s\"; known:",
                cfg.pressure_mode_s);
        for (int m = 0; m < SFL_WALK_NMODES; m++)
            fprintf(stderr, " %s", sfl_walk_mode_name(m));
        fprintf(stderr, "\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    /* THE TWO BLOCKED MODES WANT OPPOSITE THINGS FROM THIS NUMBER, so one
     * shared default would be wrong for one of them:
     *
     *   demote       needs the block SMALL enough that every line of it is
     *                still in the core when the demote pass runs.  A block
     *                that is too big places NOTHING at all -- the L3 is
     *                non-inclusive, so a clean private-cache victim is
     *                dropped rather than filled, and CLDEMOTE on a line the
     *                core no longer holds is a documented NOP.  bw_host.c:318
     *                measured 4/16/32/64/256 KiB all working; 64 KiB is what
     *                the victim seed already uses.
     *   block_cycle  needs the block BIG (but inside the 2 MiB L2) -- that is
     *                the whole mechanism, since the in-block L2 hits are what
     *                throttle the lap rate and so the LLC-install rate.
     *
     * "auto" resolves per mode.  An explicit value always wins. */
    if (strcmp(cfg.pressure_block_s, "auto") == 0)
        cfg.pressure_block = (cfg.pressure_mode == SFL_WALK_BLOCK_CYCLE)
                                 ? (1ULL << 20) : (64ULL << 10);
    else
        cfg.pressure_block = parse_size(cfg.pressure_block_s);
    /* The blocked modes make two passes over a block and need every line of
     * it still resident for the second one, so the block has to fit the 2 MiB
     * L2 with room to spare.  A block that does not is not a slow run, it is
     * a run that places nothing (bw_host.c:318). */
    if (!cfg.pressure_block || cfg.pressure_block % SFL_WALK_STRIDE ||
        cfg.pressure_block > (2ULL << 20)) {
        fprintf(stderr, "REFUSED: --pressure-block must be a multiple of %u "
                "and at most 2M (it must fit the L2)\n", SFL_WALK_STRIDE);
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.pressure_cycles <= 0) {
        fprintf(stderr, "REFUSED: --pressure-cycles must be >= 1\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    cfg.prefill_mode = prefill_mode_parse(cfg.prefill_mode_s);
    if (cfg.prefill_mode < 0) {
        fprintf(stderr, "REFUSED: unknown --prefill \"%s\"; known: none llc "
                "sf_stale\n", cfg.prefill_mode_s);
        return exp_finish(ctx) ? 1 : 2;
    }
    /* parse_size() maps garbage to 0, which is also a legal value here, so
     * the two must be told apart: "--prefill-bytes 2Q" silently becoming
     * "no prefill" is the exact failure mode plat_cli exists to prevent. */
    if (strcmp(cfg.prefill_bytes_s, "0") == 0) {
        cfg.prefill_bytes = 0;
    } else {
        cfg.prefill_bytes = parse_size(cfg.prefill_bytes_s);
        if (!cfg.prefill_bytes) {
            fprintf(stderr, "REFUSED: cannot parse --prefill-bytes \"%s\"\n",
                    cfg.prefill_bytes_s);
            return exp_finish(ctx) ? 1 : 2;
        }
    }
    if (cfg.prefill_bytes % SFL_WALK_STRIDE) {
        fprintf(stderr, "REFUSED: --prefill-bytes must be a multiple of %u\n",
                SFL_WALK_STRIDE);
        return exp_finish(ctx) ? 1 : 2;
    }
    /* A named mode with no footprint, or a footprint with no mode, is almost
     * always a half-edited command line.  Refuse both rather than silently
     * running a cell with no prefill and labelling it f_TD = 1.875 MB. */
    if ((cfg.prefill_mode != SFL_PREFILL_NONE) != (cfg.prefill_bytes > 0)) {
        fprintf(stderr, "REFUSED: --prefill %s with --prefill-bytes %s; a "
                "prefill mode needs a non-zero footprint and vice versa\n",
                cfg.prefill_mode_s, cfg.prefill_bytes_s);
        return exp_finish(ctx) ? 1 : 2;
    }
    if (cfg.prefill_mode != SFL_PREFILL_NONE && cfg.prefill_s <= 0.0) {
        fprintf(stderr, "REFUSED: --prefill-s must be > 0\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    cfg.prefill_block = parse_size(cfg.prefill_block_s);
    /* Same ceiling as --pressure-block, and the same reason: a block whose
     * lines are no longer in the core when its demote pass runs places
     * NOTHING (bw_host.c:318).  256 KiB is the largest size measured working. */
    if (!cfg.prefill_block || cfg.prefill_block % SFL_WALK_STRIDE ||
        cfg.prefill_block > (256ULL << 10)) {
        fprintf(stderr, "REFUSED: --prefill-block must be a multiple of %u and "
                "at most 256K (bw_host.c:318 measured 4/16/32/64/256 KiB "
                "placing; bigger blocks place nothing)\n", SFL_WALK_STRIDE);
        return exp_finish(ctx) ? 1 : 2;
    }
    if (strcmp(cfg.census_target, "victim") &&
        strcmp(cfg.census_target, "pressure") &&
        strcmp(cfg.census_target, "prefill")) {
        fprintf(stderr, "REFUSED: --census-target must be victim | pressure | "
                "prefill\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (strcmp(cfg.census_target, "prefill") == 0 &&
        cfg.prefill_mode == SFL_PREFILL_NONE) {
        fprintf(stderr, "REFUSED: --census-target prefill needs a --prefill "
                "mode to sample\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    if (!cfg.host_max_ws || !cfg.host_page_size || !cfg.victim_window ||
        (cfg.host_page_size != BW_HP_1G &&
         cfg.host_page_size != BW_HP_2M &&
         cfg.host_page_size != BW_HP_4K) ||
        cfg.victim_window % SFL_LINE != 0 ||
        parse_ws_list(cfg.host_ws_list_s, &cfg.ws, &cfg.nws) != 0) {
        fprintf(stderr, "REFUSED: bad size/list option\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    const variant_t *want[SFL_NVARIANTS];
    int nwant = 0;
    {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", cfg.variants_s);
        for (char *tok = strtok(buf, ", \t\n"); tok; tok = strtok(NULL, ", \t\n")) {
            const variant_t *v = variant_by_name(tok);
            if (!v) {
                fprintf(stderr, "REFUSED: unknown variant \"%s\"; known:", tok);
                for (size_t i = 0; i < SFL_NVARIANTS; i++)
                    fprintf(stderr, " %s", SFL_VARIANTS[i].name);
                fprintf(stderr, "\n");
                return exp_finish(ctx) ? 1 : 2;
            }
            if (nwant >= (int)SFL_NVARIANTS) break;
            want[nwant++] = v;
        }
    }
    if (nwant == 0) {
        fprintf(stderr, "REFUSED: --variants selected nothing\n");
        return exp_finish(ctx) ? 1 : 2;
    }
    /* A device_* victim is seeded and probed through the traffic generator,
     * which --no-device never opens.  Refuse instead of running the cell and
     * emitting a row of zeros that reads like a measured result. */
    if (cfg.no_device) {
        for (int i = 0; i < nwant; i++)
            if (!want[i]->is_host) {
                fprintf(stderr, "REFUSED: --no-device cannot run variant %s "
                        "(it needs the FPGA traffic generator)\n",
                        want[i]->name);
                return exp_finish(ctx) ? 1 : 2;
            }
    }
    for (int i = 0; i < cfg.nws; i++) {
        if (cfg.ws[i] > cfg.host_max_ws) {
            fprintf(stderr, "REFUSED: W exceeds host-max-ws-per-core\n");
            return exp_finish(ctx) ? 1 : 2;
        }
    }

    {
        int pkg = node_package(cfg.host_node);
        if (pkg >= 0 && pkg != cfg.host_socket) {
            fprintf(stderr,
                "REFUSED: --host-node %d is on package %d, but --host-socket "
                "is %d.\n"
                "  Every CHA counter here is read per socket, so this pair "
                "would report package %d's\n"
                "  coherence traffic while the pressure ran on package %d. "
                "Pass --host-socket %d.\n",
                cfg.host_node, pkg, cfg.host_socket, cfg.host_socket, pkg, pkg);
            return exp_finish(ctx) ? 1 : 2;
        }
    }


    plat_report_csv_header(ctx->rep, SFL_CSV_HEADER);
    plat_report_kv(ctx->rep, "experiment", "sf_knee_lifetime_clst_probe");
    /* SCHEMA VERSION LIVES IN TWO PLACES: here, and as the literal first
     * field of the csv_row format in run_cell().  Change both or the manifest
     * and the rows disagree about what they are (discrimination Section 5). */
    plat_report_kv_int(ctx->rep, "schema_version", 7);
    plat_report_kv_int(ctx->rep, "host_node", cfg.host_node);
    plat_report_kv_int(ctx->rep, "host_mem_node", cfg.host_mem_node);
    plat_report_kv_int(ctx->rep, "host_page_size_bytes",
                       (long long)cfg.host_page_size);
    plat_report_kv_bool(ctx->rep, "host_contiguous_range",
                        cfg.host_contiguous_range);
    plat_report_kv_int(ctx->rep, "device_node", cfg.device_node);
    plat_report_kv_int(ctx->rep, "victim_window_bytes",
                       (long long)cfg.victim_window);
    plat_report_kv_int(ctx->rep, "victim_lines",
                       (long long)(cfg.victim_window / SFL_LINE));
    plat_report_kv_bool(ctx->rep, "no_device", cfg.no_device);
    plat_report_kv(ctx->rep, "pressure_mode", "%s",
                   sfl_walk_mode_name(cfg.pressure_mode));
    plat_report_kv_int(ctx->rep, "pressure_block_bytes",
                       (long long)cfg.pressure_block);
    plat_report_kv_int(ctx->rep, "pressure_cycles", cfg.pressure_cycles);
    plat_report_kv(ctx->rep, "prefill_mode", "%s",
                   prefill_mode_name(cfg.prefill_mode));
    plat_report_kv_int(ctx->rep, "prefill_bytes_per_core",
                       (long long)cfg.prefill_bytes);
    plat_report_kv_dbl(ctx->rep, "prefill_s", cfg.prefill_s);
    plat_report_kv_int(ctx->rep, "prefill_block_bytes",
                       (long long)cfg.prefill_block);
    plat_report_kv(ctx->rep, "mechanism_witness",
                   "CLST source=Host ip Shared->Invalid in victim PA window");

    if (ctx->dry_run) {
        printf("[dry-run] parsed %d W points, %d variants; hardware work skipped\n",
               cfg.nws, nwant);
        free(cfg.ws);
        return exp_finish(ctx);
    }

    int rc = 1;
    bw_buf_t *hbuf = NULL, *dbuf = NULL, *pbuf = NULL;
    const bw_chunk_t *pf_range = NULL;
    victim_line_t *vlines = NULL;
    uint32_t *order = NULL;
    tgen_handle_t h;
    memset(&h, 0, sizeof(h));
    int h_open = 0, workers_started = 0;
    host_ctl_t ctls[SFL_MAX_PAIRS];
    host_worker_t workers[SFL_MAX_PAIRS * 2];
    int npairs = 0, nworkers = 0;
    long long msr_1a4_before = -1;
    int uncore_pinned = 0;
    bw_h2d_t *h2d = NULL;
    plat_cha_t *cha = NULL;
    holder_t holder, coholder, witness;
    memset(&holder, 0, sizeof(holder));
    memset(&coholder, 0, sizeof(coholder));
    memset(&witness, 0, sizeof(witness));

    if (exclusivity_check(cfg.force_shared, getpid()) != 0) {
        /* --no-device does not touch the FPGA, so the singleton that check
         * really protects is no longer in play -- but it is NOT a free pass.
         * The CHA PMON boxes are a PER-SOCKET singleton, and two processes
         * programming the same socket's boxes silently overwrite each other's
         * event selects.  The check cannot tell which socket the other run is
         * on, so it still refuses and the operator decides. */
        if (cfg.no_device)
            fprintf(stderr,
                "  --no-device needs no FPGA, so that process only conflicts "
                "if it programs socket %d's CHA PMON.\n"
                "  If it is confined to the other socket, re-run with "
                "--force-shared.\n", cfg.host_socket);
        goto out;
    }

    if (cfg.max_busy_cpus >= 0) {
        int busy[256], nbusy = 0;
        if (busy_cpus_on_node(cfg.host_node, 0.25, busy, 256, &nbusy) == 0) {
            printf("[ambient] %d CPU(s) on node %d already >50%% busy\n",
                   nbusy, cfg.host_node);
            if (nbusy > cfg.max_busy_cpus) {
                fprintf(stderr,
                    "REFUSED: %d CPUs on node %d are already busy (limit %d):",
                    nbusy, cfg.host_node, cfg.max_busy_cpus);
                for (int i = 0; i < nbusy && i < 16; i++)
                    fprintf(stderr, " %d", busy[i]);
                fprintf(stderr, "\n  A competing job on this node steals "
                        "cycles from the pressure workers AND lands in the CHA\n"
                        "  counters, which have no PA filter.  Measured "
                        "2026-08-18: the residence census read 14-36 lookups\n"
                        "  per victim line instead of ~1.0.  Wait for the other "
                        "job, confine it to the other socket, or pass\n"
                        "  --max-busy-cpus -1 if you accept the contamination.\n");
                goto out;
            }
        }
    }

    cpu_pair_t pairs[SFL_MAX_PAIRS];
    if (cfg.host_cpu_pairs) {
        if (parse_cli_pairs(cfg.host_cpu_pairs, pairs, SFL_MAX_PAIRS, &npairs) != 0 ||
            verify_cli_pairs(pairs, npairs) != 0) {
            fprintf(stderr, "REFUSED: bad --host-cpu-pairs\n");
            goto out;
        }
    } else if (discover_pairs(cfg.host_node, pairs, SFL_MAX_PAIRS, &npairs) != 0) {
        fprintf(stderr, "REFUSED: cannot discover host CPU pairs on node %d\n",
                cfg.host_node);
        goto out;
    }
    if (cfg.expect_pairs > 0 && npairs != cfg.expect_pairs) {
        fprintf(stderr, "REFUSED: expected %d pairs, found %d\n",
                cfg.expect_pairs, npairs);
        goto out;
    }

    /* The holder core's SMT pair leaves the pressure set in EVERY variant, so
     * every variant sees byte-identical pressure topology (the only intended
     * difference is where the victim lines live).  The CO-HOLDER's pair leaves
     * it too, and it leaves unconditionally — not only when host_s2 is on the
     * variant list — because a pressure set that changes size with the variant
     * list would make two runs of this binary incomparable for a reason that
     * has nothing to do with the victim. */
    if (npairs < 4) {
        fprintf(stderr, "REFUSED: need at least 4 physical cores\n");
        goto out;
    }
    if (cfg.holder_cpu < 0)     cfg.holder_cpu    = pairs[npairs - 1].cpu[0];
    if (cfg.co_holder_cpu == -1) cfg.co_holder_cpu = pairs[npairs - 2].cpu[0];
    if (cfg.witness_cpu == -1)   cfg.witness_cpu   = pairs[npairs - 3].cpu[0];
    {
        /* Three distinct PHYSICAL cores, all three out of the pressure set in
         * EVERY variant:
         *   holder     builds and probes the victim
         *   co-holder  host_s2's second sharer
         *   witness    the census's THIRD PARTY
         *
         * The witness has to be a third core, not the co-holder: in host_s2 the
         * co-holder is itself a sharer, so asking it to read the window again
         * hits its own L1 and the CHA never sees the lookup (measured
         * 2026-08-18: 35 ns, ~0 counts, verdict MISMATCH). They must also be
         * three separate PHYSICAL cores — SMT siblings share an L2, so a
         * sibling pair cannot make a line S in two private caches
         * (project_two_core_host_s_default).
         *
         * All three leave the pressure set unconditionally, not only when the
         * variant that needs them is on the list, so the pressure topology is
         * a property of the binary and not of --variants. */
        struct { const char *tag; int cpu; } res[3] = {
            { "holder",    cfg.holder_cpu },
            { "co-holder", cfg.co_holder_cpu },
            { "witness",   cfg.witness_cpu },
        };
        for (int k = 0; k < 3; k++) {
            if (res[k].cpu < 0) continue;
            int p = -1;
            for (int i = 0; i < npairs; i++)
                if (pairs[i].cpu[0] == res[k].cpu ||
                    pairs[i].cpu[1] == res[k].cpu) { p = i; break; }
            if (p < 0) {
                fprintf(stderr, "REFUSED: --%s-cpu %d is not a free physical "
                        "core on node %d (already reserved, or not on the "
                        "node)\n", res[k].tag, res[k].cpu, cfg.host_node);
                goto out;
            }
            printf("[%s] cpu %d (pair [%d,%d] out of the pressure set)\n",
                   res[k].tag, res[k].cpu, pairs[p].cpu[0], pairs[p].cpu[1]);
            for (int i = p; i < npairs - 1; i++) pairs[i] = pairs[i + 1];
            npairs--;
        }
    }
    printf("[pressure] %d pairs / %d threads\n", npairs, npairs * 2);
    for (int i = 0; i < nwant; i++) {
        if (want[i]->needs_co && cfg.co_holder_cpu < 0) {
            fprintf(stderr, "REFUSED: variant %s needs a co-holder, but "
                    "--co-holder-cpu is disabled\n", want[i]->name);
            goto out;
        }
    }

    /* Read the HW-prefetcher MSR BEFORE any worker thread can change it. The
     * pressure walk is a sequential stream, so this bit field decides both how
     * much of W is actually resident and how fast the stream cycles — i.e. it
     * moves the very axis this experiment measures. Runs before 2026-08-18 did
     * not record it and therefore cannot be compared against these. */
    {
        int fd = -1;
        if (open_msr_fd(&fd, (uint32_t)cfg.holder_cpu) == 0) {
            msr_1a4_before = (long long)read_msr(fd, 0x1a4);
            close(fd);
        }
        printf("[prefetch] MSR 0x1a4 = %#llx before the run; policy = %s\n",
               msr_1a4_before,
               !cfg.no_prefetch ? "leave as found"
               : strcmp(cfg.pf_scope, "all") == 0
                   ? "disable on the pressure workers AND the probe cores"
                   : "disable on the PROBE CORES ONLY (pressure stays prefetched)");
    }

    /* Flag the CALL, not its return: pin_uncore() returns -1 when only ONE of
     * the two package writes failed, and that half-changed state still has to
     * be restored. */
    if (cfg.pin_uncore) { (void)pin_uncore(1); uncore_pinned = 1; }

    /* hdm_discover() reads sysfs and libnuma only -- no BAR, no TGEN -- so it
     * runs under --no-device too, and the "victim is provably outside the HDM
     * window" proof below stays armed.  Skipping it there would drop a real
     * safety gate for no reason: the victim buffer still must not land in
     * device memory, whoever is driving it. */
    int hdm_node = -1;
    (void)hdm_discover(&hdm_node);

    size_t host_total_bytes = (size_t)cfg.host_max_ws * (size_t)npairs;
    hbuf = bw_alloc(host_total_bytes, cfg.host_mem_node,
                    (size_t)cfg.host_page_size);
    /* The victim window.  With the FPGA it must sit on the node the device
     * reaches (--device-node); without it there is no device, so it belongs
     * next to the rest of the host-only run on --host-mem-node. */
    dbuf = bw_alloc((size_t)SFL_HP,
                    cfg.no_device ? cfg.host_mem_node : cfg.device_node,
                    SFL_HP);
    if (!hbuf || !dbuf) {
        fprintf(stderr, "REFUSED: buffer allocation failed\n");
        goto out;
    }
    bw_buf_describe(hbuf, "host-pressure");
    bw_buf_describe(dbuf, cfg.no_device ? "host-victim" : "device-victim");
    if (!pa_disjoint(hbuf, dbuf)) {
        fprintf(stderr, "REFUSED: host and victim PA ranges overlap\n");
        goto out;
    }
    if (hdm_node >= 0 && bw_buf_pa_outside_node(dbuf, hdm_node) != 1) {
        fprintf(stderr, "REFUSED: cannot prove host-DRAM victim is outside HDM\n");
        goto out;
    }

    const bw_chunk_t *host_range = NULL;
    for (int i = 0; i < hbuf->nchunks; i++) {
        if (hbuf->chunks[i].bytes >= host_total_bytes) {
            host_range = &hbuf->chunks[i];
            break;
        }
    }
    if (cfg.host_contiguous_range && !host_range) {
        fprintf(stderr, "REFUSED: host pressure needs one PA-contiguous run "
                "of %zu bytes; largest run is %zu bytes\n",
                host_total_bytes, hbuf->max_chunk_bytes);
        goto out;
    }
    if (!host_range) {
        /* MEASURED 2026-08-18: this fallback is NOT cosmetic.  A run whose
         * pressure buffer came back as 64 scattered 2 MiB chunks produced
         * 300x fewer SF_EVICTIONs at the same W and the same host bandwidth
         * than a run that got one contiguous 128 MiB run — the PA bits above
         * the page offset feed the PA->CHA hash, so fragmentation reshapes
         * the per-CHA load and moves the whole sub-capacity part of the
         * curve.  Cells within one run stay comparable; cells across runs
         * with different chunking do NOT.  Pass --host-contiguous-range to
         * refuse instead. */
        host_range = &hbuf->chunks[0];
        fprintf(stderr,
            "[warn] pressure buffer is FRAGMENTED: largest PA run is %zu bytes, "
            "need %zu.\n"
            "  Falling back to chunk 0.  Sub-capacity eviction rates from this "
            "run are NOT comparable\n"
            "  to a run that got a contiguous range (measured: 300x at "
            "2.75 MB/CHA).  Use --host-contiguous-range to refuse.\n",
            hbuf->max_chunk_bytes, host_total_bytes);
    }

    /* ---- Prefill buffer -------------------------------------------------
     * A THIRD range, disjoint from both the pressure buffer and the victim.
     * Same page size and the same contiguity rule as the pressure buffer:
     * the PA bits above the page offset feed the PA->CHA hash, so a
     * fragmented prefill would spread over the CHAs differently from the
     * pressure it is supposed to be competing with. */
    if (cfg.prefill_mode != SFL_PREFILL_NONE) {
        size_t pf_total = (size_t)cfg.prefill_bytes * (size_t)npairs;
        pbuf = bw_alloc(pf_total, cfg.host_mem_node, (size_t)cfg.host_page_size);
        if (!pbuf) {
            fprintf(stderr, "REFUSED: prefill buffer allocation failed "
                    "(%zu bytes)\n", pf_total);
            goto out;
        }
        bw_buf_describe(pbuf, "prefill");
        if (!pa_disjoint(pbuf, hbuf) || !pa_disjoint(pbuf, dbuf)) {
            fprintf(stderr, "REFUSED: prefill PA range overlaps the pressure "
                    "buffer or the victim\n");
            goto out;
        }
        for (int i = 0; i < pbuf->nchunks; i++)
            if (pbuf->chunks[i].bytes >= pf_total) {
                pf_range = &pbuf->chunks[i];
                break;
            }
        if (cfg.host_contiguous_range && !pf_range) {
            fprintf(stderr, "REFUSED: prefill needs one PA-contiguous run of "
                    "%zu bytes; largest run is %zu bytes\n",
                    pf_total, pbuf->max_chunk_bytes);
            goto out;
        }
        if (!pf_range) {
            pf_range = &pbuf->chunks[0];
            fprintf(stderr, "[warn] prefill buffer is FRAGMENTED: largest PA "
                    "run is %zu bytes, need %zu.\n"
                    "  Falling back to chunk 0.  The prefill's per-CHA spread "
                    "is then not comparable to the\n"
                    "  pressure's.  Use --host-contiguous-range to refuse.\n",
                    pbuf->max_chunk_bytes, pf_total);
        }
        plat_report_kv_int(ctx->rep, "prefill_pa_base",
                           (long long)pf_range->phys);
        plat_report_kv_int(ctx->rep, "prefill_chunk_bytes",
                           (long long)pf_range->bytes);
        plat_report_kv_int(ctx->rep, "prefill_range_bytes",
                           (long long)pf_total);
    }

    if (collect_victim_lines(dbuf, cfg.victim_window, &vlines,
                             &(uint64_t){0}) != 0) {
        fprintf(stderr, "REFUSED: cannot collect victim line list\n");
        goto out;
    }
    uint64_t nlines = cfg.victim_window / SFL_LINE;
    order = malloc((size_t)nlines * sizeof(*order));
    if (!order) goto out;
    for (uint64_t i = 0; i < nlines; i++) order[i] = (uint32_t)i;
    shuffle_u32(order, (uint32_t)nlines, 0x535f6c696665ULL);

    if (!cfg.no_device) {
        if (avmm_check_version(cfg.bdf) != 0 || tgen_open(&h, cfg.bdf) != 0) {
            fprintf(stderr, "REFUSED: FPGA BAR unavailable for %s\n", cfg.bdf);
            goto out;
        }
        h_open = 1;
    } else {
        printf("[no-device] host-only: no BAR, no TGEN, no CLST, no H2D PMON; "
               "victim on node %d, cold purge is a host CLFLUSH pass\n",
               cfg.host_mem_node);
    }

    if (!cfg.no_device && strcmp(cfg.h2d_witness, "off") != 0) {
        h2d = bw_h2d_open(cfg.host_socket);
        if (!h2d) fprintf(stderr, "[warn] H2D PMON unavailable\n");
    }

    memset(ctls, 0, sizeof(ctls));
    memset(workers, 0, sizeof(workers));
    nworkers = host_spawn(workers, ctls, pairs, npairs,
                          (const char *)host_range->virt, cfg.host_max_ws,
                          pf_range ? (const char *)pf_range->virt : NULL,
                          cfg.prefill_bytes,
                          cfg.pressure_block, cfg.prefill_block,
                          (uint32_t)cfg.pressure_cycles,
                          cfg.no_prefetch && strcmp(cfg.pf_scope, "all") == 0);
    if (nworkers < 0) {
        fprintf(stderr, "REFUSED: host worker spawn failed\n");
        goto out;
    }
    workers_started = 1;

    /* Holder thread: spawned in every variant so the CPU picture is identical;
     * it only touches the victims when a host variant commands it. */
    holder.cpu = cfg.holder_cpu;
    holder.vlines = vlines;
    holder.order = order;
    holder.nlines = nlines;
    holder.demote_block = cfg.demote_block;
    holder.no_prefetch = cfg.no_prefetch;
    if (pthread_create(&holder.thr, NULL, holder_fn, &holder) != 0) {
        fprintf(stderr, "REFUSED: holder spawn failed\n");
        goto out;
    }
    while (!holder.ready) _mm_pause();

    {
        struct { holder_t *h; int cpu; const char *tag; } aux[2] = {
            { &coholder, cfg.co_holder_cpu, "co-holder" },
            { &witness,  cfg.witness_cpu,   "witness"   },
        };
        for (int k = 0; k < 2; k++) {
            if (aux[k].cpu < 0) continue;
            aux[k].h->cpu = aux[k].cpu;
            aux[k].h->vlines = vlines;
            aux[k].h->order = order;
            aux[k].h->nlines = nlines;
            aux[k].h->demote_block = cfg.demote_block;
            aux[k].h->no_prefetch = cfg.no_prefetch;
            if (pthread_create(&aux[k].h->thr, NULL, holder_fn, aux[k].h) != 0) {
                fprintf(stderr, "REFUSED: %s spawn failed\n", aux[k].tag);
                goto out;
            }
            while (!aux[k].h->ready) _mm_pause();
        }
    }

    if (cfg.cha_pmon) {
        cha = plat_cha_open(PLAT_CHA_SOCKETS);
        if (!cha) {
            fprintf(stderr, "[warn] plat_cha_open failed — cha columns empty\n");
        } else {
            int nact = plat_cha_program(cha, SFL_CHA_EVTS, SFL_NSLOTS);
            if (nact <= 0) {
                fprintf(stderr, "[warn] plat_cha_program failed (%d)\n", nact);
                plat_cha_close(cha);
                cha = NULL;
            } else {
                printf("[cha] armed %d CHA(s) over the exposure window\n", nact);
            }
        }
    }

    char pairs_json[2048];
    size_t off = 0;
    off += (size_t)snprintf(pairs_json, sizeof(pairs_json), "[");
    for (int i = 0; i < npairs && off < sizeof(pairs_json) - 64; i++)
        off += (size_t)snprintf(pairs_json + off, sizeof(pairs_json) - off,
                                "%s[%d,%d]", i ? "," : "",
                                pairs[i].cpu[0], pairs[i].cpu[1]);
    snprintf(pairs_json + off, sizeof(pairs_json) - off, "]");
    plat_report_kv_int(ctx->rep, "host_physical_cores", npairs);
    plat_report_kv_int(ctx->rep, "host_threads", npairs * 2);
    plat_report_kv(ctx->rep, "host_cpu_pairs", "%s", pairs_json);
    plat_report_kv_int(ctx->rep, "host_pressure_pa_base",
                       (long long)host_range->phys);
    plat_report_kv_int(ctx->rep, "host_pressure_range_bytes",
                       (long long)host_total_bytes);
    plat_report_kv_int(ctx->rep, "host_pressure_chunk_bytes",
                       (long long)host_range->bytes);
    plat_report_kv_int(ctx->rep, "victim_pa_base", (long long)vlines[0].pa);
    plat_report_kv_bool(ctx->rep, "pa_disjoint", 1);
    if (hdm_node >= 0) plat_report_kv_int(ctx->rep, "hdm_node", hdm_node);
    plat_report_kv(ctx->rep, "variants", "%s", cfg.variants_s);
    plat_report_kv_int(ctx->rep, "holder_cpu", cfg.holder_cpu);
    plat_report_kv_int(ctx->rep, "co_holder_cpu", cfg.co_holder_cpu);
    plat_report_kv_int(ctx->rep, "witness_cpu", cfg.witness_cpu);
    plat_report_kv_int(ctx->rep, "pressure_pairs", npairs);
    plat_report_kv_bool(ctx->rep, "cha_pmon", cha != NULL);
    plat_report_kv_int(ctx->rep, "demote_block_bytes",
                       (long long)cfg.demote_block);
    plat_report_kv_int(ctx->rep, "msr_1a4_before_run", msr_1a4_before);
    plat_report_kv_bool(ctx->rep, "no_prefetch", cfg.no_prefetch);

    plat_report_kv_int(ctx->rep, "max_busy_cpus", cfg.max_busy_cpus);
    plat_report_kv(ctx->rep, "prefetch_scope", "%s", cfg.pf_scope);

    const char *run_id = ctx->out_dir ? strrchr(ctx->out_dir, '/') : NULL;
    run_id = run_id ? run_id + 1 : (ctx->out_dir ? ctx->out_dir : "stdout");

    /* Phase 0a — what does a private / LLC / DRAM read cost right now, and did
     * CLDEMOTE land?  Must precede the ladder: its cuts are what turns a
     * host_llc probe latency into a residence verdict. */
    if (cfg.band_cal) {
        /* The cuts are needed by ANY reader that classifies a latency into
         * priv / LLC / DRAM -- the host_llc victim, and equally the `llc`
         * prefill's survival sample.  Arm E runs `--variants host_e --prefill
         * llc`: no SEED_DEMOTE variant, but it needs the cuts, and skipping
         * the calibration there silently emptied prefill_frac_* for the whole
         * ladder. */
        /* ANY host arm consumes the cuts -- run_cell() calls band_split()
         * for every is_host variant, and drop_of() prefers drop_resident
         * over the legacy hit rate whenever the columns are filled.  So does
         * the `llc` prefill's survival sample.  Gating on host_llc alone left
         * `--variants host_e` (Arm E) with empty band columns and silently
         * demoted its whole ladder to the legacy metric. */
        int needs_cuts = (cfg.prefill_mode == SFL_PREFILL_LLC);
        for (int i = 0; i < nwant; i++)
            if (want[i]->is_host) needs_cuts = 1;
        if (!needs_cuts)
            printf("[bandcal] skipped: no host variant and no llc prefill\n");
        else if (band_cal(ctx, &cfg, &h, dbuf, vlines, nlines, order,
                          &holder) != 0)
            fprintf(stderr, "[bandcal] FAILED — band columns stay empty\n");
    }
    plat_report_kv_int(ctx->rep, "band_ref_priv_ns", cfg.ref_priv_ns);
    plat_report_kv_int(ctx->rep, "band_ref_llc_ns", cfg.ref_llc_ns);
    plat_report_kv_int(ctx->rep, "band_ref_dram_ns", cfg.ref_dram_ns);
    plat_report_kv_int(ctx->rep, "band_t_pl_ns", cfg.band_t_pl_ns);
    plat_report_kv_int(ctx->rep, "band_t_ld_ns", cfg.band_t_ld_ns);
    plat_report_kv_bool(ctx->rep, "cldemote_lands", cfg.cldemote_ok);
    if (cfg.prefill_mode == SFL_PREFILL_LLC &&
        !(cfg.band_t_pl_ns && cfg.band_t_ld_ns))
        fprintf(stderr, "[warn] --prefill llc without band cuts: the "
                "prefill_frac_* columns will be EMPTY for every cell.\n"
                "  The survival readout needs band calibration; run with "
                "--band-cal 1 (and check cldemote_lands).\n");

    /* Phase 0b — where does each variant's victim actually live?  The gate the
     * cliff comparison rests on: two victims that read identically here are
     * not two residence classes, whatever their cliffs do. */
    if (cfg.census && strcmp(cfg.census_target, "victim") == 0)
        (void)census(ctx, &cfg, &h, dbuf, vlines, nlines, order, want, nwant,
                     &holder, &coholder, &witness, cha);
    else if (cfg.census && cha)
        census_streams(ctx, &cfg, ctls, npairs, workers, nworkers, host_range,
                       pf_range, &witness, cha);
    else if (cfg.census)
        fprintf(stderr, "[censusQ] skipped: --census-target %s needs CHA "
                "PMON\n", cfg.census_target);

    /* Phase 1 — the ladder. */
    int order_index = 0;
    for (int rep = 1; rep <= cfg.reps; rep++) {
        int asc = rep % 2;
        for (int wi = 0; wi < cfg.nws; wi++) {
            int idx = asc ? wi : (cfg.nws - 1 - wi);
            /* Rotate which variant leads each rung so none of them always
             * inherits another's cache aftermath. */
            for (int a = 0; a < nwant; a++) {
                const variant_t *v = want[(a + rep) % nwant];
                order_index++;
                (void)run_cell(ctx, &cfg, &h, dbuf, vlines, nlines, order,
                               ctls, npairs, workers, nworkers, h2d, run_id,
                               rep, order_index, cfg.ws[idx], v, &holder,
                               &coholder, &witness, pf_range, cha);
            }
        }
    }

    rc = 0;

out:
    if (workers_started) host_quit(ctls, npairs, workers, nworkers);
    holder_quit(&holder);
    holder_quit(&coholder);
    holder_quit(&witness);
    if (cha) plat_cha_close(cha);
    if (h2d) bw_h2d_close(h2d);
    if (h_open) tgen_close(&h);
    /* Only unpin if WE pinned.  Every refusal above this point reaches the
     * out: label, and MSR 0x620 is machine-wide: restoring a pin we never
     * took would unpin the uncore under whatever else is running. */
    if (uncore_pinned) (void)pin_uncore(0);
    free(order);
    free(vlines);
    bw_free(pbuf);
    bw_free(dbuf);
    bw_free(hbuf);
    free(cfg.ws);
    int frc = exp_finish(ctx);
    return rc ? rc : frc;
}
