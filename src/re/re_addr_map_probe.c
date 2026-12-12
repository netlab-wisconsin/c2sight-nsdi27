/**
 * File: src/re/re_addr_map_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Nail the SPR address decomposition on THIS die: which CHA slice a
 *   physical address homes to, and which set inside that slice it lands in.
 *   Execution of doc/writing/appendix/bg_spr_coherence/re_tests/specs/
 *   sf_set_index_nail.md; results are owned by
 *   doc/opened_issues/spr_pa_mapping_and_llc_sf_sharing.md (Section 4).
 *
 *   WHY. The existing local-SF "~24 apparent ways" is CAPACITY-NORMALIZED
 *   (44-48 MiB / (16 CHA x 2048 set x 64 B)), not a per-set associativity: a
 *   random line is congruent with a victim with probability
 *   ~1/(n_slice x n_set) ~ 1/32768, so no small group ever formed and every
 *   target came back `aggregate_capacity`. Knowing (slice, set) raises that
 *   density to ~1 and turns the way count into a ~24-line ramp. This probe
 *   produces the two predicates that unlock it.
 *
 *   HOST-ONLY. No BAR, no traffic generator, no HDM, no device. One 1 GiB
 *   hugepage on one NUMA node, one socket's cores.
 *
 *   THREE MODES
 *   ------------
 *   --mode slice-scan   Section 5a. One 1 GiB page pins PA[63:30]; flip
 *                       PA[6] .. PA[29] one bit at a time from the page base
 *                       and read the landing CHA per flip (freeze-shutter
 *                       PMON, argmax of REQUESTS.READS over the socket's
 *                       slices). That is the delta table. Then TEST whether
 *                       the flips COMPOSE by XOR: every two-bit combination
 *                       plus a batch of random multi-bit offsets, predicted
 *                       vs measured. Linear => cha_of() is a pure computation
 *                       for the rest of the run; non-linear => the measured
 *                       table stands and every consumer must measure the
 *                       lines it uses (which set-nail does regardless).
 *
 *   --mode set-nail     Section 5b, the main event. Pick a victim line v.
 *                       Enumerate its predicted congruent set
 *                       C = { id : set_of(id) == set_of(v) and
 *                                  cha_of(id) == cha_of(v) },
 *                       VERIFY every member by direct PMON measurement (so
 *                       the result does not inherit the model's errors), and
 *                       ramp the number of congruent lines held private-E on
 *                       helper cores while probing v. Three arms, and the
 *                       verdict needs all three:
 *                         forward  C                     -> must evict
 *                         ctrl A   same slice, other set -> must stay ~0
 *                         ctrl B   same set, other slice -> must stay ~0
 *                       plus an empty-group control at N = 0.
 *
 *                       Then the per-bit congruence scan that actually pins
 *                       the set-index BITS rather than assuming PA[16:6]:
 *                       for each bit b, take v_b = v XOR (1<<b) and test two
 *                       groups against it --
 *                         C_b  (v_b's own set, v_b's slice) -> positive
 *                              control, must evict for every b;
 *                         C_v  (v's set, v_b's slice)       -> evicts IFF
 *                              flipping b did NOT change the set.
 *                       The bits where C_v stops evicting ARE the set index.
 *                       A high bit that also stops it is a bit hashed INTO
 *                       the set index -- the case Kim et al. say does not
 *                       occur on SPR, tested here rather than assumed.
 *
 *   --mode all          slice-scan then set-nail, one 1 GiB page, one report.
 *
 *   READ-OUT DISCIPLINE (spec Section 5c/6). Local-SF replacement has not been
 *   shown to be LRU on this rig, so the FORWARD ramp is reported as a curve
 *   and fitted (p_evict(N) = 1 - exp(-(N-theta)/N_fit)) by the analyzer --
 *   this binary never prints a "ways" number. The CONTROLS are the hard part
 *   of the verdict: a different set or a different slice must not touch the
 *   victim whatever the replacement policy is.
 *
 *   L2 NESTING, baked in. SPR L2 is 2 MiB / 16-way / 2048 set and its
 *   nominal set index is also PA[16:6], so congruent lines nominally share
 *   ONE L2 set. A helper holding more than a few would evict them from its
 *   own L2 before they ever reached the SF, manufacturing a flat ramp. Each
 *   helper therefore holds at most AM_L2_SET_CAP lines, and the run refuses
 *   to start when the helper count cannot carry --ramp-max under that cap.
 *   The census phase measures the real occupancy instead of trusting it.
 *
 *   OUTPUT. Human tables + `PT key=value` machine lines on stdout, and under
 *   --out-dir: csv/slice_scan.csv, csv/set_nail.csv, csv/bit_scan.csv,
 *   csv/census.csv, raw/run.log, and addr_map.txt -- the saved predicate pair
 *   (include/platform/plat_addr_map.h) that the Section 19 way ramp loads
 *   instead of re-measuring. The analyzer is python/re/analyze_addr_map.py.
 *
 *   Usage:
 *     sudo bin/re_addr_map_probe --mode all --socket 1 --node 2 \
 *          --holder-cpu 32 --helper-cpus 33-63 --out-dir log/addr_map/run1
 */
#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "exp.h"
#include "am_tier.h"
#include "am_xstruct.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define LINE            64u
#define GIB             (1024ULL * 1024 * 1024)
#define AM_MAX_WORKERS  64
#define AM_MAX_RAMP     256    /* hard cap on lines held at once            */
#define AM_MAX_REPS     255
#define AM_L2_SET_CAP   12     /* lines of ONE L2 set per helper (16-way L2) */
#define AM_MAX_STEPS    64
#define AM_MAX_DREPS    4096   /* evict-dest trials per (victim, N)          */

/* ---------------------------------------------------------- reporting ----- */

static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;
static volatile uint64_t G_SINK = 0;

static void say(const char *fmt, ...)
{
    va_list ap;
    char buf[4096];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    plat_report_say(G_REP, "%s", buf);
    if (G_LOG) fputs(buf, G_LOG);
}

static void pt(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    say("PT %s\n", buf);
}

static FILE *csv_open(exp_ctx_t *ctx, const char *name, const char *hdr)
{
    if (!ctx->out_dir) return NULL;
    char dir[1024], path[1280];
    snprintf(dir, sizeof dir, "%s/csv", ctx->out_dir);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "[re_addr_map] csv open failed: %s\n", path); return NULL; }
    fputs(hdr, f);
    return f;
}

/* The project CFLAGS carry no -mcldemote. */
static inline void cl_demote(const volatile void *p)
{
    __asm__ __volatile__("cldemote (%0)" :: "r"(p) : "memory");
}

/* ------------------------------------------------------------ options ----- */

static const char *g_mode        = "all";
static int         g_socket      = 1;
static int         g_node        = 2;
static int         g_holder_cpu  = 32;
static const char *g_helpers     = NULL;   /* NULL -> physical cores of --socket minus holder */
static int         g_census_cpu  = -1;     /* -1 -> last helper                 */
static int         g_khammer     = 1500;   /* load+CLFLUSH iterations per CHA probe */
static int         g_scan_reps   = 3;      /* majority vote per scanned address */
static int         g_pair_bits   = 1;      /* 1 -> test every two-bit combination */
static int         g_rand_probes = 128;    /* random multi-bit composition tests */
static long long   g_victim_id   = -1;     /* -1 -> auto (first clean victim)   */
static int         g_victims     = 4;      /* victims swept in set-nail         */
static int         g_ramp_max    = 48;
static int         g_ramp_step   = 1;      /* ladder step above 14 (diagnostic)  */
static int         g_ramp_reps   = 31;
static int         g_bit_scan    = 1;
static int         g_bit_n       = 40;     /* group size used by the bit scan   */
static int         g_census      = 1;
static int         g_census_n    = 24;
static int         g_census_holds = 1;   /* HOLD broadcasts before the read  */
static const char *g_pressure    = "sf";   /* sf = private-E | llc = cldemote   */
static const char *g_victim_state = "sf";  /* sf = victim private-E | llc = victim also cldemoted */
static const char *g_map_in      = NULL;   /* load a map instead of measuring   */
static int         g_verify_max  = 4096;   /* candidates measured per enumeration */
static const char *g_label       = "run";
static const char *g_dest_n      = "0,12,20,24,25,26,31"; /* evict-dest ladder */
static int         g_dest_reps   = 255;    /* trials per (victim, N)           */
static int         g_dest_census = 1;      /* run the shuttered LLC_LOOKUP rail */
static int         g_dest_creps  = 32;     /* census reads per census point    */
static int         g_dest_settle = 0;      /* us between the eviction and the probe */
/* xstruct (doc/specs/2026-08-23-ed-td-floating-ways-ds.zh.md). m = TD
 * occupants installed before the pressure, n = ED occupants. The n ladder is
 * dense over 12..26 because the whole verdict is whether the LLC victims
 * start dying BEFORE the known 24-way ED cliff or exactly at it. */
static const char *g_xs_m        = "1,5,10,15";
static const char *g_xs_n        = "0,3,6,9,12-26,28,31,35,39,43";
static int         g_xs_reps     = 255;
static const char *g_xs_fill     = "demote";  /* demote (LLC_E) | shared (LLC_S) */
static int         g_xs_census   = 1;
static int         g_xs_creps    = 16;
static const char *g_xs_census_n = "0,24,25,31";

static const plat_opt_t OPTS[] = {
    { "mode",        PLAT_OPT_STR, &g_mode,       "slice-scan | set-nail | all | evict-dest | scan-dest | xstruct | scan-xstruct" },
    { "socket",      PLAT_OPT_INT, &g_socket,     "package whose CHA slices are read (holder+helpers live here)" },
    { "node",        PLAT_OPT_INT, &g_node,       "NUMA node for the 1 GiB window (an SNC node of --socket)" },
    { "holder-cpu",  PLAT_OPT_INT, &g_holder_cpu, "core that holds and probes the victim, and runs the CHA hammer" },
    { "helper-cpus", PLAT_OPT_STR, &g_helpers,    "cores holding the congruent group (default: physical cores of --socket minus holder)" },
    { "census-cpu",  PLAT_OPT_INT, &g_census_cpu, "third core for the read-only LLC_LOOKUP census (default: last helper)" },
    { "khammer",     PLAT_OPT_INT, &g_khammer,    "load+CLFLUSH iterations per PA->CHA measurement (default 1500)" },
    { "scan-reps",   PLAT_OPT_INT, &g_scan_reps,  "repeats per scanned address, majority vote (default 3)" },
    { "pair-bits",   PLAT_OPT_INT, &g_pair_bits,  "slice-scan: 1 = test every two-bit XOR composition (default 1)" },
    { "rand-probes", PLAT_OPT_INT, &g_rand_probes,"slice-scan: random multi-bit composition tests (default 128)" },
    { "victim-id",   PLAT_OPT_U64, &g_victim_id,  "set-nail: first victim line id inside the 1 GiB page (default: auto)" },
    { "victims",     PLAT_OPT_INT, &g_victims,    "set-nail: victims swept (default 4)" },
    { "ramp-max",    PLAT_OPT_INT, &g_ramp_max,   "set-nail: largest congruent group held (default 48)" },
    { "ramp-step",   PLAT_OPT_INT, &g_ramp_step,  "set-nail: ladder step above N=14 (default 1; raise it to reach a large --ramp-max inside the 64-point cap)" },
    { "ramp-reps",   PLAT_OPT_INT, &g_ramp_reps,  "set-nail: independent trials per ramp point (default 31)" },
    { "bit-scan",    PLAT_OPT_INT, &g_bit_scan,   "set-nail: run the per-bit set-index scan (default 1)" },
    { "bit-n",       PLAT_OPT_INT, &g_bit_n,      "set-nail: group size used by the per-bit scan (default 40)" },
    { "census",      PLAT_OPT_INT, &g_census,     "set-nail: run the read-only LLC_LOOKUP census (default 1)" },
    { "census-n",    PLAT_OPT_INT, &g_census_n,   "set-nail: group size the census inspects (default 24)" },
    { "census-holds",PLAT_OPT_INT, &g_census_holds,"set-nail: HOLD broadcasts issued before each census read (default 1)" },
    { "pressure",    PLAT_OPT_STR, &g_pressure,   "set-nail: sf (private-E, ED pressure) | llc (cldemote, TD pressure)" },
    { "victim-state",PLAT_OPT_STR, &g_victim_state,"victim start state: e (private-E, alias sf, default) | m (dirty, store) | llc (also cldemoted -- the same-type control against --pressure llc)" },
    { "map-in",      PLAT_OPT_STR, &g_map_in,     "set-nail: load addr_map.txt instead of measuring the slice map" },
    { "verify-max",  PLAT_OPT_INT, &g_verify_max, "set-nail: max candidates measured per enumeration (default 4096)" },
    { "dest-n",      PLAT_OPT_STR, &g_dest_n,     "evict-dest: pressure ladder, a cpu-list style N list (default 0,12,20,24,25,26,31)" },
    { "dest-reps",   PLAT_OPT_INT, &g_dest_reps,  "evict-dest: trials per (victim, N) (default 255)" },
    { "dest-census", PLAT_OPT_INT, &g_dest_census,"evict-dest: run the shuttered LLC_LOOKUP rail (default 1)" },
    { "dest-census-reps", PLAT_OPT_INT, &g_dest_creps, "evict-dest: census reads per census point (default 32)" },
    { "dest-settle-us", PLAT_OPT_INT, &g_dest_settle, "evict-dest: us to wait between the pressure and the probe read -- does the line STAY where it landed? (default 0)" },
    { "xs-m",        PLAT_OPT_STR, &g_xs_m,       "xstruct: TD-occupant ladder, a cpu-list style m list (default 1,5,10,15)" },
    { "xs-n",        PLAT_OPT_STR, &g_xs_n,       "xstruct: ED-occupant ladder, a cpu-list style n list (default 0,3,6,9,12-26,28,31,35,39,43)" },
    { "xs-reps",     PLAT_OPT_INT, &g_xs_reps,    "xstruct: trials per (target, m, n) (default 255)" },
    { "xs-fill",     PLAT_OPT_STR, &g_xs_fill,    "xstruct: how the m victims enter the LLC -- demote (holder CLDEMOTE, LLC_E) | shared (two reserved helpers read them, LLC_S)" },
    { "xs-census",   PLAT_OPT_INT, &g_xs_census,  "xstruct: run the shuttered LLC_LOOKUP rail (default 1)" },
    { "xs-census-reps", PLAT_OPT_INT, &g_xs_creps, "xstruct: census reads per (m, n, role) point (default 16)" },
    { "xs-census-n", PLAT_OPT_STR, &g_xs_census_n,"xstruct: n rungs the census inspects (default 0,24,25,31)" },
    { "label",       PLAT_OPT_STR, &g_label,      "free-form run label recorded in the manifest" },
    { NULL, 0, NULL, NULL }
};

static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1, .unfreeze_pmon = 1 };

/* --------------------------------------------------------- PMON slots ----- */

/* Slot 0 is the slice locator. REQUESTS.READS counts at the HOME CHA of a
 * read, which is the definition of "the slice this PA belongs to"; that is
 * also the event McCalpin's measurement uses. TOR_INSERTS.IA counts at the
 * CHA that serves the requesting core and is carried as an independent
 * witness -- when the two disagree on a line, the line is not localized and
 * the run says so rather than picking one. */
enum { SL_REQ_RD = 0, SL_TOR_IA, SL_NSLOT_SCAN };
static const plat_cha_evt_t EVT_SCAN[PLAT_CHA_SLOTS] = {
    { "REQ_RD", CHA_EV_REQUESTS,     REQUESTS_PMON_UMASK_READS, 0 },
    { "TOR_IA", CHA_EV_TOR_INSERTS,  TOR_UMASK_IA, (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { "REQ_RD2",CHA_EV_REQUESTS,     REQUESTS_PMON_UMASK_READS, 0 },
    { "TOR_IA2",CHA_EV_TOR_INSERTS,  TOR_UMASK_IA, (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
};

/* LLC_LOOKUP 0x34 state bits; the ext request filter is MANDATORY or these
 * read 0 (same encodings re_local_sf_capacity.c uses). */
#define AM_UM_SF_S      0x02
#define AM_UM_SF_E      0x04
#define AM_UM_LLC_S     0x10
#define AM_UM_LLC_E     0x20
#define AM_UM_LLC_M     0x40
#define AM_LOOKUP_EXT   (0x1FE0ULL << 32)
enum { CS_SF_E = 0, CS_SF_S, CS_LLC_E, CS_LLC_S };
static const plat_cha_evt_t EVT_CENSUS[PLAT_CHA_SLOTS] = {
    { "SF_E",  CHA_EV_LLC_LOOKUP, AM_UM_SF_E,  AM_LOOKUP_EXT },
    { "SF_S",  CHA_EV_LLC_LOOKUP, AM_UM_SF_S,  AM_LOOKUP_EXT },
    { "LLC_E", CHA_EV_LLC_LOOKUP, AM_UM_LLC_E, AM_LOOKUP_EXT },
    { "LLC_S", CHA_EV_LLC_LOOKUP, AM_UM_LLC_S, AM_LOOKUP_EXT },
};

/* evict-dest (ds Section 5.1, rail T2). The question is WHICH STRUCTURE
 * answered the post-eviction re-read, so the four slots are the three LLC
 * states a migrated line could carry plus SF_E as the "it was never evicted"
 * control. LLC_M is the one the census set above does NOT carry, and it is
 * exactly the encoding a dirty victim parked in the LLC would light. */
enum { DS_LLC_E = 0, DS_LLC_M, DS_LLC_S, DS_SF_E };
static const plat_cha_evt_t EVT_DEST[PLAT_CHA_SLOTS] = {
    { "LLC_E", CHA_EV_LLC_LOOKUP, AM_UM_LLC_E, AM_LOOKUP_EXT },
    { "LLC_M", CHA_EV_LLC_LOOKUP, AM_UM_LLC_M, AM_LOOKUP_EXT },
    { "LLC_S", CHA_EV_LLC_LOOKUP, AM_UM_LLC_S, AM_LOOKUP_EXT },
    { "SF_E",  CHA_EV_LLC_LOOKUP, AM_UM_SF_E,  AM_LOOKUP_EXT },
};

static plat_cha_t *g_cha = NULL;

/* ------------------------------------------------------- cpu-list utils --- */

static int parse_cpu_list(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;
    while (*p) {
        char *e = NULL;
        long a = strtol(p, &e, 10), b;
        if (e == p) return -1;
        b = a;
        if (*e == '-') { p = e + 1; b = strtol(p, &e, 10); if (e == p) return -1; }
        if (a < 0 || b < a) return -1;
        for (long c = a; c <= b; c++) { if (n >= max) return -1; out[n++] = (int)c; }
        if (*e == ',')       p = e + 1;
        else if (*e == '\0') break;
        else                 return -1;
    }
    return n ? n : -1;
}

/* Physical cores of @pkg: a cpu survives only when it is the first entry of
 * its own thread_siblings_list. An SMT twin shares one L1/L2 with its sibling
 * and would add no SF footprint while doubling the L2 pressure on one set. */
static int physical_cores_of_pkg(int pkg, int *out, int max)
{
    int n = 0;
    for (int cpu = 0; cpu < AM_MAX_WORKERS * 8; cpu++) {
        char path[160], buf[256];
        FILE *f;
        long first;
        char *e = NULL;
        if (plat_cpu_pkg(cpu) < 0) break;
        if (plat_cpu_pkg(cpu) != pkg) continue;
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(buf, sizeof buf, f)) { fclose(f); continue; }
        fclose(f);
        first = strtol(buf, &e, 10);
        if (e == buf || first != cpu) continue;
        if (n >= max) break;
        out[n++] = cpu;
    }
    return n;
}

/* -------------------------------------------------------- helper pool ----- */

/* WCMD_SHARE is the xstruct `shared` fill: the RESERVED helpers (the tail of
 * the helper list, which own no pressure slot) each read the m victim lines,
 * so every victim ends up with two sharers -- S state, which [Z24]'s
 * allocation rule puts in the LLC/TD and NOT in the SF/ED. It is a separate
 * command rather than part of WCMD_HOLD because the victims must be in place
 * BEFORE the pressure arrives, and wbroadcast() is what orders the two. */
typedef enum { WCMD_HOLD = 1, WCMD_SHARE, WCMD_STOP } wcmd_t;

static volatile int g_cmd;
static volatile int g_seq;
static volatile int g_live;     /* group slots the current command covers */
static volatile int g_demote;   /* 1 -> cldemote after the load (TD pressure) */
static int          g_victim_demote;  /* 1 -> the victim itself is also cldemoted (holder thread only, set once before the ramp) */
/* How the victim is BUILT at the top of every trial. VB_E and VB_LLC are the
 * two states set-nail already had (--victim-state sf|llc); VB_M is new and
 * only evict-dest uses it -- a dirty victim is the arm where the hardware has
 * no "just drop it" option, so it is the sharpest form of the destination
 * question (ds Section 4.1 row B). */
enum { VB_E = 0, VB_M, VB_LLC };
static int          g_victim_build = VB_E;

typedef struct {
    int                cpu;
    int                nown;
    uint32_t           own[AM_MAX_RAMP];
    /* THE MAILBOX, and the qualifier on it is load-bearing.
     *
     * The conductor writes these pointers in wpublish() and the helper threads
     * read them in worker_main(); the only thing sequencing the two is the
     * volatile g_seq handshake plus __sync_synchronize(). The POINTEE was
     * already volatile, which says nothing about the POINTER, so gcc 13 -O2
     * inlined wpublish() into its three call sites, found no read of vic[]
     * that it was obliged to honour between one publish and the next, and
     * deleted the stores. The helpers then skipped every line (!W->vic[k]),
     * every ramp point read 0 %, and the census reported every pressure line
     * as a lookup miss -- a completely silent, completely plausible null that
     * cost the 2026-08-22 mnode3 set-index run. `volatile` on the pointer,
     * plus the barrier at the end of wpublish(), is what keeps the stores. */
    volatile uint64_t * volatile vic[AM_MAX_RAMP];
    int                nsh;                  /* xstruct shared fill: 0 on every pressure helper */
    /* Same mailbox, same qualifier, same reason as vic[] above: the
     * conductor writes these in wpublish_share() and the reserved helpers
     * read them in worker_main(), with nothing between the two but the
     * g_seq handshake. Dropping the second `volatile` here would let the
     * same optimisation delete the same stores, silently. */
    volatile uint64_t * volatile sh[AM_MAX_RAMP];
    uint64_t           floor_ticks;
    int                pin_ok;
    char               pad0[64];
    volatile int       ready;   /* set AFTER the ramp; wspawn waits on it   */
    volatile int       ack;
    uint64_t           sink;
    /* Self-witness, so "the helper is holding" stops being an assumption.
     * @nloads counts loads actually issued in the last HOLD, and @reread_ns
     * is the helper timing its OWN first live line right after loading it:
     * an L1/L2 hit says the line is in this core's private cache, a DRAM-class
     * number says it left. The 2026-08-22 mnode3 null had no way to tell
     * "the helper never ran" from "the helper ran and lost the line". */
    uint32_t           nloads;
    uint32_t           reread_ns;
    /* pad0/pad1 isolate the three fields the conductor and the worker BOTH
     * touch (ready/ack/sink) by a full cache line on each side, so no two
     * workers' acks can share a line however the array packs. That is the
     * property that matters; an aligned(64) attribute on the struct is NOT
     * used, because it makes sizeof depend on the exact field layout and any
     * later edit (this one added `ready`) turns into a compile error about
     * array element alignment rather than a padding adjustment. */
    char               pad1[64];
} worker_t;

static worker_t  g_W[AM_MAX_WORKERS];
static pthread_t g_TH[AM_MAX_WORKERS];
static int       g_wcpu[AM_MAX_WORKERS];
static int       g_nw = 0;

static void *worker_main(void *arg)
{
    worker_t *W = (worker_t *)arg;
    host_op_result_t r;
    uint64_t sink = 0;
    int last = 0;
    /* Pin AND ramp: a helper left at 800 MHz answers snoops at DRAM class and
     * an idle helper sheds its clean lines to a C6 flush within a few ms, so
     * every holder in this repo stays pinned, ramped and SPINNING. */
    W->floor_ticks = plat_cpu_pin_and_ramp(W->cpu);
    W->pin_ok = W->floor_ticks != 0;
    __sync_synchronize();
    W->ready = 1;
    for (;;) {
        while (g_seq == last)
            for (int i = 0; i < 256; i++) _mm_pause();
        last = g_seq;
        __sync_synchronize();
        int live = g_live, dem = g_demote;
        switch ((wcmd_t)g_cmd) {
        case WCMD_HOLD: {
            uint32_t nl = 0;
            volatile uint64_t *first = NULL;
            for (int k = 0; k < W->nown; k++) {
                if ((int)W->own[k] >= live || !W->vic[k]) continue;
                host_load_cacheable(W->vic[k], &r);
                sink += r.value_observed;
                if (dem) cl_demote(W->vic[k]);
                if (!first) first = W->vic[k];
                nl++;
            }
            _mm_mfence();
            W->nloads = nl;
            if (first && !dem) {
                host_load_cacheable(first, &r);
                sink += r.value_observed;
                W->reread_ns = (uint32_t)host_tsc_to_ns(r.latency_ticks);
            } else {
                W->reread_ns = 0;
            }
            break;
        }
        case WCMD_SHARE:
            /* No L2 cap here on purpose: a reserved helper may hold more
             * congruent lines than its 16-way L2 set can keep, and that is
             * harmless for this construction -- a clean S line dropped from
             * an L2 leaves the LLC copy (and therefore the TD entry, which
             * IS the LLC tag) standing. The pressure helpers, whose lines
             * must STAY private-E to be ED-resident, keep the cap. */
            for (int k = 0; k < W->nsh; k++) {
                if (k >= live || !W->sh[k]) continue;
                host_load_cacheable(W->sh[k], &r);
                sink += r.value_observed;
            }
            _mm_mfence();
            break;
        case WCMD_STOP:
            W->sink = sink;
            __sync_synchronize();
            W->ack = last;
            return NULL;
        }
        W->sink = sink;
        __sync_synchronize();
        W->ack = last;
    }
}

static void wbroadcast(wcmd_t c, int live)
{
    g_cmd = (int)c;
    g_live = live;
    __sync_synchronize();
    g_seq++;
    for (int i = 0; i < g_nw; i++)
        while (g_W[i].ack != g_seq)
            for (int k = 0; k < 64; k++) _mm_pause();
    __sync_synchronize();
}

/* Spawn one thread per helper core. Slot ownership is round-robin and FIXED,
 * so publishing a new group is a pointer rewrite and never a re-spawn.
 * @cap_lines is the largest group the run will ever hold; the L2 cap is
 * checked once, here, so a run that cannot honour it fails at start rather
 * than producing a flat ramp.
 *
 * @nres helpers at the TAIL of the list are RESERVED: they own no pressure
 * slot and exist only to carry the xstruct `shared` fill. Reserving them
 * shrinks the pool the cap is computed against, which is why the cap check
 * runs after the split and not before it. */
static int wspawn(const char *spec, int holder_cpu, int socket, int cap_lines,
                  int nres)
{
    int n;
    if (spec) {
        n = parse_cpu_list(spec, g_wcpu, AM_MAX_WORKERS);
        if (n < 0) { fprintf(stderr, "bad --helper-cpus %s\n", spec); return -1; }
    } else {
        n = physical_cores_of_pkg(socket, g_wcpu, AM_MAX_WORKERS);
        int m = 0;
        for (int i = 0; i < n; i++) if (g_wcpu[i] != holder_cpu) g_wcpu[m++] = g_wcpu[i];
        n = m;
    }
    if (n < 1) { fprintf(stderr, "no helper cores\n"); return -1; }
    for (int i = 0; i < n; i++) {
        if (g_wcpu[i] == holder_cpu) {
            fprintf(stderr, "--helper-cpus contains the holder cpu %d\n", holder_cpu);
            return -1;
        }
        if (plat_cpu_pkg(g_wcpu[i]) != socket) {
            fprintf(stderr, "helper cpu %d is not on socket %d\n", g_wcpu[i], socket);
            return -1;
        }
    }
    if (nres < 0 || nres >= n) {
        fprintf(stderr, "%d reserved helper(s) out of %d -- nothing left to "
                "carry the pressure\n", nres, n);
        return -1;
    }
    int npw = n - nres;                      /* helpers that carry pressure */
    int per = (cap_lines + npw - 1) / npw;
    if (per > AM_L2_SET_CAP) {
        fprintf(stderr, "group %d over %d helpers = %d lines of ONE L2 set each "
                "-- over the %d-line cap (helper L2 is 16-way, and congruent "
                "lines nominally share one L2 set). Pass more --helper-cpus or "
                "lower --ramp-max.\n", cap_lines, npw, per, AM_L2_SET_CAP);
        return -1;
    }
    memset(g_W, 0, sizeof g_W);
    for (int w = 0; w < n; w++) {
        g_W[w].cpu = g_wcpu[w];
        g_W[w].nown = 0;
        g_W[w].nsh  = 0;
        for (int g = w; w < npw && g < cap_lines; g += npw) {
            if (g_W[w].nown >= AM_MAX_RAMP) break;
            g_W[w].own[g_W[w].nown++] = (uint32_t)g;
        }
        plat_cpu_prefetch_off(g_wcpu[w]);
        if (pthread_create(&g_TH[w], NULL, worker_main, &g_W[w]) != 0) {
            fprintf(stderr, "pthread_create failed for helper %d\n", w);
            return -1;
        }
        g_nw++;
    }
    /* Wait for every helper to finish its ramp before returning. Without this
     * the conductor reads pin_ok while the last-spawned threads are still
     * inside plat_cpu_ramp() -- which both mis-reports them as unpinned AND,
     * worse, lets the first trials run against helpers that are still near
     * 800 MHz. plat_cpu_ramp() caps itself at ~6 s, so this terminates. */
    for (int w = 0; w < g_nw; w++)
        while (!g_W[w].ready)
            for (int k = 0; k < 256; k++) _mm_pause();
    __sync_synchronize();
    return 0;
}

static void wpublish(volatile uint64_t *const *grp, int n)
{
    for (int w = 0; w < g_nw; w++)
        for (int k = 0; k < g_W[w].nown; k++)
            g_W[w].vic[k] = (int)g_W[w].own[k] < n ? grp[g_W[w].own[k]] : NULL;
    /* Publish BEFORE any caller can raise g_seq. wbroadcast() has its own
     * barrier, but this one belongs here: it makes wpublish() correct on its
     * own rather than by the grace of what the next call happens to do. */
    __sync_synchronize();
}

/* xstruct `shared` fill: hand the m victim lines to every RESERVED helper.
 * Both of them take the whole list, so each victim gets two sharers -- one
 * sharer would leave the line in E and therefore in the ED, which is the
 * opposite of what this fill is for. */
static void wpublish_share(volatile uint64_t *const *vic, int m, int nres)
{
    for (int w = 0; w < g_nw; w++) {
        int reserved = w >= g_nw - nres;
        g_W[w].nsh = 0;
        if (!reserved) continue;
        for (int k = 0; k < m && k < AM_MAX_RAMP; k++) g_W[w].sh[k] = vic[k];
        g_W[w].nsh = m < AM_MAX_RAMP ? m : AM_MAX_RAMP;
    }
    __sync_synchronize();
}

static void wstop(void)
{
    if (g_nw) wbroadcast(WCMD_STOP, 0);
    for (int w = 0; w < g_nw; w++) pthread_join(g_TH[w], NULL);
    g_nw = 0;
}

/* ---------------------------------------------------------- the oracle ---- */

/* The three tiers and the two cuts live in src/re/am_tier.c so
 * tests/unit/am_tier_test.c can pin the boundary conditions with no root and
 * no hardware. */
typedef struct { uint64_t hot, llc, cold, cut, cut_lo, cut_hi; int ok; } ruler_t;

/* Per-victim latency ruler, on the currently pinned holder core. hot = a
 * back-to-back re-read (L1/L2 hit); llc = load + CLDEMOTE + re-read; cold =
 * CLFLUSH + read. The drop cut is midpoint(hot, llc) because an SF
 * back-invalidation can land the victim in EITHER the LLC or DRAM -- the
 * question the oracle answers is "did the line leave the private caches",
 * not "did it come from DRAM". */
static void ruler_measure(volatile uint64_t *p, ruler_t *R, int reps)
{
    uint64_t h[64], l[64], c[64];
    host_op_result_t r;
    if (reps > 64) reps = 64;
    for (int i = 0; i < reps; i++) {
        host_load_cacheable(p, &r);
        host_load_cacheable(p, &r);
        h[i] = host_tsc_to_ns(r.latency_ticks);
        host_load_cacheable(p, &r);
        cl_demote(p);
        _mm_mfence();
        host_load_cacheable(p, &r);
        l[i] = host_tsc_to_ns(r.latency_ticks);
        _mm_clflush((const void *)p);
        _mm_mfence();
        host_load_cacheable(p, &r);
        c[i] = host_tsc_to_ns(r.latency_ticks);
    }
    plat_dist_t d;
    plat_dist_u64(h, (size_t)reps, &d); R->hot  = (uint64_t)d.p50;
    plat_dist_u64(l, (size_t)reps, &d); R->llc  = (uint64_t)d.p50;
    plat_dist_u64(c, (size_t)reps, &d); R->cold = (uint64_t)d.p50;
    /* --victim-state llc (the same-type control): the trial holds the victim
     * itself at LLC latency via CLDEMOTE, so "still resident" already reads
     * at ~llc, not ~hot -- the drop cut has to move to midpoint(llc,cold) or
     * every un-evicted rep would misread as a hit past the sf-victim cut. */
    R->cut = g_victim_demote ? (R->llc + R->cold) / 2 : (R->hot + R->llc) / 2;
    /* evict-dest needs BOTH cuts, because its question is three-way: the line
     * is either still private, or in the LLC, or gone to memory. set-nail's
     * single `cut` deliberately cannot express the middle case. */
    am_tier_cuts(R->hot, R->llc, R->cold, &R->cut_lo, &R->cut_hi);
    /* The cut is only meaningful when the three bands are ordered and the
     * CLDEMOTE hint actually took: llc must sit clearly above hot and clearly
     * below cold. */
    R->ok = am_ruler_ok(R->hot, R->llc, R->cold);
}

/* One independent trial. FLUSH-DISCIPLINED over the WHOLE candidate array,
 * not just the @n lines in play: a line seeded by the previous ramp point
 * and left resident would keep carrying the eviction and make the ramp
 * monotone for the wrong reason. */
/* The trial PREFIX: reset, build the victim in its start state, and let the
 * helpers take @n candidates. Split out of trial() so the timed rail and the
 * shuttered PMON rail run the SAME construction -- two copies of this is how
 * the two rails would quietly start measuring different experiments. */
static void dest_build(volatile uint64_t *vic, volatile uint64_t *const *pool,
                       int npool, int n)
{
    host_op_result_t r;
    _mm_clflush((const void *)vic);
    for (int k = 0; k < npool; k++) _mm_clflush((const void *)pool[k]);
    _mm_mfence();

    if (g_victim_build == VB_M) {
        /* RFO: the line lands in the holder's L1 dirty, and the home CHA
         * records it as SF_E (there is no SF_M encoding -- SF_E merges E and
         * M, ed_td_two_trackers.md Section 7). Only the VICTIM is ever
         * written; writing the pool would make the helpers RFO against each
         * other and the pressure would stop being "one E line per core". */
        host_store_cacheable(vic, 0x5AA55AA5C0FFEEULL, &r);
    } else {
        host_load_cacheable(vic, &r);      /* victim -> holder private-E */
        G_SINK += r.value_observed;
    }
    /* --victim-state llc: demote the victim too, so it starts this trial in
     * the SAME array the candidates are about to fill (same-type control),
     * instead of only the ED/directory path a plain private-E load takes. */
    if (g_victim_demote) cl_demote(vic);
    _mm_mfence();

    wbroadcast(WCMD_HOLD, n);              /* helpers take their lines   */

    /* Optional dwell between the eviction and the probe. The default 0 asks
     * "where did the line land"; a nonzero value asks the follow-up question
     * the ds Section 10 blind spot 1 names, "does it STAY there" -- ambient
     * traffic on a live box is free to take the LLC way back.
     *
     * A local TSC spin, not ls_settle_us(): that lives in L2 line_state and
     * drags the traffic generator in behind it, and this probe is host-only.
     * No syscall, so nothing enters the kernel between the eviction and the
     * read it is supposed to be timing. */
    if (g_dest_settle > 0) {
        uint64_t want = (uint64_t)((double)g_dest_settle * 1000.0 *
                                   host_timer_tsc_per_ns());
        uint64_t t0 = host_tsc_begin();
        while (host_tsc_end(t0) < want)
            for (int i = 0; i < 64; i++) _mm_pause();
    }
}

/* One trial, returning the probe read's latency in ns. */
static uint64_t trial_ns(volatile uint64_t *vic, volatile uint64_t *const *pool,
                         int npool, int n)
{
    host_op_result_t r;
    dest_build(vic, pool, npool, n);
    host_load_cacheable(vic, &r);          /* the probe                  */
    G_SINK += r.value_observed;
    return host_tsc_to_ns(r.latency_ticks);
}

static int trial(volatile uint64_t *vic, volatile uint64_t *const *pool,
                 int npool, int n, uint64_t cut_ns)
{
    return trial_ns(vic, pool, npool, n) > cut_ns;
}

/* @seq (may be NULL) receives the per-rep outcome IN ORDER. The order is the
 * whole point: an evict_pct of 50 % made of one long run of drops followed by
 * one long run of hits is a drifting machine, while an alternating sequence is
 * a coin flip. The runs test over this sequence is how the analyzer decides
 * random-vs-LRU replacement (spec section 6) without borrowing the Remote-SF
 * tool, whose stability probe asks a different question. */
static double evict_pct(volatile uint64_t *vic, volatile uint64_t *const *pool,
                        int npool, int n, uint64_t cut_ns, int reps,
                        unsigned char *seq)
{
    int drop = 0;
    for (int i = 0; i < reps; i++) {
        int d = trial(vic, pool, npool, n, cut_ns);
        if (seq) seq[i] = (unsigned char)d;
        drop += d;
    }
    return 100.0 * (double)drop / (double)reps;
}

/* ------------------------------------------------- slice measurement ------ */

/* Measure the slice of one line, majority over @reps hammers. Returns the
 * CHA id, or -1 when the repeats disagree or no slice dominated. @witness
 * (may be NULL) receives the TOR_INSERTS.IA answer from the LAST hammer, so
 * the caller can record whether the second event agreed. */
static int measure_cha(volatile uint64_t *va, int sock, int reps, int k,
                       int *witness, int64_t *hit_out, int64_t *run_out)
{
    int vote[PLAT_CHA_MAX];
    memset(vote, 0, sizeof vote);
    int64_t hit = 0, run = 0;
    int any = 0;
    for (int i = 0; i < reps; i++) {
        int64_t h = 0, s = 0;
        int c = plat_addr_cha_probe(g_cha, sock, SL_REQ_RD, va, k, &h, &s);
        if (c >= 0 && c < PLAT_CHA_MAX) { vote[c]++; any = 1; hit = h; run = s; }
    }
    if (witness) {
        int64_t h2 = 0, s2 = 0;
        *witness = plat_addr_cha_probe(g_cha, sock, SL_TOR_IA, va, k, &h2, &s2);
    }
    if (hit_out) *hit_out = hit;
    if (run_out) *run_out = run;
    if (!any) return -1;
    int best = -1, bv = 0, tie = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        if (vote[i] > bv) { bv = vote[i]; best = i; tie = 0; }
        else if (vote[i] == bv && bv) tie = 1;
    }
    /* A strict majority, not a plurality: 2 of 3 is a measurement, 1/1/1 is
     * noise wearing a CHA id. */
    if (tie || bv * 2 <= reps) return -1;
    return best;
}

/* ----------------------------------------------------- 5a: slice-scan ----- */

typedef struct {
    plat_addr_map_t map;
    int             seen[PLAT_CHA_MAX];
} scan_t;

static int run_slice_scan(exp_ctx_t *ctx, const plat_chunk_t *ch, scan_t *S)
{
    FILE *csv = csv_open(ctx, "slice_scan.csv",
        "kind,bit_a,bit_b,line_id,pa,cha_meas,cha_pred,tor_ia_cha,hit,runner,match\n");
    char *base = (char *)ch->virt;
    uint64_t pa0 = ch->phys;
    plat_addr_map_t *M = &S->map;

    plat_addr_map_init(M);
    M->base_pa = pa0;
    M->sock    = g_socket;
    M->node    = g_node;

    say("\n== 5a slice-scan: PA -> CHA over one 1 GiB window ==\n");
    say("   window base pa=0x%012llx  socket=%d node=%d  k=%d reps=%d\n",
        (unsigned long long)pa0, g_socket, g_node, g_khammer, g_scan_reps);

    int wit = -1;
    int64_t hit = 0, run = 0;
    int bc = measure_cha((volatile uint64_t *)base, g_socket, g_scan_reps,
                         g_khammer, &wit, &hit, &run);
    if (bc < 0) {
        say("   [FAIL] the window base did not localize to any slice "
            "(hit=%lld runner=%lld). The per-CHA read-out or the pin is "
            "broken, not the hash.\n", (long long)hit, (long long)run);
        pt("phase=slice_scan verdict=base_not_localized");
        if (csv) fclose(csv);
        return 1;
    }
    M->base_cha = bc;
    S->seen[bc] = 1;
    say("   base cha=%02d (REQ_RD hit=%lld runner=%lld, TOR_IA says cha=%02d)\n",
        bc, (long long)hit, (long long)run, wit);
    if (csv) fprintf(csv, "base,-1,-1,0,0x%llx,%d,%d,%d,%lld,%lld,1\n",
                     (unsigned long long)pa0, bc, bc, wit,
                     (long long)hit, (long long)run);

    /* ---- single-bit flips: the delta table ---- */
    int nlocal = 0, nwit_ok = 0;
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++) {
        uint64_t off = 1ULL << b;
        volatile uint64_t *va = (volatile uint64_t *)(base + off);
        int c = measure_cha(va, g_socket, g_scan_reps, g_khammer, &wit, &hit, &run);
        if (c < 0) {
            say("   bit %2d -> NOT LOCALIZED (hit=%lld runner=%lld)\n",
                b, (long long)hit, (long long)run);
            if (csv) fprintf(csv, "single,%d,-1,%llu,0x%llx,-1,-1,%d,%lld,%lld,0\n",
                             b, (unsigned long long)(off / LINE),
                             (unsigned long long)(pa0 + off), wit,
                             (long long)hit, (long long)run);
            continue;
        }
        M->delta[b] = c ^ bc;
        S->seen[c] = 1;
        nlocal++;
        nwit_ok += (wit == c);
        if (csv) fprintf(csv, "single,%d,-1,%llu,0x%llx,%d,-1,%d,%lld,%lld,1\n",
                         b, (unsigned long long)(off / LINE),
                         (unsigned long long)(pa0 + off), c, wit,
                         (long long)hit, (long long)run);
    }
    say("   single-bit flips: %d/%d localized, TOR_IA agreed on %d\n",
        nlocal, PLAT_ADDR_BIT_HI - PLAT_ADDR_BIT_LO + 1, nwit_ok);
    say("   delta table (cha(base^1<<b) XOR base_cha):\n     ");
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++) {
        say("b%02d=%-3d", b, M->delta[b]);
        if ((b - PLAT_ADDR_BIT_LO) % 8 == 7) say("\n     ");
    }
    say("\n");

    /* ---- composition tests: does the delta table compose by XOR? ---- */
    int tested = 0, ok = 0;
    if (g_pair_bits) {
        for (int b1 = PLAT_ADDR_BIT_LO; b1 <= PLAT_ADDR_BIT_HI; b1++) {
            if (M->delta[b1] < 0) continue;
            for (int b2 = b1 + 1; b2 <= PLAT_ADDR_BIT_HI; b2++) {
                if (M->delta[b2] < 0) continue;
                uint64_t off = (1ULL << b1) | (1ULL << b2);
                volatile uint64_t *va = (volatile uint64_t *)(base + off);
                int c = measure_cha(va, g_socket, g_scan_reps, g_khammer, NULL, &hit, &run);
                if (c < 0) continue;
                S->seen[c] = 1;
                int pred = bc ^ M->delta[b1] ^ M->delta[b2];
                tested++; ok += (c == pred);
                if (csv) fprintf(csv, "pair,%d,%d,%llu,0x%llx,%d,%d,-1,%lld,%lld,%d\n",
                                 b1, b2, (unsigned long long)(off / LINE),
                                 (unsigned long long)(pa0 + off), c, pred,
                                 (long long)hit, (long long)run, c == pred);
            }
        }
        say("   two-bit compositions: %d/%d matched the XOR prediction\n", ok, tested);
    }

    /* Random multi-bit offsets are the stronger test: a hash can be additive
     * on pairs and still not on eight bits at once. The PRNG is a fixed-seed
     * xorshift so the same run re-tests the same addresses. */
    uint64_t rs = 0x9E3779B97F4A7C15ULL;
    int rtested = 0, rok = 0;
    for (int i = 0; i < g_rand_probes; i++) {
        rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
        uint64_t off = rs & PLAT_ADDR_WIN_MASK;
        volatile uint64_t *va = (volatile uint64_t *)(base + off);
        int c = measure_cha(va, g_socket, g_scan_reps, g_khammer, NULL, &hit, &run);
        if (c < 0) continue;
        S->seen[c] = 1;
        int pred = plat_addr_cha_of(M, pa0 + off);
        if (pred < 0) continue;
        rtested++; rok += (c == pred);
        if (csv) fprintf(csv, "random,-1,-1,%llu,0x%llx,%d,%d,-1,%lld,%lld,%d\n",
                         (unsigned long long)(off / LINE),
                         (unsigned long long)(pa0 + off), c, pred,
                         (long long)hit, (long long)run, c == pred);
    }
    say("   random multi-bit compositions: %d/%d matched\n", rok, rtested);

    M->lin_tested = tested + rtested;
    M->lin_ok     = ok + rok;
    M->linear     = (M->lin_tested > 0 && M->lin_ok == M->lin_tested);
    M->nslice = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) M->nslice += S->seen[i] != 0;

    say("   slices observed in this window: %d  ->", M->nslice);
    for (int i = 0; i < PLAT_CHA_MAX; i++) if (S->seen[i]) say(" %d", i);
    say("\n");
    say("   VERDICT: slice hash over PA[%d:%d] is %s (%d/%d compositions matched)\n",
        PLAT_ADDR_BIT_HI, PLAT_ADDR_BIT_LO,
        M->linear ? "XOR-LINEAR" : "NOT XOR-linear",
        M->lin_ok, M->lin_tested);

    pt("phase=slice_scan base_pa=0x%llx base_cha=%d nslice=%d linear=%d "
       "lin_ok=%d lin_tested=%d singles=%d node=%d socket=%d",
       (unsigned long long)pa0, bc, M->nslice, M->linear, M->lin_ok,
       M->lin_tested, nlocal, g_node, g_socket);
    for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++)
        pt("phase=slice_delta bit=%d delta=%d", b, M->delta[b]);

    if (csv) fclose(csv);
    return M->base_cha < 0;
}

/* ------------------------------------------- candidate enumeration -------- */

/* Enumerate lines that the model says land in (@want_set, @want_cha), then
 * VERIFY each by direct PMON measurement and keep only the confirmed ones.
 * The model is an enumeration shortcut; the measurement is the authority.
 *
 * @set_lo/@set_hi define the set-index bit range under test -- the caller
 * passes the HYPOTHESIS (PA[16:6] here), and the whole point of the bit scan
 * below is that the hypothesis is then falsifiable.
 *
 * Returns the number of confirmed lines written into @out (up to @want), and
 * reports how many predictions the measurement contradicted through
 * @pred_ok/@pred_n. */
static int enumerate_congruent(const plat_addr_map_t *M, char *base, uint64_t pa0,
                               uint64_t exclude_id, uint32_t want_set, int want_cha,
                               int set_lo, int set_hi, int want,
                               volatile uint64_t **out, uint64_t *out_id,
                               int *pred_ok, int *pred_n)
{
    uint64_t stride = 1ULL << (set_hi + 1 - 6);   /* lines between same-set ids */
    uint64_t npage  = GIB / LINE;
    uint64_t first  = ((uint64_t)want_set) << (set_lo - 6);
    int n = 0, tried = 0;
    if (pred_ok) *pred_ok = 0;
    if (pred_n)  *pred_n  = 0;
    for (uint64_t id = first; id < npage && n < want && tried < g_verify_max;
         id += stride) {
        if (id == exclude_id) continue;
        uint64_t pa = pa0 + id * LINE;
        if (plat_addr_cha_of(M, pa) != want_cha) continue;
        volatile uint64_t *va = (volatile uint64_t *)(base + id * LINE);
        tried++;
        int c = measure_cha(va, g_socket, g_scan_reps, g_khammer, NULL, NULL, NULL);
        if (pred_n) (*pred_n)++;
        if (c == want_cha) {
            if (pred_ok) (*pred_ok)++;
            out[n] = va;
            if (out_id) out_id[n] = id;
            n++;
        }
    }
    return n;
}

/* Same, but for a slice OTHER than @not_cha inside one set: the Reference
 * arm. A single foreign slice is used (not a mixture) so control B is itself
 * a congruent group -- it just belongs to a different slice. */
static int enumerate_other_slice(const plat_addr_map_t *M, char *base, uint64_t pa0,
                                 uint32_t want_set, int not_cha, int set_lo, int set_hi,
                                 int want, volatile uint64_t **out, uint64_t *out_id,
                                 int *chosen_cha)
{
    uint64_t stride = 1ULL << (set_hi + 1 - 6);
    uint64_t npage  = GIB / LINE;
    uint64_t first  = ((uint64_t)want_set) << (set_lo - 6);
    int pick = -1;
    for (uint64_t id = first; id < npage; id += stride) {
        int c = plat_addr_cha_of(M, pa0 + id * LINE);
        if (c >= 0 && c != not_cha) { pick = c; break; }
    }
    if (pick < 0) return 0;
    if (chosen_cha) *chosen_cha = pick;
    return enumerate_congruent(M, base, pa0, (uint64_t)-1, want_set, pick,
                               set_lo, set_hi, want, out, out_id, NULL, NULL);
}

/* ---------------------------------------------------------- 5b: the ramp -- */

/* Coarse below 16 (nothing is expected to happen there), then EVERY N: the
 * smoke run went 0 % at N = 24 and 100 % at N = 26, so a step of 2 straddles
 * the knee and cannot say which N is the first that evicts. */
static void ramp_steps(int max, int *out, int *n)
{
    int k = 0;
    out[k++] = 0;                                  /* the empty control */
    for (int v = 4; v <= max && v <= 12; v += 4)  out[k++] = v;
    for (int v = 14; v <= max && k < AM_MAX_STEPS; v += g_ramp_step) out[k++] = v;
    if (out[k - 1] != max && k < AM_MAX_STEPS) out[k++] = max;
    *n = k;
    /* A truncated ladder that looks complete is how a "the knee is at the top
     * of the range" artefact gets published. Say what was dropped. */
    if (out[k - 1] != max)
        say("[warn] ramp ladder truncated at N=%d (%d points, cap %d); "
            "--ramp-max %d was not reached\n", out[k - 1], k, AM_MAX_STEPS, max);
}

typedef struct {
    volatile uint64_t *fwd[AM_MAX_RAMP];  uint64_t fwd_id[AM_MAX_RAMP];  int nfwd;
    volatile uint64_t *ca[AM_MAX_RAMP];   uint64_t ca_id[AM_MAX_RAMP];   int nca;
    volatile uint64_t *cb[AM_MAX_RAMP];   uint64_t cb_id[AM_MAX_RAMP];   int ncb;
    int ca_set, cb_cha;
} arms_t;

static void run_arm(FILE *csv, FILE *scsv, const char *arm, uint64_t vid,
                    uint64_t vpa, int vcha, uint32_t vset, volatile uint64_t *vva,
                    volatile uint64_t *const *pool, int npool,
                    const int *steps, int nsteps, const ruler_t *R, int reps,
                    double *out_pct)
{
    unsigned char seq[AM_MAX_REPS];
    wpublish(pool, npool);
    for (int i = 0; i < nsteps; i++) {
        int n = steps[i];
        if (n > npool) n = npool;
        double p = evict_pct(vva, pool, npool, n, R->cut, reps, seq);
        if (out_pct) out_pct[i] = p;
        if (scsv) {
            fprintf(scsv, "%s,%llu,%d,%d,", arm, (unsigned long long)vid, n, reps);
            for (int r = 0; r < reps; r++) fputc('0' + seq[r], scsv);
            fputc('\n', scsv);
        }
        if (csv)
            fprintf(csv, "%s,%llu,0x%llx,%d,%u,%d,%d,%.2f,%llu,%llu,%llu,%llu,%d,%s,%s\n",
                    arm, (unsigned long long)vid, (unsigned long long)vpa, vcha, vset,
                    n, reps, p, (unsigned long long)R->cut,
                    (unsigned long long)R->hot, (unsigned long long)R->llc,
                    (unsigned long long)R->cold, g_nw, g_pressure, g_victim_state);
        pt("phase=ramp arm=%s victim=%llu cha=%d set=%u n=%d reps=%d evict_pct=%.2f",
           arm, (unsigned long long)vid, vcha, vset, n, reps, p);
    }
}

/* ------------------------------------------------------ census (5c) ------- */

/* Read-only third-core census: rebuild the state, then have the census core
 * read ONE line inside a PMON window and report which structure answered.
 * A fresh rebuild per line keeps every reading independent -- the census read
 * itself downgrades the line it inspects, so inspecting two lines off one
 * build would measure the first read's side effects. */
/* The census shutter is driven through an MSR fd opened ON THE CENSUS CORE,
 * not through plat_cha's fds.
 *
 * DELIBERATE LOCAL EXCEPTION, the same one cha_hash_probe documents. A census
 * read is ONE cacheline lookup. plat_cha_shutter() writes the freeze bit
 * through fds that plat_cha_open() placed on the first cpu of each package, so
 * from any other core each freeze write becomes an smp_call_function IPI --
 * and the kernel's shared smp_call cachelines are themselves LLC lookups,
 * landing inside the very window that is supposed to contain one. Measured on
 * the 2026-08-21 first pass: a floor of ~15 SF_S and ~18 LLC_S per census
 * read, which swamps the signal it was meant to gate. A local write to
 * /dev/cpu/<self>/msr needs no IPI. Socket scope is fine because MSR 0x2ff0
 * is package-scoped and the counters being read live on that package. */
static int g_census_fd = -1;

static void census_shutter(int closed)
{
    if (g_census_fd < 0) { plat_cha_shutter(g_cha, closed); return; }
    write_msr(g_census_fd, PMON_GBL_CTL_FRZ_ALL_ADDR,
              closed ? PMON_GBL_CTL_FRZ_ALL_MASK : 0);
}

/* Who is supposed to be holding the inspected line when the census reads it.
 *
 * CL_HELD is the measurement; the other two are the controls that make a zero
 * readable. CL_FLUSHED is the FLOOR -- nobody holds it, so every state counter
 * should read 0 and whatever survives is this window's noise. CL_HOLDER is the
 * POSITIVE CONTROL that the 2026-08-22 mnode3 null needed and did not have:
 * the same kind of address, held by the one agent already known to produce a
 * readable SF entry (the conductor on the holder core, which is how the
 * `victim` arm works). Without it, "every pressure line is a lookup miss" has
 * two readings that no other row can separate -- the helpers are not holding,
 * or a congruent pressure line is somehow not inspectable at all. */
typedef enum { CL_HELD = 0, CL_FLUSHED, CL_HOLDER } cl_own_t;

static void census_line(volatile uint64_t *vic, volatile uint64_t *const *pool,
                        int npool, int n, volatile uint64_t *look, int home_cha,
                        cl_own_t own, int64_t out[4], int64_t sock_out[4],
                        uint64_t *lat_ns)
{
    host_op_result_t r;
    plat_cha_snap_t a, b;
    plat_cha_delta_t d;

    /* The OPENING snapshot is taken BEFORE the state is built, not after.
     * plat_cha_snap() is ~136 preads through fds that live on another cpu, so
     * from here it costs ~1 ms of cross-cpu MSR traffic -- and a set holding
     * 25 entries in a 25-way structure does not survive a millisecond of
     * kernel IPI work intact. Measured on the 2026-08-21 second pass: with the
     * snapshot between the build and the read, 18 of 24 pressure lines came
     * back as lookup MISSES (all four state counters zero, read latency at
     * DRAM class) even though a helper had just taken each of them. Both
     * snapshots still bracket only the shuttered window, so the arithmetic is
     * unchanged; only the DEAD TIME moves out of the middle. */
    plat_cpu_pin(g_census_cpu);
    plat_cha_snap(g_cha, &a);

    plat_cpu_pin(g_holder_cpu);
    _mm_clflush((const void *)vic);
    for (int k = 0; k < npool; k++) _mm_clflush((const void *)pool[k]);
    _mm_mfence();
    host_load_cacheable(vic, &r);
    G_SINK += r.value_observed;
    _mm_mfence();
    /* PUBLISH, then broadcast. The workers' vic[] slots still point at
     * whatever arm ran last -- for the census that is control B, whose lines
     * live on a DIFFERENT slice. Without this the helpers dutifully hold 24
     * lines that have nothing to do with the line being inspected, and every
     * census read comes back a lookup miss (all four state counters zero,
     * read latency at DRAM class) while the victim, which the conductor loads
     * itself, reads a clean SF_E=1. That asymmetry is what exposed it. */
    wpublish(pool, npool);
    /* @g_census_holds > 1 asks the same question again a few microseconds
     * later: a line that is present after one broadcast and gone after four
     * is aging out of the helper's private cache, which is a different fault
     * from never arriving there. */
    for (int h = 0; h < g_census_holds; h++)
        wbroadcast(WCMD_HOLD, n);
    if (own == CL_FLUSHED) { _mm_clflush((const void *)look); _mm_mfence(); }
    if (own == CL_HOLDER) {
        host_load_cacheable(look, &r);
        G_SINK += r.value_observed;
        _mm_mfence();
    }

    plat_cpu_pin(g_census_cpu);
    /* Let the migration back to the census core settle OUTSIDE the shutter.
     * sched_setaffinity leaves kernel work in flight, and that work is
     * cachelines -- i.e. LLC lookups landing in a window that is supposed to
     * hold exactly one. A few microseconds is far too short to cost an SF
     * entry (the millisecond-long snapshot that used to sit here was not). */
    for (int i = 0; i < 4096; i++) _mm_pause();

    census_shutter(0);
    host_load_cacheable(look, &r);
    _mm_mfence();
    census_shutter(1);
    plat_cha_snap(g_cha, &b);
    G_SINK += r.value_observed;
    plat_cha_delta(&a, &b, &d);
    for (int e = 0; e < 4; e++) {
        out[e] = plat_cha_at(&d, g_socket, home_cha, e);
        /* The socket-wide sum separates "no lookup happened at all" (the read
         * hit in the census core's own cache) from "the lookup landed on a
         * different slice than the one we think owns this PA". Without it a
         * row of zeros is unreadable. */
        if (sock_out) sock_out[e] = plat_cha_sum(&d, g_socket, e);
    }
    if (lat_ns) *lat_ns = host_tsc_to_ns(r.latency_ticks);
    plat_cpu_pin(g_holder_cpu);
}

/* What the helpers themselves say about the HOLD that just ran. Printed next
 * to the census rows on purpose: the two together are the (i)/(ii)/(iii)
 * split the 2026-08-22 mnode3 null needs. "0 helpers loaded" is (iii) and
 * nothing else; "30 loaded, every re-read a private hit, and the census still
 * sees a miss" would be an instrument fault instead. */
static void helper_witness(uint64_t vid, int nn)
{
    int live_w = 0;
    uint64_t nl = 0, rr_hot = 0, rr_cold = 0;
    uint32_t rrmin = 0xFFFFFFFFu, rrmax = 0;
    for (int w = 0; w < g_nw; w++) {
        if (!g_W[w].nloads) continue;
        live_w++;
        nl += g_W[w].nloads;
        uint32_t rr = g_W[w].reread_ns;
        if (rr < rrmin) rrmin = rr;
        if (rr > rrmax) rrmax = rr;
        if (rr <= 40) rr_hot++; else rr_cold++;
    }
    say("   helper witness n=%d: %d/%d helpers loaded, %llu lines total; "
        "own-line re-read %u..%u ns, %llu private-hit / %llu missed\n",
        nn, live_w, g_nw, (unsigned long long)nl,
        rrmin == 0xFFFFFFFFu ? 0 : rrmin, rrmax,
        (unsigned long long)rr_hot, (unsigned long long)rr_cold);
    /* THE GATE. Every arm of this probe means the opposite of what it says
     * when the helpers are not holding: a flat 0 % ramp reads as "the set is
     * deeper than the group" and a census of lookup misses reads as "the
     * group is scattered across sets", and both are wrong. Say so loudly
     * rather than letting the verdict line carry it. */
    if (nl < (uint64_t)nn)
        say("   [INVALID] %d line(s) were asked for and %llu were loaded -- "
            "every ramp and census number above this line is meaningless. "
            "The helper mailbox is not reaching the workers.\n",
            nn, (unsigned long long)nl);
    pt("phase=helper_witness victim=%llu n=%d helpers_loaded=%d helpers=%d "
       "lines=%llu reread_min_ns=%u reread_max_ns=%u private_hit=%llu missed=%llu",
       (unsigned long long)vid, nn, live_w, g_nw, (unsigned long long)nl,
       rrmin == 0xFFFFFFFFu ? 0 : rrmin, rrmax,
       (unsigned long long)rr_hot, (unsigned long long)rr_cold);
}

/* ------------------------------------------------- evict-dest census ------ */

/* The shutter for the evict-dest rail, driven through an fd opened ON THE
 * HOLDER core. Same deliberate local exception census_shutter() documents:
 * plat_cha_shutter() would turn each freeze write into an smp_call IPI, and
 * the kernel's smp_call cachelines are themselves LLC lookups landing inside
 * a window that is supposed to contain exactly one. */
static int g_dest_fd = -1;

static void dest_shutter(int closed)
{
    if (g_dest_fd < 0) { plat_cha_shutter(g_cha, closed); return; }
    write_msr(g_dest_fd, PMON_GBL_CTL_FRZ_ALL_ADDR,
              closed ? PMON_GBL_CTL_FRZ_ALL_MASK : 0);
}

/* One evict-dest trial with the PMON shutter open across the probe read only:
 * which structure answered? Returns the read latency in ns; @out receives the
 * home CHA's four EVT_DEST counters and @sock_out (may be NULL) the
 * socket-wide sums.
 *
 * @flush_first is the FLOOR arm: CLFLUSH the victim after the pressure, so
 * nothing anywhere holds it. Every counter should then read 0 and whatever
 * survives is this window's ambient noise (ds Section 5.2 gate G5).
 *
 * The opening snapshot is taken BEFORE the build, not after, for the reason
 * census_line() records: plat_cha_snap() is ~136 preads through fds that live
 * on another cpu, and a 24-entry set does not survive a millisecond of kernel
 * IPI traffic intact. Both snapshots still bracket only the shuttered window,
 * so the arithmetic is unchanged -- only the dead time moves out of the
 * middle. */
static uint64_t dest_census(volatile uint64_t *vic, volatile uint64_t *const *pool,
                            int npool, int n, int home_cha, int flush_first,
                            int64_t out[4], int64_t sock_out[4])
{
    host_op_result_t r;
    plat_cha_snap_t a, b;
    plat_cha_delta_t d;

    plat_cha_snap(g_cha, &a);
    dest_build(vic, pool, npool, n);
    if (flush_first) { _mm_clflush((const void *)vic); _mm_mfence(); }

    dest_shutter(0);
    host_load_cacheable(vic, &r);
    _mm_mfence();
    dest_shutter(1);
    plat_cha_snap(g_cha, &b);

    G_SINK += r.value_observed;
    plat_cha_delta(&a, &b, &d);
    for (int e = 0; e < 4; e++) {
        out[e] = plat_cha_at(&d, g_socket, home_cha, e);
        if (sock_out) sock_out[e] = plat_cha_sum(&d, g_socket, e);
    }
    return host_tsc_to_ns(r.latency_ticks);
}

/* ------------------------------------------------------ xstruct (ED/TD) --- */

/* doc/specs/2026-08-23-ed-td-floating-ways-ds.zh.md.
 *
 * evict-dest asked where ONE back-invalidated line goes. This asks the
 * capacity question that answer unlocked: with the TD side of a (CHA, set)
 * already holding m LLC-resident lines, how many ED occupants n does it take
 * before those m start dying? Under a hard partition the answer is "not until
 * n passes the 24-way ED cliff, and then only because the ED->TD migration
 * starts pushing lines into this very set". Under [Y19]'s floating ways the
 * two structures share F ways and the LLC victims die F rungs EARLIER. */

static int g_xs_shared = 0;    /* 1 -> `shared` fill (two reserved helpers) */
static int g_xs_nres   = 0;    /* reserved helpers, 2 for `shared`, else 0  */

/* The trial prefix, shared by the timed rail and the shuttered census rail
 * so the two cannot drift apart. @mall is the size of the whole victim half
 * of the pool: EVERY victim line is flushed, not just the m in play, or a
 * line left resident by a larger-m cell would still be occupying the set. */
static void xs_build(volatile uint64_t *const *vic, int mall, int m,
                     volatile uint64_t *const *press, int npress, int n)
{
    host_op_result_t r;
    for (int k = 0; k < mall; k++)   _mm_clflush((const void *)vic[k]);
    for (int k = 0; k < npress; k++) _mm_clflush((const void *)press[k]);
    _mm_mfence();

    if (g_xs_shared) {
        wbroadcast(WCMD_SHARE, m);         /* victims -> S -> LLC/TD      */
    } else {
        /* One at a time: load then demote, so at most one victim is live in
         * the holder's L2 at once. All m are congruent and share ONE 16-way
         * L2 set, and a build that left them there would be measuring the
         * holder's L2, not the LLC. */
        for (int k = 0; k < m; k++) {
            host_load_cacheable(vic[k], &r);
            G_SINK += r.value_observed;
            cl_demote(vic[k]);
        }
        _mm_mfence();
    }
    wbroadcast(WCMD_HOLD, n);              /* then the ED pressure        */
}

/* One trial: build, then time a single read of victim @j. ONE victim per
 * trial by design -- see am_xstruct.h and ds Section 4. */
static uint64_t xs_trial_ns(volatile uint64_t *const *vic, int mall, int m,
                            volatile uint64_t *const *press, int npress,
                            int n, int j)
{
    host_op_result_t r;
    xs_build(vic, mall, m, press, npress, n);
    host_load_cacheable(vic[j], &r);
    G_SINK += r.value_observed;
    return host_tsc_to_ns(r.latency_ticks);
}

/* The same trial with the PMON shutter open across the probe read only.
 * @flush_first is the floor arm (ds Section 5, gate G5). Snapshot placement
 * copies dest_census(): the opening snap is taken before the build so its
 * ~136 preads cannot sit inside the window they bracket. */
static uint64_t xs_census(volatile uint64_t *const *vic, int mall, int m,
                          volatile uint64_t *const *press, int npress,
                          int n, int j, int home_cha, int flush_first,
                          int64_t out[4], int64_t sock_out[4])
{
    host_op_result_t r;
    plat_cha_snap_t a, b;
    plat_cha_delta_t d;

    plat_cha_snap(g_cha, &a);
    xs_build(vic, mall, m, press, npress, n);
    if (flush_first) { _mm_clflush((const void *)vic[j]); _mm_mfence(); }

    dest_shutter(0);
    host_load_cacheable(vic[j], &r);
    _mm_mfence();
    dest_shutter(1);
    plat_cha_snap(g_cha, &b);

    G_SINK += r.value_observed;
    plat_cha_delta(&a, &b, &d);
    for (int e = 0; e < 4; e++) {
        out[e] = plat_cha_at(&d, g_socket, home_cha, e);
        if (sock_out) sock_out[e] = plat_cha_sum(&d, g_socket, e);
    }
    return host_tsc_to_ns(r.latency_ticks);
}

/* --------------------------------------------------------------- main ----- */

static int mode_of(const char *s, int *scan, int *nail, int *dest, int *xs)
{
    *scan = *nail = *dest = *xs = 0;
    if      (!strcmp(s, "slice-scan"))   { *scan = 1; }
    else if (!strcmp(s, "set-nail"))     { *nail = 1; }
    else if (!strcmp(s, "all"))          { *scan = 1; *nail = 1; }
    else if (!strcmp(s, "evict-dest"))   { *dest = 1; }
    else if (!strcmp(s, "scan-dest"))    { *scan = 1; *dest = 1; }
    else if (!strcmp(s, "xstruct"))      { *xs = 1; }
    else if (!strcmp(s, "scan-xstruct")) { *scan = 1; *xs = 1; }
    else return -1;
    return 0;
}

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "re_addr_map_probe",
        "SPR address decomposition: measure PA->CHA over one 1 GiB window and "
        "nail the SF set index by congruent-group eviction with same-slice / "
        "same-set controls (host-only)", OPTS, &PRE);
    if (!ctx) return 1;
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");

    int do_scan = 0, do_nail = 0, do_dest = 0, do_xs = 0;
    if (mode_of(g_mode, &do_scan, &do_nail, &do_dest, &do_xs) != 0) {
        fprintf(stderr, "bad --mode %s (slice-scan | set-nail | all | "
                        "evict-dest | scan-dest | xstruct | scan-xstruct)\n", g_mode);
        return exp_finish(ctx) || 1;
    }
    if (g_ramp_step < 1 || g_ramp_step > 64) {
        fprintf(stderr, "bad --ramp-step %d (1..64)\n", g_ramp_step);
        return 2;
    }
    /* xstruct ladders. mall = the victim half of the pool, xnmax = the
     * pressure half; the two are disjoint, so the pool must yield their sum
     * (am_xs_pool_need). */
    int xm[AM_MAX_STEPS], nxm = 0, xmmax = 0;
    int xn[AM_MAX_STEPS], nxn = 0, xnmax = 0;
    int xcn[AM_MAX_STEPS], nxcn = 0, xs_need = 0;
    if (do_xs) {
        nxm  = parse_cpu_list(g_xs_m, xm, AM_MAX_STEPS);
        nxn  = parse_cpu_list(g_xs_n, xn, AM_MAX_STEPS);
        nxcn = parse_cpu_list(g_xs_census_n, xcn, AM_MAX_STEPS);
        if (nxm < 1 || nxn < 1 || nxcn < 1) {
            fprintf(stderr, "bad --xs-m / --xs-n / --xs-census-n (cpu-list style)\n");
            return exp_finish(ctx) || 1;
        }
        for (int i = 0; i < nxm; i++) if (xm[i] > xmmax) xmmax = xm[i];
        for (int i = 0; i < nxn; i++) if (xn[i] > xnmax) xnmax = xn[i];
        for (int i = 0; i < nxm; i++) if (xm[i] < 1) {
            fprintf(stderr, "--xs-m must be >= 1 (m = 0 has no victim to probe)\n");
            return exp_finish(ctx) || 1;
        }
        xs_need = am_xs_pool_need(xmmax, xnmax);
        /* xnmax == 0 is legal and useful: the n = 0 column alone is gate
         * G3, the calibration that says how many of the m victims the fill
         * actually leaves in the LLC before any pressure exists. */
        if (xs_need < 1 || xs_need > AM_MAX_RAMP || xnmax < 0 ||
            g_xs_reps < 1 || g_xs_reps > AM_MAX_DREPS ||
            g_xs_creps < 1 || g_xs_creps > AM_MAX_DREPS) {
            fprintf(stderr, "bad xstruct ladder: pool need %d (cap %d), n max %d, "
                    "reps %d\n", xs_need, AM_MAX_RAMP, xnmax, g_xs_reps);
            return exp_finish(ctx) || 1;
        }
        if      (!strcmp(g_xs_fill, "demote")) { g_xs_shared = 0; g_xs_nres = 0; }
        else if (!strcmp(g_xs_fill, "shared")) { g_xs_shared = 1; g_xs_nres = 2; }
        else {
            fprintf(stderr, "bad --xs-fill %s (demote | shared)\n", g_xs_fill);
            return exp_finish(ctx) || 1;
        }
    }
    int dsteps[AM_MAX_STEPS], ndsteps = 0, dnmax = 0;
    if (do_dest) {
        ndsteps = parse_cpu_list(g_dest_n, dsteps, AM_MAX_STEPS);
        if (ndsteps < 1) {
            fprintf(stderr, "bad --dest-n %s (cpu-list style, e.g. 0,12,24,25,31)\n",
                    g_dest_n);
            return exp_finish(ctx) || 1;
        }
        for (int i = 0; i < ndsteps; i++) if (dsteps[i] > dnmax) dnmax = dsteps[i];
        if (dnmax < 1 || dnmax > AM_MAX_RAMP ||
            g_dest_reps < 1 || g_dest_reps > AM_MAX_DREPS ||
            g_dest_creps < 1 || g_dest_creps > AM_MAX_DREPS ||
            g_dest_settle < 0 || g_dest_settle > 1000000) {
            fprintf(stderr, "bad --dest-n max (%d) / --dest-reps / --dest-census-reps\n",
                    dnmax);
            return exp_finish(ctx) || 1;
        }
    }
    if (g_ramp_max < 4 || g_ramp_max > AM_MAX_RAMP ||
        g_ramp_reps < 1 || g_ramp_reps > AM_MAX_REPS ||
        g_bit_n < 4 || g_bit_n > AM_MAX_RAMP ||
        g_census_n < 1 || g_census_n > AM_MAX_RAMP ||
        g_census_holds < 1 || g_census_holds > 4096 ||
        g_scan_reps < 1 || g_scan_reps > 15 || g_victims < 1 || g_victims > 32) {
        fprintf(stderr, "bad --ramp-max/--ramp-reps/--bit-n/--census-n/"
                        "--scan-reps/--victims\n");
        return exp_finish(ctx) || 1;
    }
    int demote;
    if      (!strcmp(g_pressure, "sf"))  demote = 0;
    else if (!strcmp(g_pressure, "llc")) demote = 1;
    else { fprintf(stderr, "bad --pressure %s (sf | llc)\n", g_pressure);
           return exp_finish(ctx) || 1; }
    g_demote = demote;

    /* `sf` is kept as the alias for `e`: it is what every command line and
     * every run dir before 2026-08-23 says, and silently changing what those
     * mean would relabel the 2026-08-22 cross-type sweeps. */
    if      (!strcmp(g_victim_state, "sf") ||
             !strcmp(g_victim_state, "e"))   g_victim_build = VB_E;
    else if (!strcmp(g_victim_state, "m"))   g_victim_build = VB_M;
    else if (!strcmp(g_victim_state, "llc")) g_victim_build = VB_LLC;
    else { fprintf(stderr, "bad --victim-state %s (e|sf | m | llc)\n", g_victim_state);
           return exp_finish(ctx) || 1; }
    g_victim_demote = (g_victim_build == VB_LLC);

    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv(ctx->rep, "suite", "addr_map");

    if (ctx->dry_run) {
        say("[dry-run] re_addr_map_probe suite=addr_map mode=%s socket=%d node=%d "
            "page=1G holder=%d helpers=%s\n", g_mode, g_socket, g_node,
            g_holder_cpu, g_helpers ? g_helpers : "(physical cores of --socket minus holder)");
        if (do_scan)
            say("[dry-run] slice-scan: base + single flips PA[%d:%d] (%d addresses), "
                "%s two-bit compositions, %d random multi-bit compositions; "
                "k=%d hammer iters x %d reps, argmax REQUESTS.READS with "
                "TOR_INSERTS.IA as the witness\n",
                PLAT_ADDR_BIT_LO, PLAT_ADDR_BIT_HI,
                PLAT_ADDR_BIT_HI - PLAT_ADDR_BIT_LO + 1,
                g_pair_bits ? "all" : "no", g_rand_probes, g_khammer, g_scan_reps);
        if (do_nail)
            say("[dry-run] set-nail: %d victim(s), ramp 0..%d x %d reps, pressure=%s; "
                "arms forward / ctrl_a_same_slice_diff_set / "
                "ctrl_b_same_set_diff_slice; bit-scan=%d (n=%d) census=%d (n=%d); "
                "set-index hypothesis PA[16:6], falsified per bit by the scan\n",
                g_victims, g_ramp_max, g_ramp_reps, g_pressure,
                g_bit_scan, g_bit_n, g_census, g_census_n);
        if (do_dest) {
            say("[dry-run] evict-dest: %d victim(s), victim_state=%s pressure=%s, "
                "ladder N=", g_victims, g_victim_state, g_pressure);
            for (int i = 0; i < ndsteps; i++) say("%s%d", i ? "," : "", dsteps[i]);
            say(" x %d reps; settle=%d us; census=%d (%d reads/point); tiers "
                "priv/llc/dram cut at mid(hot,llc) and mid(llc,cold)\n",
                g_dest_reps, g_dest_settle, g_dest_census, g_dest_creps);
        }
        if (do_xs) {
            say("[dry-run] xstruct: %d target(s), fill=%s pressure=%s, m =",
                g_victims, g_xs_fill, g_pressure);
            for (int i = 0; i < nxm; i++) say("%s%d", i ? "," : "", xm[i]);
            say("  n =");
            for (int i = 0; i < nxn; i++) say("%s%d", i ? "," : "", xn[i]);
            say(" x %d reps; pool need %d congruent lines/target; census=%d "
                "(%d reads/point); ONE victim probed per trial, rotating\n",
                g_xs_reps, xs_need, g_xs_census, g_xs_creps);
        }
        say("[dry-run] out-dir=%s\n", ctx->out_dir ? ctx->out_dir : "(none)");
        return exp_finish(ctx) || 0;
    }

    /* ---- machine state ---- */
    long long pf_before = plat_cpu_prefetch_read(g_holder_cpu);
    plat_report_kv(ctx->rep, "msr_1a4_before_run", "0x%llx", (unsigned long long)pf_before);
    say("[addr_map] MSR 0x1a4 as found on cpu%d = 0x%llx (restored on every exit path)\n",
        g_holder_cpu, (unsigned long long)pf_before);

    if (plat_cpu_pkg(g_holder_cpu) != g_socket) {
        fprintf(stderr, "--holder-cpu %d is not on socket %d\n", g_holder_cpu, g_socket);
        return exp_finish(ctx) || 1;
    }
    plat_cpu_prefetch_off(g_holder_cpu);
    if (plat_cpu_pin_and_ramp(g_holder_cpu) == 0)
        say("[warn] pin/ramp of holder cpu %d failed\n", g_holder_cpu);

    /* ---- the 1 GiB window ---- */
    plat_buf_t buf;
    if (plat_buf_alloc(&buf, GIB, g_node, PLAT_PAGE_1G) != 0) {
        fprintf(stderr, "1 GiB hugepage on node %d unavailable -- this probe has "
                "no 2 MiB fallback: 2 MiB pins only PA[20:0] and leaves the "
                "slice bits above it uncontrolled.\n", g_node);
        return exp_finish(ctx) || 1;
    }
    if (buf.nchunks != 1 || buf.chunks[0].bytes != GIB) {
        fprintf(stderr, "expected one contiguous 1 GiB chunk, got %zu chunk(s)\n",
                buf.nchunks);
        plat_buf_free(&buf);
        return exp_finish(ctx) || 1;
    }
    char    *base = (char *)buf.chunks[0].virt;
    uint64_t pa0  = buf.chunks[0].phys;
    if (pa0 & (GIB - 1)) {
        fprintf(stderr, "1 GiB chunk pa 0x%llx is not 1 GiB aligned\n",
                (unsigned long long)pa0);
        plat_buf_free(&buf);
        return exp_finish(ctx) || 1;
    }
    plat_report_kv(ctx->rep, "window_pa", "0x%llx", (unsigned long long)pa0);
    say("[addr_map] 1 GiB window va=%p pa=0x%012llx node=%d\n",
        (void *)base, (unsigned long long)pa0, g_node);

    /* ---- PMON ---- */
    g_cha = plat_cha_open(PLAT_CHA_SOCKETS);
    if (!g_cha) {
        fprintf(stderr, "plat_cha_open failed (sudo? modprobe msr?)\n");
        plat_buf_free(&buf);
        return exp_finish(ctx) || 1;
    }
    plat_cha_uncore_pin(g_cha, 0);
    if (plat_cha_program(g_cha, EVT_SCAN, SL_NSLOT_SCAN) < 0) {
        fprintf(stderr, "plat_cha_program failed\n");
        plat_cha_close(g_cha);
        plat_buf_free(&buf);
        return exp_finish(ctx) || 1;
    }
    say("[addr_map] socket %d has %d active CHA slices\n",
        g_socket, plat_cha_nactive(g_cha, g_socket));

    int rc = 0;
    scan_t S;
    memset(&S, 0, sizeof S);
    plat_addr_map_init(&S.map);

    if (do_scan) {
        rc = run_slice_scan(ctx, &buf.chunks[0], &S);
    } else if (g_map_in) {
        if (plat_addr_map_load(&S.map, g_map_in) != 0) {
            fprintf(stderr, "--map-in %s: load failed\n", g_map_in);
            rc = 1;
        } else if (S.map.base_pa != pa0) {
            fprintf(stderr, "--map-in %s was measured on window 0x%llx but this "
                    "run got 0x%llx -- a map does not carry across 1 GiB pages\n",
                    g_map_in, (unsigned long long)S.map.base_pa,
                    (unsigned long long)pa0);
            rc = 1;
        } else {
            say("[addr_map] loaded slice map from %s (base_cha=%d linear=%d)\n",
                g_map_in, S.map.base_cha, S.map.linear);
        }
    } else {
        fprintf(stderr, "--mode set-nail needs --map-in (or use --mode all)\n");
        rc = 1;
    }

    if (rc) do_nail = 0;      /* no slice map -> nothing to nail against */

    /* ============================ 5b: set-nail ============================ */
    if (do_nail) {
        /* The HYPOTHESIS under test. Kim et al. report PA[16:6] / 2048 sets on
         * another SPR part; nothing below assumes it is right -- the per-bit
         * scan is what turns it into a measurement. */
        const int SET_LO = 6, SET_HI = 16;
        const uint32_t SET_MASK = (1u << (SET_HI - SET_LO + 1)) - 1;

        int cap = g_ramp_max > g_bit_n ? g_ramp_max : g_bit_n;
        if (g_census_n > cap) cap = g_census_n;
        if (wspawn(g_helpers, g_holder_cpu, g_socket, cap, 0) != 0) { rc = 1; goto done; }
        if (g_census_cpu < 0) g_census_cpu = g_wcpu[g_nw - 1];
        plat_cpu_prefetch_off(g_census_cpu);
        if (g_census && open_msr_fd(&g_census_fd, (uint32_t)g_census_cpu) != 0) {
            say("[warn] no local msr fd on census cpu %d -- the census falls "
                "back to plat_cha_shutter and carries an IPI noise floor\n",
                g_census_cpu);
            g_census_fd = -1;
        }
        say("[addr_map] %d helper cores, census cpu %d, cap %d lines "
            "(<= %d per helper per L2 set)\n",
            g_nw, g_census_cpu, cap, AM_L2_SET_CAP);
        for (int w = 0; w < g_nw; w++)
            if (!g_W[w].pin_ok) say("[warn] helper cpu %d did not ramp\n", g_W[w].cpu);

        FILE *csv = csv_open(ctx, "set_nail.csv",
            "arm,victim_id,victim_pa,victim_cha,victim_set,n,reps,evict_pct,"
            "cut_ns,hot_ns,llc_ns,cold_ns,helpers,pressure,victim_state\n");
        FILE *bcsv = g_bit_scan ? csv_open(ctx, "bit_scan.csv",
            "bit,victim_id,vb_id,vb_pa,vb_cha,vb_set,same_set_pred,arm,n,reps,"
            "evict_pct,cut_ns\n") : NULL;
        FILE *ccsv = g_census ? csv_open(ctx, "census.csv",
            "role,victim_id,line_id,pa,home_cha,n,sf_e,sf_s,llc_e,llc_s,"
            "sock_sf_e,sock_sf_s,sock_llc_e,sock_llc_s,read_ns\n") : NULL;
        FILE *scsv = csv_open(ctx, "ramp_seq.csv", "arm,victim_id,n,reps,seq\n");

        int steps[AM_MAX_STEPS], nsteps;
        ramp_steps(g_ramp_max, steps, &nsteps);

        say("\n== 5b set-nail: does PA[%d:%d] select the set? ==\n", SET_HI, SET_LO);
        say("   hypothesis set_of(pa) = (pa >> %d) & 0x%X   (%u sets)\n",
            SET_LO, SET_MASK, SET_MASK + 1);

        int nail_ok = 0, nail_run = 0;
        for (int vi = 0; vi < g_victims; vi++) {
            /* Victim ids are spread across the page so the sweep does not
             * report one set four times. */
            uint64_t vid = g_victim_id >= 0
                         ? (uint64_t)g_victim_id + (uint64_t)vi * 1361
                         : (uint64_t)(vi * 199933 + 8191);
            vid %= (GIB / LINE);
            uint64_t vpa = pa0 + vid * LINE;
            volatile uint64_t *vva = (volatile uint64_t *)(base + vid * LINE);
            uint32_t vset = (uint32_t)((vpa >> SET_LO) & SET_MASK);

            int vcha = measure_cha(vva, g_socket, g_scan_reps, g_khammer, NULL, NULL, NULL);
            int vpred = plat_addr_cha_of(&S.map, vpa);
            if (vcha < 0) {
                say("\n [victim %d id=%llu] NOT LOCALIZED -- skipped\n",
                    vi, (unsigned long long)vid);
                pt("phase=victim victim=%llu verdict=not_localized",
                   (unsigned long long)vid);
                continue;
            }

            ruler_t R;
            ruler_measure(vva, &R, 21);
            say("\n [victim %d] id=%llu pa=0x%012llx cha=%02d (model said %02d) set=%u\n"
                "   ruler hot=%llu llc=%llu cold=%llu ns -> cut=%llu ns  (%s)\n",
                vi, (unsigned long long)vid, (unsigned long long)vpa, vcha, vpred, vset,
                (unsigned long long)R.hot, (unsigned long long)R.llc,
                (unsigned long long)R.cold, (unsigned long long)R.cut,
                R.ok ? "bands ordered" : "BANDS NOT ORDERED - cut unreliable");
            if (!R.ok) {
                pt("phase=victim victim=%llu verdict=ruler_bad hot=%llu llc=%llu cold=%llu",
                   (unsigned long long)vid, (unsigned long long)R.hot,
                   (unsigned long long)R.llc, (unsigned long long)R.cold);
                continue;
            }

            arms_t A;
            memset(&A, 0, sizeof A);
            int pok = 0, pn = 0;
            A.nfwd = enumerate_congruent(&S.map, base, pa0, vid, vset, vcha,
                                         SET_LO, SET_HI, g_ramp_max,
                                         A.fwd, A.fwd_id, &pok, &pn);
            /* Control A: one OTHER set index on the SAME slice. Half the set
             * space away, so it cannot be a near-miss of the victim's set. */
            A.ca_set = (int)((vset + (SET_MASK + 1) / 2) & SET_MASK);
            A.nca = enumerate_congruent(&S.map, base, pa0, (uint64_t)-1,
                                        (uint32_t)A.ca_set, vcha,
                                        SET_LO, SET_HI, g_ramp_max,
                                        A.ca, A.ca_id, NULL, NULL);
            /* Control B: the victim's OWN set on one other slice. */
            A.ncb = enumerate_other_slice(&S.map, base, pa0, vset, vcha,
                                          SET_LO, SET_HI, g_ramp_max,
                                          A.cb, A.cb_id, &A.cb_cha);

            say("   candidates: forward=%d (model predicted %d/%d correctly), "
                "ctrlA=%d on set %d, ctrlB=%d on cha %02d\n",
                A.nfwd, pok, pn, A.nca, A.ca_set, A.ncb, A.cb_cha);
            pt("phase=candidates victim=%llu cha=%d set=%u fwd=%d ctrl_a=%d "
               "ctrl_a_set=%d ctrl_b=%d ctrl_b_cha=%d model_pred_ok=%d model_pred_n=%d",
               (unsigned long long)vid, vcha, vset, A.nfwd, A.nca, A.ca_set,
               A.ncb, A.cb_cha, pok, pn);
            if (A.nfwd < 16) {
                say("   [skip] fewer than 16 confirmed congruent lines\n");
                continue;
            }

            double pf[AM_MAX_STEPS], pa[AM_MAX_STEPS], pb[AM_MAX_STEPS];
            run_arm(csv, scsv, "forward", vid, vpa, vcha, vset, vva,
                    A.fwd, A.nfwd, steps, nsteps, &R, g_ramp_reps, pf);
            if (A.nca >= 16)
                run_arm(csv, scsv, "ctrl_a_same_slice_diff_set", vid, vpa, vcha, vset, vva,
                        A.ca, A.nca, steps, nsteps, &R, g_ramp_reps, pa);
            else memset(pa, 0, sizeof pa);
            if (A.ncb >= 16)
                run_arm(csv, scsv, "ctrl_b_same_set_diff_slice", vid, vpa, vcha, vset, vva,
                        A.cb, A.ncb, steps, nsteps, &R, g_ramp_reps, pb);
            else memset(pb, 0, sizeof pb);

            say("   %-4s", "N");
            for (int i = 0; i < nsteps; i++) say(" %5d", steps[i]);
            say("\n   %-4s", "fwd");
            for (int i = 0; i < nsteps; i++) say(" %5.0f", pf[i]);
            say("\n   %-4s", "ctlA");
            for (int i = 0; i < nsteps; i++) say(" %5.0f", A.nca >= 16 ? pa[i] : -1.0);
            say("\n   %-4s", "ctlB");
            for (int i = 0; i < nsteps; i++) say(" %5.0f", A.ncb >= 16 ? pb[i] : -1.0);
            say("\n");

            /* The verdict this probe is allowed to print: the CONTROLS, which
             * are hard zeros under any replacement policy. The forward knee is
             * a curve for the analyzer to fit -- under random replacement
             * there is no cliff to read off here. */
            double fmax = 0, amax = 0, bmax = 0, empty = pf[0];
            for (int i = 1; i < nsteps; i++) {
                if (pf[i] > fmax) fmax = pf[i];
                if (A.nca >= 16 && pa[i] > amax) amax = pa[i];
                if (A.ncb >= 16 && pb[i] > bmax) bmax = pb[i];
            }
            int ok = (empty <= 5.0) && (fmax >= 90.0) && (amax <= 5.0) && (bmax <= 5.0);
            nail_run++;
            nail_ok += ok;
            say("   verdict: empty=%.0f%% fwd_max=%.0f%% ctlA_max=%.0f%% "
                "ctlB_max=%.0f%% -> %s\n", empty, fmax, amax, bmax,
                ok ? "SET INDEX CONFIRMED at this victim"
                   : "NOT confirmed (see the arm that failed)");
            pt("phase=verdict victim=%llu cha=%d set=%u empty_pct=%.2f "
               "fwd_max_pct=%.2f ctrl_a_max_pct=%.2f ctrl_b_max_pct=%.2f ok=%d",
               (unsigned long long)vid, vcha, vset, empty, fmax, amax, bmax, ok);

            /* ---- per-bit set-index scan (only for the first victim: it is
             * 24 bits x 2 enumerations and the answer is a property of the
             * addressing, not of the victim) ---- */
            if (g_bit_scan && vi == 0 && ok) {
                say("\n   -- per-bit congruence scan: which PA bits move the set? --\n");
                say("   bit  vb_cha  same_set?   C_b(evict%%)  C_v(evict%%)  reading\n");
                for (int b = PLAT_ADDR_BIT_LO; b <= PLAT_ADDR_BIT_HI; b++) {
                    uint64_t vbid = vid ^ (1ULL << (b - 6));
                    if (vbid >= GIB / LINE) continue;
                    uint64_t vbpa = pa0 + vbid * LINE;
                    volatile uint64_t *vbva = (volatile uint64_t *)(base + vbid * LINE);
                    uint32_t vbset = (uint32_t)((vbpa >> SET_LO) & SET_MASK);
                    int same_set = (vbset == vset);
                    int vbcha = measure_cha(vbva, g_socket, g_scan_reps, g_khammer,
                                            NULL, NULL, NULL);
                    if (vbcha < 0) {
                        say("   %3d   NOT LOCALIZED\n", b);
                        continue;
                    }
                    ruler_t Rb;
                    ruler_measure(vbva, &Rb, 15);
                    if (!Rb.ok) { say("   %3d   ruler bands not ordered - skipped\n", b); continue; }

                    volatile uint64_t *gb[AM_MAX_RAMP], *gv[AM_MAX_RAMP];
                    uint64_t idb[AM_MAX_RAMP], idv[AM_MAX_RAMP];
                    int nb = enumerate_congruent(&S.map, base, pa0, vbid, vbset, vbcha,
                                                 SET_LO, SET_HI, g_bit_n, gb, idb, NULL, NULL);
                    int nv = enumerate_congruent(&S.map, base, pa0, vbid, vset, vbcha,
                                                 SET_LO, SET_HI, g_bit_n, gv, idv, NULL, NULL);
                    if (nb < 16 || nv < 16) {
                        say("   %3d   too few candidates (C_b=%d C_v=%d)\n", b, nb, nv);
                        continue;
                    }
                    wpublish(gb, nb);
                    double eb = evict_pct(vbva, gb, nb, nb, Rb.cut, g_ramp_reps, NULL);
                    wpublish(gv, nv);
                    double ev = evict_pct(vbva, gv, nv, nv, Rb.cut, g_ramp_reps, NULL);

                    /* C_v holds v's set on v_b's slice. It evicts v_b exactly
                     * when flipping b left the set alone. A LOW bit that still
                     * evicts is not in the set index; a HIGH bit that stops
                     * evicting is hashed INTO it. */
                    const char *reading =
                        (eb >= 90.0 && ev <= 5.0)  ? "IN set index"
                      : (eb >= 90.0 && ev >= 90.0) ? "tag/slice bit"
                                                   : "ambiguous";
                    say("   %3d   %02d      %-9s   %6.0f       %6.0f      %s%s\n",
                        b, vbcha, same_set ? "yes" : "no", eb, ev, reading,
                        ((ev <= 5.0) != (same_set == 0)) ? "  <-- DISAGREES with PA[16:6]" : "");
                    if (bcsv) {
                        fprintf(bcsv, "%d,%llu,%llu,0x%llx,%d,%u,%d,C_b,%d,%d,%.2f,%llu\n",
                                b, (unsigned long long)vid, (unsigned long long)vbid,
                                (unsigned long long)vbpa, vbcha, vbset, same_set,
                                nb, g_ramp_reps, eb, (unsigned long long)Rb.cut);
                        fprintf(bcsv, "%d,%llu,%llu,0x%llx,%d,%u,%d,C_v,%d,%d,%.2f,%llu\n",
                                b, (unsigned long long)vid, (unsigned long long)vbid,
                                (unsigned long long)vbpa, vbcha, vbset, same_set,
                                nv, g_ramp_reps, ev, (unsigned long long)Rb.cut);
                    }
                    pt("phase=bit_scan bit=%d victim=%llu vb=%llu vb_cha=%d "
                       "vb_set=%u same_set_pred=%d cb_pct=%.2f cv_pct=%.2f",
                       b, (unsigned long long)vid, (unsigned long long)vbid, vbcha,
                       vbset, same_set, eb, ev);
                }
                /* Record the verified range only after the scan agreed with
                 * it end to end; a partial scan leaves the map's set_lo/set_hi
                 * at 0 and plat_addr_set_of() then refuses to answer. */
                S.map.set_lo = SET_LO;
                S.map.set_hi = SET_HI;
            }

            /* ---- census ---- */
            /* NOT gated on `ok`. When the forward arm reads 0 % the census
             * is the only thing that can say WHY -- whether the pressure
             * lines reached this CHA's SF at all (so the group is scattered
             * across sets) or reached it and failed to displace the victim
             * (so the set is deeper than the group). Gating it behind the
             * arm it is meant to explain made the 2026-08-22 mnode3 null
             * undiagnosable. */
            if (g_census) {
                int cn = g_census_n < A.nfwd ? g_census_n : A.nfwd;
                if (plat_cha_program(g_cha, EVT_CENSUS, 4) < 0) {
                    say("   [warn] census reprogram failed\n");
                } else {
                    int64_t o[4], so[4];
                    uint64_t lat;
                    struct { const char *role; volatile uint64_t *look;
                             uint64_t id; int n; cl_own_t own; } arms[3] = {
                        { "floor",  vva, vid, 0, CL_FLUSHED },  /* nobody holds it   */
                        { "victim", vva, vid, 0, CL_HELD },     /* holder holds it E */
                        /* POSITIVE CONTROL: a real congruent pressure line,
                         * held by the conductor instead of by a helper. It
                         * shares the victim's slice and set index, so a zero
                         * here means the census cannot see this class of
                         * address at all, and a one means the census is fine
                         * and the helpers are the thing that is not holding. */
                        { "solo",   A.fwd[0], A.fwd_id[0], 0, CL_HOLDER },
                    };
                    for (int aidx = 0; aidx < 3; aidx++) {
                        census_line(vva, A.fwd, A.nfwd, arms[aidx].n, arms[aidx].look,
                                    vcha, arms[aidx].own, o, so, &lat);
                        say("   census %-6s: home SF_E=%lld SF_S=%lld LLC_E=%lld "
                            "LLC_S=%lld | socket-wide %lld/%lld/%lld/%lld | read=%llu ns\n",
                            arms[aidx].role,
                            (long long)o[CS_SF_E], (long long)o[CS_SF_S],
                            (long long)o[CS_LLC_E], (long long)o[CS_LLC_S],
                            (long long)so[CS_SF_E], (long long)so[CS_SF_S],
                            (long long)so[CS_LLC_E], (long long)so[CS_LLC_S],
                            (unsigned long long)lat);
                        if (ccsv) fprintf(ccsv,
                            "%s,%llu,%llu,0x%llx,%d,%d,%lld,%lld,%lld,%lld,"
                            "%lld,%lld,%lld,%lld,%llu\n", arms[aidx].role,
                            (unsigned long long)vid, (unsigned long long)arms[aidx].id,
                            (unsigned long long)vpa, vcha, arms[aidx].n,
                            (long long)o[CS_SF_E], (long long)o[CS_SF_S],
                            (long long)o[CS_LLC_E], (long long)o[CS_LLC_S],
                            (long long)so[CS_SF_E], (long long)so[CS_SF_S],
                            (long long)so[CS_LLC_E], (long long)so[CS_LLC_S],
                            (unsigned long long)lat);
                        pt("phase=census role=%s victim=%llu n=%d sf_e=%lld sf_s=%lld "
                           "llc_e=%lld llc_s=%lld read_ns=%llu", arms[aidx].role,
                           (unsigned long long)vid, arms[aidx].n,
                           (long long)o[CS_SF_E], (long long)o[CS_SF_S],
                           (long long)o[CS_LLC_E], (long long)o[CS_LLC_S],
                           (unsigned long long)lat);
                    }

                    /* Two occupancies, because one number cannot separate
                     * "the helper never got an SF entry" from "the set is
                     * churning at the knee". CENSUS_LOW sits far below the
                     * measured knee, where nothing should be evicting;
                     * @cn sits just under it. */
                    const int CENSUS_LOW = 8;
                    int narr[2] = { CENSUS_LOW < cn ? CENSUS_LOW : cn, cn };
                    for (int ai = 0; ai < 2; ai++) {
                        int nn = narr[ai];
                        if (ai == 1 && narr[1] == narr[0]) break;
                        int64_t tot[4] = {0,0,0,0};
                        uint64_t lat_sum = 0;
                        int nmiss = 0;
                        for (int k = 0; k < nn; k++) {
                            census_line(vva, A.fwd, A.nfwd, nn, A.fwd[k], vcha,
                                        CL_HELD, o, so, &lat);
                            for (int e = 0; e < 4; e++) tot[e] += o[e];
                            lat_sum += lat;
                            nmiss += (o[0] + o[1] + o[2] + o[3]) == 0;
                            if (ccsv) fprintf(ccsv,
                                "pressure,%llu,%llu,0x%llx,%d,%d,%lld,%lld,%lld,%lld,"
                                "%lld,%lld,%lld,%lld,%llu\n",
                                (unsigned long long)vid,
                                (unsigned long long)A.fwd_id[k],
                                (unsigned long long)(pa0 + A.fwd_id[k] * LINE), vcha, nn,
                                (long long)o[CS_SF_E], (long long)o[CS_SF_S],
                                (long long)o[CS_LLC_E], (long long)o[CS_LLC_S],
                                (long long)so[CS_SF_E], (long long)so[CS_SF_S],
                                (long long)so[CS_LLC_E], (long long)so[CS_LLC_S],
                                (unsigned long long)lat);
                        }
                        say("   census over %d pressure lines at N=%d (per line): "
                            "SF_E=%.2f SF_S=%.2f LLC_E=%.2f LLC_S=%.2f, "
                            "%d/%d lookup misses, mean read=%llu ns\n", nn, nn,
                            (double)tot[CS_SF_E] / nn, (double)tot[CS_SF_S] / nn,
                            (double)tot[CS_LLC_E] / nn, (double)tot[CS_LLC_S] / nn,
                            nmiss, nn, (unsigned long long)(lat_sum / (unsigned)nn));
                        pt("phase=census role=pressure victim=%llu n=%d lines=%d "
                           "sf_e_per_line=%.3f sf_s_per_line=%.3f llc_e_per_line=%.3f "
                           "llc_s_per_line=%.3f miss=%d mean_read_ns=%llu",
                           (unsigned long long)vid, nn, nn,
                           (double)tot[CS_SF_E] / nn, (double)tot[CS_SF_S] / nn,
                           (double)tot[CS_LLC_E] / nn, (double)tot[CS_LLC_S] / nn,
                           nmiss, (unsigned long long)(lat_sum / (unsigned)nn));
                        helper_witness(vid, nn);
                    }
                    plat_cha_program(g_cha, EVT_SCAN, SL_NSLOT_SCAN);
                }
            }
        }

        say("\n== set-nail summary: %d/%d victims confirmed ==\n", nail_ok, nail_run);
        pt("phase=summary victims_ok=%d victims_run=%d set_lo=%d set_hi=%d "
           "linear=%d nslice=%d", nail_ok, nail_run, S.map.set_lo, S.map.set_hi,
           S.map.linear, S.map.nslice);
        if (nail_run && !nail_ok) rc = 1;

        if (csv)  fclose(csv);
        if (bcsv) fclose(bcsv);
        if (ccsv) fclose(ccsv);
        if (scsv) fclose(scsv);
        if (g_census_fd >= 0) {
            /* Leave the shutter OPEN: a leaked global freeze bit makes every
             * later uncore counter on this package read 0, silently. */
            write_msr(g_census_fd, PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
            close(g_census_fd);
            g_census_fd = -1;
        }
        wstop();
    }

    /* ========================= evict-dest =================================
     * doc/specs/2026-08-23-sf-evict-destination-ds.zh.md.
     *
     * set-nail asks "did the line leave the private caches"; this asks WHERE
     * IT WENT. Same construction, same helper discipline, one extra cut. */
    if (do_dest && !rc) {
        const int SET_LO = 6, SET_HI = 16;
        const uint32_t SET_MASK = (1u << (SET_HI - SET_LO + 1)) - 1;
        static uint64_t lat[AM_MAX_DREPS];

        if (wspawn(g_helpers, g_holder_cpu, g_socket, dnmax, 0) != 0) { rc = 1; goto done; }
        if (g_dest_census && open_msr_fd(&g_dest_fd, (uint32_t)g_holder_cpu) != 0) {
            say("[warn] no local msr fd on holder cpu %d -- the census falls back "
                "to plat_cha_shutter and carries an IPI noise floor\n", g_holder_cpu);
            g_dest_fd = -1;
        }
        say("[addr_map] %d helper cores, cap %d lines (<= %d per helper per L2 set)\n",
            g_nw, dnmax, AM_L2_SET_CAP);
        for (int w = 0; w < g_nw; w++)
            if (!g_W[w].pin_ok) say("[warn] helper cpu %d did not ramp\n", g_W[w].cpu);

        FILE *dcsv = csv_open(ctx, "evict_dest.csv",
            "victim_id,victim_pa,victim_cha,victim_set,victim_state,pressure,n,reps,"
            "priv_pct,llc_pct,dram_pct,lat_min,lat_p25,lat_p50,lat_p75,lat_max,"
            "hot_ns,llc_ns,cold_ns,cut_lo_ns,cut_hi_ns,helpers\n");
        FILE *lcsv = csv_open(ctx, "evict_dest_lat.csv",
            "victim_id,victim_state,pressure,n,rep,lat_ns,tier\n");
        FILE *dccsv = g_dest_census ? csv_open(ctx, "evict_dest_census.csv",
            "victim_id,victim_state,pressure,n,rep,role,llc_e,llc_m,llc_s,sf_e,"
            "sock_llc_e,sock_llc_m,sock_llc_s,sock_sf_e,read_ns,tier\n") : NULL;

        say("\n== evict-dest: victim_state=%s pressure=%s -- where does the line go? ==\n",
            g_victim_state, g_pressure);
        say("   ladder N =");
        for (int i = 0; i < ndsteps; i++) say(" %d", dsteps[i]);
        say("   x %d reps/point, %d victim(s), settle %d us\n",
            g_dest_reps, g_victims, g_dest_settle);
        plat_report_kv(ctx->rep, "dest_settle_us", "%d", g_dest_settle);

        int dv_run = 0, dv_ok = 0;
        for (int vi = 0; vi < g_victims; vi++) {
            /* SAME id formula as set-nail, so the four ds Section 4.1 rows
             * (each its own process) sweep the SAME (CHA,set) targets and are
             * comparable cell by cell. */
            uint64_t vid = g_victim_id >= 0
                         ? (uint64_t)g_victim_id + (uint64_t)vi * 1361
                         : (uint64_t)(vi * 199933 + 8191);
            vid %= (GIB / LINE);
            uint64_t vpa = pa0 + vid * LINE;
            volatile uint64_t *vva = (volatile uint64_t *)(base + vid * LINE);
            uint32_t vset = (uint32_t)((vpa >> SET_LO) & SET_MASK);

            int vcha = measure_cha(vva, g_socket, g_scan_reps, g_khammer, NULL, NULL, NULL);
            if (vcha < 0) {
                say("\n [victim %d id=%llu] NOT LOCALIZED -- skipped\n",
                    vi, (unsigned long long)vid);
                pt("phase=dest_victim victim=%llu verdict=not_localized",
                   (unsigned long long)vid);
                continue;
            }

            ruler_t R;
            ruler_measure(vva, &R, 21);
            say("\n [victim %d] id=%llu pa=0x%012llx cha=%02d set=%u\n"
                "   ruler hot=%llu llc=%llu cold=%llu ns -> cuts %llu / %llu  (%s)\n",
                vi, (unsigned long long)vid, (unsigned long long)vpa, vcha, vset,
                (unsigned long long)R.hot, (unsigned long long)R.llc,
                (unsigned long long)R.cold, (unsigned long long)R.cut_lo,
                (unsigned long long)R.cut_hi,
                R.ok ? "bands ordered" : "BANDS NOT ORDERED - gate G1 fails");
            pt("phase=dest_ruler victim=%llu cha=%d set=%u hot_ns=%llu llc_ns=%llu "
               "cold_ns=%llu cut_lo_ns=%llu cut_hi_ns=%llu ruler_ok=%d",
               (unsigned long long)vid, vcha, vset, (unsigned long long)R.hot,
               (unsigned long long)R.llc, (unsigned long long)R.cold,
               (unsigned long long)R.cut_lo, (unsigned long long)R.cut_hi, R.ok);
            if (!R.ok) continue;          /* gate G1 */

            volatile uint64_t *pool[AM_MAX_RAMP];
            uint64_t pool_id[AM_MAX_RAMP];
            int pok = 0, pn = 0;
            int npool = enumerate_congruent(&S.map, base, pa0, vid, vset, vcha,
                                            SET_LO, SET_HI, dnmax,
                                            pool, pool_id, &pok, &pn);
            say("   candidates: %d congruent (model predicted %d/%d correctly)\n",
                npool, pok, pn);
            pt("phase=dest_candidates victim=%llu cha=%d set=%u pool=%d "
               "model_pred_ok=%d model_pred_n=%d",
               (unsigned long long)vid, vcha, vset, npool, pok, pn);
            if (npool < dnmax) {
                say("   [skip] fewer congruent lines (%d) than the top rung N=%d\n",
                    npool, dnmax);
                continue;
            }
            wpublish(pool, npool);

            double priv0 = -1, privtop = -1, llctop = -1, dramtop = -1, llc0 = -1;
            say("   %-5s %7s %7s %7s   %s\n", "N", "priv%", "llc%", "dram%",
                "lat ns  min/p25/p50/p75/max");
            for (int i = 0; i < ndsteps; i++) {
                int nn = dsteps[i] > npool ? npool : dsteps[i];
                int bins[TIER_N] = { 0, 0, 0 };
                for (int r = 0; r < g_dest_reps; r++) {
                    lat[r] = trial_ns(vva, pool, npool, nn);
                    int t = am_tier_of(lat[r], R.cut_lo, R.cut_hi);
                    bins[t]++;
                    if (lcsv)
                        fprintf(lcsv, "%llu,%s,%s,%d,%d,%llu,%s\n",
                                (unsigned long long)vid, g_victim_state, g_pressure,
                                nn, r, (unsigned long long)lat[r], am_tier_name(t));
                }
                plat_dist_t d;
                plat_dist_u64(lat, (size_t)g_dest_reps, &d);
                double pp = 100.0 * bins[TIER_PRIV] / g_dest_reps;
                double pl = 100.0 * bins[TIER_LLC]  / g_dest_reps;
                double pd = 100.0 * bins[TIER_DRAM] / g_dest_reps;
                if (dsteps[i] == 0)     { priv0 = pp; llc0 = pl; }
                if (dsteps[i] == dnmax) { privtop = pp; llctop = pl; dramtop = pd; }
                say("   %-5d %6.1f%% %6.1f%% %6.1f%%   %.0f/%.0f/%.0f/%.0f/%.0f\n",
                    nn, pp, pl, pd, d.min, d.p25, d.p50, d.p75, d.max);
                if (dcsv)
                    fprintf(dcsv,
                        "%llu,0x%llx,%d,%u,%s,%s,%d,%d,%.2f,%.2f,%.2f,"
                        "%.0f,%.0f,%.0f,%.0f,%.0f,%llu,%llu,%llu,%llu,%llu,%d\n",
                        (unsigned long long)vid, (unsigned long long)vpa, vcha, vset,
                        g_victim_state, g_pressure, nn, g_dest_reps, pp, pl, pd,
                        d.min, d.p25, d.p50, d.p75, d.max,
                        (unsigned long long)R.hot, (unsigned long long)R.llc,
                        (unsigned long long)R.cold, (unsigned long long)R.cut_lo,
                        (unsigned long long)R.cut_hi, g_nw);
                pt("phase=dest_ramp victim=%llu cha=%d set=%u victim_state=%s "
                   "pressure=%s n=%d reps=%d priv_pct=%.2f llc_pct=%.2f dram_pct=%.2f "
                   "p50_ns=%.0f", (unsigned long long)vid, vcha, vset, g_victim_state,
                   g_pressure, nn, g_dest_reps, pp, pl, pd, d.p50);
            }

            /* The verdict this probe prints is only what the gates decide.
             * WHERE the line went is the tier mix at the top rung, and it is
             * reported, not judged, here -- the analyzer owns that call. */
            int g2 = g_victim_build == VB_LLC ? (llc0  >= 95.0) : (priv0 >= 95.0);
            int g6 = g_victim_build == VB_LLC ? 1 : (privtop <= 10.0);
            dv_run++;
            dv_ok += (g2 && g6);
            say("   gates: G2 empty-control %s | G6 cliff %s -> %s\n",
                g2 ? "pass" : "FAIL", g6 ? "pass" : "FAIL",
                (g2 && g6) ? "usable" : "NOT usable");
            pt("phase=dest_verdict victim=%llu victim_state=%s pressure=%s "
               "g2_empty=%d g6_cliff=%d priv0_pct=%.2f llc0_pct=%.2f "
               "priv_top_pct=%.2f llc_top_pct=%.2f dram_top_pct=%.2f n_top=%d",
               (unsigned long long)vid, g_victim_state, g_pressure, g2, g6,
               priv0, llc0, privtop, llctop, dramtop, dnmax);

            /* ---- rail T2: which structure answered the probe read? ---- */
            if (g_dest_census) {
                if (plat_cha_program(g_cha, EVT_DEST, 4) < 0) {
                    say("   [warn] census reprogram failed\n");
                } else {
                    int cn[2] = { 0, dnmax };
                    for (int ci = 0; ci < 2; ci++) {
                        for (int fl = 0; fl < 2; fl++) {   /* 0 = probe, 1 = floor */
                            int64_t tot[4] = {0,0,0,0}, o[4], so[4];
                            uint64_t lsum = 0;
                            int tb[TIER_N] = {0,0,0};
                            for (int r = 0; r < g_dest_creps; r++) {
                                uint64_t ns = dest_census(vva, pool, npool, cn[ci],
                                                          vcha, fl, o, so);
                                int t = am_tier_of(ns, R.cut_lo, R.cut_hi);
                                for (int e = 0; e < 4; e++) tot[e] += o[e];
                                lsum += ns; tb[t]++;
                                if (dccsv) fprintf(dccsv,
                                    "%llu,%s,%s,%d,%d,%s,%lld,%lld,%lld,%lld,"
                                    "%lld,%lld,%lld,%lld,%llu,%s\n",
                                    (unsigned long long)vid, g_victim_state, g_pressure,
                                    cn[ci], r, fl ? "floor" : "probe",
                                    (long long)o[DS_LLC_E], (long long)o[DS_LLC_M],
                                    (long long)o[DS_LLC_S], (long long)o[DS_SF_E],
                                    (long long)so[DS_LLC_E], (long long)so[DS_LLC_M],
                                    (long long)so[DS_LLC_S], (long long)so[DS_SF_E],
                                    (unsigned long long)ns, am_tier_name(t));
                            }
                            double k = (double)g_dest_creps;
                            say("   census %-5s N=%-3d per read: LLC_E=%.2f LLC_M=%.2f "
                                "LLC_S=%.2f SF_E=%.2f | tiers %d/%d/%d | mean %llu ns\n",
                                fl ? "floor" : "probe", cn[ci],
                                tot[DS_LLC_E]/k, tot[DS_LLC_M]/k, tot[DS_LLC_S]/k,
                                tot[DS_SF_E]/k, tb[TIER_PRIV], tb[TIER_LLC],
                                tb[TIER_DRAM], (unsigned long long)(lsum / (uint64_t)g_dest_creps));
                            pt("phase=dest_census victim=%llu victim_state=%s "
                               "pressure=%s n=%d role=%s reads=%d llc_e=%.3f "
                               "llc_m=%.3f llc_s=%.3f sf_e=%.3f priv=%d llc=%d dram=%d "
                               "mean_ns=%llu", (unsigned long long)vid, g_victim_state,
                               g_pressure, cn[ci], fl ? "floor" : "probe", g_dest_creps,
                               tot[DS_LLC_E]/k, tot[DS_LLC_M]/k, tot[DS_LLC_S]/k,
                               tot[DS_SF_E]/k, tb[TIER_PRIV], tb[TIER_LLC], tb[TIER_DRAM],
                               (unsigned long long)(lsum / (uint64_t)g_dest_creps));
                        }
                        if (cn[1] == cn[0]) break;
                    }
                    /* measure_cha() for the NEXT victim needs EVT_SCAN back. */
                    plat_cha_program(g_cha, EVT_SCAN, SL_NSLOT_SCAN);
                }
            }
        }

        say("\n== evict-dest summary: %d/%d victims passed both gates "
            "(victim_state=%s pressure=%s) ==\n",
            dv_ok, dv_run, g_victim_state, g_pressure);
        pt("phase=dest_summary victims_ok=%d victims_run=%d victim_state=%s "
           "pressure=%s", dv_ok, dv_run, g_victim_state, g_pressure);

        if (dcsv)  fclose(dcsv);
        if (lcsv)  fclose(lcsv);
        if (dccsv) fclose(dccsv);
        if (g_dest_fd >= 0) {
            /* Leave the shutter OPEN: a leaked global freeze bit makes every
             * later uncore counter on this package read 0, silently. */
            write_msr(g_dest_fd, PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
            close(g_dest_fd);
            g_dest_fd = -1;
        }
        wstop();
    }

    /* ============================== xstruct ===============================
     * doc/specs/2026-08-23-ed-td-floating-ways-ds.zh.md.
     *
     * m LLC-resident victims are installed FIRST, then n ED occupants arrive,
     * then exactly one victim is read. The x axis is n (the eviction-set
     * size), the y axis is that read's dram_pct (the victim drop rate). */
    if (do_xs && !rc) {
        const int SET_LO = 6, SET_HI = 16;
        const uint32_t SET_MASK = (1u << (SET_HI - SET_LO + 1)) - 1;
        static uint64_t xlat[AM_MAX_DREPS];
        static ruler_t  XR[AM_MAX_RAMP];
        static double   agg[AM_MAX_STEPS][AM_MAX_STEPS];
        static int      aggn[AM_MAX_STEPS][AM_MAX_STEPS];

        if (wspawn(g_helpers, g_holder_cpu, g_socket, xnmax, g_xs_nres) != 0) {
            rc = 1; goto done;
        }
        if (g_xs_census && open_msr_fd(&g_dest_fd, (uint32_t)g_holder_cpu) != 0) {
            say("[warn] no local msr fd on holder cpu %d -- the census falls back "
                "to plat_cha_shutter and carries an IPI noise floor\n", g_holder_cpu);
            g_dest_fd = -1;
        }
        int npw = g_nw - g_xs_nres;
        say("[addr_map] %d helper cores (%d carry pressure, %d reserved for the "
            "`%s` fill), cap %d lines (<= %d per pressure helper per L2 set)\n",
            g_nw, npw, g_xs_nres, g_xs_fill, xnmax, AM_L2_SET_CAP);
        for (int w = 0; w < g_nw; w++)
            if (!g_W[w].pin_ok) say("[warn] helper cpu %d did not ramp\n", g_W[w].cpu);

        plat_report_kv(ctx->rep, "xs_fill", "%s", g_xs_fill);
        plat_report_kv(ctx->rep, "xs_m", "%s", g_xs_m);
        plat_report_kv(ctx->rep, "xs_n", "%s", g_xs_n);
        plat_report_kv(ctx->rep, "xs_reps", "%d", g_xs_reps);
        plat_report_kv(ctx->rep, "pressure", "%s", g_pressure);
        plat_report_kv(ctx->rep, "helpers", "%d", npw);

        FILE *xcsv = csv_open(ctx, "xstruct.csv",
            "target_id,target_pa,cha,set,fill,pressure,m,n,reps,"
            "priv_pct,llc_pct,dram_pct,"
            "lat_min,lat_p25,lat_p50,lat_p75,lat_max,helpers\n");
        FILE *xlcsv = csv_open(ctx, "xstruct_lat.csv",
            "target_id,fill,pressure,m,n,rep,vic_idx,lat_ns,tier\n");
        FILE *xrcsv = csv_open(ctx, "xstruct_ruler.csv",
            "target_id,vic_idx,vic_id,vic_pa,cha,set,"
            "hot_ns,llc_ns,cold_ns,cut_lo_ns,cut_hi_ns,ruler_ok\n");
        FILE *xccsv = g_xs_census ? csv_open(ctx, "xstruct_census.csv",
            "target_id,fill,pressure,m,n,rep,role,vic_idx,llc_e,llc_m,llc_s,sf_e,"
            "sock_llc_e,sock_llc_m,sock_llc_s,sock_sf_e,read_ns,tier\n") : NULL;

        say("\n== xstruct: fill=%s pressure=%s -- does ED pressure evict TD lines? ==\n",
            g_xs_fill, g_pressure);
        say("   m =");
        for (int i = 0; i < nxm; i++) say(" %d", xm[i]);
        say("   n =");
        for (int i = 0; i < nxn; i++) say(" %d", xn[i]);
        say("   x %d reps/cell, %d target(s), pool %d lines/target\n",
            g_xs_reps, g_victims, xs_need);

        int xt_run = 0, xt_ok = 0;
        for (int vi = 0; vi < g_victims; vi++) {
            /* SAME id formula as set-nail and evict-dest: the three modes
             * sweep the SAME (CHA, set) targets, so their rows are
             * comparable cell by cell. */
            uint64_t vid = g_victim_id >= 0
                         ? (uint64_t)g_victim_id + (uint64_t)vi * 1361
                         : (uint64_t)(vi * 199933 + 8191);
            vid %= (GIB / LINE);
            uint64_t vpa = pa0 + vid * LINE;
            volatile uint64_t *vva = (volatile uint64_t *)(base + vid * LINE);
            uint32_t vset = (uint32_t)((vpa >> SET_LO) & SET_MASK);

            int vcha = measure_cha(vva, g_socket, g_scan_reps, g_khammer, NULL, NULL, NULL);
            if (vcha < 0) {
                say("\n [target %d id=%llu] NOT LOCALIZED -- skipped\n",
                    vi, (unsigned long long)vid);
                pt("phase=xs_target target=%llu verdict=not_localized",
                   (unsigned long long)vid);
                continue;
            }

            /* The anchor line only NAMES the target; the victims and the
             * pressure come out of the congruent pool, so the anchor itself
             * is excluded and never touched again. */
            volatile uint64_t *pool[AM_MAX_RAMP];
            uint64_t pool_id[AM_MAX_RAMP];
            int pok = 0, pn = 0;
            int npool = enumerate_congruent(&S.map, base, pa0, vid, vset, vcha,
                                            SET_LO, SET_HI, xs_need,
                                            pool, pool_id, &pok, &pn);
            say("\n [target %d] anchor id=%llu pa=0x%012llx cha=%02d set=%u  "
                "pool %d/%d (model %d/%d)\n", vi, (unsigned long long)vid,
                (unsigned long long)vpa, vcha, vset, npool, xs_need, pok, pn);
            pt("phase=xs_target target=%llu cha=%d set=%u pool=%d pool_need=%d "
               "model_pred_ok=%d model_pred_n=%d", (unsigned long long)vid,
               vcha, vset, npool, xs_need, pok, pn);
            if (npool < xs_need) {
                say("   [skip] fewer congruent lines (%d) than the pool need %d\n",
                    npool, xs_need);
                continue;
            }
            volatile uint64_t **press = pool + xmmax;
            int npress = npool - xmmax;

            wpublish(press, npress);
            if (g_xs_shared) wpublish_share(pool, xmmax, g_xs_nres);
            wbroadcast(WCMD_HOLD, 0);          /* nobody holds anything yet */

            /* One ruler per victim LINE: the cuts move by ~10 ns from one
             * line to the next, and the probe rotates over all m of them. */
            int rulers_ok = 1;
            for (int k = 0; k < xmmax; k++) {
                ruler_measure(pool[k], &XR[k], 21);
                if (!XR[k].ok) rulers_ok = 0;
                if (xrcsv)
                    fprintf(xrcsv, "%llu,%d,%llu,0x%llx,%d,%u,%llu,%llu,%llu,%llu,%llu,%d\n",
                            (unsigned long long)vid, k, (unsigned long long)pool_id[k],
                            (unsigned long long)(pa0 + pool_id[k] * LINE), vcha, vset,
                            (unsigned long long)XR[k].hot, (unsigned long long)XR[k].llc,
                            (unsigned long long)XR[k].cold, (unsigned long long)XR[k].cut_lo,
                            (unsigned long long)XR[k].cut_hi, XR[k].ok);
            }
            say("   rulers: hot=%llu llc=%llu cold=%llu ns (victim 0) -> cuts %llu / %llu  (%s)\n",
                (unsigned long long)XR[0].hot, (unsigned long long)XR[0].llc,
                (unsigned long long)XR[0].cold, (unsigned long long)XR[0].cut_lo,
                (unsigned long long)XR[0].cut_hi,
                rulers_ok ? "all bands ordered" : "SOME BANDS NOT ORDERED - gate G1 fails");
            pt("phase=xs_ruler target=%llu victims=%d ruler_ok=%d hot_ns=%llu "
               "llc_ns=%llu cold_ns=%llu", (unsigned long long)vid, xmmax, rulers_ok,
               (unsigned long long)XR[0].hot, (unsigned long long)XR[0].llc,
               (unsigned long long)XR[0].cold);
            if (!rulers_ok) continue;          /* gate G1 */
            xt_run++;

            say("   %-4s |", "m\\n");
            for (int i = 0; i < nxn; i++) say(" %5d", xn[i]);
            say("   <- n (ED occupants);  cells are dram_pct (victim drop rate)\n");

            int m_ok = 0;
            for (int mi = 0; mi < nxm; mi++) {
                int m = xm[mi];
                double drop[AM_MAX_STEPS];
                double llc0 = -1;
                say("   %-4d |", m);
                for (int ni = 0; ni < nxn; ni++) {
                    int n = xn[ni] > npress ? npress : xn[ni];
                    int bins[TIER_N] = { 0, 0, 0 };
                    for (int r = 0; r < g_xs_reps; r++) {
                        int j = am_xs_probe_idx(r, m);
                        xlat[r] = xs_trial_ns(pool, xmmax, m, press, npress, n, j);
                        int t = am_tier_of(xlat[r], XR[j].cut_lo, XR[j].cut_hi);
                        bins[t]++;
                        if (xlcsv)
                            fprintf(xlcsv, "%llu,%s,%s,%d,%d,%d,%d,%llu,%s\n",
                                    (unsigned long long)vid, g_xs_fill, g_pressure,
                                    m, n, r, j, (unsigned long long)xlat[r],
                                    am_tier_name(t));
                    }
                    plat_dist_t d;
                    plat_dist_u64(xlat, (size_t)g_xs_reps, &d);
                    double pp = 100.0 * bins[TIER_PRIV] / g_xs_reps;
                    double pl = 100.0 * bins[TIER_LLC]  / g_xs_reps;
                    double pd = 100.0 * bins[TIER_DRAM] / g_xs_reps;
                    drop[ni] = pd;
                    if (xn[ni] == 0) llc0 = pl;
                    agg[mi][ni] += pd; aggn[mi][ni]++;
                    say(" %5.1f", pd);
                    if (xcsv)
                        fprintf(xcsv, "%llu,0x%llx,%d,%u,%s,%s,%d,%d,%d,"
                                "%.2f,%.2f,%.2f,%.0f,%.0f,%.0f,%.0f,%.0f,%d\n",
                                (unsigned long long)vid, (unsigned long long)vpa,
                                vcha, vset, g_xs_fill, g_pressure, m, n, g_xs_reps,
                                pp, pl, pd, d.min, d.p25, d.p50, d.p75, d.max, npw);
                    pt("phase=xs_cell target=%llu cha=%d set=%u fill=%s pressure=%s "
                       "m=%d n=%d reps=%d priv_pct=%.2f llc_pct=%.2f dram_pct=%.2f "
                       "p50_ns=%.0f", (unsigned long long)vid, vcha, vset, g_xs_fill,
                       g_pressure, m, n, g_xs_reps, pp, pl, pd, d.p50);
                }
                /* N* is where the drop curve crosses 50 %, and W_dir is what
                 * that crossing implies about the total tag count of this
                 * set. Both are computed in src/re/am_xstruct.c, which is
                 * unit-tested, because they are the numbers the verdict is
                 * read off. */
                double nstar = am_xs_cross(xn, drop, nxn, 50.0);
                double wdir  = am_xs_wdir(nstar, m);
                /* The rung the ED->TD migration cannot explain: n = 24 is
                 * the last one at which the ED still fits, so a rise at or
                 * below it is the ONLY evidence of shared capacity (ds
                 * Section 6). */
                double drop24 = -1; int n24 = -1;
                for (int ni = 0; ni < nxn; ni++)
                    if (xn[ni] <= 24) { drop24 = drop[ni]; n24 = xn[ni]; }
                say("   -> m=%-3d empty-control llc%%=%.2f  drop@n=%d: %.2f%%  "
                    "N*=%.2f  W_dir=%.2f\n", m, llc0, n24, drop24, nstar, wdir);
                pt("phase=xs_verdict target=%llu fill=%s pressure=%s m=%d "
                   "llc0_pct=%.2f n_ed_max=%d drop_ed_max_pct=%.2f n_star=%.3f "
                   "w_dir=%.3f", (unsigned long long)vid, g_xs_fill, g_pressure,
                   m, llc0, n24, drop24, nstar, wdir);
                if (m == 1 && llc0 >= 95.0) m_ok = 1;      /* gate G2 */
            }
            xt_ok += m_ok;

            /* ---- rail T2: which structure answered the probe read? ---- */
            if (g_xs_census) {
                if (plat_cha_program(g_cha, EVT_DEST, 4) < 0) {
                    say("   [warn] census reprogram failed\n");
                } else {
                    for (int mi = 0; mi < nxm; mi++) {
                        int m = xm[mi];
                        for (int ci = 0; ci < nxcn; ci++) {
                            int n = xcn[ci] > npress ? npress : xcn[ci];
                            for (int fl = 0; fl < 2; fl++) {
                                int64_t tot[4] = {0,0,0,0}, o[4], so[4];
                                uint64_t lsum = 0;
                                int tb[TIER_N] = {0,0,0};
                                for (int r = 0; r < g_xs_creps; r++) {
                                    int j = am_xs_probe_idx(r, m);
                                    uint64_t ns = xs_census(pool, xmmax, m, press,
                                                            npress, n, j, vcha, fl, o, so);
                                    int t = am_tier_of(ns, XR[j].cut_lo, XR[j].cut_hi);
                                    for (int e = 0; e < 4; e++) tot[e] += o[e];
                                    lsum += ns; tb[t]++;
                                    if (xccsv) fprintf(xccsv,
                                        "%llu,%s,%s,%d,%d,%d,%s,%d,%lld,%lld,%lld,%lld,"
                                        "%lld,%lld,%lld,%lld,%llu,%s\n",
                                        (unsigned long long)vid, g_xs_fill, g_pressure,
                                        m, n, r, fl ? "floor" : "probe", j,
                                        (long long)o[DS_LLC_E], (long long)o[DS_LLC_M],
                                        (long long)o[DS_LLC_S], (long long)o[DS_SF_E],
                                        (long long)so[DS_LLC_E], (long long)so[DS_LLC_M],
                                        (long long)so[DS_LLC_S], (long long)so[DS_SF_E],
                                        (unsigned long long)ns, am_tier_name(t));
                                }
                                double k = (double)g_xs_creps;
                                say("   census %-5s m=%-3d n=%-3d per read: LLC_E=%.2f "
                                    "LLC_M=%.2f LLC_S=%.2f SF_E=%.2f | tiers %d/%d/%d "
                                    "| mean %llu ns\n", fl ? "floor" : "probe", m, n,
                                    tot[DS_LLC_E]/k, tot[DS_LLC_M]/k, tot[DS_LLC_S]/k,
                                    tot[DS_SF_E]/k, tb[TIER_PRIV], tb[TIER_LLC],
                                    tb[TIER_DRAM],
                                    (unsigned long long)(lsum / (uint64_t)g_xs_creps));
                                pt("phase=xs_census target=%llu fill=%s pressure=%s "
                                   "m=%d n=%d role=%s reads=%d llc_e=%.3f llc_m=%.3f "
                                   "llc_s=%.3f sf_e=%.3f priv=%d llc=%d dram=%d "
                                   "mean_ns=%llu", (unsigned long long)vid, g_xs_fill,
                                   g_pressure, m, n, fl ? "floor" : "probe", g_xs_creps,
                                   tot[DS_LLC_E]/k, tot[DS_LLC_M]/k, tot[DS_LLC_S]/k,
                                   tot[DS_SF_E]/k, tb[TIER_PRIV], tb[TIER_LLC],
                                   tb[TIER_DRAM],
                                   (unsigned long long)(lsum / (uint64_t)g_xs_creps));
                            }
                        }
                    }
                    plat_cha_program(g_cha, EVT_SCAN, SL_NSLOT_SCAN);
                }
            }
        }

        /* ---- the aggregate matrix: the figure, in text ---- */
        say("\n== xstruct mean drop rate over %d target(s), fill=%s pressure=%s ==\n",
            xt_run, g_xs_fill, g_pressure);
        say("   %-4s |", "m\\n");
        for (int i = 0; i < nxn; i++) say(" %5d", xn[i]);
        say("\n");
        for (int mi = 0; mi < nxm; mi++) {
            say("   %-4d |", xm[mi]);
            for (int ni = 0; ni < nxn; ni++)
                say(" %5.1f", aggn[mi][ni] ? agg[mi][ni] / aggn[mi][ni] : 0.0);
            say("\n");
            double mean[AM_MAX_STEPS];
            for (int ni = 0; ni < nxn; ni++)
                mean[ni] = aggn[mi][ni] ? agg[mi][ni] / aggn[mi][ni] : 0.0;
            double nstar = am_xs_cross(xn, mean, nxn, 50.0);
            pt("phase=xs_mean fill=%s pressure=%s m=%d targets=%d n_star=%.3f "
               "w_dir=%.3f", g_xs_fill, g_pressure, xm[mi], xt_run, nstar,
               am_xs_wdir(nstar, xm[mi]));
        }

        say("\n== xstruct summary: %d target(s) run, %d passed the m=1 empty "
            "control (fill=%s pressure=%s) ==\n", xt_run, xt_ok, g_xs_fill, g_pressure);
        pt("phase=xs_summary targets_run=%d targets_g2_ok=%d fill=%s pressure=%s",
           xt_run, xt_ok, g_xs_fill, g_pressure);

        if (xcsv)  fclose(xcsv);
        if (xlcsv) fclose(xlcsv);
        if (xrcsv) fclose(xrcsv);
        if (xccsv) fclose(xccsv);
        if (g_dest_fd >= 0) {
            /* Leave the shutter OPEN: a leaked global freeze bit makes every
             * later uncore counter on this package read 0, silently. */
            write_msr(g_dest_fd, PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
            close(g_dest_fd);
            g_dest_fd = -1;
        }
        wstop();
    }

done:
    /* The helper threads spin forever by design; a failure path that skipped
     * wstop() would leave 31 cores at 100 % until process exit. Idempotent:
     * wstop() zeroes g_nw. */
    wstop();

    /* ---- the deliverable: the two predicates, on disk ---- */
    if (S.map.base_cha >= 0 && ctx->out_dir) {
        char path[1280];
        snprintf(path, sizeof path, "%s/addr_map.txt", ctx->out_dir);
        if (plat_addr_map_save(&S.map, path) == 0)
            say("[addr_map] wrote %s -- cha_of()/set_of() for this window\n", path);
        else
            say("[warn] could not write %s\n", path);
    }
    if (S.map.base_cha >= 0) {
        say("\n== address decomposition, this die / this SNC node / this 1 GiB window ==\n");
        say("   PA[5:0]   line offset\n");
        if (S.map.set_lo)
            say("   PA[%d:%d]  set index  (%u sets)      set_of(pa) = (pa >> %d) & 0x%X\n",
                S.map.set_hi, S.map.set_lo, plat_addr_nsets(&S.map),
                S.map.set_lo, plat_addr_nsets(&S.map) - 1);
        else
            say("   set index  NOT VERIFIED this run (bit scan did not complete)\n");
        say("   slice      %s over PA[%d:%d], %d slices observed, base_cha=%d\n",
            S.map.linear ? "XOR-linear (measured delta table)"
                         : "measured delta table, composition NOT XOR-linear",
            PLAT_ADDR_BIT_HI, PLAT_ADDR_BIT_LO, S.map.nslice, S.map.base_cha);
    }

    plat_cha_close(g_cha);
    plat_buf_free(&buf);
    return exp_finish(ctx) || rc;
}
